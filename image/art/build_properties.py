"""Supply the GSI's version to derive_classpath in an unbooted chroot.

Bionic reads a single file at /dev/__properties__ via ContextsPreSplit.
Use the prop_area layout in bionic/libc/system_properties. No device dump
or running Android property service is needed.
"""
from pathlib import Path
import struct
import sys

root = Path(sys.argv[1])
prefix = b'ro.build.version.'
values = {}
for line in (root / 'system/build.prop').read_bytes().splitlines():
    key, _, value = line.partition(b'=')
    if key.startswith(prefix):
        values[key[len(prefix):]] = value
if not values.get(b'sdk') or not values.get(b'codename'):
    sys.exit('Missing Android SDK version in system/build.prop')

# Offsets are relative to the data area. Reserve the root and dirty backup.
data = bytearray(20 + 92)

def append(raw):
    offset = len(data)
    data.extend(raw)
    data.extend(bytes(-len(data) % 4))
    return offset

def node(parent, link, name):
    offset = append(struct.pack('<5I', len(name), 0, 0, 0, 0) + name + b'\0')
    struct.pack_into('<I', data, parent + link, offset)
    return offset

# Children are compared by length first, then lexicographically.
parent = 0
for name in (b'ro', b'build', b'version'):
    parent = node(parent, 16, name)
link = 16
for name in sorted(values, key=lambda n: (len(n), n)):
    parent = node(parent, link, name)
    link = 12  # right sibling
    value = values[name]
    if len(value) < 92:
        info = struct.pack('<I92s', len(value) << 24, value)
    else:
        offset = 96 + len(prefix + name) + 1
        info = struct.pack('<I56sI32x', 1 << 16, b'', offset)
    prop = append(info + prefix + name + b'\0' + (value + b'\0' if len(value) >= 92 else b''))
    struct.pack_into('<I', data, parent + 4, prop)
header = struct.pack('<4I112x', len(data), 0, 0x504f5250, 0xfc6ed0ab)
path = root / 'dev/__properties__'
path.write_bytes(header + data)
path.chmod(0o444)
