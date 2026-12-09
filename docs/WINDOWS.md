# donsole 在 Windows 上构建与运行

上游仓库只提交了 `src/main.cpp` 和 `src/CMakeLists.txt`，**`src/screen.h` 缺失**，
而且 `build.sh` 只适用于 Unix。这个目录记录了为 Windows 做的补齐与验证结果。

## 需要什么

| 组件 | 说明 |
|---|---|
| Visual Studio 2022 | 勾选「使用 C++ 的桌面开发」，含 Windows 10/11 SDK（ConPTY 需要 1809+） |
| CMake ≥ 3.16 | 或 `pip install cmake` |
| Qt 6 | MSVC 2022 x64 构建，需要 Widgets + Network（`C:\Qt\6.9.3\msvc2022_64` 这类路径） |
| bash（可选） | Git for Windows 的 bash。有 bash 才有 donsole 的精确 `exec`（F5 `bind -x`）；没有则自动退回 pwsh/powershell/cmd，`exec` 走「打字 + 读输出流」模式 |

## 构建

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -QtDir C:\Qt\6.9.3\msvc2022_64 -Dist
```

* 产物：`build\Release\donsole-t.exe`
* `-Dist` 会把它和 Qt 运行库一起放到 `dist\`（不依赖 `windeployqt`，见下）
* 不传 `-QtDir` 时会自动找 `C:\Qt\*\msvc2022_64`、`$env:QTDIR` 等位置

## 运行

```powershell
dist\donsole-t.exe                       # 开窗口，默认用 bash（找不到就用 powershell）
dist\donsole-t.exe --shell cmd.exe       # 指定 shell
dist\donsole-t.exe --dir .\proj          # 指定状态目录（决定会话 id）
dist\donsole-t.exe --snapshot shot.png   # 渲染一帧存成 png（测试用）
```

窗口里 `Ctrl+Shift+C/V/A`、鼠标拖动选中、双击选词、右键菜单都与 Linux 一致。

## 1.2.0（Live2D / 设置界面 / 三套背景）的 Windows 说明

1.2.0 把立绘换成了 **Qt WebEngine + Live2D Cubism 4**（`assets/web/`），Windows 上需要额外的运行库：

* `Qt6WebEngineCore.dll`、`Qt6WebEngineWidgets.dll`、`Qt6WebEngineQuick.dll`、`Qt6WebChannel.dll`、`Qt6Positioning.dll`、`Qt6Qml*.dll`、`Qt6Quick*.dll`
* `QtWebEngineProcess.exe`
* `resources/`（`*.pak`、`icudtl.dat`、`v8_context_snapshot.bin`）
* `translations/qtwebengine_locales/`

`build.ps1 -Dist` 会把上面这些连同 `assets/`（背景、Live2D 模型）一起打进 `dist/`（约 467 MB）。

运行：

```powershell
dist\donsole-t.exe                 # 默认开 Live2D（assets/web/index.html 存在时）
dist\donsole-t.exe --no-wallpaper  # 只关背景
```

> WebEngine 的 Chromium 内部 IPC 用命名管道，在 DSH 沙箱里会报
> `named-platform-channel-pipe ... 拒绝访问` 而无法启动；
> 你自己双击运行不受此限制。

### 依赖重安装（重新搭建环境时）

Qt WebEngine 不在 addons 仓库，而在 **extensions** 仓库：

```
online/qtsdkrepository/windows_x86/extensions/qtwebengine/693/msvc2022_64/
  extensions.qtwebengine.693.win64_msvc2022_64/6.9.3-0-...qtwebengine-Windows-...7z
```

`aqt install-qt ... --noarchives -m qtwebengine --dry-run` 会打印出真实下载地址。

## 背景 / 壁纸

**默认就带背景**：`assets/wallpaper.jpg` 随包放到 exe 旁边，启动时自动加载。
图片取自用户装着的 DSH 皮肤插件 `@smalltailqwq/dsh-client-ui-skin-maid-atelier`
（作者 Small-tailqwq，深蓝宴会厅那张，1586x992），这里只借用作本地背景；
壁纸和立绘的版权都归皮肤作者，**不进版本库**（`.gitignore` 忽略 `assets/wallpaper.*`
与 `assets/maid-*.png`），换台机器时把图片放到 exe 旁边或 `assets/` 即可。

与 Konsole 的 `ColorSchemeWallpaper::draw()` 一样：先铺底色 `#0e1220`，再按
`wallpaperOpacity = 0.55` 把壁纸等比裁切铺满，保证文字仍然清楚。

```powershell
dist\donsole-t.exe                              # 默认皮肤背景 + 两位女仆立绘
dist\donsole-t.exe --wallpaper C:\图片\x.jpg   # 换成自己的图（立绘保留）
dist\donsole-t.exe --no-deco                     # 只留背景，不画立绘
dist\donsole-t.exe --no-wallpaper --no-deco      # 回到纯深色底
```

### 默认 shell（Windows）

`1.2.0` 起 Windows 默认用 **PowerShell**（提示符是熟悉的 `PS C:\...>`）：

```
pwsh → powershell → cmd → bash（都没有时才回退）
```

想用 Git Bash（可拿到 `exec` 的精确退出码，靠 bash rc 的 F5 `bind -x`）：

```powershell
dist\donsole-t.exe --shell bash          # 或写全路径
$env:DONSOLE_SHELL = 'bash'                # 或用环境变量
```

用 PowerShell / cmd 时，`exec` 会自动走“打字 + 收输出流”的 raw 模式（拿不到退出码）。

## 两侧立绘

皮肤里的两位鲸鱼女仆（`maid-right.png` 记事本+羽毛笔、`maid-left.png` 拎裙摆）
是带透明通道的原画，窗口贴底左右各放一张，高度取窗口的 62%，画在壁纸之上、
文字之下。文字因此会压在立绘上，所以只要背景或立绘存在，字形会额外垫一层 1px
深色描边阴影，白色围裙和亮窗前的字也读得清。查找顺序与壁纸相同。

查找顺序：`--wallpaper` 指定 > exe 同目录的 `wallpaper.jpg|png` >
`assets/wallpaper.jpg|png`（源码树里跑也能找到）> 纯底色。

适配 libvterm 时还修了一个相关 bug：libvterm 把「默认前景/背景」存成具体的 RGB 值
（通常是黑/白），早先的适配层把它当成「这一格有底色」，于是整屏每格都刷黑，底色和
壁纸全被盖住。现在与 `vterm_state_get_default_colors()` 相同的颜色一律视为未设置，
交给窗口底色/壁纸去画。

## 为什么会出现两个窗口（已修）

双击 `donsole-t.exe` 却看到「一个黑窗口 + 一个 Git Bash 窗口」时，其实是两个独立问题：

1. **donsole-t 自己的控制台窗口**：它原来按 CUI（控制台）子系统链接，双击或从 mintty
   启动时 Windows 会给它配一个控制台窗口，标题就是 exe 路径。现在改成 **Windows GUI
   子系统**（`WIN32_EXECUTABLE ON`），这个窗口不再出现；启动失败时改为弹 `QMessageBox`。
2. **Git Bash 自己 AllocConsole 开的新窗口**：MSYS2/Cygwin **默认禁用 ConPTY 支持**，
   bash 检测不到可用的控制台，就自己新建一个，于是命令跑在新窗口里、donsole 窗口一片黑。
   MSYS2 的开关是环境变量 `MSYS=enable_pcon`。窗口现在启动 bash 时会自动把它带上
   （保留用户已有的 `MSYS` 取值并追加）。

如果还是看到 bash 的独立窗口，通常是 Git for Windows 太旧（ConPTY 支持从 2.36 起）：
升级 Git for Windows，或者先 `$env:MSYS='enable_pcon'` 再启动，也可以用
`--shell powershell.exe` 避开。

## Windows 上改了什么

1. **`src/screen.h`（新增）**：上游漏提交的实现。这里没有自己写状态机，而是用
   [libvterm](https://www.leonerd.org.uk/code/libvterm/)（MIT，纯 C99，已 vendored 到
   `third_party/libvterm/`）做 VT 解析与屏幕模型，`screen.h` 只做「libvterm 单元格 →
   `Cell` 网格」的适配，`main.cpp` 的绘制代码基本不用动。
2. **ConPTY 启动修正**（`Pty::start`）：
   * 用 `STARTUPINFOEXW` + `PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE` 正确传递伪控制台
   * 管道句柄**不可继承**、`CreateProcessW` 传 `bInheritHandles=FALSE`；子进程的
     std 句柄指向交给 `CreatePseudoConsole` 的那两个端（与官方样例一致）。
     句柄可继承或 `bInheritHandles=TRUE` 会造成「只有输出、输入进不去」
   * `lpApplicationName` 传完整路径（`CreateProcessW` 的搜索路径只对 NULL 生效）
3. **shell 选择**：`$DONSOLE_SHELL` > PATH 上的 bash > 常见 Git Bash 位置 > pwsh >
   powershell > cmd；只有 bash 才走 `--rcfile` 和 F5 精确 exec（`usesRc()`）。
4. **API 传输**：Unix 上是 `QLocalServer`（AF_UNIX）；Windows 上是命名管道
   `\\.\pipe\donsole-<hash>`。**默认的 `UserAccessOption` 在受限环境里会
   `CreateNamedPipe` 失败（GetLastError=5），这里显式设成 `WorldAccessOption`。**
5. **构建脚本**：新增 `build.ps1`；`src/CMakeLists.txt` 增加 libvterm 子目录、
   `/utf-8`、`_WIN32_WINNT=0x0A00`、C 语言（libvterm 是 C）。
6. **`DONSOLE_MANUAL_MOC`（默认 OFF）**：受限环境下 CMake 的 automoc 会用 libuv
   起子进程并被拒（`AutoMoc subprocess error ... libuv process spawn failed`），
   `build.ps1` 会先手动跑 `moc` 再编译，绕过这个问题。

## 测试

```powershell
python tests\win_smoke_test.py dist\donsole-t.exe --shell powershell.exe
```

覆盖 11 项：`info` 尺寸、`subscribe` 订阅推流、`type` 注入、ConPTY 实际执行并回显、
`output` 输出流序列号、`resize`、`exec`、`clear`、`stop` 与进程退出。

有 bash 的机器上可以去掉 `--shell`，让它用 bash（`exec` 会走 F5 的精确模式）。

### 回归自测（选区 / 失焦闪屏 / L2D 状态）

```powershell
powershell -ExecutionPolicy Bypass -File tools\check-regressions.ps1
```

走命名管道直连 API，检查 `{"op":"session"}` 的 L2D 状态透传、`l2d/state` 文件与 API
不互相覆盖、以及 web 模式下快照里没有 Qt 画的选区带。**必须用完整权限跑**：受限沙箱里
QtWebEngine 的 Chromium 会直接退出。


## 已知限制

* `bin/donsole`（bash TUI）和 `bin/donsole-d.py` 依赖 `AF_UNIX`/`pty` 模块，
  **在 Windows 上跑不了**；Windows 端目前就是 `donsole-t.exe` 这个自包含窗口，
  API 走命名管道，普通 Unix 风格的 CLI 还没接上。
* 没有 bash 时 `exec` 只能返回输出、拿不到退出码（与「前台是 ssh/vim」时的行为一致）。
* `windeployqt` 在受限环境里不可用（它也是用 Qt 的管道去跑 `qtpaths`），
  `build.ps1 -Dist` 改为按固定清单复制 DLL 与插件。

## 解压后 shell 是 Low 完整性？（重要）

如果发布包是**在受限环境里构建/解包的**，目录可能带上 `Low Mandatory Level` 的完整性标签，
Windows 会把这个标签传给目录里新建的文件。表现是：

- 窗口里的 shell `whoami /groups | findstr Mandatory` 显示 **Low**；
- 普通用户目录（如 `AppData\Roaming`）写不进去，PowerShell 提示 PSReadLine 历史记录访问被拒。

检查与修复（管理员 cmd）：

```bat
icacls . | findstr /i Mandatory
icacls . /setintegritylevel Medium /t /c /q
```

包内自带 `fix-integrity.cmd`，右键"以管理员身份运行"即可。
**更简单的办法**：把压缩包解压到 `C:\donsole` 这类全新目录（不要在受限/沙箱目录里解压）。

