# Golden Sun 3D icon (48x48) and HOME-menu banner (256x128): a handheld
# with a sun and a moon on its screen. Drawn at 8x and downsampled.
import sys
from PIL import Image, ImageDraw, ImageFilter, ImageFont

OUT = sys.argv[1]
S = 8


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(len(a)))


def vgrad(w, h, top, bottom):
    g = Image.new("RGBA", (w, h))
    d = ImageDraw.Draw(g)
    for y in range(h):
        d.line([(0, y), (w, y)], fill=lerp(top, bottom, y / max(1, h - 1)))
    return g


def sun(d, cx, cy, r, rays=True):
    if rays:
        import math
        for i in range(12):
            a = i * math.pi / 6
            r1, r2 = r * 1.25, r * 1.75
            w = r * 0.28
            pa = (cx + math.cos(a) * r2, cy + math.sin(a) * r2)
            pb = (cx + math.cos(a + 0.18) * r1, cy + math.sin(a + 0.18) * r1)
            pc = (cx + math.cos(a - 0.18) * r1, cy + math.sin(a - 0.18) * r1)
            d.polygon([pa, pb, pc], fill=(255, 196, 40, 255))
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(255, 176, 20, 255))
    r2 = r * 0.72
    d.ellipse([cx - r2 - r * 0.12, cy - r2 - r * 0.12, cx + r2 - r * 0.12, cy + r2 - r * 0.12], fill=(255, 226, 90, 255))


def moon(img, cx, cy, r, sky):
    m = Image.new("L", img.size, 0)
    md = ImageDraw.Draw(m)
    md.ellipse([cx - r, cy - r, cx + r, cy + r], fill=255)
    md.ellipse([cx - r + r * 0.55, cy - r - r * 0.25, cx + r + r * 0.55, cy + r - r * 0.25], fill=0)
    layer = Image.new("RGBA", img.size, (222, 232, 255, 255))
    img.paste(layer, (0, 0), m)


def handheld(w, h, scale):
    """The console body with screen, d-pad and buttons, as an RGBA image."""
    img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    u = scale  # one icon pixel at 8x
    # Body: wide with round ends.
    bx0, by0, bx1, by1 = 1 * u, 9 * u, w - 1 * u, h - 9 * u
    bh = by1 - by0
    body = Image.new("L", (w, h), 0)
    bd = ImageDraw.Draw(body)
    bd.rounded_rectangle([bx0, by0, bx1, by1], radius=int(bh * 0.42), fill=255)
    grad = vgrad(w, h, (120, 92, 214, 255), (64, 40, 150, 255))
    img.paste(grad, (0, 0), body)
    # Outline.
    d.rounded_rectangle([bx0, by0, bx1, by1], radius=int(bh * 0.42), outline=(34, 20, 90, 255), width=int(u * 0.9))
    # Screen bezel and screen.
    sx0, sy0, sx1, sy1 = 13 * u, by0 + 3 * u, w - 13 * u, by1 - 3 * u
    d.rounded_rectangle([sx0 - u, sy0 - u, sx1 + u, sy1 + u], radius=2 * u, fill=(30, 26, 48, 255))
    scr = vgrad(sx1 - sx0, sy1 - sy0, (40, 70, 170, 255), (250, 150, 70, 255))
    sd = ImageDraw.Draw(scr)
    sw, sh = scr.size
    sun(sd, sw * 0.34, sh * 0.58, sh * 0.25)
    moon(scr, int(sw * 0.76), int(sh * 0.30), int(sh * 0.20), None)
    img.paste(scr, (sx0, sy0))
    # D-pad.
    cx, cy = 6.5 * u, (by0 + by1) / 2
    a, b = 1.0 * u, 3.0 * u
    pad = (36, 28, 60, 255)
    d.rectangle([cx - a, cy - b, cx + a, cy + b], fill=pad)
    d.rectangle([cx - b, cy - a, cx + b, cy + a], fill=pad)
    # A / B buttons.
    for (ox, oy) in ((w - 5.2 * u, cy - 1.6 * u), (w - 8.6 * u, cy + 1.4 * u)):
        r = 1.5 * u
        d.ellipse([ox - r, oy - r, ox + r, oy + r], fill=(236, 210, 255, 255), outline=pad, width=int(u * 0.5))
    return img


# Icon 48x48.
W = 48 * S
icon = handheld(W, W, S)
icon.resize((48, 48), Image.LANCZOS).save(OUT + "/gs3d-48.png")
icon.resize((24, 24), Image.LANCZOS).save(OUT + "/gs3d-24.png")
icon.resize((192, 192), Image.LANCZOS).save(OUT + "/gs3d-preview.png")

# Banner 256x128: sky, the handheld and the name.
BW, BH = 256 * 4, 128 * 4
ban = vgrad(BW, BH, (24, 30, 84, 255), (120, 70, 150, 255))
hh = handheld(48 * S, 48 * S, S).resize((int(48 * S * 1.25), int(48 * S * 1.25)), Image.LANCZOS)
ban.alpha_composite(hh, (int(BW * 0.5 - hh.width / 2), int(BH * 0.02)))
d = ImageDraw.Draw(ban)
try:
    font = ImageFont.truetype("C:/Windows/Fonts/segoeuib.ttf", 64)
except OSError:
    font = ImageFont.load_default()
text = "Golden Sun 3D"
tw = d.textlength(text, font=font)
tx, ty = (BW - tw) / 2, BH * 0.80
for dx, dy in ((-4, 0), (4, 0), (0, -4), (0, 4), (-3, -3), (3, 3), (-3, 3), (3, -3)):
    d.text((tx + dx, ty + dy), text, font=font, fill=(40, 20, 80, 255))
d.text((tx, ty), text, font=font, fill=(255, 214, 80, 255))
ban.resize((256, 128), Image.LANCZOS).save(OUT + "/banner.png")
print("ok")
