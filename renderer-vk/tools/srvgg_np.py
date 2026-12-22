"""srvgg_np.py - Real-ESRGAN realesr-general-x4v3 (SRVGGNetCompact) in plain numpy, CPU, no torch.
Weights: the two official .pth files (v0.2.5.0 release). dn = denoise strength as in Real-ESRGAN's
inference_realesrgan.py -dn: weights = dn*general-x4v3 + (1-dn)*general-wdn-x4v3 (0 keeps grain, 1 smooths).
  srvgg_np.py MODELDIR DN IN.png OUT.png    (RGB only; alpha handled by the caller)
"""
import pickle, sys, zipfile
import numpy as np
from PIL import Image


def load_pth(path):
    z = zipfile.ZipFile(path); root = z.namelist()[0].split('/')[0]
    class U(pickle.Unpickler):
        def find_class(self, mod, name):
            if name == '_rebuild_tensor_v2':
                def rb(st, off, size, stride, *a):
                    arr = np.frombuffer(st, np.float32)
                    return np.lib.stride_tricks.as_strided(arr[off:], size, [s * 4 for s in stride]).copy()
                return rb
            if name == 'OrderedDict':
                import collections; return collections.OrderedDict
            if name.endswith('Storage'): return name
            return super().find_class(mod, name)
        def persistent_load(self, pid):
            return z.read(f'{root}/data/{pid[2]}')
    d = U(z.open(f'{root}/data.pkl')).load()
    return d.get('params', d)


def weights(mdir, dn):
    a = load_pth(f'{mdir}/realesr-general-x4v3.pth'); b = load_pth(f'{mdir}/realesr-general-wdn-x4v3.pth')
    return {k: dn * a[k] + (1 - dn) * b[k] for k in a}


def conv3(x, w, b):
    """x HxWxC, w OxCx3x3 -> HxWxO (zero padding, as nn.Conv2d(padding=1))."""
    h, wd, c = x.shape; p = np.pad(x, ((1, 1), (1, 1), (0, 0)))
    cols = np.empty((h, wd, 9 * c), np.float32)
    for i in range(3):
        for j in range(3):
            cols[..., (i * 3 + j) * c:(i * 3 + j + 1) * c] = p[i:i + h, j:j + wd]
    wm = w.transpose(2, 3, 1, 0).reshape(9 * c, -1)
    return cols @ wm + b


def run(wt, img):
    """img HxWx3 uint8 -> 4H x 4W x 3 uint8 (SRVGGNetCompact forward)."""
    x = img.astype(np.float32) / 255
    convs = sorted({int(k.split('.')[1]) for k in wt if k.endswith('.weight') and wt[k].ndim == 4})
    y = x
    for i in convs:
        y = conv3(y, wt[f'body.{i}.weight'], wt[f'body.{i}.bias'])
        a = wt.get(f'body.{i + 1}.weight')
        if a is not None and a.ndim == 1: y = np.where(y > 0, y, y * a)   # PReLU
    h, w, _ = x.shape
    y = y.reshape(h, w, 3, 4, 4).transpose(0, 3, 1, 4, 2).reshape(4 * h, 4 * w, 3)   # pixel shuffle
    y = y + np.repeat(np.repeat(x, 4, 0), 4, 1)                                        # + nearest base
    return (np.clip(y, 0, 1) * 255 + 0.5).astype(np.uint8)


if __name__ == '__main__':
    mdir, dn, i, o = sys.argv[1], float(sys.argv[2]), sys.argv[3], sys.argv[4]
    Image.fromarray(run(weights(mdir, dn), np.array(Image.open(i).convert('RGB')))).save(o)
