#!/usr/bin/env python3
"""build.py [ninja arguments]: build ART with the NDK, against the GSI's own libraries.

The parts that know how Java references are stored are built from source
(libart, libartbase, libdexfile and friends, dex2oat); everything else is linked to
as it is in the image, which works because libc++ is given the platform's
namespace. The sources come from the lists in ART's Android.bp files.
"""
import glob, os, re, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
top = os.path.dirname(os.path.dirname(here))
src = f'{top}/build/src'; art = f'{src}/art'; out = f'{top}/build/art'; gen = f'{out}/gen'
ndk = glob.glob(f'{top}/build/ndk/*/toolchains/llvm/prebuilt/*')[0]
sysroot = os.environ.get('ANDROIDIOS_SYSTEM_ROOT', f'{top}/build/system/root/data')
debug = os.environ.get('ART_DEBUG') == '1'
if debug: out += '-debug'
os.makedirs(gen, exist_ok=True)

# --- Android.bp

def parse_bp(path):
    s = open(path).read()
    tokens = re.findall(r'//[^\n]*|/\*.*?\*/|"(?:[^"\\]|\\.)*"|[A-Za-z_][\w.\-]*|\d+|[{}\[\]():,=+@]', s, re.S)
    tokens = [t for t in tokens if t[:2] not in ('//', '/*')]
    i = 0
    def value():
        nonlocal i
        v = primary()
        while i < len(tokens) and tokens[i] == '+':
            i += 1; w = primary()
            if isinstance(v, list) and isinstance(w, list): v = v + w
        return v
    def primary():
        nonlocal i
        t = tokens[i]; i += 1
        if t == '[':
            r = []
            while tokens[i] != ']':
                r.append(value())
                if tokens[i] == ',': i += 1
            i += 1; return r
        if t == '{': return props('}')
        if t[0] == '"': return t[1:-1]
        if i < len(tokens) and tokens[i] == '(':        # select(...): nothing here needs one
            depth = 0
            while True:
                depth += (tokens[i] == '(') - (tokens[i] == ')'); i += 1
                if not depth: return []
        return t
    def props(end):
        nonlocal i
        r = {}
        while tokens[i] != end:
            k = tokens[i].strip('"'); i += 2
            r[k] = value()
            if tokens[i] == ',': i += 1
        i += 1; return r
    modules = {}
    while i < len(tokens):
        kind = tokens[i]; i += 1
        if tokens[i] in '=+':
            i += 1 if tokens[i] == '=' else 2
            value()
        else:
            i += 1; m = props('}'); m['kind'] = kind
            if 'name' in m: modules[m['name']] = m
    return modules

def srcs(d, name):
    """The arm64 Android sources of a module, generated ones included."""
    bp = parse_bp(f'{art}/{d}/Android.bp'); m = bp[name]
    r = list(m.get('srcs', []))
    for k in ('arch', 'codegen'): r += m.get(k, {}).get('arm64', {}).get('srcs', [])
    r += m.get('target', {}).get('android', {}).get('srcs', [])
    r = [f'{art}/{d}/{f}' for f in dict.fromkeys(r) if not f.startswith(':')]
    for g in m.get('generated_sources', []):
        if g in bp: r += [operators(d, h) for h in bp[g]['srcs']]
    return list(dict.fromkeys(r))

rules = []
def build(outs, rule, ins, implicit=(), **kv):
    rules.append(f'build {outs}: {rule} {" ".join(ins)}' + (f' | {" ".join(implicit)}' if implicit else '') + '\n' + ''.join(f'  {k} = {v}\n' for k, v in kv.items()))

generated = {}
def operators(d, h):
    o = f'{gen}/{d}/{h}.operator_out.cc'
    if o not in generated:
        generated[o] = 1; build(o, 'operators', [f'{art}/{d}/{h}'], base=f'{art}/{d}')
    return o

# --- flags

def aconfig(files, header, ns, macro=''):
    names = sorted(set(re.findall(r'^\s*name: "(\w+)"', ''.join(open(f).read() for f in files), re.M)))
    s = '#pragma once\n' + ''.join(f'#define {macro}{n.upper()} false\n' for n in names if macro)
    s += f'namespace {ns} {{\n' + ''.join(f'constexpr bool {n}() {{ return false; }}\n' for n in names) + '}\n'
    s += ''.join(f'static inline bool {ns.replace("::", "_")}_{n}() {{ return false; }}\n' for n in names)
    p = f'{gen}/{header}'
    if not os.path.exists(p) or open(p).read() != s: open(p, 'w').write(s)
aconfig([f'{art}/build/flags/art-flags.aconfig'], 'com_android_art_flags.h', 'com::android::art::flags', 'COM_ANDROID_ART_FLAGS_')
aconfig([f'{art}/build/flags/art-rw-flags.aconfig'], 'com_android_art_rw_flags.h', 'com::android::art::rw::flags')

# libc++ of the NDK, in the namespace of the platform's.
site = open(f'{ndk}/sysroot/usr/include/c++/v1/__config_site').read().replace('__ndk1', '__1')
os.makedirs(f'{gen}/libcxx', exist_ok=True); open(f'{gen}/libcxx/__config_site', 'w').write(site)

defines = '''ART_TARGET ART_TARGET_ANDROID ART_DEFAULT_GC_TYPE_IS_CMS ART_PAGE_SIZE_AGNOSTIC=1 USE_D8_DESUGAR=1
ART_STACK_OVERFLOW_GAP_arm=8192 ART_STACK_OVERFLOW_GAP_arm64=8192 ART_STACK_OVERFLOW_GAP_riscv64=8192 ART_STACK_OVERFLOW_GAP_x86=8192 ART_STACK_OVERFLOW_GAP_x86_64=8192
ART_FRAME_SIZE_LIMIT=1744 ART_BASE_ADDRESS=0x02000000 ART_BASE_ADDRESS_MIN_DELTA=(-0x1000000) ART_BASE_ADDRESS_MAX_DELTA=0x1000000
ART_ENABLE_CODEGEN_arm64 VIXL_INCLUDE_TARGET_A64 VIXL_CODE_BUFFER_MALLOC _GNU_SOURCE'''.split()
defines += ['DYNAMIC_ANNOTATIONS_ENABLED=1', 'VIXL_DEBUG'] if debug else ['NDEBUG']
incs = [f'{here}/include', gen, f'{out}/gen', f'{art}/libartbase', f'{art}/libdexfile', f'{art}/libdexfile/external/include', f'{art}/runtime', f'{art}/compiler/export', f'{art}/compiler',
        f'{art}/dex2oat', f'{art}/disassembler', f'{art}/libelffile', f'{art}/libprofile', f'{art}/libartpalette/include', f'{art}/libnativebridge/include',
        f'{art}/libnativeloader/include', f'{art}/sigchainlib', f'{art}/cmdline', f'{art}/tools/cpp-define-generator', f'{art}/libdexfile/external/include', art,
        f'{src}/libbase/include', f'{src}/fmtlib/include', f'{src}/logging/liblog/include', f'{src}/libnativehelper/include_jni', 
        f'{src}/libnativehelper/header_only_include', f'{src}/libnativehelper/include_platform_header_only', f'{src}/libnativehelper/include_platform', f'{src}/unwinding/libunwindstack/include', f'{src}/libprocinfo/include', f'{src}/libziparchive/include', f'{src}/libziparchive/incfs_support/include',
        f'{src}/tinyxml2', f'{src}/lz4/lib', f'{src}/lzma/C', f'{src}/dlmalloc', f'{src}/vixl/src', f'{src}/cpu_features/include', f'{src}/core/libcutils/include',
        f'{src}/core/libsystem/include', f'{src}/core/libutils/include',
        f'{src}/libcore/ojluni/src/main/native', f'{src}/libnativehelper/include']         # last: it has a Utils.h, and macOS ignores case
# Headers private to bionic, behind the NDK's own.
after = [f'{src}/bionic/libc/platform', f'{src}/bionic/libc']
common = ' '.join(['--target=aarch64-linux-android35', '-fPIC', '-O3' if not debug else '-O1', '-gline-tables-only', '-march=armv8.2-a', '-mbranch-protection=none', '-ffunction-sections',
    '-fno-exceptions', '-ftrivial-auto-var-init=zero', '-fstrict-aliasing', '-fvisibility=protected', '-Wno-everything', '-Werror=return-type', '-Wno-return-type-c-linkage'] + [f"'-D{d}'" for d in defines] + [f'-I{i}' for i in incs] + [f'-idirafter{a}' for a in after])
cxx = f'-std=gnu++2a -fno-rtti -nostdinc++ -isystem {gen}/libcxx -isystem {ndk}/sysroot/usr/include/c++/v1'

def objects(name, files, extra='', implicit=()):
    r = []
    for f in files:
        o = f'{out}/obj/{name}/' + os.path.relpath(f, gen if f.startswith(gen) else src if f.startswith(src) else here).replace('../', '') + '.o'
        rule = 'cxx' if f.endswith(('.cc', '.cpp')) else 'as' if f.endswith('.S') else 'cc'
        build(o, rule, [f], [f'{out}/gen/asm_defines.h', *implicit], extra=extra); r.append(o)
    return r
def shared(name, objs, libs, extra=''):
    o = f'{out}/{name}.so'
    build(o, 'link', objs, [x for x in libs if x.startswith(out)], flags=f'-shared -Wl,-soname,{name}.so {extra}', libs=' '.join(libs)); return o
def binary(name, objs, libs):
    o = f'{out}/{name}'; build(o, 'link', objs, [x for x in libs if x.startswith(out)], flags='-pie', libs=' '.join(libs)); return o

apex = f'{sysroot}/apex/com.android.art/lib64'
def gsi(*names): return [f'{apex}/{n}.so' for n in names]
base = gsi('libc++', 'libbase') + [f'{sysroot}/system/lib64/liblog.so', f'{sysroot}/system/lib64/libz.so', f'{sysroot}/apex/com.android.runtime/lib64/bionic/libc.so', '-lm', '-ldl']

# --- generated code

build(f'{out}/asm_defines.s', 'cxx_s', [f'{art}/tools/cpp-define-generator/asm_defines.cc'])
build(f'{out}/gen/asm_defines.h', 'asm_defines', [f'{out}/asm_defines.s'])
mterp = f'{gen}/mterp_arm64ng.S'
common_mterp = parse_bp(f'{art}/runtime/Android.bp')['libart_mterp.arm64ng']
build(mterp, 'mterp', sorted(glob.glob(f'{art}/runtime/interpreter/mterp/arm64ng/*.S')))

# --- libraries

zip_o = objects('ziparchive', [f'{src}/libziparchive/{f}' for f in ('zip_archive.cc', 'zip_archive_stream_entry.cc', 'zip_cd_entry_map.cc', 'zip_error.cpp', 'zip_writer.cc', 'incfs_support/signal_handling.cpp')], '-DZLIB_CONST -D_FILE_OFFSET_BITS=64') + \
    objects('tinyxml2', [f'{src}/tinyxml2/tinyxml2.cpp'])
artbase_o = objects('libartbase', srcs('libartbase', 'libartbase_defaults'))
artbase = shared('libartbase', artbase_o + zip_o, gsi('libartpalette') + base, '-Wl,--exclude-libs=libziparchive.a')
dexfile_o = objects('libdexfile', srcs('libdexfile', 'libdexfile_defaults'))
dexfile = shared('libdexfile', dexfile_o + zip_o, [artbase] + gsi('libartpalette') + base)
profile_o = objects('libprofile', srcs('libprofile', 'libprofile_defaults'))
profile = shared('libprofile', profile_o, [artbase, dexfile] + gsi('libartpalette') + base)
elffile_o = objects('libelffile', srcs('libelffile', 'libelffile-defaults'))
cpu_o = objects('cpu_features', [f'{src}/cpu_features/{f}' for f in ('src/impl_aarch64_linux_or_android.c', 'src/filesystem.c', 'src/hwcaps.c', 'src/stack_line_reader.c', 'src/string_view.c')],
    f'-DSTACK_LINE_READER_BUFFER_SIZE=1024 -DHAVE_STRONG_GETAUXVAL')

runtime = [f for f in srcs('runtime', 'libart-runtime_common_defaults') if not f.endswith('metrics/statsd.cc')] + [mterp, f'{here}/stubs.cc']
runtime_o = objects('libart', runtime, '-DBUILDING_LIBART -fno-delete-null-pointer-checks')
deps = gsi('libartpalette', 'liblz4', 'liblzma', 'libnativebridge', 'libnativeloader', 'libsigchain', 'libunwindstack')
libart = shared('libart', runtime_o + elffile_o + cpu_o + objects('nojit', [f'{here}/nojit.cc']), [artbase, dexfile, profile] + deps + base + [f'{sysroot}/apex/com.android.runtime/lib64/bionic/libdl_android.so'])

vixl = glob.glob(f'{src}/vixl/src/*.cc') + glob.glob(f'{src}/vixl/src/aarch64/*.cc')
compiler_o = objects('compiler', srcs('compiler', 'libart-compiler-defaults') + [f'{art}/compiler/optimizing/{f}' for f in ('nodes_shared.cc', 'instruction_simplifier_shared.cc')]) + objects('vixl', vixl)
dex2oat_o = objects('dex2oat', srcs('dex2oat', 'libart-dex2oat-defaults') + [f'{art}/dex2oat/linker/arm/relative_patcher_arm_base.cc'] + srcs('dex2oat', 'dex2oat-defaults') + srcs('disassembler', 'libart-disassembler-defaults'))
# On its own legs, so that it does not matter which runtime the image has.
dex2oat = binary('dex2oat64', dex2oat_o + compiler_o + runtime_o + elffile_o + cpu_o + dexfile_o + profile_o + artbase_o + zip_o, deps + base + [f'{sysroot}/apex/com.android.runtime/lib64/bionic/libdl_android.so'])

jvm = shared('libopenjdkjvm', objects('openjdkjvm', srcs('openjdkjvm', 'libopenjdkjvm_defaults')), [libart, artbase, dexfile] + gsi('libnativehelper', 'libnativebridge', 'libnativeloader') + base)

# app_process, which is also the zygote (image/zygote).
zygote = f'{top}/image/zygote'
app_process = binary('app_process64', objects('zygote', [f'{zygote}/app_main.cpp', f'{zygote}/zygote.cpp'], f'-I{src}/base/core/jni/include -I{src}/core/libutils/binder/include'),
    [f'{sysroot}/system/lib64/{n}.so' for n in ('libandroid_runtime', 'libbinder', 'libcutils', 'libhidlbase')] + gsi('libsigchain') +
    [f'{sysroot}/system/lib64/{n}.so' for n in ('libutils', 'libwilhelm')] + [f'-Wl,--export-dynamic-symbol=fork,--export-dynamic-symbol=getsockname,--export-dynamic-symbol=_ZN7android4util13ExecuteBinaryERKNSt3__16vectorINS1_12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEENS6_IS8_EEEE,--version-script={zygote}/exports.txt'] + base)

header = f'''ninja_required_version = 1.8
cxx = {ndk}/bin/clang++
cc = {ndk}/bin/clang
flags = {common}
cxxflags = {cxx}
rule cxx
  command = $cxx $flags $cxxflags $extra -MD -MF $out.d -c $in -o $out
  depfile = $out.d
  deps = gcc
  description = $out
rule cxx_s
  command = $cxx $flags $cxxflags -MD -MF $out.d -S $in -o $out
  depfile = $out.d
  deps = gcc
rule cc
  command = $cc $flags $extra -MD -MF $out.d -c $in -o $out
  depfile = $out.d
  deps = gcc
rule as
  command = $cc $flags $extra -D__ASSEMBLY__ -MD -MF $out.d -c $in -o $out
  depfile = $out.d
  deps = gcc
rule asm_defines
  command = python3 {art}/tools/cpp-define-generator/make_header.py $in > $out
rule operators
  command = python3 {art}/tools/generate_operator_out.py $base $in > $out
rule mterp
  command = python3 {art}/runtime/interpreter/mterp/gen_mterp.py $out $in
rule link
  command = $cxx --target=aarch64-linux-android35 -nostdlib++ -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1 -Wl,-Bsymbolic -Wl,--gc-sections -Wl,--allow-shlib-undefined $flags_ $flags -o $out @$out.rsp $libs
  rspfile = $out.rsp
  rspfile_content = $in
  description = $out
'''.replace('$flags_ $flags -o', '$flags -o')
open(f'{out}/build.ninja', 'w').write(header + '\n'.join(rules))
sys.exit(subprocess.call(['ninja', '-C', out, *sys.argv[1:]]))
