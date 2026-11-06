"""Minimal glTF 2.0 binary (.glb) writer for the extracted Ghoulies models."""
import json, struct, io
import numpy as np
from PIL import Image


class GLB:
    def __init__(self):
        self.bin = bytearray(); self.views = []; self.acc = []; self.images = []; self.textures = []
        self.materials = []; self.meshes = []; self.nodes = []
        self.samplers = [{"magFilter": 9729, "minFilter": 9987}]

    def _view(self, data, target=None):
        while len(self.bin) % 4:
            self.bin += b'\0'
        v = {"buffer": 0, "byteOffset": len(self.bin), "byteLength": len(data)}
        if target:
            v["target"] = target
        self.bin += data
        self.views.append(v)
        return len(self.views) - 1

    def accessor(self, arr, ctype, typ, target=None, normalized=False, minmax=False):
        arr = np.ascontiguousarray(arr)
        a = {"bufferView": self._view(arr.tobytes(), target), "componentType": ctype, "count": int(arr.shape[0]), "type": typ}
        if normalized:
            a["normalized"] = True
        if minmax:
            a["min"] = arr.min(0).astype(float).tolist()
            a["max"] = arr.max(0).astype(float).tolist()
        self.acc.append(a)
        return len(self.acc) - 1

    def image(self, px):
        b = io.BytesIO()
        Image.fromarray(px, 'RGBA').save(b, 'PNG')
        self.images.append({"bufferView": self._view(b.getvalue()), "mimeType": "image/png"})
        self.textures.append({"source": len(self.images) - 1, "sampler": 0})
        return len(self.textures) - 1

    def material(self, name, tex=None, mask=False, extras=None, colour=None):
        mat = {"name": name, "pbrMetallicRoughness": {"metallicFactor": 0.0, "roughnessFactor": 1.0}, "doubleSided": True}
        if colour is not None:   # sRGB bytes -> linear factor (glTF baseColorFactor is linear)
            lin = [((c / 255.0) / 12.92 if c / 255.0 <= 0.04045 else ((c / 255.0 + 0.055) / 1.055) ** 2.4) for c in colour[:3]]
            mat["pbrMetallicRoughness"]["baseColorFactor"] = lin + [1.0]
        if tex is not None:
            mat["pbrMetallicRoughness"]["baseColorTexture"] = {"index": tex}
        if mask:
            mat["alphaMode"] = "MASK"
            mat["alphaCutoff"] = 0.5
        if extras:
            mat["extras"] = extras
        self.materials.append(mat)
        return len(self.materials) - 1

    def save(self, path, extras=None):
        g = {"asset": {"version": "2.0", "generator": "GhouliesPort tools/models"}, "scene": 0,
             "scenes": [{"nodes": list(range(len(self.nodes)))}],
             "nodes": self.nodes, "meshes": self.meshes, "accessors": self.acc, "bufferViews": self.views,
             "buffers": [{"byteLength": len(self.bin)}]}
        if self.materials:
            g["materials"] = self.materials
        if self.images:
            g["images"] = self.images; g["textures"] = self.textures; g["samplers"] = self.samplers
        if extras:
            g["extras"] = extras
        js = json.dumps(g, separators=(',', ':')).encode()
        while len(js) % 4:
            js += b' '
        while len(self.bin) % 4:
            self.bin += b'\0'
        out = struct.pack('<III', 0x46546C67, 2, 12 + 8 + len(js) + 8 + len(self.bin))
        out += struct.pack('<II', len(js), 0x4E4F534A) + js
        out += struct.pack('<II', len(self.bin), 0x004E4942) + bytes(self.bin)
        open(path, 'wb').write(out)
