#!/usr/bin/env python3
"""把壁纸压成小尺寸 RGB 马赛克，供 donsole 客户端着色（不依赖 PIL 运行）。"""
import struct, sys
from PIL import Image

src = sys.argv[1] if len(sys.argv) > 1 else "assets/wallpaper-2560x1600.jpg"
out = sys.argv[2] if len(sys.argv) > 2 else "assets/mosaic.rgb"
W, H = 160, 90

im = Image.open(src).convert("RGB").resize((W, H), Image.LANCZOS)
# 压暗 + 轻微提亮人物：整体乘 0.42，再叠一层从下往上变亮的底
px = im.load()
for y in range(H):
    t = y / (H - 1)
    f = 0.34 + 0.10 * t
    for x in range(W):
        r, g, b = px[x, y]
        px[x, y] = (int(r * f), int(g * f), int(b * f) + int(10 * t))
with open(out, "wb") as fh:
    fh.write(struct.pack("<II", W, H))
    fh.write(im.tobytes())
print(f"saved {out} {W}x{H} {len(im.tobytes())//1024}KB")
