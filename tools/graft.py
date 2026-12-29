#!/usr/bin/env python3
"""graft.py TARGET OBJECTS... -o OUT --region FIRST LAST [--lld LD]

Replace part of a stripped-of-nothing ELF library by newly compiled code.
The functions from symbol FIRST up to and including symbol LAST make room for
the text of OBJECTS (compiled with -fno-pic); their data goes to a new segment
at the end. Undefined symbols are taken from TARGET. Whatever in TARGET referred
to a replaced function now refers to the new function of that name. Text stays in
one segment, as elfpack requires.
"""
import argparse, hashlib, os, struct, subprocess, sys, tempfile

ap = argparse.ArgumentParser()
ap.add_argument('target'); ap.add_argument('objects', nargs='+')
ap.add_argument('-o', required=True); ap.add_argument('--region', nargs=2, required=True)
ap.add_argument('--lld', default='ld.lld')
ap.add_argument('--alias', action='append', default=[], help='NEW=OLD: references to OLD go to NEW')
a = ap.parse_args()
die = lambda *m: sys.exit('graft: ' + ' '.join(map(str, m)))

class Elf:
    def __init__(self, path):
        b = self.b = bytearray(open(path, 'rb').read())
        self.phoff, self.shoff = struct.unpack_from('<QQ', b, 32)
        self.phnum, _, self.shnum, self.shstr = struct.unpack_from('<4H', b, 56)
        self.ph = [list(struct.unpack_from('<IIQQQQQQ', b, self.phoff + 56 * i)) for i in range(self.phnum)]
        self.sh = [list(struct.unpack_from('<IIQQQQIIQQ', b, self.shoff + 64 * i)) for i in range(self.shnum)]
        self.names = [self.str(self.sh[self.shstr][4] + s[0]) for s in self.sh]
    def str(self, off): return self.b[off:self.b.index(0, off)].decode()
    def sec(self, name): return self.sh[self.names.index(name)]
    def symbols(self, name='.symtab'):
        s = self.sec(name); st = self.sh[s[6]][4]
        for o in range(s[4], s[4] + s[5], 24):
            n, info, other, shndx, value, size = struct.unpack_from('<IBBHQQ', self.b, o)
            yield self.str(st + n), info & 15, shndx, value, size

t = Elf(a.target)
syms = [s for s in t.symbols() if s[2] and s[2] < 0xff00]
def plain(n): return n.split('.__uniq.')[0].split('.llvm.')[0]
funcs = {}; choices = {}
for n, ty, _, v, size in syms:
    if ty in (1, 2, 10): funcs.setdefault(n, (v, size))
    if ty == 10: choices[n] = None         # the address is that of a resolver
for n in choices:                          # every processor here has these versions
    for v in (f'__{n}_aarch64', f'__{n}_aarch64_simd', f'__{n}_aarch64_mte'):
        if v in funcs: choices[n] = funcs[v]
for r in a.region:
    if r not in funcs: die('no symbol', r)
lo = funcs[a.region[0]][0]; hi = sum(funcs[a.region[1]])
text = t.sec('.text')
if not text[3] <= lo < hi <= text[3] + text[5]: die('region is not in .text')
end = max(p[3] + p[6] for p in t.ph if p[0] == 1)
base = (end + 0xffff) & ~0xffff

# ---- link the new code ----
tmp = tempfile.mkdtemp()
merged = os.path.join(tmp, 'm.o'); out = os.path.join(tmp, 'new')
subprocess.run([a.lld, '-r', '-o', merged, *a.objects], check=True)
m = Elf(merged)
needed = {s[0] for s in m.symbols() if s[0] and not s[2]}
have = {s[0] for s in m.symbols() if s[0] and s[2]}
inside = lambda v: lo <= v < hi
script = 'SECTIONS {\n'
missing = []
for n in sorted(needed):
    if n in choices:
        if not choices[n]: die('no version of', n)
        script += f'  "{n}" = {choices[n][0]:#x};\n'
    elif n in funcs and not inside(funcs[n][0]): script += f'  "{n}" = {funcs[n][0]:#x};\n'
    elif n != '_GLOBAL_OFFSET_TABLE_': missing.append(n)
if missing: die('not in the target:', *missing)
script += f'''  . = {lo:#x}; .text : {{ *(.text .text.*) }}
  __over = . - {hi:#x}; ASSERT(. <= {hi:#x}, "the new code is too large")
  . = {base:#x}; .rodata : {{ *(.rodata .rodata.*) }} .data.rel.ro : {{ *(.data.rel.ro .data.rel.ro.*) }}
  .init_array : {{ __ctors = .; *(.init_array .init_array.*) __ctors_end = .; }} .got : {{ *(.got .got.plt) }}
  .data : {{ *(.data .data.*) }} . = ALIGN(16); __file_end = .; .bss : {{ *(.bss .bss.* COMMON) }} __mem_end = .;
  /DISCARD/ : {{ *(.eh_frame .eh_frame_hdr .comment .note.* .llvm_addrsig) }} }}\n'''
open(os.path.join(tmp, 's'), 'w').write(script)
subprocess.run([a.lld, '-static', '--emit-relocs', '--gc-sections', '-e', '0', '-z', 'max-page-size=16384',
                *(x for n in funcs if n in have and not n.startswith('_ZN') for x in ('-u', n)), '-T', os.path.join(tmp, 's'), merged, '-o', out], check=False).returncode and die('linking failed')
n = Elf(out)
nsym = {s[0]: s for s in n.symbols() if s[0]}
if nsym['__ctors'][3] != nsym['__ctors_end'][3]: print('graft: note: constructors are taken over from the target', file=sys.stderr)
new = {}
for s in nsym.values(): new.setdefault(plain(s[0]), s[3])
for al in a.alias: x, y = al.split('='); new[y] = nsym[x][3]
byaddr = {}
for s in syms:
    if inside(s[3]) and s[1] in (2, 10): byaddr.setdefault(s[3], []).append(plain(s[0]))
def moved(v, why):
    for name in byaddr.get(v, []):
        if name in new: return new[name]
    die(f'{why} refers to {v:#x} {byaddr.get(v)}, which has no successor')

# ---- redirect the old references ----
b = t.b
off = lambda v: next(p[2] + v - p[3] for p in t.ph if p[0] == 1 and p[3] <= v < p[3] + p[5])
calls = pointers = 0
code = [(s[3], s[5]) for s in t.sh if s[2] & 4 and s[1] == 1]
for start, size in code:
    o = off(start); words = struct.unpack_from(f'<{size // 4}I', b, o)
    page = {}
    for i, w in enumerate(words):
        pc = start + 4 * i
        if inside(pc): continue
        if w >> 26 & 31 == 5:
            to = pc + ((w & 0x3ffffff ^ 0x2000000) - 0x2000000) * 4
            if inside(to):
                d = moved(to, f'branch at {pc:#x}') - pc
                struct.pack_into('<I', b, o + 4 * i, w & 0xfc000000 | d // 4 & 0x3ffffff); calls += 1
        elif w >> 24 & 0x9f == 0x90:
            imm = (w >> 5 & 0x7ffff) << 2 | w >> 29 & 3
            page[w & 31] = (pc & ~0xfff) + ((imm ^ 0x100000) - 0x100000 << 12), i
        elif w >> 22 == 0x244 and (w >> 5 & 31) in page and i - page[w >> 5 & 31][1] < 16:
            to = page[w >> 5 & 31][0] + (w >> 10 & 0xfff)
            if inside(to):                 # adrp + add of a function
                r, at = w >> 5 & 31, page[w >> 5 & 31][1]
                v = moved(to, f'address at {pc:#x}'); pages = (v >> 12) - (start + 4 * at >> 12)
                struct.pack_into('<I', b, o + 4 * at, 0x90000000 | (pages & 3) << 29 | (pages >> 2 & 0x7ffff) << 5 | r)
                struct.pack_into('<I', b, o + 4 * i, w & ~(0xfff << 10) | (v & 0xfff) << 10); pointers += 1
rela = t.sec('.rela.dyn'); relocs = bytearray(b[rela[4]:rela[4] + rela[5]])
for o in range(0, len(relocs), 24):
    where, info, add = struct.unpack_from('<QQq', relocs, o)
    if info & 0xffffffff in (1027, 1032) and inside(add): struct.pack_into('<q', relocs, o + 16, moved(add, f'relocation of {where:#x}')); pointers += 1
for tab in ('.dynsym', '.symtab'):
    s = t.sec(tab)
    for o in range(s[4], s[4] + s[5], 24):
        v = struct.unpack_from('<Q', b, o + 8)[0]
        if inside(v) and struct.unpack_from('<H', b, o + 6)[0]:
            if tab == '.dynsym': struct.pack_into('<Q', b, o + 8, moved(v, 'export'))
            else: struct.pack_into('<IBBHQQ', b, o, 0, 0, 0, 0, 0, 0)

# ---- put it together ----
def content(name):
    if name not in n.names: return None
    s = n.sec(name); return s[3], n.b[s[4]:s[4] + s[5]]
v, c = content('.text')
struct.pack_into(f'<{(hi - lo) // 4}I', b, off(lo), *[0xd4200000] * ((hi - lo) // 4))
b[off(v):off(v) + len(c)] = c
fill = nsym['__file_end'][3] - base; mem = nsym['__mem_end'][3] - base
seg = bytearray(fill)
for name in ('.rodata', '.data.rel.ro', '.init_array', '.got', '.data'):
    x = content(name)
    if x and x[1]: seg[x[0] - base:x[0] - base + len(x[1])] = x[1]
for i, s in enumerate(n.sh):               # absolute addresses become relative relocations
    if s[1] != 4: continue
    where = n.sh[s[7]]
    if not where[2] & 2: continue
    st = n.sh[s[6]][4]
    for o in range(s[4], s[4] + s[5], 24):
        r, info, add = struct.unpack_from('<QQq', n.b, o)
        ty = info & 0xffffffff
        if ty == 257: relocs += struct.pack('<QQq', r, 1027, struct.unpack_from('<Q', seg, r - base)[0])
        elif where[3] >= base and ty not in (0, 260, 261): die('unexpected relocation', ty, 'in', n.names[s[7]])
if '.got' in n.names:
    s = n.sec('.got')
    for r in range(s[3], s[3] + s[5], 8):
        x = struct.unpack_from('<Q', seg, r - base)[0]
        if x: relocs += struct.pack('<QQq', r, 1027, x)
relocs = b''.join(sorted((bytes(relocs[i:i + 24]) for i in range(0, len(relocs), 24)), key=lambda r: (r[8:16] != struct.pack('<Q', 1027),)))
seg += bytes(-len(seg) % 16)
mem = max(mem, len(seg))
# The table of segments and the relocations grow, so they get a segment too.
ro = (base + mem + 0xffff) & ~0xffff
table = 56 * (t.phnum + 2)
ph = [list(p) for p in t.ph]
file_rw = (len(b) + 0x3fff) & ~0x3fff; file_ro = (file_rw + len(seg) + 0x3fff) & ~0x3fff
last = max(i for i, p in enumerate(ph) if p[0] == 1)
ph[last + 1:last + 1] = [[1, 6, file_rw, base, base, len(seg), mem, 0x4000], [1, 4, file_ro, ro, ro, table + len(relocs), table + len(relocs), 0x4000]]
for p in ph:
    if p[0] == 6: p[2:7] = [file_ro, ro, ro, table, table]
dyn = next(p for p in t.ph if p[0] == 2)
count = 0
while count * 24 < len(relocs) and struct.unpack_from('<Q', relocs, count * 24 + 8)[0] == 1027: count += 1
for o in range(dyn[2], dyn[2] + dyn[5], 16):
    tag = struct.unpack_from('<Q', b, o)[0]
    if tag in (7, 8, 0x6ffffff9): struct.pack_into('<Q', b, o + 8, {7: ro + table, 8: len(relocs), 0x6ffffff9: count}[tag])
i = t.names.index('.rela.dyn')
struct.pack_into('<QQQ', b, t.shoff + 64 * i + 16, ro + table, file_ro + table, len(relocs))
struct.pack_into('<Q', b, 32, file_ro); struct.pack_into('<H', b, 56, t.phnum + 2)
b += bytes(file_rw - len(b)) + seg; b += bytes(file_ro - len(b))
b += b''.join(struct.pack('<IIQQQQQQ', *p) for p in ph) + relocs
note = t.sec('.note.gnu.build-id')         # the packs are looked up by build id
b[note[4] + 16:note[4] + note[5]] = hashlib.sha512(b).digest()[:note[5] - 16]
open(a.o, 'wb').write(b)
print(f'graft: {len(c)} of {hi - lo} bytes of code, {mem >> 10} KB of data; {calls} calls and {pointers} pointers redirected', file=sys.stderr)
