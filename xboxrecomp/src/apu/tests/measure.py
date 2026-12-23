# measure.py: analyses for apu_audio_test output (int16 stereo raw, 48 kHz)
import numpy as np, sys
def load(p): return np.fromfile(p, dtype='<i2').reshape(-1, 2).astype(float) / 32768
def thdn(x, f, sr=48000):
    # the pitch register is integer, so the tone comes out a hair off f: fit f too
    x = x[len(x)//4:]                 # skip start-up
    for span in (3e-4, 1e-5, 3e-7):
        g = f * (1 + np.linspace(-span, span, 61))
        f = g[np.argmax([level_raw(x, h, sr) for h in g])]
    n = np.arange(len(x)); A = np.stack([np.sin(2*np.pi*f*n/sr), np.cos(2*np.pi*f*n/sr), np.ones_like(n)], 1)
    c = np.linalg.lstsq(A, x, rcond=None)[0]; r = x - A @ c
    return 20*np.log10(np.sqrt(np.mean(r**2)) / np.sqrt(np.mean((A[:, :2] @ c[:2])**2)))
def level_raw(x, f, sr=48000):
    n = np.arange(len(x))
    A = np.stack([np.sin(2*np.pi*f*n/sr), np.cos(2*np.pi*f*n/sr)], 1)
    return np.hypot(*np.linalg.lstsq(A, x, rcond=None)[0])
def level(x, f, sr=48000):
    x = x[len(x)//4:]; n = np.arange(len(x))
    A = np.stack([np.sin(2*np.pi*f*n/sr), np.cos(2*np.pi*f*n/sr)], 1)
    c = np.linalg.lstsq(A, x, rcond=None)[0]; return np.hypot(*c)
def ild_itd(p):
    x = load(p)[16000:]; L, R = x[:, 0], x[:, 1]
    ild = 10*np.log10(np.mean(R**2) / np.mean(L**2))
    cc = np.correlate(L[:20000], R[:20000], 'full'); lag = np.argmax(cc) - 19999   # >0: L lags R
    return ild, lag
if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'thdn': print('%.1f' % thdn(load(sys.argv[2])[:, 0], float(sys.argv[3])))
    if cmd == 'pan':  print('ILD_R_over_L_dB=%.1f ITD_L_lag_samples=%d' % ild_itd(sys.argv[2]))
    if cmd == 'cat':
        x = load(sys.argv[2])[:, 0]
        print(' '.join('%s=%.4f' % (k, level(x, f)) for k, f in (('music', 1000), ('voice', 2310), ('effects', 3470))))
