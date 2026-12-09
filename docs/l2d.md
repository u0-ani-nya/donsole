# L2D 图层（终端 | l2d | 背景）

## 实时模式（QtWebEngine，推荐）

不再烘焙帧，`donsole-t` 内嵌 **QWebEngineView** 直接跑实时 Live2D —— **不需要 Node / Bun / Deno**，
JS 由内嵌 Chromium 执行，模型是原始 `.model3.json`（含动作、表情、物理、眨眼）。

```
donsole-t
├── TermView          壁纸 + 底色（QPainter）
├── QWebEngineView    live2d（透明背景，pixi-live2d-display + Cubism Core）
└── PaintOverlay      终端文字/选区/光标（透明，叠在最上面）
```

启动：

```bash
donsole-t --dir <状态目录>           --wallpaper assets/wallpaper-2560x1600.jpg           --l2d-live assets/web/index.html
```

`donsole` 会**自动带上** `--l2d-live`（只要 `assets/web/index.html` 存在）。

### 状态与行为

`donsole l2d <状态>` 写 `<状态目录>/l2d/state`，`donsole-t` 每 120ms 轮询后注入 JS：

| 状态 | 行为 |
|---|---|
| `idle` | 视线跟随鼠标（盯着用户），轻微呼吸/眨眼 |
| `working` | 低头看"资料"（眼球 + 头部下压） |
| `thinking` | 视线略上扬；随机托腮 / 挠头（抬手臂 + 头歪 + 手抖） |
| `done` | 举手动作 + 脸红表情 + 身体轻微蹦跳（"快夸我"） |

`donsole run '…'` 会自动 `thinking` → `idle`（只在 idle/thinking 之间自动切，手动切到别的状态不抢）。

### 调试

```bash
# 把 web 画布导成 png（WebEngine 的内容不能用 QWidget::grab 抓到）
donsole-t --dir /tmp/t --l2d-live assets/web/index.html --l2d-dump /tmp/canvas.png --geometry 900x620
```


### 已知模型修补：鼻子上那个黑块（已在贴图层修掉）

大肥鱼模型里有 **两个不属于任何 part 的 ArtMesh**（`ArtMesh246` / `ArtMesh682`，都在 `texture_00`），
任何 part 透明度都关不掉它们（147 个 part 全关实验过），参数也控制不了（509 个参数全试过）。

**JSON 删不掉 mesh**：`model3.json` 只是运行时清单（Moc/Textures/Physics/Motions 引用），
`cdi3.json` 是编辑器用的显示名元数据，`vtube.json` 是 VTube Studio 私有设置（`ArtMeshDetails` 里
根本没有这两个 ArtMesh），`items_pinned_to_model.json` 的 `Items` 是空的。

**最终做法：改贴图（asset 级，不动代码、不动 moc3）**

- 这两个 ArtMesh 共用同一块 UV：`u 0.84619–0.88277`、`v 0.66034–0.72546`，在 `texture_00.png`（4096×8192）
  上对应像素 `x 3465–3616, y 2249–2783`（**Cubism 的 v 轴是底部为 0，要翻转一次**，我第一次擦错就是栽在这）
- 全模型 715 个 drawable 里，没有第二个用这块 UV → 擦掉不会误伤
- 操作：把这块 alpha 置 0，原图存为 `texture_00.png.orig`

验证：鼻子区域暗像素 `37 → 0`，头发/脸/裙子/尾巴全部完好。
如需还原：`cp texture_00.png.orig texture_00.png`。

> 想彻底从 moc3 里删掉这两个 ArtMesh，只能改二进制或找作者要 `.cmo3`（公开包不含工程文件；
> 而且这个模型是 MOC3 v5，需要 Cubism 5 Editor）。贴图层修补已经等效且可逆。

### 和烘焙帧模式的关系

烘焙帧（下文）仍然保留，作为没有 WebEngine 时的降级路径：`--l2d <目录>`。
两者接口一致，都是 `donsole l2d <状态>`。


`donsole-t` 支持三层叠放：

```
┌───────────────────────────────┐
│ 终端文字（最上层，always）      │
├───────────────────────────────┤
│ l2d 图层（透明帧序列，可换状态） │
├───────────────────────────────┤
│ 背景（--wallpaper 图片）        │
└───────────────────────────────┘
```

- 背景：`--wallpaper <图片>`（老参数，不变）
- l2d：`--l2d <目录>`，或默认 `<状态目录>/l2d`（存在 `manifest.json` 才启用）
- 状态切换：`donsole l2d <状态名>` → 写 `<l2d 目录>/state`，`donsole-t` 每 150ms 轮询，切到对应帧序列

## 素材目录约定

```
<l2d 目录>/
├── manifest.json
├── state                 # 由 donsole l2d 写入，内容就是状态名
├── idle/000.png 001.png ...
└── thinking/000.png ...
```

`manifest.json`：

```json
{
  "anchor": "right-bottom",          // right-bottom | right-top | left-bottom | left-top | center
  "scale": 1.0,                      // fit 之后的额外倍率
  "offset": [-40, 0],                // 像素偏移，x 向右、y 向下
  "fit": { "mode": "height", "ratio": 0.85 },   // 按窗口高度 85% 缩放；mode=width / none
  "default": "idle",
  "states": {
    "idle":     { "fps": 12, "loop": true,  "frames": ["idle/000.png", "idle/001.png"] },
    "thinking": { "fps": 12, "loop": true,  "frames": ["thinking/000.png"] },
    "done":     { "fps": 12, "loop": false, "frames": ["done/000.png", "done/001.png"] }
  }
}
```

- 帧支持 Qt 能读的格式，**PNG（带 alpha）最稳**；WebP 需要 Qt 的 imageformats 插件
- `loop: false` 表示播到最后一帧停住（适合"完成/点头"这种一次性动作）
- 每帧尺寸最好一致（同一台相机、同一画布），不然切换时会跳
- 帧数 × 分辨率 = 内存；`donsole-t` 会缓存当前状态的帧，切状态时清缓存，单状态建议 ≤ 300 帧

## agent 怎么按状态控制

```bash
donsole l2d thinking    # 开始思考 / 调工具
donsole l2d idle        # 回到待机
donsole l2d done        # 一次性动作
donsole l2d --list      # 看当前状态 + 可用状态
```

状态和语义解耦：名字随便起，只要 `manifest.json` 里有对应 `states` 键。

## 画一张出来看看（无窗口，用于验证素材）

```bash
./build/donsole-t --dir /tmp/t --l2d /tmp/t/l2d \
  --wallpaper assets/wallpaper-2560x1600.jpg \
  --snapshot /tmp/t/shot.png --geometry 900x620
```

## 从 Live2D 模型烘焙成帧序列

`tools/l2d-bake/` 是一个无头 Chrome 烘焙器：吃 Cubism 模型（`.model3.json`），
按动作/表情渲染出 PNG 序列 + `manifest.json`。

```bash
cd tools/l2d-bake
npm install                      # pixi.js + pixi-live2d-display + puppeteer-core
node bake.mjs --model /path/to/xxx.model3.json \
             --out /tmp/myl2d \
             --states idle:Idle,thinking:TapBody \
             --fps 12 --seconds 4 --height 720 \
             --chrome /usr/bin/google-chrome
```

产物直接就是上面的目录结构，`donsole-t --l2d /tmp/myl2d` 就能用。

> 说明：烘焙器是"离线渲染"路线 —— 好处是 `donsole-t` 不需要 QtWebEngine、不需要
> Cubism SDK，帧序列纯 QPixmap 画；代价是动作是预先录好的，不能跟随鼠标/点击。
> 真·实时 Live2D（跟随光标、物理、口型）需要把渲染器嵌进 `donsole-t`，
> 那是下一步的事，接口可以保持 `donsole l2d` 不变。

## 现成素材：大肥鱼（DeepSeek-chan）

模型来源：`assets/web/model/DeepSeek-chan-main/`（Cubism 4，5 张 4096 贴图）。
`tools/l2d-bake` 已经用它烘过一套帧，放在 `assets/l2d/deepseek-chan/`：

| 状态 | 动作 | 帧数 |
|---|---|---|
| `idle` | IDLE | 48 |
| `thinking` | 竖手指切出来动画 | 48 |
| `wave` | 默认手切举手 | 48 |
| `wag` | 狗尾草切换出来 | 48 |

项目里要用，直接软链过去（47MB 一份，不用每个项目复制）：

```bash
ln -s ~/.dsh/skills/donsole/assets/l2d/deepseek-chan <项目>/.donsole/l2d
donsole l2d idle        # 或者 thinking / wave / wag
```

重新烘焙（换动作 / 换尺寸）：

```bash
cd tools/l2d-bake
node bake.mjs \
  --model ../../assets/web/model/bake.model3.json \
  --out ../../assets/l2d/deepseek-chan \
  --states idle:Idle,thinking:Finger,wave:Hand,wag:Wag \
  --fps 12 --seconds 4 --height 800 --chrome /usr/bin/google-chrome
```

> `bake.model3.json` 是把原始 `大肥鱼.model3.json` 补上 `Motions` / `Expressions` 引用的版本
> —— 原始文件是给 VTube Studio 用的，`FileReferences` 里没有动作表，直接喂给烘焙器会一个动作都没有。

## 外观设置（右键 → 设置… / Ctrl+,）

| 页 | 项 |
|---|---|
| 背景 | 背景包（三套 + 自定义图）、时间模式、**背景不透明度**、**背景染色（调色板 + #RRGGBB）+ 染色强度** |
| 立绘 | 启用、模型（大肥鱼 / 第三方）、位置、**大小**、**垂直位置**、**拖动调节按钮** |
| 终端 | 字号、**文字颜色（调色板 + HEX）**、**文字玻璃底**、记住窗口大小 |

### 拖动调节模式

设置 → 立绘 → 「拖动调节位置/大小…」，或按 `Ctrl+Shift+L`：

- **左键拖动** = 移动模型（offsetX / offsetY，范围放宽到 ±10 屏）
- **滚轮** = 缩放（0.05×–8×）
- **Esc 或 双击** = 退出并**保存到 `~/.config/donsole/settings.json`**
- 设置里还有「复位位置与大小」（回到 2.8× / 垂直 -18%）

> 位置不再用下拉框预设；拖动结果直接覆盖「大小/垂直位置」两个滑杆的值。

## 状态联动（agent 可控）

| 触发 | 状态 |
|---|---|
| `donsole run '…'` 执行期间 | `working`（低头看资料） |
| `donsole run` 结束 | `idle`（盯着用户） |
| `donsole task done <id>` | `done`（举手 + 脸红 + 蹦，约 2 秒后回 idle） |
| `donsole l2d thinking` | 手动：思考（随机托腮/挠头） |

视线跟随：鼠标移动即触发（不需要按键），方向已按 Cubism 约定修正（上为正）。
