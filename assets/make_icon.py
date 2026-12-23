"""Draws assets/yuppi.png and yuppi.ico: a Y that is also someone cheering. Needs Pillow."""
import math
from pathlib import Path
from PIL import Image, ImageChops, ImageDraw, ImageFilter

N = 1024
K = N / 256  # coordinates below are on a 256 grid


def canvas():
    m = Image.new("L", (N, N))
    return m, ImageDraw.Draw(m)


def limb(d, a, b, c, r0, r1):
    """A curved stroke from a to c, bent towards b, going from radius r0 to r1."""
    for i in range(81):
        t = i / 80
        x, y = ((1 - t) ** 2 * p + 2 * t * (1 - t) * q + t * t * r for p, q, r in zip(a, b, c))
        r = r0 + (r1 - r0) * t
        d.ellipse([(x - r) * K, (y - r) * K, (x + r) * K, (y + r) * K], fill=255)


def figure(eyes):
    m, d = canvas()
    limb(d, (126, 158), (62, 146), (58, 82), 24, 21)
    limb(d, (126, 158), (194, 140), (196, 66), 24, 22)
    limb(d, (126, 154), (126, 180), (120, 208), 26, 21)
    # Blur and threshold melt the limbs into one soft shape.
    m = m.filter(ImageFilter.GaussianBlur(8 * K)).point(lambda v: max(0, min(255, int((v - 127.5) * 9 + 127.5))))
    d = ImageDraw.Draw(m)
    r = 33 if eyes else 28
    d.ellipse([(127 - r) * K, (84 - r) * K, (127 + r) * K, (84 + r) * K], fill=255)
    for x in (119, 140) if eyes else ():
        d.rounded_rectangle([(x - 5) * K, 73 * K, (x + 5) * K, 93 * K], 5 * K, fill=0)
    m = m.rotate(-6, Image.BICUBIC, center=(128 * K, 136 * K))
    small = m.resize((int(N * .93),) * 2, Image.LANCZOS)
    m = Image.new("L", (N, N))
    m.paste(small, ((N - small.width) // 2, (N - small.height) // 2 - int(2 * K)))
    return m


def gradient():
    spots = [(.1, .05, .28, (255, 190, 60)), (.9, .1, .3, (255, 95, 40)), (.95, .75, .3, (225, 30, 170)),
             (.2, .95, .32, (95, 40, 235)), (.05, .5, .22, (255, 90, 120))]
    n = 128
    im = Image.new("RGB", (n, n))
    for py in range(n):
        for px in range(n):
            x, y = px / n, py / n
            x, y = x + .07 * math.sin(6 * y + 1.3), y + .07 * math.sin(5 * x + .4)
            total, color = .35, [v * .35 for v in (240, 60, 90)]
            for sx, sy, r, c in spots:
                w = 2.2 * math.exp(-((x - sx) ** 2 + (y - sy) ** 2) / (2 * r * r))
                total += w
                color = [a + w * b for a, b in zip(color, c)]
            im.putpixel((px, py), tuple(int(v / total) for v in color))
    grain = Image.effect_noise((N, N), 14)
    return ImageChops.add(im.resize((N, N), Image.BICUBIC), Image.merge("RGB", [grain] * 3), 1, -128)


def icon(back, eyes):
    out = Image.new("RGBA", (N, N))
    m, d = canvas()
    d.rounded_rectangle([8 * K, 8 * K, 248 * K, 248 * K], 56 * K, fill=255)
    out.paste(back, mask=m)
    out.paste((255, 255, 255, 255), mask=figure(eyes))
    return out


here = Path(__file__).parent
back = gradient()
full, plain = icon(back, True), icon(back, False)
full.resize((512, 512), Image.LANCZOS).save(here / "yuppi.png")
sizes = (16, 20, 24, 32, 40, 48, 64, 128, 256)
made = [(plain if s < 32 else full).resize((s, s), Image.LANCZOS) for s in sizes]  # eyes would smear when tiny
made[-1].save(here / "yuppi.ico", sizes=[(s, s) for s in sizes], append_images=made[:-1])
