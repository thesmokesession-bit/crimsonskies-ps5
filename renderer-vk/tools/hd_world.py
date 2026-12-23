#!/usr/bin/env python3
"""hd_world.py - mission (world) texture pack around tools/hd-pack.sh.

  hd_world.py prep OUT DUMP...   union of NV2A_TEX_DUMP folders -> OUT-x4, OUT-anime (padded inputs
                                 for `hdpack`, each with its .hdpack settings) + OUT-manifest.json
  hd_world.py post OUT PACK      OUT-up-x4, OUT-up-anime (hdpack output) -> PACK: crop the padding,
                                 hard alpha for cutouts, 2x where chosen, RGB PNG when opaque
  hd_world.py soft OUT HASH...   faithful re-upscale of those textures (general-wdn-x4v3, numpy) -> OUT-up-soft
  hd_world.py post OUT PACK HASH...  post only those
  hd_world.py test               self-check of pad/crop and the classifiers

Skipped (stay original): movie frames (640x480 fmt 1E), menu text (1D), names in --skip folders
(menu pack), sides < 32, near-flat colour (std < 4), normal maps (water / bump data for the dot-product modes), cube strips.
Every texture is padded with wrapped texels before the upscale and cropped after, so repeated
textures stay seamless (tile=[y, x] in the manifest only reports whether the edges match). Model: realesrgan-x4plus (truer on terrain, rock, paint,
liveries); realesrgan-x4plus-anime for flat graphic art (flat_share > FLAT_ANIME: HUD, icons, glows);
override with OVERRIDE below. Output side capped at 2048 (4x up to 512, 2x up to 1024, larger stay original).
"""
import json, os, re, sys
import numpy as np
from PIL import Image

NAME = re.compile(r'^([0-9a-f]{16})_(\d+)x(\d+)_([0-9a-f]{2})\.png$')
MODELS = {'x4': 'realesrgan-x4plus', 'anime': 'realesrgan-x4plus-anime'}
OVERRIDE = {}          # hash prefix (8 hex) -> 'x4' | 'anime' | 'skip'
FLAT_ANIME = 0.45     # flat-pixel share above which a texture is graphic art (HUD, icons, glows)
CAP = 2048


def is_normal_map(a):
    rgb = a[..., :3].astype(np.float32)
    m = rgb.reshape(-1, 3).mean(0)
    return m[2] > 170 and abs(m[0] - 128) < 45 and abs(m[1] - 128) < 45 and m[2] > m[0] + 40


def flat_share(a):
    """Share of visible texels whose neighbours differ by <= 2: high for HUD/icon/glow art, low for
    photo-like or painted surfaces (model compare jobs/hdworld/modelcmp.png: 0.04-0.39 vs 0.47-1.0)."""
    f = a[..., :3].astype(np.int16)
    g = np.maximum(np.abs(np.diff(f, axis=0))[:, :-1].max(-1), np.abs(np.diff(f, axis=1))[:-1].max(-1))
    v = a[:-1, :-1, 3] > 0
    return float((g[v] <= 2).mean()) if v.any() else 1.0


def wrap_axes(a):
    """(tile_y, tile_x): opposite edges differ no more than neighbouring texels do."""
    f = a[..., :3].astype(np.float32)
    def ok(edge, inner):
        return bool(edge <= 1.5 * inner + 2)
    ix = np.abs(np.diff(f, axis=1)).mean(); iy = np.abs(np.diff(f, axis=0)).mean()
    ex = np.abs(f[:, 0] - f[:, -1]).mean(); ey = np.abs(f[0] - f[-1]).mean()
    return ok(ey, iy), ok(ex, ix)


def bleed(a):
    """RGB under alpha 0 from the nearest visible texels (no dark fringe from the upscaler)."""
    a = a.copy(); vis = a[..., 3] > 0
    if vis.all() or not vis.any(): return a
    rgb = a[..., :3].astype(np.float32) * vis[..., None]; w = vis.astype(np.float32)
    for _ in range(8):   # ponytail: 8 texels of real bleed (the model's reach at input scale), rest = mean colour
        if w.min() > 0: break
        s = sum(np.roll(np.roll(rgb, dy, 0), dx, 1) for dy in (-1, 0, 1) for dx in (-1, 0, 1))
        n = sum(np.roll(np.roll(w, dy, 0), dx, 1) for dy in (-1, 0, 1) for dx in (-1, 0, 1))
        grow = (w == 0) & (n > 0)
        rgb[grow] = s[grow] / n[grow, None]; w = np.where(grow, 1.0, w)
    rgb[w == 0] = a[..., :3][vis].mean(0)
    a[..., :3] = np.where(vis[..., None], a[..., :3], np.clip(rgb, 0, 255).astype(np.uint8))
    return a


def pad(a, py, px):
    if py: a = np.pad(a, ((py, py), (0, 0), (0, 0)), mode='wrap')
    if px: a = np.pad(a, ((0, 0), (px, px), (0, 0)), mode='wrap')
    return a


def prep(out, dumps, skip_dirs):
    skip = set()
    for d in skip_dirs: skip |= set(os.listdir(d))
    src = {}
    for d in dumps:
        for n in sorted(os.listdir(d)):
            if NAME.match(n): src.setdefault(n, os.path.join(d, n))
    mp = f'{out}-manifest.json'   # incremental: names already prepped are kept (resume after a cut-off call)
    man, why = (json.load(open(mp)) if os.path.exists(mp) else {}), {}
    big = lambda n: max(map(int, NAME.match(n).group(2, 3))) * 2 > CAP   # already 2048: stays original
    man = {n: e for n, e in man.items() if n not in skip and not big(n)}
    for k in MODELS: os.makedirs(f'{out}-{k}', exist_ok=True)
    for n, p in sorted(src.items()):
        if n in man: continue
        _, w, h, fmt = NAME.match(n).groups(); w, h = int(w), int(h)
        r = ('movie' if fmt == '1e' and (w, h) == (640, 480) else 'text' if fmt == '1d' else
             'menu' if n in skip else 'tiny' if min(w, h) < 32 else 'big' if big(n) else 'cube' if h == 6 * w else None)
        a = None
        if not r:
            a = np.array(Image.open(p).convert('RGBA'))
            if is_normal_map(a): r = 'normalmap'
            elif a.reshape(-1, 4).std(0).max() < 4: r = 'flat'
            elif OVERRIDE.get(n[:8]) == 'skip': r = 'override'
        if r: why[r] = why.get(r, 0) + 1; continue
        ty, tx = wrap_axes(a)
        alpha = a[..., 3]
        binary = bool(((alpha == 0) | (alpha == 255)).all() and (alpha == 0).any())
        z, t = alpha == 0, alpha < 255
        m0 = a[..., :3][z].max(-1) if z.any() else np.zeros(1)
        b0 = (m0 < 8).mean()   # black share under a=0: DXT1 cutouts, fire/glow sprites (a0501fc0 99.8%, 3410699a 94.5%; clouds 0%)
        black0 = bool(z.any() and (b0 >= 0.9 or (b0 >= 0.5 and m0.mean() < 20)))   # + fireballs with a dim DXT fringe under a=0 (24218eb1 63.6%/10.6; smoke 49939fca 21.8%/16.7 and walls >= 28.9 stay bled)
        premul = bool(not binary and t.any() and (a[..., :3][t].max(-1) <= alpha[t] + 2).all())
        k = OVERRIDE.get(n[:8]) or ('anime' if flat_share(a) > FLAT_ANIME else 'x4')
        # wrap-pad both axes always: the game repeats textures whose edges don't match (zeppelin hull bands,
        # ch_boss), and an unpadded upscale sharpens that mismatch into lines; on atlases the margin is cropped
        py, px = max(8, h // 8), max(8, w // 8)
        keep = premul or (black0 and not binary)   # soft sprites black under a=0 (fire, glows; often additive) keep it
        Image.fromarray(pad(a if keep else bleed(a), py, px)).save(os.path.join(f'{out}-{k}', n))
        man[n] = dict(src=p, model=k, pad=[py, px], scale=4 if max(w, h) * 4 <= CAP else 2,
                      binary_alpha=binary, opaque=bool(alpha.min() == 255), tile=[ty, tx],
                      black0=black0, premul=premul)
        if len(man) % 20 == 0: json.dump(man, open(mp, 'w'), indent=1, sort_keys=True)
    for k, m in MODELS.items():
        with open(os.path.join(f'{out}-{k}', '.hdpack'), 'w') as f:
            f.write(f'HDPACK_MODEL={m}\nHDPACK_FMTS="{" ".join(f"{i:02x}" for i in range(64))}"\n'
                    'HDPACK_MIN=1\nHDPACK_MAX=99999\n')   # prep already chose: no format filter here
    json.dump(man, open(f'{out}-manifest.json', 'w'), indent=1, sort_keys=True)
    print(f'prep: {len(man)} to upscale (x4 {sum(v["model"] == "x4" for v in man.values())}, '
          f'anime {sum(v["model"] == "anime" for v in man.values())}); skipped {why}')


def finish(u, e, w, h):
    """4x upscale u of the padded texture e -> final RGBA/RGB array."""
    py, px = e['pad']; s = u.shape[0] // (h + 2 * py)
    u = u[s * py:u.shape[0] - s * py, s * px:u.shape[1] - s * px]
    if e['opaque']: u = u[..., :3]
    elif e['binary_alpha']: u = u.copy(); u[..., 3] = np.where(u[..., 3] >= 128, 255, 0)
    if e['scale'] != s:
        im = Image.fromarray(u).resize((w * e['scale'], h * e['scale']), Image.LANCZOS)
        u = np.array(im)
        if e['binary_alpha']: u[..., 3] = np.where(u[..., 3] >= 128, 255, 0)
    if not e['opaque']:
        u = u.copy()
        if e.get('premul'): u[..., :3] = np.minimum(u[..., :3], u[..., 3:4])   # stays premultiplied
        if e.get('black0'): u[..., :3][u[..., 3] == 0] = 0                       # transparent stays black
    return u


def soft(out, prefixes, dn=0.0):
    """Faithful re-upscale (planes, hangar: x4plus painted grime into plastic, jobs/hdworld/cmp_*.png):
    realesr-general-wdn-x4v3 (dn 0 = keep the art's grain) in numpy on the same padded input; alpha Lanczos.
    Manifest model -> 'soft' (post reads OUT-up-soft); the padded input stays in OUT-<old model>."""
    import srvgg_np as sv
    mp = f'{out}-manifest.json'; man = json.load(open(mp)); os.makedirs(f'{out}-up-soft', exist_ok=True)
    mdir = os.environ.get('SRVGG_MODELS', os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../jobs/hdworld/models'))
    w = sv.weights(mdir, dn); n_done = 0
    for n, e in sorted(man.items()):
        if not any(n.startswith(p) for p in prefixes): continue
        e.setdefault('padin', f"{out}-{e['model']}/{n}"); o = f'{out}-up-soft/{n}'
        if e['model'] != 'soft' or not os.path.exists(o):
            a = np.array(Image.open(e['padin']).convert('RGBA'))
            rgb = sv.run(w, a[..., :3])
            al = np.array(Image.fromarray(a[..., 3]).resize(rgb.shape[1::-1], Image.LANCZOS))
            Image.fromarray(np.dstack([rgb, al])).save(o + '.tmp.png'); os.replace(o + '.tmp.png', o)
            e['model'] = 'soft'; json.dump(man, open(mp + '.tmp', 'w'), indent=1, sort_keys=True); os.replace(mp + '.tmp', mp)   # per file, atomic: calls get cut
        n_done += 1
    print(f'soft: {n_done} at dn {dn} in {out}-up-soft')


def post(out, pack, only=()):
    man = json.load(open(f'{out}-manifest.json'))
    os.makedirs(pack, exist_ok=True); done = miss = 0
    for n, e in man.items():
        if only and not any(n.startswith(p) for p in only): continue
        p = os.path.join(f"{out}-up-{e['model']}", n)
        if not os.path.exists(p): miss += 1; continue
        q = os.path.join(pack, n)
        if os.path.exists(q) and os.path.getmtime(q) >= max(os.path.getmtime(p), os.path.getmtime(f'{out}-manifest.json')):
            done += 1; continue   # resume: already written from this upscale and manifest
        _, w, h, _ = NAME.match(n).groups()
        u = finish(np.array(Image.open(p).convert('RGBA')), e, int(w), int(h))
        Image.fromarray(u).save(q + '.tmp', 'PNG', compress_level=6)   # level 9 + optimize: 8x slower for 11% smaller
        os.replace(q + '.tmp', q)   # a cut-off call never leaves a half file that looks done
        done += 1
    print(f'post: wrote {done} to {pack}, {miss} without upscaler output')


def test():
    rng = np.random.default_rng(1)
    t = rng.integers(0, 255, (16, 32, 4), dtype=np.uint8); t[..., 3] = 255
    e = dict(pad=[2, 4], opaque=True, binary_alpha=False, scale=4)
    up = np.kron(pad(t, 2, 4), np.ones((4, 4, 1), np.uint8))           # stand-in upscaler: nearest 4x
    assert (finish(up, e, 32, 16) == np.kron(t, np.ones((4, 4, 1), np.uint8))[..., :3]).all()
    # seamless detection: a smooth periodic texture tiles, a gradient does not
    yy, xx = np.mgrid[0:64, 0:64]
    per = (127 + 100 * np.sin(2 * np.pi * xx / 64) * np.cos(2 * np.pi * yy / 64)).astype(np.uint8)
    assert wrap_axes(np.dstack([per] * 4)) == (True, True)
    assert wrap_axes(np.dstack([(xx * 4).astype(np.uint8)] * 4))[1] is False
    nm = np.zeros((8, 8, 4), np.uint8); nm[...] = (128, 128, 255, 255)
    assert is_normal_map(nm) and not is_normal_map(np.dstack([per] * 4))
    c = np.zeros((4, 4, 4), np.uint8); c[1, 1] = (200, 10, 10, 255)
    assert (bleed(c)[0, 0, :3] == (200, 10, 10)).all() and bleed(c)[0, 0, 3] == 0
    e2 = dict(pad=[0, 0], opaque=False, binary_alpha=True, scale=2)
    u = np.zeros((16, 16, 4), np.uint8); u[..., 3] = 140
    assert set(np.unique(finish(u, e2, 4, 4)[..., 3])) == {255}
    g = np.zeros((16, 16, 4), np.uint8); g[..., :3] = 200; g[:8, ..., 3] = 0; g[8:, ..., 3] = 100
    f = finish(g, dict(pad=[0, 0], opaque=False, binary_alpha=False, scale=4, black0=True, premul=True), 4, 4)
    assert f[:8, ..., :3].max() == 0 and f[8:, ..., :3].max() == 100   # glow: black under a=0, rgb <= a
    assert np.dstack([per] * 4).reshape(-1, 4).std(0).max() >= 4   # detail is not 'flat'
    assert flat_share(nm) == 1.0 and flat_share(rng.integers(0, 255, (32, 32, 4), dtype=np.uint8) | 1) < 0.1
    import tempfile
    with tempfile.TemporaryDirectory() as td:
        os.makedirs(f'{td}/d'); os.makedirs(f'{td}/s')
        for i in range(3): Image.fromarray(np.dstack([per] * 3 + [per * 0 + 255]).astype(np.uint8)).save(f'{td}/d/{i:016x}_64x64_0c.png')
        prep(f'{td}/o', [f'{td}/d'], []); assert len(json.load(open(f'{td}/o-manifest.json'))) == 3
        open(f'{td}/s/{1:016x}_64x64_0c.png', 'w').close()
        prep(f'{td}/o', [f'{td}/d'], [f'{td}/s']); assert len(json.load(open(f'{td}/o-manifest.json'))) == 2
    print('hd_world test OK')


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['prep']:
        sk = [x[7:] for x in a if x.startswith('--skip=')]
        prep(a[1], [x for x in a[2:] if not x.startswith('--skip=')], sk)
    elif a[:1] == ['post']: post(a[1], a[2], a[3:])
    elif a[:1] == ['soft']: soft(a[1], a[2:], float(os.environ.get('DN', '0')))
    elif a[:1] == ['test']: test()
    else: sys.exit(__doc__)
