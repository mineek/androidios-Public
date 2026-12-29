"""lightapex.py IN.apex OUT.apex: an APEX without its file system, which lies in
/apex already. The package manager reads the rest: manifest, and who signed it."""
import struct, sys, zipfile
src, dst = sys.argv[1:]
with zipfile.ZipFile(src) as z, zipfile.ZipFile(dst, 'w') as o:
    for e in z.infolist():
        if e.filename in ('apex_payload.img', 'original_apex') or e.is_dir(): continue
        n = zipfile.ZipInfo(e.filename, (2009, 1, 1, 0, 0, 0)); n.compress_type = e.compress_type; n.external_attr = e.external_attr
        if e.compress_type == zipfile.ZIP_STORED:        # aligned, for who maps it
            at = o.fp.tell() + 30 + len(e.filename.encode()); pad = -(at + 4) % 4
            n.extra = struct.pack('<HH', 0xd935, pad) + bytes(pad)
        o.writestr(n, z.read(e))
def directory(b):
    end = b.rindex(b'PK\5\6'); return end, struct.unpack_from('<I', b, end + 16)[0]
with open(src, 'rb') as f:
    f.seek(0, 2); size = f.tell(); f.seek(max(0, size - (8 << 20))); tail = f.read(); base = size - len(tail)
start = directory(tail)[1] - base
block = b''
if tail[start - 16:start] == b'APK Sig Block 42':
    n = struct.unpack_from('<Q', tail, start - 24)[0] + 8; block = tail[start - n:start]
b = open(dst, 'rb').read(); end, start = directory(b)
b = bytearray(b[:start] + block + b[start:]); struct.pack_into('<I', b, end + len(block) + 16, start + len(block))
open(dst, 'wb').write(b)
