"""For every actor model: which bundles contain it, and which assets/code reference its name outside the asset table."""
import bnl, glob, os, json, re, collections
files = sorted(glob.glob(r'../../../disc/bundles/**/*.bnl', recursive=True))
models = json.load(open('../../CharacterViewer/models/index.json'))
names = [m['asset'] for m in models]
short = {m['asset']: m['name'].replace('actor_', '') for m in models}
contains = collections.defaultdict(list); refs = collections.defaultdict(list); types = collections.Counter()
xbe = open(r'../../../disc/default.xbe', 'rb').read()
for f in files:
    B = bnl.Bundle(f); bn = os.path.basename(f).replace('.bnl', '')
    present = {a['name'] for a in B.assets}
    for a in B.assets:
        if a['type'] == 4 and a['name'] in short: contains[a['name']].append(bn)
    # search every non-model asset's CPU data for model names / short actor names
    blob_by_asset = [(a, B.cpu_bytes(a)) for a in B.assets if a['type'] != 4]
    for a, blob in blob_by_asset:
        types[a['type']] += 0
        low = blob.lower()
        for nm in names:
            key = nm.encode()
            if key in low:
                refs[nm].append((bn, a['name'], a['type'], 'full'))
    del blob_by_asset
out = {}
for nm in names:
    sn = short[nm]
    in_xbe = nm.encode() in xbe or ('actor_' + sn).encode() in xbe
    out[nm] = dict(bundles=contains[nm], refs=refs[nm], xbe=in_xbe)
json.dump(out, open('usage.json', 'w'), indent=1)
for nm in names:
    o = out[nm]
    print('%-40s bundles=%3d refs=%3d xbe=%d' % (short[nm], len(o['bundles']), len(o['refs']), o['xbe']))
