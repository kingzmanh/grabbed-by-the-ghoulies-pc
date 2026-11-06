"""Extract character models from the Ghoulies disc bundles -> out/<name>.glb + out/index.json

usage: python export_models.py [outdir [bundles_dir]]      env ONLY=<substring>  ALL=1 (every model, not just actors)
       defaults: CharacterViewer/models from disc/bundles (retail); pass a prototype's bundles folder to export it
"""
import os, sys, json, glob, time
import numpy as np
import bnl
from glb import GLB

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
DISC = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, 'disc', 'bundles')
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'GhouliesPort', 'CharacterViewer', 'models')


def export(model, path):
    meshes = bnl.extract(model)
    texs = bnl.model_textures(model)
    g = GLB()
    texmap = {}

    def tex(i):
        if i is None or i >= len(texs) or texs[i]['px'] is None:
            return None
        if i not in texmap:
            texmap[i] = g.image(texs[i]['px'])
        return texmap[i]

    prims = []
    ntri = 0
    matcache = {}
    for me in meshes:
        st = me['streams']
        if 9 not in st:
            continue
        P = np.frombuffer(st[9][1], '<f4').reshape(-1, 3)
        nv = len(P)
        attrs = {"POSITION": g.accessor(P, 5126, "VEC3", 34962, minmax=True)}
        if 10 in st and len(st[10][1]) // 12 == nv:
            attrs["NORMAL"] = g.accessor(np.frombuffer(st[10][1], '<f4').reshape(-1, 3), 5126, "VEC3", 34962)
        if 13 in st and len(st[13][1]) // 8 == nv:
            attrs["TEXCOORD_0"] = g.accessor(np.frombuffer(st[13][1], '<f4').reshape(-1, 2), 5126, "VEC2", 34962)
        if 11 in st and len(st[11][1]) // 4 == nv:
            c = np.frombuffer(st[11][1], np.uint8).reshape(-1, 4)[:, [2, 1, 0, 3]]
            attrs["COLOR_0"] = g.accessor(c, 5121, "VEC4", 34962, normalized=True)
        for p in me['pieces']:
            if not p['tris']:
                continue
            T = np.array(p['tris'], np.uint32)
            if T.max() >= nv:
                continue
            roles = bnl.piece_material(model, p['shader']) if p['shader'] is not None else {}
            key = tuple(sorted(roles.items()))
            if key not in matcache:
                ct = roles.get('colour0', roles.get('colour1'))
                t = tex(ct)
                mask = t is not None and texs[ct]['px'][:, :, 3].min() < 128
                ex = {}
                if 'RARE_celmap0' in roles and tex(roles['RARE_celmap0']) is not None:
                    ex['celmap'] = texmap[roles['RARE_celmap0']]
                matcache[key] = g.material('mat%d' % len(matcache), t, mask, ex or None, roles.get('_colour'))
            big = nv >= 65536
            prims.append({"attributes": attrs,
                          "indices": g.accessor(T.reshape(-1).astype(np.uint32 if big else np.uint16), 5125 if big else 5123, "SCALAR", 34963),
                          "material": matcache[key]})
            ntri += len(T)
    if not prims:
        return None
    g.meshes.append({"name": model.a['name'], "primitives": prims})
    g.nodes.append({"mesh": 0, "name": model.a['name']})
    g.save(path)
    mins = [np.array(a['min']) for a in g.acc if 'min' in a]
    maxs = [np.array(a['max']) for a in g.acc if 'max' in a]
    return dict(tris=ntri, textures=len(texmap), min=np.min(mins, 0).tolist(), max=np.max(maxs, 0).tolist())


def main():
    os.makedirs(OUT, exist_ok=True)
    files = sorted(glob.glob(os.path.join(DISC, '**', '*.bnl'), recursive=True))
    only = os.environ.get('ONLY')
    every = os.environ.get('ALL')
    done = set()
    index = []
    t0 = time.time()
    for f in files:
        try:
            B = bnl.Bundle(f)
        except Exception as e:
            print('skip', os.path.basename(f), e)
            continue
        for a in B.assets:
            if a['type'] != bnl.T_MODEL or a['name'] in done:
                continue
            if '_actor_' not in a['name'] and not every:
                continue
            if only and only not in a['name']:
                continue
            if getattr(B, 'truncated', False) and B.cpu[0] + a['cpu_off'] + a['cpu_size'] > len(B.data):
                print('  (cut off in %s: %s - taken from another bundle if present)' % (os.path.basename(f), a['name']))
                continue
            done.add(a['name'])
            nm = a['name'].replace('aid_model_ghoulies_', '').replace('aid_model_', '')
            try:
                info = export(bnl.Model(B, a), os.path.join(OUT, nm + '.glb'))
            except Exception as e:
                print('  FAIL', a['name'], repr(e))
                continue
            if info:
                info.update(name=nm, asset=a['name'], bundle=os.path.basename(f))
                index.append(info)
                print('%-50s %6d tris %2d tex  (%s)' % (nm, info['tris'], info['textures'], os.path.basename(f)), flush=True)
    index.sort(key=lambda x: x['name'])
    json.dump(index, open(os.path.join(OUT, 'index.json'), 'w'), indent=1)
    print('exported', len(index), 'models in %.0f s' % (time.time() - t0))


if __name__ == '__main__':
    main()
