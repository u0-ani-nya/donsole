#!/usr/bin/env python3
"""把 Live2D 模型的贴图整体缩小一半（解码内存降到 1/4）。

背景：大肥鱼模型 5 张贴图解码成 RGBA 要 592 MB（8192x8192 那张单张就 256 MB），
再算 mipmap 约 790 MB/实例。内存紧张时 Chromium 会把渲染进程杀掉，表现就是
"窗口只剩壁纸、立绘和终端文字一起消失"（`renderProcessTerminated status=3`）。

只改贴图分辨率，不动 moc3 / UV / model3.json，所以模型照常显示，只是精度低一点
（屏幕上立绘也就 600-800 px 宽，缩一半几乎看不出来）。

用法:
    python tools/downscale-l2d-textures.py <模型目录> [<目录2> ...]

原图保留为 <文件名>.orig；重复执行是幂等的（每次都从 .orig 缩，不会越缩越小）。
想还原：把 .orig 覆盖回去即可。
"""
import os
import sys

from PIL import Image


def shrink(path: str):
    orig = path + ".orig"
    if not os.path.exists(orig):
        os.replace(path, orig)
    img = Image.open(orig)
    img.load()
    img = img.convert("RGBA")
    w, h = img.size
    nw, nh = max(1, w // 2), max(1, h // 2)
    out = img.resize((nw, nh), Image.LANCZOS)
    out.save(path, "PNG", optimize=True)
    return (w, h), (nw, nh), os.path.getsize(orig), os.path.getsize(path)


def main(dirs):
    total_before = 0
    total_after = 0
    found = 0
    for d in dirs:
        if not os.path.isdir(d):
            print(f"skip (not a dir): {d}")
            continue
        for name in sorted(os.listdir(d)):
            if not (name.startswith("texture_") and name.endswith(".png")):
                continue
            found += 1
            path = os.path.join(d, name)
            (w0, h0), (w1, h1), b, a = shrink(path)
            total_before += w0 * h0 * 4
            total_after += w1 * h1 * 4
            print(f"{name:16s} {w0}x{h0} -> {w1}x{h1}   file {b / 1e6:6.1f} MB -> {a / 1e6:6.1f} MB   [{d}]")
    if not found:
        print("没有找到 texture_*.png")
        return 1
    print(f"\n解码 RGBA: {total_before / 2**20:.0f} MB -> {total_after / 2**20:.0f} MB"
          f"（{found} 张，含 mipmap 约 {total_after / 2**20 * 1.33:.0f} MB）")
    return 0


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(main(sys.argv[1:]))
