# Decrypt and split an Xbox DSound effects image (the GP DSP program passed to DownloadEffectsImage).
# Re-implements DSOUND 0x1C9679 (image setup), 0x1CF18A/0x1CF1B7 (decrypt) and 0x1CF111 (LFSR) from XDK 5659.
# usage: python dsp_image.py <image.bin> <outdir>
import sys, os, struct

M = 0xFFFFFFFF
class Lfsr:
    def __init__(self): self.s0 = self.s1 = 0
    def step(self, p1=0, p2=0):
        if p1 == 0 and p2 == 0: p1, p2 = self.s0, self.s1
        self.s0 = ((p1 >> 1) | (p2 << 31)) & M
        self.s1 = ((((((p1 << 2) ^ p1) << 1) ^ p1) << 28 ^ p2) & 0x80000000) | (p2 >> 1)
        return struct.pack('<II', self.s0, self.s1)

R = Lfsr()   # one global generator, like the library's 0x1E3C08
def base_key():                                   # 0x1CF18A
    R.step(0x49de12ba, 0x7fa49bca)
    for _ in range(0x50): out = R.step()
    return out
def decrypt(key, data):                           # 0x1CF1B7 with param_5 == 0
    lc = base_key()
    R.step(*struct.unpack('<II', lc))
    out = bytearray(len(data))
    for i, b4 in enumerate(data):
        b2 = lc[i & 7]; c3 = key[i & 7]
        c3 = c3 - 256 if c3 > 127 else c3
        t = R.step()[0]
        out[i] = (b2 ^ t ^ ((b4 - c3 * b2) & 0xFF)) & 0xFF
    return bytes(out)

def main():
    img = open(sys.argv[1], 'rb').read(); outd = sys.argv[2]; os.makedirs(outd, exist_ok=True)
    h = struct.unpack_from('<6I', img, 0x800)
    print('header 0x800:', [hex(x) for x in h])
    body = bytearray(img[0x818:])
    toff = (h[3] + h[1]) * 4                          # descriptor table after the code/data words
    n = struct.unpack_from('<I', body, toff)[0]
    tsize = (n - 1) * 0x20 + 0x28
    print('effects:', n, 'table at body+0x%X size 0x%X' % (toff, tsize))
    keys_off = toff + tsize
    keys = decrypt(base_key(), bytes(body[keys_off:keys_off + n * 8]))
    pos = 0
    descs = []
    for i in range(n):
        d = struct.unpack_from('<8I', body, toff + 8 + i * 0x20)
        size = d[1]
        body[pos:pos + size] = decrypt(keys[i * 8:i * 8 + 8], bytes(body[pos:pos + size]))
        descs.append(d); print('effect %d: desc %s' % (i, ' '.join('%08X' % x for x in d)))
        pos += size
    open(os.path.join(outd, 'image_decrypted.bin'), 'wb').write(bytes(img[:0x818]) + bytes(body))
    open(os.path.join(outd, 'image_header.txt'), 'w').write(
        'header %s\neffects %d\n' % (' '.join('%08X' % x for x in h), n) + ''.join('effect %d %s\n' % (i, ' '.join('%08X' % x for x in d)) for i, d in enumerate(descs)))
    print('decrypted bytes:', pos, 'of', len(body))

main()
