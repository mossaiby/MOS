"""Make the sample wallpapers in sysroot/usr/share/wallpapers (needs numpy and Pillow).
They are procedural, so they carry no third-party rights."""
import os, sys
import numpy as np
from PIL import Image

out = sys.argv[1] if len(sys.argv) > 1 else "sysroot/usr/share/wallpapers"
os.makedirs(out, exist_ok=True)
W, H = 1920, 1080
y, x = np.mgrid[0:H, 0:W].astype(np.float32)
u, v = x / W, y / H
rng = np.random.default_rng(7)

# aurora: a night gradient with three soft, wavy curtains of light
sky = np.stack([np.interp(v, [0, 1], [6, 18]), np.interp(v, [0, 1], [12, 40]), np.interp(v, [0, 1], [32, 78])], -1)
img = sky.copy()
for cy, amp, freq, phase, col, width in ((0.38, 0.07, 2.1, 0.3, (60, 230, 170), 0.09),
                                         (0.30, 0.05, 3.3, 1.7, (90, 160, 255), 0.06),
                                         (0.46, 0.04, 1.4, 2.9, (170, 110, 240), 0.05)):
    centre = cy + amp * np.sin(2 * np.pi * (freq * u + phase)) + 0.015 * np.sin(2 * np.pi * (9 * u + phase))
    d = (v - centre) / width
    # light hangs down from the band in curtains: sharp lower edge, long fade upwards
    shape = np.where(d > 0, np.exp(-d * d * 2.5), np.exp(-(d / 3.2) ** 2))
    rays = 0.72 + 0.28 * np.sin(2 * np.pi * (11 * u + 1.5 * np.sin(2 * np.pi * (1.7 * u + phase)))) ** 2
    glow = shape * rays * (0.35 + 0.65 * np.sin(np.pi * u) ** 0.5) * 0.8
    img += glow[..., None] * np.array(col, np.float32) * 0.85
# stars, only where the sky is dark
n = 900
sx, sy = rng.integers(0, W, n), rng.integers(0, int(H * 0.75), n)
b = rng.uniform(80, 255, n)
for k in range(n):
    img[sy[k], sx[k]] += b[k] * (1 - min(1, img[sy[k], sx[k]].mean() / 120))
# hills in front
ridge = 0.80 + 0.05 * np.sin(2 * np.pi * (1.3 * u + 0.2)) + 0.025 * np.sin(2 * np.pi * (4.1 * u + 1.1))
hill = v > ridge
img[hill] = np.stack([np.full_like(v, 4), np.full_like(v, 8), np.full_like(v, 14)], -1)[hill]
img += rng.normal(0, 1.2, img.shape)   # a little grain so the gradient does not band
Image.fromarray(np.clip(img, 0, 255).astype(np.uint8)).save(os.path.join(out, "aurora.jpg"), quality=88, optimize=True)

# dunes: warm, simple shapes; a PNG to show the lossless path
W2, H2 = 1280, 720
y, x = np.mgrid[0:H2, 0:W2].astype(np.float32)
u, v = x / W2, y / H2
img = np.stack([np.interp(v, [0, 1], [255, 250]), np.interp(v, [0, 1], [196, 150]), np.interp(v, [0, 1], [140, 120])], -1)
for i, (base, amp, col) in enumerate(((0.55, 0.06, (232, 140, 90)), (0.68, 0.05, (205, 110, 75)), (0.82, 0.04, (160, 80, 60)))):
    edge = base + amp * np.sin(2 * np.pi * ((1.2 + i * 0.7) * u + i))
    m = np.clip((v - edge) * H2 / 2.0, 0, 1)[..., None]
    img = img * (1 - m) + np.array(col, np.float32) * m
sun = np.exp(-(((u - 0.72) / 0.07) ** 2 + ((v - 0.33) / 0.124) ** 2) ** 4)[..., None]
img = img * (1 - sun) + np.array((255, 245, 215), np.float32) * sun
Image.fromarray(np.clip(img, 0, 255).astype(np.uint8)).quantize(64, dither=Image.Dither.NONE).save(os.path.join(out, "dunes.png"), optimize=True)
