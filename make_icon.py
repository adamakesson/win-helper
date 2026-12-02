# Generates Win-Helper's icons: a smiley face.
#   app.ico         exe / Start menu: white smiley on a blue circle
#   tray-dark.ico   tray, for a dark taskbar: white wire smiley (a thin ring with a face),
#                   in the style of G-Helper's black-and-white tray icons
#   tray-light.ico  tray, for a light taskbar: the same in black
# Each size is drawn separately (stroke widths in whole-ish pixels for that size), then
# stored as PNG images in the .ico files.
import io
import struct
from PIL import Image, ImageDraw

SS = 16  # supersampling


def face(size, color, ring=True, stroke=None):
    """A smiley at size x size px. Geometry matched to G-Helper's black-and-white tray icons
    (measured from them): a ring with its middle at 0.407 x the size from the centre and
    size/16 thick (1 px at 16, 1.5 at 24, 2 at 32), and the glyph inside a box from a
    quarter to three quarters of the size, drawn with a stroke of about size/10.7 (3 px at
    32, like G-Helper's G)."""
    import math
    S = size * SS
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    k = S  # coordinates as fractions of the size
    if ring:
        r, w = 0.407 * k, k / 16.0
        c = k / 2
        d.ellipse([c - r - w / 2, c - r - w / 2, c + r + w / 2, c + r + w / 2], outline=color, width=round(w))
    sw = (stroke if stroke is not None else size / 10.7) * SS
    # eyes: round dots, as wide as the stroke plus a little
    er = sw * 0.62
    for ex in (0.385, 0.615):
        cx, cy = ex * k, 0.385 * k
        d.ellipse([cx - er, cy - er, cx + er, cy + er], fill=color)
    # smile: the lower part of a circle, its outer edge reaching the glyph box (0.25-0.75)
    cx, cy, R = 0.5 * k, 0.47 * k, 0.25 * k - sw / 2
    for t in range(25, 156):
        a = math.radians(t)
        px, py = cx + R * math.cos(a), cy + R * math.sin(a)
        d.ellipse([px - sw / 2, py - sw / 2, px + sw / 2, py + sw / 2], fill=color)
    return img.resize((size, size), Image.BOX)  # exact pixel coverage: crisper than LANCZOS at 16 px


def app_icon(size):
    """White smiley (no ring) on a blue circle with a gentle gradient."""
    S = size * SS
    grad = Image.new('RGBA', (S, S))
    gd = ImageDraw.Draw(grad)
    top, bottom = (78, 140, 255), (36, 92, 230)
    for y in range(S):
        t = y / (S - 1)
        gd.line([(0, y), (S, y)], fill=tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3)) + (255,))
    mask = Image.new('L', (S, S), 0)
    m = S * 0.03
    ImageDraw.Draw(mask).ellipse([m, m, S - m, S - m], fill=255)
    tile = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    tile.paste(grad, (0, 0), mask)
    tile = tile.resize((size, size), Image.LANCZOS)
    tile.alpha_composite(face(size, (255, 255, 255, 255), ring=False, stroke=size / 9.0))
    return tile


def save_ico(path, images):
    """An .ico with one PNG image per size."""
    pngs = []
    for im in images:
        b = io.BytesIO()
        im.save(b, 'PNG')
        pngs.append(b.getvalue())
    head = struct.pack('<HHH', 0, 1, len(images))
    offset = 6 + 16 * len(images)
    entries = b''
    for im, data in zip(images, pngs):
        w, h = im.size
        entries += struct.pack('<BBBBHHII', w % 256, h % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    with open(path, 'wb') as f:
        f.write(head + entries + b''.join(pngs))


tray_sizes = [16, 24, 32]  # the sizes G-Helper's tray icons have, so Windows scales both the same way
app_sizes = [16, 20, 24, 32, 40, 48, 64, 256]
save_ico('app.ico', [app_icon(s) for s in app_sizes])
save_ico('tray-dark.ico', [face(s, (255, 255, 255, 255)) for s in tray_sizes])
save_ico('tray-light.ico', [face(s, (0, 0, 0, 255)) for s in tray_sizes])

# preview for checking by eye
if __name__ == '__main__':
    import sys
    prev = Image.new('RGBA', (760, 230), (32, 32, 32, 255))
    x = 10
    for s in (16, 24, 32):
        prev.alpha_composite(face(s, (255, 255, 255, 255)).resize((s * 4, s * 4), Image.NEAREST), (x, 10))
        prev.alpha_composite(face(s, (255, 255, 255, 255)), (x, 160))
        x += s * 4 + 20
    light = Image.new('RGBA', (150, 230), (238, 238, 238, 255))
    light.alpha_composite(face(32, (0, 0, 0, 255)).resize((128, 128), Image.NEAREST), (10, 10))
    light.alpha_composite(face(24, (0, 0, 0, 255)), (20, 160))
    light.alpha_composite(face(16, (0, 0, 0, 255)), (60, 164))
    prev.alpha_composite(light, (x, 0))
    prev.alpha_composite(app_icon(128), (x + 160, 10))
    prev.alpha_composite(app_icon(32), (x + 200, 170))
    prev.save('icon-preview.png')
