#!/bin/sh
# Recreates the two 1440x900 demo/benchmark frames as raw A,R,G,B bytes:
#   code.argb   editor-like frame rendered from real source text (UI content)
#   photo.argb  synthetic fractal "photo" (worst case for compression)
# Needs ImageMagick (magick) and Pillow. Run from anywhere.
set -e
cd "$(dirname "$0")"
F=/System/Library/Fonts/Monaco.ttf
sed -n 1,200p ../../third_party/lz4/lz4.c | cut -c1-140 | sed 's/\t/    /g' > code.txt
ls ../../third_party/lz4 ../../toolchain ../.. | sed 's/^/  /' > side.txt
magick -size 1100x900 xc:'#1e1e1e' -font $F -pointsize 11 -fill '#d4d4d4' -annotate +12+14 @code.txt code_main.png
magick -size 340x900 xc:'#252526' -font $F -pointsize 12 -fill '#cccccc' -annotate +10+20 @side.txt code_side.png
magick code_side.png code_main.png +append -fill '#007acc' -draw "rectangle 0,878 1439,899" code.png
magick -size 1440x900 -seed 7 plasma:fractal -blur 0x2 -modulate 100,140 photo.png
rm -f code_main.png code_side.png
python3 - <<'PY'
from PIL import Image
for n in ('code', 'photo'):
    im = Image.open(n + '.png').convert('RGB'); assert im.size == (1440, 900)
    r, g, b = im.split(); a = Image.new('L', im.size, 255)
    open(n + '.argb', 'wb').write(Image.merge('RGBA', (a, r, g, b)).tobytes())
    print('wrote', n + '.argb')
PY
