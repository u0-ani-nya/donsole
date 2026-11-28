# assets

仓库**不附带**任何图片素材（壁纸版权属于皮肤作者，已按约定不分发）。

想用背景图：

1. 自己准备一张图片，放到 `assets/wallpaper.jpg`；
2. 文本客户端用马赛克背景：
   ```bash
   python3 tools/make_mosaic.py assets/wallpaper.jpg assets/mosaic.rgb
   ```
3. Qt 窗口直接指定原图：
   ```bash
   donsole-t --dir ~/proj/.donsole --wallpaper assets/wallpaper.jpg
   ```

没有图片时背景是深色纯色，一切功能不受影响。
