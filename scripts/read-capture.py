#!/usr/bin/env python3
"""Check the capture helper's shared-memory file the way the shim reads it.

Validates the header, counts the frames written over a few seconds and saves
one frame as PNG. Run it while build/capture-helper is running.
"""
import argparse
import mmap
import os
import struct
import sys
import time
import zlib

parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
parser.add_argument('png', help='where to save one frame')
parser.add_argument('--shm', default=os.environ.get('CSDUP_CAPTURE', '/dev/shm/clickshare-capture'),
                    help='shared-memory file (default: $CSDUP_CAPTURE or %(default)s)')
parser.add_argument('--seconds', type=float, default=3.0, help='how long to count frames (default: %(default)s)')
args = parser.parse_args()
path, out, seconds = args.shm, args.png, args.seconds

fd = os.open(path, os.O_RDONLY)
size = os.fstat(fd).st_size
m = mmap.mmap(fd, size, prot=mmap.PROT_READ)
assert m[0:8] == b'CSDUP001', f'bad magic {m[0:8]!r}'
width, height, stride = struct.unpack_from('<III', m, 8)
generation, seq = struct.unpack_from('<II', m, 20)
assert 0 < width <= 8192 and 0 < height <= 8192, (width, height)
assert stride >= width * 4, (stride, width)
assert size >= 4096 + 2 * stride * height, (size, stride, height)
print(f'header ok: {width}x{height} stride {stride} generation {generation} seq {seq} file {size} bytes')

first, t0, seen = seq, time.monotonic(), {seq}
while time.monotonic() - t0 < seconds:
    seen.add(struct.unpack_from('<I', m, 24)[0])
    time.sleep(0.002)
last = struct.unpack_from('<I', m, 24)[0]
ts = struct.unpack_from('<Q', m, 32)[0]
age_ms = (time.monotonic_ns() - ts) / 1e6
print(f'seq {first} -> {last}: {(last - first) / seconds:.1f} writes/s, last frame {age_ms:.0f} ms old')

for _ in range(10):
    s1 = struct.unpack_from('<I', m, 24)[0]
    start = 4096 + (s1 % 2) * stride * height
    frame = m[start:start + stride * height]
    if struct.unpack_from('<I', m, 24)[0] == s1:
        break
else:
    sys.exit('could not read a stable frame')

alphas = set(frame[3::4 * 997])
print(f'alpha samples: {sorted(alphas)}')
distinct = len(set(frame[i:i + 4] for i in range(0, len(frame), 4 * 1009)))
print(f'distinct sampled pixels: {distinct}')

rows = bytearray()
for y in range(height):
    row = frame[y * stride:y * stride + width * 4]
    rgb = bytearray(width * 3)
    rgb[0::3], rgb[1::3], rgb[2::3] = row[2::4], row[1::4], row[0::4]
    rows += b'\0' + rgb


def chunk(kind, data):
    return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))


with open(out, 'wb') as f:
    f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 2, 0, 0, 0))
            + chunk(b'IDAT', zlib.compress(bytes(rows), 1)) + chunk(b'IEND', b''))
print(f'wrote {out}')
