# Build an .ico from a title's save icon (XPR0 with one DXT texture: SaveImage.xbx / $$XSIMAGE section).
# usage: make_icon.py <SaveImage.xbx> <out.ico> [preview.png]
import sys, struct
from PIL import Image

def c565(c):
    r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
    return (r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2)

def decode_dxt(data, w, h, kind):
    img = Image.new('RGBA', (w, h)); px = img.load()
    bs = 8 if kind == 1 else 16
    bw, bh = (w + 3) // 4, (h + 3) // 4
    for by in range(bh):
        for bx in range(bw):
            b = data[(by * bw + bx) * bs:(by * bw + bx + 1) * bs]
            cb = b if kind == 1 else b[8:]
            c0, c1, idx = struct.unpack_from('<HHI', cb, 0)
            p0, p1 = c565(c0), c565(c1)
            if c0 > c1 or kind != 1:
                cols = [p0 + (255,), p1 + (255,), tuple((2 * a + c) // 3 for a, c in zip(p0, p1)) + (255,), tuple((a + 2 * c) // 3 for a, c in zip(p0, p1)) + (255,)]
            else:
                cols = [p0 + (255,), p1 + (255,), tuple((a + c) // 2 for a, c in zip(p0, p1)) + (255,), (0, 0, 0, 0)]
            alpha = None
            if kind == 3:
                alpha = [((b[i // 2] >> ((i & 1) * 4)) & 15) * 17 for i in range(16)]
            elif kind == 5:
                a0, a1 = b[0], b[1]
                av = [a0, a1] + ([((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)] if a0 > a1 else [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255])
                bits = int.from_bytes(b[2:8], 'little')
                alpha = [av[(bits >> (3 * i)) & 7] for i in range(16)]
            for i in range(16):
                x, y = bx * 4 + i % 4, by * 4 + i // 4
                if x < w and y < h:
                    c = cols[(idx >> (2 * i)) & 3]
                    px[x, y] = c if alpha is None else c[:3] + (alpha[i],)
    return img

d = open(sys.argv[1], 'rb').read()
assert d[:4] == b'XPR0'
hdr = struct.unpack_from('<I', d, 8)[0]
common, data_off, lock, fmt, size = struct.unpack_from('<5I', d, 12)
f = (fmt >> 8) & 0xFF
w, h = 1 << ((fmt >> 20) & 15), 1 << ((fmt >> 24) & 15)
kind = {0x0C: 1, 0x0E: 3, 0x0F: 5}[f]
img = decode_dxt(d[hdr + data_off:], w, h, kind)
big = img.resize((256, 256), Image.LANCZOS)
big.save(sys.argv[2], format='ICO', sizes=[(256, 256), (128, 128), (64, 64), (48, 48), (32, 32), (24, 24), (16, 16)])
if len(sys.argv) > 3: big.save(sys.argv[3])
print('icon', w, h, 'DXT%d' % kind, '->', sys.argv[2])
