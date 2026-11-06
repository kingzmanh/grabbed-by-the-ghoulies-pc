# XDVDFS (Xbox disc filesystem) extractor. usage: xiso_extract.py <iso> <outdir> [--list]
import sys, os, struct
SECT = 2048
def main():
    iso, out = sys.argv[1], sys.argv[2]
    listonly = '--list' in sys.argv
    f = open(iso, 'rb')
    base = 0
    for b in (0, 0x18300000, 0x2080000, 0xFD90000):
        f.seek(b + 32*SECT)
        if f.read(20) == b'MICROSOFT*XBOX*MEDIA': base = b; break
    else: sys.exit('no XDVDFS')
    f.seek(base + 32*SECT + 20)
    root_sec, root_size = struct.unpack('<II', f.read(8))
    total = [0, 0]
    def walk(sec, size, path):
        if size == 0: return
        f.seek(base + sec*SECT); data = f.read(size)
        seen = set()
        def node(off):
            if off*4 >= len(data) or off in seen: return
            seen.add(off)
            p = off*4
            l, r, s, sz, attr, nl = struct.unpack_from('<HHIIBB', data, p)
            if l == 0xFFFF: return
            name = data[p+14:p+14+nl].decode('latin1')
            full = os.path.join(path, name)
            if attr & 0x10:
                if not listonly: os.makedirs(os.path.join(out, full), exist_ok=True)
                walk(s, sz, full)
            else:
                total[0] += 1; total[1] += sz
                if listonly: print(f'{sz:12d} {full}')
                else:
                    f2pos = f.tell()
                    f.seek(base + s*SECT)
                    with open(os.path.join(out, full), 'wb') as o:
                        left = sz
                        while left:
                            c = f.read(min(left, 1<<22)); o.write(c); left -= len(c)
                    f.seek(f2pos)
            if l: node(l)
            if r: node(r)
        node(0)
    if not listonly: os.makedirs(out, exist_ok=True)
    walk(root_sec, root_size, '')
    print(f'{total[0]} files, {total[1]/1e6:.1f} MB', file=sys.stderr)
main()
