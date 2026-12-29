#!/usr/bin/env python3
"""symbols.py < LOG: names the functions in what `stack` of LX_INPUT printed."""
import bisect, glob, lzma, os, re, subprocess, sys, tempfile
top = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); root = f'{top}/build/system/root/data'
bin = glob.glob(f'{top}/build/ndk/*/toolchains/llvm/prebuilt/*/bin')[0]
cache = {}
def run(*c): return subprocess.run(c, capture_output=True, text=True).stdout
def load(path):
    f = root + path
    if not os.path.isfile(f): return None
    syms = []
    def add(file, *flags):
        for l in run(f'{bin}/llvm-nm', '-C', *flags, file).splitlines():
            m = re.match(r'([0-9a-f]+) [tTwWiu] (.*)', l)
            if m: syms.append((int(m[1], 16), m[2]))
    add(f, '-D'); add(f)
    with tempfile.TemporaryDirectory() as t:
        subprocess.run([f'{bin}/llvm-objcopy', f'--dump-section=.gnu_debugdata={t}/x', f, f'{t}/o'], capture_output=True)
        if os.path.exists(f'{t}/x'):
            open(f'{t}/y', 'wb').write(lzma.open(f'{t}/x').read()); add(f'{t}/y')
    syms.sort()
    segs = [tuple(int(x, 16) for x in m.groups()) for m in re.finditer(r'LOAD\s+0x(\w+) 0x(\w+) 0x\w+ 0x(\w+)', run(f'{bin}/llvm-readelf', '-lW', f))]
    return [s[0] for s in syms], [s[1] for s in syms], segs
for l in sys.stdin:
    m = re.match(r'    (/\S+)\+(0x[0-9a-f]+)$', l)
    if m:
        if m[1] not in cache: cache[m[1]] = load(m[1])
        c, off = cache[m[1]], int(m[2], 16)
        if c:
            va = next((off - o + v for o, v, n in c[2] if o <= off < o + n), off)
            i = bisect.bisect_right(c[0], va) - 1
            if i >= 0: l = f'    {os.path.basename(m[1])}  {c[1][i][:150]}+{va - c[0][i]:#x}\n'
    sys.stdout.write(l)
