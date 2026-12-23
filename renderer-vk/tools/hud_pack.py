#!/usr/bin/env python3
"""hud_pack.py - crisp 4K HUD: split the HUD dumps (hud-src/) into two routes.

  hud_pack.py <src> <pack> <esr>      (python3 -I; PIL)
  hud_pack.py --test

shape: binary alpha and smooth colour (discs, gauge masks and fills, brackets, crosses,
       pointer): premultiplied 4x Lanczos, then the alpha edge re-cut with a 1.5 px (at 4x)
       smoothstep around 0.5 = the contour as a vector shape would draw it. Straight to <pack>.
esr:   everything else (brass frames, icons, glows): copied to <esr> with a .hdpack
       (HDPACK_MIN=16, anime model) for the runner's `hdpack <esr> <pack>` job.
"""
import os, sys
from PIL import Image

S = 4

def pixels(im):
    return list(im.get_flattened_data() if hasattr(im, 'get_flattened_data') else pixels(im))

def detail(im):
    """mean |RGB - 3x3 blur| over fully opaque texels: fine colour detail (ticks, rivets, glyphs)"""
    from PIL import ImageFilter
    bl = pixels(im.convert('RGB').filter(ImageFilter.BoxBlur(1)))
    px = pixels(im); n = 0; t = 0
    for p, q in zip(px, bl):
        if p[3] == 255: n += 1; t += sum(abs(p[c] - q[c]) for c in range(3)) / 3
    return t / n if n else 0

# by eye (jobs/polish/sheet0.png): plain shapes whose edges carry the look
SHAPES = {'6e07da2d', 'ac257549', 'eb9c4ad4', 'b62384cf', 'd4e05ba0',   # radar disc, gauge masks / fills
          '05de4554', 'f3a8a079', 'f0767283', '18b7cbe8', '82a75bc6'}   # brackets, cross, pointer, star

def classify(im, name=''):
    if name[:8] in SHAPES: return 'shape'
    if not any(p[3] > 32 for p in pixels(im)): return 'esr'
    soft = sum(1 for p in pixels(im) if 24 < p[3] < 232) / (im.width * im.height)
    return 'shape' if soft < 0.04 and detail(im) < 6 else 'esr'

def shape(im):
    """premultiplied 4x Lanczos (no fringe from the colour under alpha 0), alpha edge re-cut"""
    W, H = im.width * S, im.height * S
    pm = Image.new('RGBA', im.size)
    pm.putdata([(p[0] * p[3] // 255, p[1] * p[3] // 255, p[2] * p[3] // 255, p[3]) for p in pixels(im)])
    up = pixels(pm.resize((W, H), Image.LANCZOS))
    w = 0.75 / S * 255 * 2   # 1.5 px ramp at 4x
    def cut(v):
        t = min(1.0, max(0.0, (v - 127.5) / (w * 2) + 0.5))
        return round(255 * t * t * (3 - 2 * t))
    out = Image.new('RGBA', (W, H))
    out.putdata([(min(255, p[0] * 255 // p[3]), min(255, p[1] * 255 // p[3]), min(255, p[2] * 255 // p[3]), cut(p[3]))
                 if p[3] else (0, 0, 0, 0) for p in up])
    return out

def main(src, pack, esr):
    os.makedirs(pack, exist_ok=True); os.makedirs(esr, exist_ok=True)
    n = {'shape': 0, 'esr': 0}
    for f in sorted(os.listdir(src)):
        if not f.endswith('.png'): continue
        im = Image.open(os.path.join(src, f)).convert('RGBA')
        r = classify(im, f); n[r] += 1
        if r == 'shape': shape(im).save(os.path.join(pack, f))
        else: im.save(os.path.join(esr, f))
        print(r, f)
    with open(os.path.join(esr, '.hdpack'), 'w') as h:
        h.write('HDPACK_MIN=16\nHDPACK_MODEL=realesrgan-x4plus-anime\n')
    print('HUD_PACK shape %d esr %d' % (n['shape'], n['esr']))

def test():
    # a 32 px white disc, radius 12: 4x must be a disc of radius 48 +- 1 px with a hard edge
    from PIL import ImageDraw
    im = Image.new('RGBA', (32, 32), (255, 255, 255, 0))
    ImageDraw.Draw(im).ellipse((4, 4, 28, 28), fill=(255, 255, 255, 255))
    assert classify(im) == 'shape'
    o = shape(im); row = [o.getpixel((x, 64))[3] for x in range(128)]
    inside = [x for x, v in enumerate(row) if v >= 128]
    assert abs((inside[-1] - inside[0] + 1) - 100) <= 2, inside   # PIL's box 4..28 is 25 px
    ramp = sum(1 for v in row if 8 < v < 247)
    assert ramp <= 6, ramp                       # 2 edges, <= 3 px each
    soft = Image.new('RGBA', (32, 32), (255, 0, 0, 0))
    for x in range(16): ImageDraw.Draw(soft).line((x, 0, x, 31), fill=(255, 0, 0, 255) if x % 2 else (0, 0, 255, 255))
    assert classify(soft) == 'esr'                # fine colour detail (ticks) -> the model
    print('HUD_PACK_TEST_OK')

if __name__ == '__main__':
    test() if sys.argv[1:] == ['--test'] else main(*sys.argv[1:4])
