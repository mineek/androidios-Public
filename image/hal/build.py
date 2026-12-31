#!/usr/bin/env python3
"""build.py: build the hardware services (one process, ios-hals) with the NDK,
against the GSI's own libraries. Run image/art/build.py first, for its libc++ headers."""
import concurrent.futures as cf, glob, os, struct, subprocess, sys
here = os.path.dirname(os.path.abspath(__file__)); top = os.path.dirname(os.path.dirname(here))
src = f'{top}/build/src'; hw = f'{src}/interfaces'; out = f'{top}/build/hal'; gen = f'{out}/gen'
ndk = glob.glob(f'{top}/build/ndk/*/toolchains/llvm/prebuilt/*')[0]
aidl = glob.glob(f'{top}/build/sdk/bt/*/aidl')[0]
system = os.environ.get('ANDROIDIOS_SYSTEM_ROOT', f'{top}/build/system/root/data')
root = f'{system}/system/lib64'

# Interface packages and the frozen versions that the image's libraries have.
packages = {
    'security/keymint/aidl/aidl_api/android.hardware.security.keymint': 4,
    'security/secureclock/aidl/aidl_api/android.hardware.security.secureclock': 1,
    'security/sharedsecret/aidl/aidl_api/android.hardware.security.sharedsecret': 1,
    'health/aidl/aidl_api/android.hardware.health': 4,
    'common/aidl/aidl_api/android.hardware.common': 2,
    'common/fmq/aidl/aidl_api/android.hardware.common.fmq': 1,
    'power/aidl/aidl_api/android.hardware.power': 6,
    '../hwsys/media/aidl_api/android.media.audio.common.types': 4,
    '../hwsys/media/aidl_api/android.media.audio.eraser.types': 1,
    'audio/aidl/aidl_api/android.hardware.audio.common': 4,
    'audio/aidl/aidl_api/android.hardware.audio.effect': 3,
    'audio/aidl/aidl_api/android.hardware.audio.core.sounddose': 3,
    'audio/aidl/aidl_api/android.hardware.audio.core': 4,
    'drm/common/aidl/aidl_api/android.hardware.drm.common': 1,
    'graphics/common/aidl/aidl_api/android.hardware.graphics.common': 7,
    'graphics/allocator/aidl/aidl_api/android.hardware.graphics.allocator': 2,
    'graphics/composer/aidl/aidl_api/android.hardware.graphics.composer3': 4,
}
libs = ['libkeymint_fake_latest', 'libbinder_ndk', 'liblog', 'libbase', 'libfmq', 'libcutils', 'libutils', 'libc++']

def run(*c):
    r = subprocess.run(c, capture_output=True, text=True)
    if r.returncode: sys.exit(' '.join(c[-3:]) + '\n' + '\n'.join((r.stdout + r.stderr).splitlines()[:40]))

# (Some were not frozen yet in the sources.)
dirs = {p: next(d for d in (f'{hw}/{p}/{v}', f'{hw}/{p}/current') if os.path.isdir(d)) for p, v in packages.items()}
stamp = f'{gen}/stamp'; key = repr(sorted(packages.items()))
if not os.path.exists(stamp) or open(stamp).read() != key:
    jobs = []
    for p, v in packages.items():
        d = dirs[p]; hash = open(f'{d}/.hash').read().split()[-1] if os.path.exists(f'{d}/.hash') else 'notfrozen'
        for r, _, fs in os.walk(d):
            jobs += [(f'{aidl}', '--lang=ndk', '--structured', '--stability=vintf', f'--version={v}', f'--hash={hash}', '--min_sdk_version=35',
                *(f'-I{i}' for i in dirs.values()), '-h', f'{gen}/include', '-o', f'{gen}/src', os.path.join(r, f)) for f in fs if f.endswith('.aidl')]
    os.makedirs(gen, exist_ok=True)
    with cf.ThreadPoolExecutor() as e: list(e.map(lambda j: run(*j), jobs))
    for d in ('apex/apexd/aidl',):         # not for vendors, so without versions
        for r, _, fs in os.walk(f'{src}/{d}'):
            for f in fs:
                if f.endswith('.aidl'): run(aidl, '--lang=ndk', '--min_sdk_version=35', f'-I{src}/{d}', '-h', f'{gen}/include', '-o', f'{gen}/local', os.path.join(r, f))
    open(stamp, 'w').write(key)

for f in glob.glob(f'{here}/aidl/**/*.aidl', recursive=True):
    version = 2 if '/hyper/' in f else 1
    run(aidl, '--lang=ndk', '--structured', '--stability=vintf', '--min_sdk_version=35', f'--version={version}', '--hash=notfrozen',
        f'-I{here}/aidl', *(f'-I{i}' for i in dirs.values()), '-h', f'{gen}/include', '-o', f'{gen}/local', f)

# The maps that Android's BPF programs would have.
with open(f'{gen}/include/bpf_maps.inc', 'w') as f:
    for o in sorted(glob.glob(f'{system}/apex/com.android.tethering/etc/bpf/mainline/*.o')):
        if o.endswith('test.o'): continue
        run(f'{ndk}/bin/llvm-objcopy', f'--dump-section=.android_maps={out}/maps', o, f'{out}/maps.o')
        d = open(f'{out}/maps', 'rb').read()
        for i in range(0, len(d), 192):
            type, key, value, entries, flags = struct.unpack_from('<5I', d, i); path = d[i + 0x76:i + 192].split(b'\0')[0].decode()
            if type not in (24, 27): f.write(f'{{{type}, {key}, {value}, {entries}, {flags}, "{path}"}},\n')

flags = ['--target=aarch64-linux-android35', '-std=gnu++20', '-O2', '-fno-rtti', '-fPIC', '-march=armv8.2-a', '-Wall', '-Wno-unused-parameter', '-DNDEBUG', '-nostdinc++',
    '-isystem', f'{top}/build/art/gen/libcxx', '-isystem', f'{ndk}/sysroot/usr/include/c++/v1', f'-I{gen}/include', f'-I{src}/keymaster/ng/include',
    f'-I{src}/keymaster/include', f'-I{src}/libbase/include', f'-I{src}/fmtlib/include', f'-I{src}/core/libcutils/include', f'-I{src}/fmq/include', f'-I{src}/fmq/base', f'-I{src}/logging/liblog/include', f'-I{src}/core/libsystem/include', f'-I{src}/core/libutils/include', f'-I{src}/core/libutils/binder/include', f'-I{src}/native/libs/binder/ndk/include_cpp', f'-idirafter{src}/native/libs/binder/ndk/include_platform']
def compile(f):
    o = f'{out}/{os.path.basename(f)}.o'; run(f'{ndk}/bin/clang++', *flags, '-c', f, '-o', o); return o
with cf.ThreadPoolExecutor() as e: objs = list(e.map(compile, sorted(glob.glob(f'{here}/*.cpp') + glob.glob(f'{gen}/local/**/*.cpp', recursive=True))))
versions = [f'{os.path.basename(p)}-V{v}-ndk' for p, v in packages.items()]
run(f'{ndk}/bin/clang++', '--target=aarch64-linux-android35', '-nostdlib++', '-pie', '-Wl,--build-id=sha1', '-Wl,-z,max-page-size=16384', '-Wl,--allow-shlib-undefined', *objs,
    *(f'{root}/{l}.so' for l in versions + libs), '-o', f'{out}/ios-hals')

# Two libraries that other processes load, so they bring their own libc++.
lib = f'{out}/root/vendor/lib64/hw'; os.makedirs(lib, exist_ok=True)
shared = ['--target=aarch64-linux-android35', '-shared', '-fPIC', '-O2', '-march=armv8.2-a', '-Wall', '-Wno-unused-parameter', '-Wno-nullability-completeness', '-fvisibility=hidden', '-static-libstdc++',
    '-Wl,--build-id=sha1', '-Wl,-z,max-page-size=16384', '-Wl,--exclude-libs,ALL', '-Wl,--no-undefined',
    f'-I{src}/core/libcutils/include', f'-I{src}/hwhardware/include', f'-I{src}/core/libsystem/include', f'-idirafter{src}/native/libs/nativewindow/include',
    f'-idirafter{src}/native/libs/arect/include', f'-idirafter{src}/native/libs/nativebase/include']
gfx = f'{here}/../gfx'; mapper = f'{hw}/graphics/mapper/stable-c'
run(f'{ndk}/bin/clang++', *shared, '-std=gnu++20', f'-I{mapper}/include', f'-I{mapper}/implutils/include', f'-I{gen}/include', f'-I{src}/libbase/include', f'-I{src}/logging/liblog/include', f'-I{src}/native/libs/binder/ndk/include_cpp',
    f'{gfx}/mapper.cpp', '-Wl,-soname,mapper.ios.so', '-llog', '-lbinder_ndk', '-o', f'{lib}/mapper.ios.so')
run(f'{ndk}/bin/clang', *shared, '-std=gnu11', '-Wno-unused-function', f'-I{src}/native/vulkan/include', f'{gfx}/vulkan.c', '-Wl,-soname,vulkan.ios.so', f'{root}/libnativewindow.so', '-o', f'{lib}/vulkan.ios.so')
