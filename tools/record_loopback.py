# Record the default speaker output (WASAPI loopback) to a WAV. usage: python record_loopback.py <seconds> <out.wav>
import sys, warnings, numpy as np, soundcard as sc, scipy.io.wavfile as wavfile
warnings.filterwarnings('ignore')
secs, out = int(sys.argv[1]), sys.argv[2]
spk = sc.default_speaker()
mic = sc.get_microphone(id=str(spk.name), include_loopback=True)
frames = []
with mic.recorder(samplerate=48000, channels=2) as r:
    for _ in range(secs * 10): frames.append(r.record(numframes=4800))
a = np.clip(np.concatenate(frames), -1, 1)
wavfile.write(out, 48000, (a * 32767).astype(np.int16))
print('recorded %.1f s from %s' % (len(a) / 48000, spk.name))
