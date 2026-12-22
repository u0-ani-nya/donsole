# donsole — deepseek-harness-console

**你和 agent 共用同一个终端里的小工位。**

`donsole` 是一个**独立程序**（Qt 窗口 + Python 守护进程 + 内置终端模拟器 + 客户端），
**不依赖 screen / tmux / Konsole**：

- 它自己持有 pty、自己维护屏幕网格，你看到的每一行都是它渲染的；
- 背景图也是它画的（真彩色 48;2 马赛克），所以在 GNOME Terminal、XFCE、iTerm2、
  Windows Terminal、SSH 里都**长得一样**；
- 对外是一个 **Unix socket API**：agent 可以执行命令、拿输出、抓屏幕、注入按键、改尺寸；
- 你在终端里 `donsole` 进去，agent 在同一个会话里跑命令，两边看到的是同一块屏幕。

```bash
donsole            # 进入共享会话（没有就自动起守护进程）
donsole run 'pytest -q'    # agent 用：在同一个会话里执行，返回输出和退出码
donsole look       # agent 用：抓当前屏幕
donsole doctor     # 环境检查
```

## 下载

<https://github.com/u0-ani-nya/donsole/releases>

| 平台 | 包 |
|---|---|
| Linux | `donsole_1.5.5_amd64.deb`（Debian/Ubuntu KDE，装完 `donsole`） |
| Linux（免安装） | `donsole-1.5.5-linux.tar.gz`（解压后 `./donsole-1.5.5/build/donsole-t`） |
| Windows x64 | `donsole-*-windows-x64.zip`（解压运行 `donsole-t.exe`，Win10 1809+） |
| 源码 | `donsole-1.5.5-src.zip` |

## 更新日志

完整日志见 [CHANGELOG.md](CHANGELOG.md)。

### 1.5.5 — 全屏 TUI 在真实窗口 + HiDPI 下正常

- **启用 libvterm 备用屏**（`vterm_screen_enable_altscreen`）：之前 `?1049h` 被静默忽略，whiptail / vim / htop 的内容画进主屏、退出后不恢复，`alt` 也传不到渲染器——whiptail 于是走了普通屏的「自然字距」排版，背景块裂成竖条、边框错位。
- **网格度量统一**：`relayout()` 与绘制用同一组 `cw_/ch_`（对应 Konsole 的 `calcGeometry()`），修 pty 列数多出约 9%、右边被裁。
- 背景块 / 选区按设备像素对齐（1.5x 缩放不再漏细线）。
- 宽字符（`软件包设置`、`<确定>`）背景占 2 格；libvterm 续格继承左格颜色；Qt 路径先铺背景再画字。

### 1.5.4 — 全屏 TUI 背景 / 列对齐

- 选区、背景色块、文字、光标回到**列网格**（修 1.5-fix 自然步进导致的全屏程序背景裂条、列错位）。
- 背景块不再带文字阴影，单元格坐标取整避免格缝。
- 单元格宽度改用字体平均字宽（Noto Sans 等比例字体下字距不再被撑开、中文两格过宽）。
- 文本客户端（`donsole-d.py`）也跟踪 SGR 背景色（40-47 / 100-107 / 48;5 / 48;2）。

### 1.5 — 多标签 / 分屏 / 工具栏

- **每个标签 = 一个独立 session**：标签标题 `[状态] Donsole-<对话标题>`（绿=空闲 / 黄=忙碌 / 红圈=未连接）；
  多标签时窗口标题只写 `Donsole`，关到只剩一个标签时自动提升为该标签标题并隐藏标签栏。
- **分屏**：左右 / 上下 / 自动，可嵌套；拖分割条改比例；`Ctrl+Shift+←/→/↑/↓` 换焦点；
  `Ctrl+Shift+F` 最大化当前窗格；每个窗格带标题条（`↗` 移到新标签页 / `□` 最大化 / `×` 关闭）。
- **工具栏**：新建标签页 / 拆分视图▾ / 复制 / 粘贴 / 设置；右键菜单同步。
- **分组**：「与后一个标签页一组」把下一个标签的 session 拉进当前分屏；「取消分组」把窗格摘回独立标签。
- **管理员模式多窗格**：分裂模式的管道协议加 `paneId`，High host 按窗格各起一个 shell。
- **修**：整窗周期性闪烁（窗口只保留一个不透明 Chromium 表面）；console 缩成一小片（坐标按页面
  `innerWidth` 校准）；标签标题在分屏后回退；关闭确认对话框重复按钮；窗口图标不再叠加状态点。
- **API**：`panes` / `split` / `ungroup` / `tab-new` / `tab-close` / `tab-next`；`type`/`screen` 等支持 `{"pane":N}`。

### 1.2.0 (Linux)

- **实时 Live2D 立绘**：`donsole-t` 内嵌 QtWebEngine 渲染「大肥鱼」，运行时不依赖 Node
  - 三层结构：背景（壁纸 + 染色）→ 立绘 → 终端文字（页面内 canvas，永远压在立绘上）
  - 状态驱动：`idle` 盯鼠标 / `working` 低头扫读 / `thinking` 抬眼 + 歪头 / `done` 脸红举手
  - 接口：`donsole l2d <状态>`、socket `{"op":"l2d","state":...}`、调试 `{"op":"l2d-debug"}`
- **设置界面**（右键 → 设置… / `Ctrl+,`）：背景包与时段、背景不透明度与染色、文字颜色（调色板 + HEX）、文字玻璃底、立绘开关/模型/大小/垂直位置
- **拖动调节模式**（`Ctrl+Shift+L` 或设置里的按钮）：左键拖动、滚轮缩放、双击/Esc 保存
- **随包素材**：大肥鱼 Live2D 模型 + 三套背景（文化系の部室 / 一人部屋２ / 一人部屋３，各含日中/夕方/夜开灯/夜关灯）
- **窗口图标**：换成 donsole.png
- 修：启动时 L2D 状态丢失、文字层偶发不渲染、调背景不透明度会重置立绘、鼻子上的多余黑块（改贴图）


## 原生窗口：donsole-t（C++/Qt6）

文本客户端把背景画成马赛克，格子只有 100×40，必然是糊的。真正的清晰版是
`donsole-t`：一个 Qt6 终端窗口，**像 Konsole 一样用 QPainter 把壁纸当 QPixmap 画在
文字层下面**（全分辨率，按窗口裁剪缩放），文字只是画在上面。

```bash
./build.sh                       # 需要 Qt6 + cmake
./build/donsole-t --dir ~/proj/.donsole --wallpaper assets/wallpaper-2560x1600.jpg
donsole                          # 已构建时自动用它开窗口
```

它内置同一个 socket API，所以 `donsole run` / `donsole look` 对窗口会话同样有效。

### 交互

| 操作 | 效果 |
|---|---|
| 左键拖动 | 选中文本（半透明高亮，跨行） |
| 双击 | 选一整段词（字母/数字/`_ - . / :`） |
| `Ctrl+Shift+C` / 右键 → 复制 | 复制选中内容（行尾空格自动去掉） |
| `Ctrl+Shift+V` / 右键 → 粘贴 / 中键 | 粘贴，`\n` 自动转成回车 |
| `Ctrl+Shift+A` / 右键 → 全选 | 全选屏幕 |
| 右键 → 清屏 | 发 `Ctrl-L` |

选中和复制是窗口自己处理的，走系统剪贴板，和浏览器/编辑器互通。

### 参考的开源实现（已核对源码）

| 来源 | 位置 | 做法 |
|---|---|---|
| Konsole | `src/colorscheme/ColorSchemeWallpaper.cpp` `draw()` | 先按 `bgColorOpacity` 铺背景色，再 `setOpacity(_opacity)`，最后 `drawPixmap(rect, *_picture, srcRect)` |
| Konsole | 同上 `ScaledRect()` / `RatioMode()` | `Crop` → `Qt::KeepAspectRatioByExpanding`，按 anchor 计算源矩形 |
| Konsole | `src/terminalDisplay/TerminalPainter.cpp:620` `drawBackground()` | 有壁纸就交给 wallpaper 画，否则填背景色 |
| Konsole | `src/colorscheme/ColorScheme.cpp:456` | 配置键 `Wallpaper` / `FillStyle` / `Anchor` / `WallpaperOpacity` / `WallpaperFlipType` |
| VTE | `src/vtegtk.cc:5617`、`src/vte.cc:2367` | 只有 `set_background_alpha`，**没有背景图 API** |
| GNOME Terminal | `src/` 全局检索 `background_image` | 无结果——它本身不提供背景图 |

链接：<https://github.com/KDE/konsole/blob/master/src/colorscheme/ColorSchemeWallpaper.cpp>、
<https://github.com/KDE/konsole/blob/master/src/terminalDisplay/TerminalPainter.cpp>、
<https://github.com/GNOME/vte/blob/master/src/vtegtk.cc>。
仓库已浅克隆在 `refs/`（konsole / gnome-terminal / vte）便于对照。

### 平台

| 平台 | 状态 | 说明 |
|---|---|---|
| Linux | ✅ 预构建 | `donsole_1.5.5_amd64.deb`；forkpty + pty.h |
| Windows | ✅ 预构建（x64） | `donsole-*-windows-x64.zip`（解压运行 `donsole-t.exe`）；`#ifdef Q_OS_WIN` 走 **ConPTY**（Win10 1809+），不需要 screen/tmux |
| macOS | 🟡 源码就绪 | `<util.h>` 的 forkpty；`brew install qt cmake` 自编译 |

## 它是怎么工作的

```
你 ── 键盘 ──► 客户端 ──┐                        ┌── bash (pty)
                        ├── Unix socket ── 守护 ──┤
agent ── CLI/socket ────┘     屏幕网格/解析/回放    └── 你的命令
```

- 守护进程：`bin/donsole-d.py serve`，在 `/tmp/donsole-<hash>.sock` 上监听（0600）。
- 客户端：`bin/donsole-d.py attach`，raw 模式接管终端，负责画背景 + 转发按键 + 重绘脏行。
- API 是逐行 JSON，例如：

```json
{"op":"exec","cmd":"pytest -q","timeout":120}
{"op":"type","data":"echo hi\n"}
{"op":"dump","lines":80}
{"op":"resize","rows":40,"cols":120}
{"op":"ping"}
```

`exec` 走的是会话里预置的 `bind -x` 快捷键（F5），所以**不会在你的提示符上留下任何
注入痕迹**——你只会看到一行暗色的 `$ pytest -q` 和它的输出。

## 远程 / SSH

会话在**哪台机器上跑，socket 就在哪台机器上**。所以：

```bash
ssh server 'cd ~/proj && donsole open'       # 在服务器上起会话
ssh server 'cd ~/proj && donsole run "make -j8"'   # agent 在服务器上执行
ssh server 'cd ~/proj && donsole look -n 40'       # 看服务器上的屏幕
```

你本人 `ssh -t server 'cd ~/proj && donsole attach'` 接进去，和 agent 共享同一个 tty。

## 看板（可选）

不想让终端被提示符占着、只想看进度时，开另一个窗口：

![donsole watch](docs/preview.png)

```bash
donsole watch      # 全屏看板：进度条 + 任务 + 共享日志，可直接回消息/答问题
donsole board      # 一次性快照，可管道给 less
donsole tail -f    # 只跟日志
```

`watch` 和 `shell` 可以同时开：同一份状态，谁写谁读都一致。


## 关于窗口尺寸

- 会话是在**当前窗口**里创建的，所以提示符一开始就在左上角。
- 放大/缩小窗口后，会话里的守护进程会在 0.4 秒内把画面归位：先发 clear 把内容推进滚动
  缓冲，再让 shell 在左上角重画提示符——不会“掉到下面”。
- 用 `donsole attach` 接一个已经存在的会话时，也会先归位再接管。
- 壁纸是 **Konsole 配色方案**决定的：在普通窗口里 `donsole shell` 不会带壁纸，要壁纸就
  用 `donsole` / `donsole console` 开新窗口。

## 会话宿主

会话**不靠 multiplexer**（不需要 GNU screen / tmux）：

| 形态 | 会话谁持有 | 平台 |
|---|---|---|
| `donsole`（原生窗口） | `donsole-t` 自己 fork pty / 起 ConPTY | Linux / macOS / Windows |
| `donsole shell`（文本模式） | `donsole-d.py` 自己起 pty，客户端通过 socket 接入 | Linux / macOS / WSL |
| `donsole open` / agent 的 `run` | 同上，socket 在 `/tmp/donsole-<hash>.sock` | 同上 |

`Ctrl-A d` 脱离、`donsole attach` 再接回，是 donsole 自己实现的，不是 screen 的键位。

## 在别的环境里

`donsole doctor` 会列一遍当前机器缺什么。

| 环境 | 共享终端 | 背景 | 说明 |
|---|---|---|---|
| Linux + KDE | ✅ `donsole` / `donsole shell` | ✅ | 原生窗口自己画壁纸 + Live2D（`donsole-t`） |
| Linux + GNOME / XFCE / 其它终端 | ✅ `donsole shell` | ✅ 马赛克（文本模式） | 文本客户端画真彩色马赛克；要高清壁纸用 `donsole-t` |
| macOS | ✅ 源码就绪 | ✅（`donsole-t` 自己画） | `forkpty`（`util.h`）；缺 `flock` 自动改用 mkdir 锁；bash 建议 4.4+（`brew install bash`） |
| Windows + WSL | ✅ | ✅ | 同 Linux |
| Windows 原生 | ✅ 预构建（x64） | ✅（`donsole-t` 自己画） | `donsole-t` 走 **ConPTY**（Win10 1809+）；文本模式 `donsole shell` 仍只在 POSIX 可用 |
| SSH 远程 | ✅ | 取决于本地终端 | 会话在远端跑，背景由本地客户端画 |

背景不再依赖 Konsole 的配色方案：`donsole-t` 用 QPainter 自己画壁纸和 Live2D，文本客户端画真彩色马赛克，
所以 GNOME Terminal / Windows Terminal / iTerm2 里也一样。

## 目录长什么样

```
<项目>/.donsole/
├── project.json      # 项目名、阶段、进度、当前动作
├── tasks.json        # 任务列表
├── events.jsonl      # 日志 + 双向消息 + 提问/回答（只追加）
├── asks/Q1.json      # 待回答 / 已回答的提问
├── shell/
│   ├── alive         # shell 的存活锁（flock）
│   ├── queue/        # agent 排进来的命令
│   ├── out/          # agent 命令的输出
│   ├── done/         # agent 命令的退出码
│   └── transcript.log
├── cursors/          # 各自读到第几行了
└── lock              # flock
```

状态目录解析顺序：`--dir` → `$DONSOLE_DIR` → 向上找最近的 `.donsole` → `./.donsole`。
在项目任意子目录里跑都落到同一份状态。

建议加进 `.gitignore`：

```bash
echo '.donsole/' >> .gitignore
```

## 安装 / 卸载

```bash
./install.sh            # 软链接到 ~/.dsh/skills/donsole + ~/.local/bin/donsole
./install.sh --copy     # 复制一份
./install.sh --uninstall
```

依赖：`bash` 4.4+、`jq`、`flock`（util-linux）。

## 常见问题

**agent 说没有 shell 在跑？** 让他提醒你开一个：`donsole shell`。或者你在别的终端
先跑起来，再让他干活。

**`donsole run` 卡住不动？** 命令是前台执行的，会占住你的终端；长命令要 `--timeout` 给足。
你按 Ctrl-C 会打断它，agent 那边会收到 130。

**跑 vim / less / python 可以吗？** 可以，执行前会把终端还原成正常模式，退出后恢复。
但 `run` 注入的命令是前台管道，不适合跑全屏程序——那种你自己敲。

**agent 的提问超时了？** 说明你没开 shell/watch。开一个窗口跑着，或者让他在对话里直接问。

**两边内容不一致？** 都读同一个目录；检查是不是在别的目录跑的（`donsole path` 告诉你用的是哪个）。

**清空重来？** `donsole reset --yes`（只删 `.donsole/`）。
