# Native-decode test fixtures

Inputs for `NativeDecodeParityTest`. Every file is generated from one
deterministic 64x48 pattern (gradient + red/green/blue blocks), so a pixel
difference in the test means a decoder difference, never a fixture difference.

All files are 64x48 except `heic.heic` (128x64, see below).

## Regenerating

```sh
python3 - <<'EOF'
from PIL import Image, ImageDraw
W, H = 64, 48
img = Image.new("RGB", (W, H))
px = img.load()
for y in range(H):
    for x in range(W):
        px[x, y] = ((x * 4) % 256, (y * 5) % 256, ((x * 3 + y * 7)) % 256)
d = ImageDraw.Draw(img)
d.rectangle([4, 4, 20, 20], fill=(255, 0, 0))
d.rectangle([40, 24, 60, 44], fill=(0, 200, 40))
d.ellipse([26, 8, 44, 26], fill=(20, 40, 220))
img.save("progressive.jpg", quality=90, progressive=True, subsampling=2)
img.convert("CMYK").save("cmyk.jpg", quality=90)          # 4-component (CMYK) JPEG
img.save("interlaced.png", interlace=1)                   # see note below
img.convert("P", palette=Image.ADAPTIVE, colors=64).save("palette.png", transparency=0)

g16 = Image.new("I;16", (W, H))
gp = g16.load()
for y in range(H):
    for x in range(W):
        gp[x, y] = (x * 1000 + y * 130) % 65536             # 16-bit grayscale
g16.save("gray16.png")

rgba = img.convert("RGBA")
rp = rgba.load()
for y in range(rgba.height):
    for x in range(rgba.width):
        r, g, b, _ = rp[x, y]
        rp[x, y] = (r, g, b, 255 if x < rgba.width // 2 else 40)   # real alpha
rgba.save("alpha.webp", lossless=True)

img.save("base.png")
EOF

# Pillow cannot write Adam7-interlaced PNG: ImageMagick can.
magick base.png -interlace PNG interlaced.png

# HEIC: HEVC CTUs are 64x64, so any size that is not a multiple of 64 gets
# padded and gains a `clap` clean-aperture box that decoders apply
# inconsistently (Android's ignores it, returning the padded size). 128x64 is
# CTU-aligned: ispe is exactly 128x64 and no clap box is written, so the
# dimension assertions hold on any decoder.
magick base.png -resize 128x64! b128.png
magick b128.png -quality 90 heic.heic

# AVIF only matters for -Pupix.avifDecoder=true builds.
magick base.png -quality 90 sample.avif

rm base.png b128.png
```

Verify with:

```sh
for f in *; do identify -format "%f %m %wx%h depth=%z %[colorspace]\n" "$f"; done
```
