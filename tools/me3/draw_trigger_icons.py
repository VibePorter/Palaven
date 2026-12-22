#!/usr/bin/env python3
"""Redo ME3's 64x64 ZL prompt (2026-12-22). Usage: draw_trigger_icons.py ORIGINAL_PNG_DIR OUT_DIR

Same look as the original ZR (which stays as it is): cream letters on a red glow. GUI_SF_ConversationWheel's stock
Paragon tint would flatten this to one colour; me3_interrupt_paragon_colour (app/me3_src/me3_interrupt_colour.h) turns
it into bright cyan letters on a blue glow instead.
The silhouette keeps the stock size: its inner edge touches the interrupt's timing ring.
"""
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter, ImageFont

S = 16                      # supersampling
RIM = 3.0                   # original rim and its inner glow kept, texels
INTERIOR_ALPHA, HALO_ALPHA = 130, 240
INTERIOR_RGB, HALO_RGB, LETTER_RGB = (165, 0, 8), (240, 0, 12), (255, 243, 200)
FONT = 'C:/Windows/Fonts/bahnschrift.ttf'
NAME = 'Xbox_ControllerIcons_LTrigger_9231794d'


def bezier(a, b, c, d, n=40):
    return [tuple((1 - t) ** 3 * a[i] + 3 * (1 - t) ** 2 * t * b[i] + 3 * (1 - t) * t * t * c[i] + t ** 3 * d[i]
                  for i in (0, 1)) for t in (k / n for k in range(n + 1))]


def silhouette(mirror):
    pts = [(18.5, 13.5), (47.5, 13.5), (47.5, 36)]
    pts += bezier((47.5, 36), (47.5, 46), (42, 51.5), (33, 51.5))
    pts += [(16.5, 51.5), (16, 49)]
    pts += bezier((16, 49), (22, 42), (22.5, 26), (18.5, 13.5))
    if mirror:
        pts = [(64 - x, y) for x, y in pts]
    mask = Image.new('L', (64 * S, 64 * S))
    ImageDraw.Draw(mask).polygon([(x * S, y * S) for x, y in pts], fill=255)
    return mask


def shrink(mask, texels):   # erode by a round brush (a blur threshold is too soft at the corners)
    step = 4
    for _ in range(round(texels * S / step)):
        mask = mask.filter(ImageFilter.MinFilter(2 * step + 1))
    return mask


def letters(text, inner):
    font = ImageFont.truetype(FONT, 22 * S)
    font.set_variation_by_name('Bold')
    big = Image.new('L', (64 * S, 64 * S))
    ImageDraw.Draw(big).text((8 * S, 8 * S), text, font=font, fill=255)
    big = big.crop(big.getbbox()).resize((round(16 * S), round(15 * S)), Image.LANCZOS)
    out = Image.new('L', (64 * S, 64 * S))
    # Centre in the free space: vertically in the interior, horizontally with equal gaps to the curved rim, measured on
    # the rows the letters cover.
    _, top, _, bottom = inner.getbbox()
    y = round((top + bottom - big.height) / 2)
    gaps = []
    for row in range(big.height):
        space = inner.crop((0, y + row, inner.width, y + row + 1)).getbbox()
        ink = big.crop((0, row, big.width, row + 1)).getbbox()
        if ink:
            gaps.append((space[0] - ink[0], space[2] - ink[2]))
    x = round((max(g[0] for g in gaps) + min(g[1] for g in gaps)) / 2)
    out.paste(big, (x, y))
    print(f'{text}: gap left/right {(x - max(g[0] for g in gaps)) / S:.2f}/{(min(g[1] for g in gaps) - x) / S:.2f}, '
          f'top/bottom {(y - top) / S:.2f}/{(bottom - y - big.height) / S:.2f} texels')
    return out.filter(ImageFilter.MaxFilter(2 * round(0.25 * S) + 1))  # slightly heavier strokes


def draw(base):
    """The original button (rim, outer glow) with an even red glow and new centred letters."""
    shape = silhouette(False)
    inner = shrink(shape, RIM)
    glyph = letters('ZL', inner).resize((64, 64), Image.BOX)
    inside = inner.filter(ImageFilter.GaussianBlur(0.8 * S)).resize((64, 64), Image.BOX)
    glow = glyph.filter(ImageFilter.GaussianBlur(1.8))
    out = Image.new('RGBA', (64, 64))
    pixels = []
    for old, k, letter, halo in zip(zip(*[iter(base.tobytes())] * 4), inside.tobytes(), glyph.tobytes(), glow.tobytes()):
        k, letter, halo = k / 255, letter / 255, min(1, halo / 255 * 2.6)
        fill = tuple(a + (b - a) * halo for a, b in zip(INTERIOR_RGB, HALO_RGB))
        layers = [(old[:3], old[3] / 255 * (1 - k)), (fill, (INTERIOR_ALPHA + (HALO_ALPHA - INTERIOR_ALPHA) * halo) / 255 * k)]
        alpha = sum(a for _, a in layers)
        rgb = [sum(c[i] * a for c, a in layers) / alpha if alpha else old[i] for i in range(3)]
        total = letter + alpha * (1 - letter)
        rgb = [(LETTER_RGB[i] * letter + rgb[i] * alpha * (1 - letter)) / total if total else old[i] for i in range(3)]
        pixels.append(tuple(round(c) for c in rgb) + (round(total * 255),))
    out.putdata(pixels)
    core, al = glyph.tobytes(), out.getchannel('A').tobytes()
    ring = glyph.point(lambda v: 255 if v else 0).filter(ImageFilter.MaxFilter(3)).tobytes()
    print(f'ZL: letter core min {min(a for a, c in zip(al, core) if c == 255)}, '
          f'surrounding ring max {max(a for a, c, n in zip(al, core, ring) if n and not c)}')
    return out


if __name__ == '__main__':
    base_dir, out_dir = Path(sys.argv[1]), Path(sys.argv[2])
    out_dir.mkdir(parents=True, exist_ok=True)
    draw(Image.open(base_dir / f'{NAME}.png').convert('RGBA')).save(out_dir / f'{NAME}.png')
