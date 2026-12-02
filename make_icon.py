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


def face(size, color, ring=True, ring_w=None, stroke=None):
    """A smiley at size x size px: optional ring, two eyes and a smile."""
    S = size * SS
    img = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    u = S / 32.0  # drawn on a 32-unit grid, like G-Helper's 32 px icons
    ring_w = ring_w if ring_w is not None else max(1.0, size / 13.0)  # 2.5 px at 32, 1.2 at 16
    stroke = stroke if stroke is not None else max(1.1, size / 12.0)  # 2.7 px at 32, 1.3 at 16
    if ring:
        rw = ring_w * SS
        m = 2.2 * u  # outer edge 2 px in from the edge at 32 px, like G-Helper's ring
        d.ellipse([m, m, S - m, S - m], outline=color, width=round(rw))
    # eyes: round dots
    er = max(1.0, size / 11.0) * SS / 2
    for ex in (12.0, 20.0):
        cx, cy = ex * u, 12.4 * u
        d.ellipse([cx - er, cy - er, cx + er, cy + er], fill=color)
    # smile: an arc
    sw = round(stroke * SS)
    box = [8.6 * u, 7.6 * u, 23.4 * u, 22.6 * u]
    d.arc(box, start=25, end=155, fill=color, width=sw)
    # round the smile's ends
    import math
    cx, cy = (box[0] + box[2]) / 2, (box[1] + box[3]) / 2
    rx, ry = (box[2] - box[0]) / 2 - sw / 2, (box[3] - box[1]) / 2 - sw / 2
    for a in (25, 155):
        px, py = cx + rx * math.cos(math.radians(a)), cy + ry * math.sin(math.radians(a))
        d.ellipse([px - sw / 2, py - sw / 2, px + sw / 2, py + sw / 2], fill=color)
    return img.resize((size, size), Image.LANCZOS)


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
    tile.alpha_composite(face(size, (255, 255, 255, 255), ring=False, stroke=max(1.4, size / 9.5)))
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


tray_sizes = [16, 20, 24, 32, 40, 48, 64]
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
