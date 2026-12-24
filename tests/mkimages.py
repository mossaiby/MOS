"""Make image-decoder test files with Pillow, plus raw RGBA references (Pillow's own decode).
Run with a Python that has Pillow: python tests/mkimages.py OUTDIR"""
import sys, os, math
from PIL import Image

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
W, H = 67, 45   # odd sizes exercise partial MCUs, Adam7 edges and row padding

def base():
    im = Image.new("RGBA", (W, H))
    px = im.load()
    for y in range(H):
        for x in range(W):
            r = int(127 + 127 * math.sin(x / 7.0))
            g = int(255 * y / (H - 1))
            b = (x * y * 3) & 255
            a = 255 if (x + y) % 9 else (x * 4) & 255
            px[x, y] = (r, g, b, a)
    return im

src = base()
cases = []
def save(name, im, **kw):
    path = os.path.join(out, name)
    im.save(path, **kw)
    cases.append(name)

save("rgba.png", src)
save("rgb.png", src.convert("RGB"))
save("gray.png", src.convert("L"))
save("graya.png", src.convert("LA"))
save("pal.png", src.convert("RGB").quantize(64))
save("pal4.png", src.convert("RGB").quantize(16), bits=4)
save("bw.png", src.convert("1"))
save("q4_444.jpg", src.convert("RGB"), quality=95, subsampling=0)
save("q4_420.jpg", src.convert("RGB"), quality=90, subsampling=2)
save("q4_422.jpg", src.convert("RGB"), quality=90, subsampling=1)
save("prog_420.jpg", src.convert("RGB"), quality=85, subsampling=2, progressive=True)
save("prog_444.jpg", src.convert("RGB"), quality=95, subsampling=0, progressive=True)
save("gray.jpg", src.convert("L"), quality=92)
save("rst.jpg", src.convert("RGB"), quality=90, subsampling=2, restart_marker_blocks=3)
save("rgb24.bmp", src.convert("RGB"))
save("pal8.bmp", src.convert("RGB").quantize(200))
save("bw.bmp", src.convert("1"))
save("rgba32.bmp", src)
save("rgb.ppm", src.convert("RGB"))
save("gray.pgm", src.convert("L"))

# PNGs Pillow will not write: Adam7 interlacing and 16 bits per sample
import zlib, struct
def chunk(t, d):
    return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
def write_png(name, ctype, depth, samples, interlace):
    """samples(x, y) -> tuple of channel values at `depth` bits"""
    ch = {0: 1, 2: 3, 4: 2, 6: 4}[ctype]
    def rows(xs, ys):
        data = b""
        for i, y in enumerate(ys):
            row = bytearray()
            for x in xs:
                for v in samples(x, y):
                    row += struct.pack(">H", v) if depth == 16 else bytes([v])
            f = i % 5   # rotate through the filter types, applied for real
            bpp = ch * depth // 8
            prev = data_rows[-1] if data_rows else bytearray(len(row))
            outr = bytearray(len(row))
            for k in range(len(row)):
                a = row[k - bpp] if k >= bpp else 0
                b = prev[k]
                c = prev[k - bpp] if k >= bpp else 0
                if f == 0: pr = 0
                elif f == 1: pr = a
                elif f == 2: pr = b
                elif f == 3: pr = (a + b) >> 1
                else:
                    p_ = a + b - c; pa, pb, pc = abs(p_ - a), abs(p_ - b), abs(p_ - c)
                    pr = a if pa <= pb and pa <= pc else b if pb <= pc else c
                outr[k] = (row[k] - pr) & 255
            data_rows.append(row)
            data += bytes([f]) + bytes(outr)
        return data
    raw = b""
    if interlace:
        for x0, y0, dx, dy in ((0,0,8,8),(4,0,8,8),(0,4,4,8),(2,0,4,4),(0,2,2,4),(1,0,2,2),(0,1,1,2)):
            xs, ys = list(range(x0, W, dx)), list(range(y0, H, dy))
            if xs and ys:
                data_rows = []
                raw += rows(xs, ys)
    else:
        data_rows = []
        raw = rows(range(W), range(H))
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, depth, ctype, 0, 0, interlace))
    png += chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    open(os.path.join(out, name), "wb").write(png)
    cases.append(name)
data_rows = []
spx = src.load()
write_png("adam7_rgba.png", 6, 8, lambda x, y: spx[x, y], 1)
write_png("adam7_gray.png", 0, 8, lambda x, y: (spx[x, y][1],), 1)
write_png("rgb16.png", 2, 16, lambda x, y: tuple((v * 257) ^ (x & 255) for v in spx[x, y][:3]), 0)
write_png("rgba16_adam7.png", 6, 16, lambda x, y: tuple(v * 257 for v in spx[x, y]), 1)

with open(os.path.join(out, "list.txt"), "w") as f:
    for name in cases:
        if name is None: continue
        im = Image.open(os.path.join(out, name)).convert("RGBA")
        raw = name + ".rgba"
        with open(os.path.join(out, raw), "wb") as r:
            r.write(im.tobytes())
        f.write(f"{name} {im.width} {im.height}\n")
