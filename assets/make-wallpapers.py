from PIL import Image, ImageDraw, ImageFont, ImageFilter
import os
W, H = 1512, 1008
OUT = os.path.dirname(os.path.abspath(__file__))

def font(sz, bold=True):
    for p in ["/usr/share/fonts/truetype/quicksand/Quicksand-Bold.ttf",
              "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
              "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"]:
        if os.path.exists(p):
            return ImageFont.truetype(p, sz)
    return ImageFont.load_default()

def base(seed_shift=0):
    img = Image.new("RGB", (W, H), (5, 7, 14))
    d = ImageDraw.Draw(img)
    for y in range(H):
        t = y / H
        d.line([(0, y), (W, y)], fill=(int(5 + 12 * t), int(7 + 10 * t), int(14 + 26 * t)))
    glow = Image.new("RGB", (W, H), (0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse([W * 0.52, -H * 0.30, W * 1.18, H * 0.78], fill=(16, 96, 120))
    gd.ellipse([-W * 0.18, H * 0.42, W * 0.48, H * 1.30], fill=(110, 22, 84))
    glow = glow.filter(ImageFilter.GaussianBlur(170))
    img = Image.blend(img, glow, 0.85)
    # fine grid
    g = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    gd = ImageDraw.Draw(g)
    for x in range(0, W, 48):
        gd.line([(x, 0), (x, H)], fill=(34, 211, 238, 16))
    for y in range(0, H, 48):
        gd.line([(0, y), (W, y)], fill=(34, 211, 238, 16))
    img = Image.alpha_composite(img.convert("RGBA"), g).convert("RGB")
    return img

def wordmark(img, y, size, sub):
    d = ImageDraw.Draw(img)
    f = font(size)
    txt = "CYBERMODE"
    sp = int(size * 0.14)
    widths = [d.textlength(c, font=f) for c in txt]
    total = sum(widths) + sp * (len(txt) - 1)
    x = (W - total) / 2
    for c, w in zip(txt, widths):
        d.text((x, y), c, font=f, fill=(233, 246, 252))
        x += w + sp
    # accent rule + subtitle
    d.line([(W / 2 - 190, y + size * 1.28), (W / 2 + 190, y + size * 1.28)], fill=(34, 211, 238), width=2)
    fs = font(int(size * 0.24), False)
    st = sub
    tw = d.textlength(st, font=fs)
    d.text(((W - tw) / 2, y + size * 1.48), st, font=fs, fill=(244, 114, 182))

wall = base()
wordmark(wall, int(H * 0.34), 132, "OPENHARMONY 7.0  ·  x86_64")
wall.save(os.path.join(OUT, "cybermode-wallpaper.jpeg"), quality=92)

lock = base()
wordmark(lock, int(H * 0.40), 116, "SECURE  ·  x86_64")
lock.save(os.path.join(OUT, "cybermode-lock.jpeg"), quality=92)

# GRUB background: 1024x768 dark, same family
g = Image.new("RGB", (1024, 768), (5, 7, 14))
gd = ImageDraw.Draw(g)
for y in range(768):
    t = y / 768
    gd.line([(0, y), (1024, y)], fill=(int(5 + 8 * t), int(7 + 6 * t), int(14 + 18 * t)))
glow = Image.new("RGB", (1024, 768), (0, 0, 0))
gd = ImageDraw.Draw(glow)
gd.ellipse([520, -160, 1180, 460], fill=(14, 80, 100))
gd.ellipse([-120, 380, 420, 900], fill=(80, 16, 62))
glow = glow.filter(ImageFilter.GaussianBlur(140))
g = Image.blend(g, glow, 0.8)
gd = ImageDraw.Draw(g)
f = font(46)
txt = "CYBERMODE"
sp = 8
widths = [gd.textlength(c, font=f) for c in txt]
total = sum(widths) + sp * (len(txt) - 1)
x = (1024 - total) / 2
for c, w in zip(txt, widths):
    gd.text((x, 40), c, font=f, fill=(233, 246, 252))
    x += w + sp
g.save(os.path.join(OUT, "grub-bg.png"))
print("wrote", os.listdir(OUT))
