"""Convert 24-bit BMP frame dumps to PNG (stdlib only). Usage: python -I tools/bmp2png.py in.bmp [more.bmp...] -> in.png
Field-mode frames (fewer than 300 lines) are line-doubled so they look right."""
import struct, sys, zlib
def conv(path):
    d = open(path, 'rb').read()
    off = struct.unpack('<I', d[10:14])[0]; w, h = struct.unpack('<ii', d[18:26])
    stride = (w * 3 + 3) & ~3
    rows = []
    for y in range(h - 1, -1, -1):
        r = d[off + y * stride: off + y * stride + w * 3]
        rows.append(bytes(b for i in range(0, len(r), 3) for b in (r[i + 2], r[i + 1], r[i])))
    if h < 300: rows = [r for r in rows for _ in (0, 1)]
    raw = b''.join(b'\0' + r for r in rows)
    def chunk(t, x): return struct.pack('>I', len(x)) + t + x + struct.pack('>I', zlib.crc32(t + x))
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, len(rows), 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b'')
    open(path[:-4] + '.png', 'wb').write(png)
for p in sys.argv[1:]: conv(p)
