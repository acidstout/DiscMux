# Draws the DiscMux icon (disc with an iridescent sheen and a play badge) and
# writes gui/discmux.ico with one image per size (PNG entries, Windows Vista+).
# Usage: python gui/make_icon.py
import colorsys, io, math, os, struct
from PIL import Image, ImageDraw

SIZES = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
SS = 4  # supersampling


def disc(n):
    """RGBA image n x n of the whole icon."""
    N = n * SS
    img = Image.new("RGBA", (N, N), (0, 0, 0, 0))
    c = N / 2.0
    # small icons: less margin, bigger badge, no fine detail
    small = n <= 24
    R = N * (0.49 if small else 0.47)
    hole = N * (0.075 if small else 0.065)
    hub = N * (0.17 if small else 0.18)

    # silver base with a soft vertical gradient
    base = Image.new("RGBA", (N, N), (0, 0, 0, 0))
    bd = ImageDraw.Draw(base)
    for y in range(N):
        t = y / N
        g = int(225 - 45 * t)
        bd.line([(0, y), (N, y)], fill=(g, g, min(255, g + 12), 255))
    mask = Image.new("L", (N, N), 0)
    ImageDraw.Draw(mask).ellipse([c - R, c - R, c + R, c + R], fill=255)
    img.paste(base, (0, 0), mask)

    # iridescent sheen: conic hue sweep, strongest on the diagonals
    sheen = Image.new("RGBA", (N, N), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sheen)
    for a in range(0, 360, 2):
        h = (a / 360.0 + 0.55) % 1.0
        r, g, b = colorsys.hsv_to_rgb(h, 0.55, 1.0)
        k = 0.35 + 0.65 * abs(math.sin(math.radians(a * 2 + 20)))
        sd.pieslice([c - R, c - R, c + R, c + R], a, a + 2.5,
                    fill=(int(r * 255), int(g * 255), int(b * 255), int(150 * k)))
    ring = Image.new("L", (N, N), 0)
    rd = ImageDraw.Draw(ring)
    rd.ellipse([c - R, c - R, c + R, c + R], fill=255)
    rd.ellipse([c - hub, c - hub, c + hub, c + hub], fill=0)
    img = Image.alpha_composite(img, Image.composite(sheen, Image.new("RGBA", (N, N)), ring))

    d = ImageDraw.Draw(img)
    rim = max(SS, int(N * 0.018))
    # rim (Pillow 5.1 has no outline width: draw as ring)
    rimimg = Image.new("L", (N, N), 0)
    rr = ImageDraw.Draw(rimimg)
    rr.ellipse([c - R, c - R, c + R, c + R], fill=255)
    rr.ellipse([c - R + rim, c - R + rim, c + R - rim, c + R - rim], fill=0)
    img.paste(Image.new("RGBA", (N, N), (95, 100, 118, 255)), (0, 0), rimimg)

    # clear hub and hole
    d.ellipse([c - hub, c - hub, c + hub, c + hub], fill=(236, 240, 246, 255))
    hubring = Image.new("L", (N, N), 0)
    hd = ImageDraw.Draw(hubring)
    hd.ellipse([c - hub, c - hub, c + hub, c + hub], fill=255)
    w2 = max(SS, int(N * 0.012))
    hd.ellipse([c - hub + w2, c - hub + w2, c + hub - w2, c + hub - w2], fill=0)
    img.paste(Image.new("RGBA", (N, N), (150, 155, 170, 255)), (0, 0), hubring)
    alpha = img.split()[3]
    ImageDraw.Draw(alpha).ellipse([c - hole, c - hole, c + hole, c + hole], fill=0)
    img.putalpha(alpha)

    # light reflection streak (larger sizes)
    if not small:
        refl = Image.new("RGBA", (N, N), (0, 0, 0, 0))
        ImageDraw.Draw(refl).pieslice([c - R, c - R, c + R, c + R], 200, 235, fill=(255, 255, 255, 90))
        img = Image.alpha_composite(img, Image.composite(refl, Image.new("RGBA", (N, N)), ring))

    # play badge, bottom right
    br = N * (0.27 if small else 0.235)
    edge = max(SS, int(N * 0.03))
    bx = by = N - br - edge - SS
    d = ImageDraw.Draw(img)
    d.ellipse([bx - br - edge, by - br - edge, bx + br + edge, by + br + edge], fill=(255, 255, 255, 255))
    d.ellipse([bx - br, by - br, bx + br, by + br], fill=(232, 98, 18, 255))
    t = br * 0.52
    d.polygon([(bx - t * 0.62, by - t), (bx - t * 0.62, by + t), (bx + t * 0.95, by)], fill=(255, 255, 255, 255))

    return img.resize((n, n), Image.LANCZOS)


def write_ico(path, images):
    entries, blobs = [], []
    offset = 6 + 16 * len(images)
    for im in images:
        b = io.BytesIO()
        im.save(b, "PNG")
        data = b.getvalue()
        w = im.size[0]
        entries.append(struct.pack("<BBBBHHII", w % 256, w % 256, 0, 0, 1, 32, len(data), offset))
        blobs.append(data)
        offset += len(data)
    with open(path, "wb") as f:
        f.write(struct.pack("<HHH", 0, 1, len(images)))
        for e in entries:
            f.write(e)
        for b in blobs:
            f.write(b)


here = os.path.dirname(os.path.abspath(__file__))
imgs = [disc(n) for n in SIZES]
write_ico(os.path.join(here, "discmux.ico"), imgs)
# preview strip for checking
strip = Image.new("RGBA", (sum(SIZES) + 10 * len(SIZES), 256), (40, 40, 40, 255))
x = 0
for im in imgs:
    strip.paste(im, (x, 0), im)
    x += im.size[0] + 10
strip.save(os.path.join(here, "..", "build", "icon_preview.png"))
print("ok")
