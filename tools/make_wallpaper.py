#!/usr/bin/env python3
"""合成 donsole 的控制台壁纸（房间 + 两位深寻娘 + Q 版鲸鱼娘）。

素材：DSH 皮肤 @smalltailqwq/dsh-client-ui-skin-maid-atelier（美术版权归作者）。
用法: python3 tools/make_wallpaper.py [输出路径] [宽] [高]
"""
import os
import sys
from PIL import Image, ImageFilter

SKIN = os.path.expanduser(
    "~/.dsh/profiles/web/node_modules/@smalltailqwq/dsh-client-ui-skin-maid-atelier/assets/runtime"
)
ROOM = os.path.join(SKIN, "52e7dce6993e3f955c3fbb2875885e7ab60fb38ca89adb15d977c7a85d58c073.webp")
CHIBI = os.path.join(SKIN, "405917afdb68d725624bbf7e4f1619a35fc4004039b7d553c5528ca5f65308d3.webp")
MAID_L = os.path.join(SKIN, "98cf9484ee96018b1ddc6d61f30945ce973158002fe31a2be0790e44c6718515.webp")
MAID_R = os.path.join(SKIN, "2818e5359596b13c5d64f5b1c5d4a9e0c05be477824779af8af37a0e10016b07.webp")

W, H = 2560, 1440


def cover(img, w, h, anchor_y=0.42):
    scale = max(w / img.width, h / img.height)
    nw, nh = int(img.width * scale + 0.5), int(img.height * scale + 0.5)
    img = img.resize((nw, nh), Image.LANCZOS)
    left = (nw - w) // 2
    top = int((nh - h) * anchor_y)
    return img.crop((left, top, left + w, top + h))


def place(canvas, path, side, scale):
    im = Image.open(path).convert("RGBA")
    th = int(canvas.height * scale)
    tw = int(im.width * th / im.height)
    im = im.resize((tw, th), Image.LANCZOS)
    x = -int(tw * 0.16) if side == "L" else canvas.width - tw + int(tw * 0.16)
    y = canvas.height - th
    canvas.alpha_composite(im, (x, max(0, y)))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "assets/wallpaper.jpg"
    w = int(sys.argv[2]) if len(sys.argv) > 2 else W
    h = int(sys.argv[3]) if len(sys.argv) > 3 else H

    room = cover(Image.open(ROOM).convert("RGBA"), w, h)
    canvas = room.copy()

    # 两侧立绘，稍微出画，像站在窗边
    place(canvas, MAID_L, "L", 0.80)
    place(canvas, MAID_R, "R", 0.72)

    # Q 版鲸鱼娘蹲在右下角
    chibi = Image.open(CHIBI).convert("RGBA")
    th = int(h * 0.22)
    tw = int(chibi.width * th / chibi.height)
    chibi = chibi.resize((tw, th), Image.LANCZOS)
    canvas.alpha_composite(chibi, (w - tw - int(w * 0.06), h - th))

    # 上下压暗，保证终端文字可读
    shade = Image.new("L", (1, h), 0)
    for y in range(h):
        t = y / h
        v = int(150 * (1 - t) ** 1.6 + 60 * t ** 2)
        shade.putpixel((0, y), min(255, v))
    shade = shade.resize((w, h))
    canvas = Image.composite(Image.new("RGBA", (w, h), (6, 10, 26, 255)), canvas, shade)

    canvas = canvas.convert("RGB")
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    canvas.save(out, quality=92, optimize=True)
    print(f"saved {out} {canvas.size} {os.path.getsize(out)//1024}KB")


if __name__ == "__main__":
    main()
