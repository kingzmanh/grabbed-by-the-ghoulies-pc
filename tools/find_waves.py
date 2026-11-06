# Find occurrences of wavebank waves in a recording (matched filter). usage: python find_waves.py <rec.wav> <out.txt>
import sys, os, struct, numpy as np, scipy.io.wavfile as wf, scipy.signal as ss
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'disc', 'xwavebank')   # the extracted disc next to the project
rec, outp = sys.argv[1], sys.argv[2]
r, a = wf.read(rec); a = a.astype(np.float32) / 32768
m = ss.resample_poly(a.mean(1), 1, 2).astype(np.float32)   # 24 kHz mono
R = r // 2
e2 = np.concatenate([[0], np.cumsum(m.astype(np.float64) ** 2)])
def bank(name, which):
    d = open(ROOT + '\\' + name, 'rb').read()
    off, ln = struct.unpack('<II', d[16:24]); doff = struct.unpack('<I', d[32:36])[0]
    for i in which:
        if i >= ln // 24: continue
        fl, fmt, po, pl, ls, ll = struct.unpack('<6I', d[off + i * 24: off + i * 24 + 24])
        rate = (fmt >> 5) & 0x3ffffff; ch = (fmt >> 2) & 7
        if ch != 1 or pl > rate * 2 * 3 or pl < rate * 2 * 0.08: continue   # short mono clips only
        yield i, rate, np.frombuffer(d[doff + po: doff + po + pl], dtype='<i2').astype(np.float32) / 32768
res = []
import os
BANKS = os.environ.get('FW_BANKS', 'fd1,fd0')
for name, which in [x for x in (('02110fd1', range(94)), ('02110fd0', range(1700))) if x[0][-3:] in BANKS]:
    for i, rate, w in bank(name, which):
        w24 = ss.resample_poly(w, R, rate).astype(np.float32)
        if np.abs(w24).max() < 0.05: continue
        c = ss.fftconvolve(m, w24[::-1], 'valid')
        L = len(w24); en = np.sqrt(np.maximum(e2[L:] - e2[:-L], 1e-12))[:len(c)]
        ncc = c / (en * np.linalg.norm(w24) + 1e-9)
        ncc[en < 0.004 * np.sqrt(L)] = 0   # skip near-silence (rms < -48 dBFS)
        hits = []
        for k in np.argsort(ncc)[::-1][:4000]:
            if ncc[k] < 0.45: break
            if all(abs(k - h) > L for h in hits): hits.append(k)
            if len(hits) >= 12: break
        if hits:
            g = [c[h] / np.dot(w24, w24) for h in hits]
            res.append((name, i, len(hits), float(np.median([ncc[h] for h in hits])), float(np.median(np.abs(g))), [round(h / R, 1) for h in hits[:6]]))
            print(res[-1], flush=True)
with open(outp, 'w') as f:
    for x in res: f.write(repr(x) + '\n')
