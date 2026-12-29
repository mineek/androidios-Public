"""logd.py SOCKET LEVEL: print what Android programs log to SOCKET, from LEVEL (V D I W E F) up."""
import os, socket, struct, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 22)
s.bind(sys.argv[1]); os.chmod(sys.argv[1], 0o666)
while True:
    m = s.recv(65536)
    if m[0] == 2: continue      # events: binary
    level, (tag, text) = m[11], (m[12:].split(b'\0') + [b''])[:2]
    if level >= 2 + 'VDIWEF'.index(sys.argv[2]):
        tid, = struct.unpack_from('<H', m, 1)
        for line in text.decode(errors='replace').splitlines(): print('VDIWEFS'[min(level, 8) - 2], tid, tag.decode(errors='replace') + ':', line, file=sys.stderr, flush=True)
