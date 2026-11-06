"""Grabbed by the Ghoulies .bnl bundle + model (nd* node graph) reader.
Layout notes: one zlib stream after a 40-byte header; header words give (offset,size) of the asset table,
a small block, the GPU block (vertex/texture data) and the CPU block (asset records). Asset table entries
are 160 bytes: name[128], type, stamp, ?, 2, cpu_off, cpu_size, gpu_off, gpu_size.
Model node layout follows x1nixmzeng/project-grabbed (src/ghoulies/model.cpp), extended here."""
import struct, zlib, os

T_TEXTURE, T_ANIM, T_MODEL = 1, 2, 4

class Bundle:
    def __init__(self, path):
        raw = open(path, 'rb').read()
        self.path = path
        h = struct.unpack('<10I', raw[:40])
        self.hdr = h
        try:
            d = zlib.decompress(raw[h[2]:])
            self.truncated = False
        except zlib.error:   # cut-short file (seen on a prototype disc): keep what decompresses
            d = zlib.decompressobj().decompress(raw[h[2]:])
            self.truncated = True
        self.data = d
        base = h[2]   # offsets in the header are file-relative (data starts at 40)
        self.tab = (h[2] - base, h[3])
        self.gpu = (h[6] - base, h[7])       # e.g. (105888, 2398720)
        self.cpu = (h[8] - base, h[9])
        # sanity: some bundles may lay out differently; fall back by sizes
        self.assets = []
        t0, tl = self.tab
        E = 160
        for k in range(tl // E):
            e = d[t0 + k * E: t0 + (k + 1) * E]
            name = e[:128].split(b'\0')[0].decode('latin1')
            f = struct.unpack('<8I', e[128:160])
            self.assets.append(dict(name=name, type=f[0], cpu_off=f[4], cpu_size=f[5], gpu_off=f[6], gpu_size=f[7]))
        # GPU chunk lists: [entry bytes, count, (offset, size) * count] ...; an asset's gpu_off is the byte offset of
        # its list here, and its resource offsets run through those chunks laid end to end
        b0, bl = h[4] - base, h[5]
        self.chunkblk = d[b0:b0 + bl]
    def chunks(self, a):
        o = a['gpu_off']
        if o + 8 > len(self.chunkblk): return [(0, a['gpu_size'])]
        es, n = struct.unpack_from('<2I', self.chunkblk, o)
        return [struct.unpack_from('<2I', self.chunkblk, o + 8 + 8 * k) for k in range(n)]
    def gpu_slice(self, a, voff, size):
        """bytes at virtual resource offset voff of asset a"""
        cum = 0
        for po, ps in self.chunks(a):
            if voff < cum + ps:
                o = self.gpu[0] + po + (voff - cum)
                return self.data[o:o + size]
            cum += ps
        return b''
    def cpu_bytes(self, a):
        o = self.cpu[0] + a['cpu_off']; return self.data[o:o + a['cpu_size']]
    def gpu_base(self, a):
        return self.gpu[0] + a['gpu_off']

NODE = {1: 'ndGroup', 2: 'ndSkeleton', 11: 'ndRigidSkinIdx', 12: 'ndMtxArray', 17: 'ndShader2', 18: 'ndShaderParam2',
        19: 'ndVertexBuffer', 20: 'ndPushBuffer', 21: 'ndVertexShader', 22: 'ndBGPushBuffer', 23: 'ndBlendShape'}

def u32(b, o): return struct.unpack_from('<I', b, o)[0]

class Model:
    def __init__(self, bundle, asset):
        self.b = bundle; self.a = asset
        m = bundle.cpu_bytes(asset); self.m = m
        tail_off, tail_n = struct.unpack_from('<2I', m, 0)
        self.tail = [struct.unpack_from('<2I', m, tail_off + i * 8) for i in range(tail_n)]
        self.nodes = []
        for typ, off in self.tail:
            if typ == 0: self.read_main(off)
    def read_main(self, off):
        m = self.m
        b64 = 64
        self.b64 = b64
        # walk the node tree: header items at b64 + link, first link = 52
        stack = [(52, None, 0)]
        out = []
        while stack:
            link, parent, depth = stack.pop()
            o = b64 + link
            hi = struct.unpack_from('<IHHIIIIIIII', m, o)
            node = dict(link=link, offset=hi[0], type=hi[1], u1=hi[2], u2=hi[3], o1=hi[4], o2=hi[5], child=hi[6], sib=hi[7],
                        o5=hi[8], o6=hi[9], o7=hi[10], depth=depth, parent=parent)
            node['name'] = m[b64 + hi[0]: b64 + hi[0] + 16].split(b'\0')[0].decode('latin1', 'replace')
            out.append(node)
            if node['sib']: stack.append((node['sib'], parent, depth))
            if node['child']: stack.append((node['child'], node, depth + 1))
        self.nodes = out

def strip_to_tris(idx):
    t = []
    for i in range(len(idx) - 2):
        a, b, c = idx[i], idx[i + 1], idx[i + 2]
        if a == b or b == c or a == c: continue
        t.append((a, b, c) if i % 2 == 0 else (b, a, c))
    return t

def prim_to_tris(prim, idx):
    if prim == 6: return strip_to_tris(idx)                       # NV2A TRIANGLE_STRIP
    if prim == 5: return [tuple(idx[i:i + 3]) for i in range(0, len(idx) - 2, 3)]
    if prim == 7: return [(idx[0], idx[i], idx[i + 1]) for i in range(1, len(idx) - 1)]
    if prim == 8: return [t for i in range(0, len(idx) - 3, 4) for t in ((idx[i], idx[i+1], idx[i+2]), (idx[i], idx[i+2], idx[i+3]))]
    return []

def extract(model):
    """-> list of mesh dicts {pos, nrm, uv, col, skin0, skin1, pieces:[{tris, rsi, shader}]}"""
    M = model; m = M.m; b = 64; Bn = M.b
    meshes = []; cur = None; rsi = None; shp = None
    for n in M.nodes:
        t = n['type']
        def read_vb(o6, o7):
            st = {}
            for k in range(o7):
                w = struct.unpack_from('<6I', m, b + o6 + k * 24)
                sz, ty = w[0] & 0xff, (w[0] >> 8) & 0xff
                if not w[5]: continue
                st[ty] = (sz, Bn.gpu_slice(M.a, w[4], w[5]))
            return st
        if t == 19:
            cur = dict(pieces=[], streams=read_vb(n['o6'], n['o7']), morphs=[])
            meshes.append(cur)
        elif t == 23:   # ndBlendShape: o7 vertex buffers (header items) listed at o6; [0] = base mesh, rest = targets
            vbs = []
            for k in range(n['o7']):
                p = u32(m, b + n['o6'] + 4 * k)
                hi = struct.unpack_from('<IHHIIIIIIII', m, b + p)
                vbs.append(read_vb(hi[9], hi[10]))
            cur = dict(pieces=[], streams=vbs[0], morphs=vbs[1:])
            meshes.append(cur)
        elif t == 18: shp = n
        elif t == 11:
            rsi = list(m[b + n['o6']: b + n['o6'] + n['o7']])
        elif t in (20, 22) and cur is not None:
            o = b + n['offset'] + 16
            if n['o6'] == 1:
                cnt, x, prim = struct.unpack_from('<3I', m, o)
                idx = list(struct.unpack_from('<%dH' % cnt, m, o + 12))
                cur['pieces'].append(dict(tris=prim_to_tris(prim, idx), rsi=rsi, shader=shp['link'] if shp else None, prim=prim))
            else:
                N = n['o6']; cl = struct.unpack_from('<%dI' % N, m, o); ol = struct.unpack_from('<%dI' % N, m, o + 4 * N); tl = struct.unpack_from('<%dI' % N, m, o + 8 * N)
                tris = []
                for c_, o_, p_ in zip(cl, ol, tl):
                    tris += prim_to_tris(p_, list(struct.unpack_from('<%dH' % c_, m, b + o_)))
                cur['pieces'].append(dict(tris=tris, rsi=rsi, shader=shp['link'] if shp else None, prim=tl))
    return meshes

# ---------------- textures ----------------
import numpy as np

def _dxt_colors(c0, c1, alpha1bit):
    def unpack(c):
        r = ((c >> 11) & 31) * 255 // 31; g = ((c >> 5) & 63) * 255 // 63; b = (c & 31) * 255 // 31
        return np.stack([r, g, b], -1).astype(np.int32)
    a = unpack(c0); b = unpack(c1)
    gt = (c0 > c1)[:, None]
    c2 = np.where(gt, (2 * a + b) // 3, (a + b) // 2)
    c3 = np.where(gt, (a + 2 * b) // 3, 0)
    pal = np.stack([a, b, c2, c3], 1)                         # (n,4,3)
    al = np.full((len(c0), 4), 255, np.int32)
    if alpha1bit: al[:, 3] = np.where(gt[:, 0], 255, 0)
    return pal, al

def decode_dxt(data, w, h, fmt):
    bw, bh = max(1, (w + 3) // 4), max(1, (h + 3) // 4); n = bw * bh
    bs = 8 if fmt == 0xC else 16
    raw = np.frombuffer(data[:n * bs].ljust(n * bs, b'\0'), np.uint8).reshape(n, bs)
    cb = raw[:, bs - 8:]
    c0 = cb[:, 0].astype(np.int32) | (cb[:, 1].astype(np.int32) << 8)
    c1 = cb[:, 2].astype(np.int32) | (cb[:, 3].astype(np.int32) << 8)
    bits = cb[:, 4:8].copy().view('<u4')[:, 0]
    pal, al = _dxt_colors(c0, c1, fmt == 0xC)
    idx = (bits[:, None] >> (2 * np.arange(16))) & 3           # (n,16)
    rgb = np.take_along_axis(pal, idx[:, :, None].repeat(3, 2), 1)
    a = np.take_along_axis(al, idx, 1)
    if fmt == 0xE:                                              # DXT3 explicit alpha
        ab = raw[:, :8]; a = np.stack([(ab[:, i // 2] >> (4 * (i & 1))) & 15 for i in range(16)], 1).astype(np.int32) * 17
    elif fmt == 0xF:                                            # DXT5 interpolated alpha
        a0 = raw[:, 0].astype(np.int32); a1 = raw[:, 1].astype(np.int32)
        ab = raw[:, 2:8].astype(np.uint64); abits = sum(ab[:, i] << np.uint64(8 * i) for i in range(6))
        ai = ((abits[:, None] >> (np.uint64(3) * np.arange(16, dtype=np.uint64))) & np.uint64(7)).astype(np.int32)
        tab = np.zeros((n, 8), np.int32); tab[:, 0] = a0; tab[:, 1] = a1
        g6 = (a0 > a1)
        for i in range(2, 8):
            tab[:, i] = np.where(g6, ((8 - i) * a0 + (i - 1) * a1) // 7, 0)
        for i in range(2, 6):
            tab[:, i] = np.where(g6, tab[:, i], ((6 - i) * a0 + (i - 1) * a1) // 5)
        tab[:, 6] = np.where(g6, tab[:, 6], 0); tab[:, 7] = np.where(g6, tab[:, 7], 255)
        a = np.take_along_axis(tab, ai, 1)
    px = np.concatenate([rgb, a[:, :, None]], 2).reshape(bh, bw, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 4)
    return px[:h, :w].astype(np.uint8)

def unswizzle(arr, w, h):
    """Xbox (Morton) swizzled -> linear, arr shape (w*h, c)"""
    def part(v, bitsother):
        pass
    out = np.empty_like(arr)
    xs = np.arange(w); ys = np.arange(h)
    def spread(v, mask_self, mask_other):
        r = np.zeros_like(v); bit = 0; i = 1
        while i < w or i < h:
            if mask_self(i): r |= ((v & i) != 0).astype(v.dtype) << bit; bit += 1
            if mask_other(i): bit += 1
            i <<= 1
        return r
    ox = np.zeros(w, np.int64); oy = np.zeros(h, np.int64)
    bit = 0; i = 1
    while i < w or i < h:
        if i < w: ox |= ((xs & i) != 0).astype(np.int64) << bit; bit += 1
        if i < h: oy |= ((ys & i) != 0).astype(np.int64) << bit; bit += 1
        i <<= 1
    src = (oy[:, None] | ox[None, :]).reshape(-1)
    return arr[src]

def decode_texture(fmt, w, h, data):
    if fmt in (0xC, 0xE, 0xF): return decode_dxt(data, w, h, fmt)
    if fmt in (0x12, 0x1E, 0x06, 0x07):                         # A8R8G8B8 / X8R8G8B8 (LIN_ or swizzled)
        a = np.frombuffer(data[:w * h * 4], np.uint8).reshape(-1, 4)
        if fmt in (0x06, 0x07): a = unswizzle(a, w, h)
        px = a[:, [2, 1, 0, 3]].copy()
        if fmt in (0x1E, 0x07): px[:, 3] = 255
        return px.reshape(h, w, 4)
    return None

def model_textures(model):
    M = model; m = M.m; out = []
    t7 = [o for t, o in M.tail if t == 7]
    if not t7: return out
    cnt, off = struct.unpack_from('<2I', m, t7[0])
    for o in struct.unpack_from('<%dI' % cnt, m, off):
        fmt, hs, w, h, flags, x, toff, size = struct.unpack_from('<IIHHIIII', m, o)
        try: px = decode_texture(fmt, w, h, M.b.gpu_slice(M.a, toff, size))
        except Exception: px = None
        out.append(dict(fmt=fmt, w=w, h=h, px=px))
    return out

def piece_material(model, shp_link):
    """texture indices by role for the ndShaderParam2 node at link"""
    M = model; m = M.m; b = 64
    n = [x for x in M.nodes if x['link'] == shp_link]
    if not n: return {}
    B13 = struct.unpack_from('<13I', m, b + n[0]['o6'])
    roles = {'_colour': tuple(m[b + B13[0]: b + B13[0] + 4])} if B13[0] else {}   # material colour, RGBA bytes
    if not B13[2]: return roles
    refs = [u32(m, b + B13[2] + 28 * k) for k in range(B13[3])]
    for k in range(B13[10]):
        no, _, idx, _ = struct.unpack_from('<IIIi', m, b + B13[9] + 16 * k)
        nm = m[b + no: b + no + 40].split(b'\0')[0].decode('latin1')
        if idx < len(refs) and not nm.startswith('xf'): roles.setdefault(nm, refs[idx])
    return roles

class Demand(Bundle):
    """disc/demand/<hash>: one asset. Header = table-entry fields (type, stamp, ?, 2, cpu_off, cpu_size, gpu_base,
    gpu_size); the GPU chunk list sits at gpu_base, chunk offsets are relative to gpu_base."""
    def __init__(self, path):
        d = open(path, 'rb').read(); self.path = path; self.data = d
        w = struct.unpack_from('<8I', d, 0)
        self.hdr = w
        self.gpu = (w[6], w[7]); self.cpu = (0, len(d))
        self.chunkblk = d[w[6]:]
        self.assets = [dict(name='demand_' + os.path.basename(path), type=w[0], cpu_off=w[4], cpu_size=w[5], gpu_off=0, gpu_size=w[7])]
