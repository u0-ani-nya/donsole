# windows_spec —— donsole 的 Windows 专用改动清单

本目录只放 **Windows 相关** 的说明与资源；所有代码都在 `src/main.cpp` 里用
`#ifdef Q_OS_WIN` 守卫，**Linux / macOS 构建不受影响**。上游更新后按下面清单逐条重放即可。

> 验证方式见文末「验收清单」。

## 1. 终端屏幕模型（跨平台，但 Windows 必需）

- `src/screen.h`：用 libvterm（MIT，`third_party/libvterm/`）实现 `Screen` / `Parser`，
  上游 `main.cpp` 只 `#include "screen.h"` 而没有提交该文件。
- 宽字符：`cellWidth()` 判定 CJK 占两格；推给页面/API 的文本里**宽字符后补一个空格**，
  保证「字符下标 == 单元格列号」（否则着色层错位、出现叠字/方框）。

## 2. ConPTY 启动（`src/main.cpp` 中 `Pty::start` 的 `#ifdef Q_OS_WIN` 分支）

- `STARTUPINFOEXW` + `PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE`；
- 管道句柄 **不可继承**，`CreateProcessW(..., bInheritHandles = FALSE, ...)`；
- 子进程标准句柄 = 传给 `CreatePseudoConsole` 的那两个句柄；
- `lpApplicationName` 必须是**完整路径**；
- 可选加载 `conpty.dll`（Windows Terminal 的 OpenConsole 后端），找不到自动回退系统 conhost。
  **注意**：`third_party/conpty/OpenConsole.exe` 会把子进程带到 Low 完整性，默认不再随包分发。

## 3. 命名管道 API（跨平台代码，Windows 命名差异）

- Windows 下 socket 路径是 `\\.\pipe\donsole-<hex(qHash(stateDir))>`（无路径分隔符）；
- `QLocalServer` 需显式 `setSocketOptions(QLocalServer::WorldAccessOption)`，
  默认的 `UserAccessOption` 在部分环境 `CreateNamedPipe` 会 `ERROR_ACCESS_DENIED`。

## 4. 管理员模式分裂：Medium GUI + High shell

**目标**：窗口是普通用户进程（能接收资源管理器拖放），窗口里的 cmd/powershell 是管理员。

流程：

```
donsole-t.exe（管理员启动，High）
  ├─ 自己变成 pty host（无窗口）：创建 ConPTY + 启动 shell（继承 High）
  └─ 用 explorer.exe 的令牌 CreateProcessWithTokenW 拉起第二个自己（Medium，带 --pty-connect <pipe>）

Medium GUI：QLocalServer::listen(<pipe>) → 画界面、收拖放
High  host：QLocalSocket::connectToServer(<pipe>) → 双向转发帧
```

要点：

- 帧协议：`type(1) + len(u32 LE) + payload`；`'I'` 输入、`'D'` 输出、`'R'` resize、`'X'` 退出；
- **降权必须用 explorer 令牌 + `CreateProcessWithTokenW`**；
  实测 `Shell.Application::ShellExecute`（Explorer 代理）在 Windows 11 上仍然给出 High，**不可用**；
- 子进程环境必须用 `CreateEnvironmentBlock(&env, dup, FALSE)`（`userenv.lib`），
  否则 Chromium/QtWebEngine 在被拉起的 Medium 进程里会 `FATAL check.cc NOTREACHED`；
- 降权 GUI 里设置 `QTWEBENGINE_DISABLE_SANDBOX=1` 和
  `QTWEBENGINE_CHROMIUM_FLAGS="--no-sandbox --allow-file-access-from-files --enable-unsafe-swiftshader"`
  （用 **argv** 判断 `--pty-connect`，不能用 `QCoreApplication::arguments()`——它在 QApplication 之前是空列表）；
- host 连不上 GUI（12s）→ `return 2`，调用方回退成单进程提权窗口，保证一定有窗口。
- **转发帧的线程亲和**：`Pty::dataReady` 是在 **ConPTY 读线程**里 `emit` 的，host 侧转发时
  必须给连接指定主线程接收者，例如 `QObject::connect(pty, &Pty::dataReady, &app, [&]{ sock->write(..); })`；
  不指定接收者会变成直接连接，于是在读线程里 write 主线程的 `QLocalSocket`，Qt 报
  `Cannot create children for a parent that is in a different thread`，并可能写坏堆（实测崩过
  `donsole-t.exe 0xc0000374`）。
- **降权 GUI 的 stderr**：它是 GUI 子系统又没有控制台，stderr 会整段丢掉（Chromium 的
  `FATAL ... CHECK failed` 也就看不到）。所以 `--pty-connect` 进程启动时把 stderr
  `freopen` 到 `<exe目录>/donsole-gui.log`。
- **页面进程终止要留证据**：`QWebEnginePage::renderProcessTerminated` 写一行到
  `donsole-debug.log`（status / exit code）。`status=2` 是崩溃（如 `0x80000003` NOTREACHED），
  `status=3` 多为被 Chromium 杀掉（内存不足）。不自动重载，避免掩盖现象。
- **`main()` 里的分裂块必须整段在 `#ifdef Q_OS_WIN` 内**（`runPtyHost` / `curProcessIL` /
  `launchUnelevated` 都是 Windows 专用）。`connectPipe` 声明在外面并默认空，其它平台照常编译。

## 5. 文件拖放

- `TermView::setAcceptDrops(true)` + `dragEnterEvent/dropEvent`（Qt 层，跨平台）；
- 含空格的路径加双引号；首屏未出时并入 `pendingKeys_` 缓冲；
- **管理员窗口无法拖放**是 Windows UIPI 限制（OLE 拖放进 High 进程被拒），
  这正是第 4 条分裂方案存在的理由；
- 替代路径（任意权限可用）：资源管理器 `Ctrl+C` 复制文件 → donsole 里 `Ctrl+Shift+V` →
  剪贴板是文件时插成完整路径。

## 6. 控制台日志与调试

- `AttachConsole(ATTACH_PARENT_PROCESS)` + `freopen("CONOUT$")`：GUI 程序从 cmd/PowerShell 启动时，
  stderr 直接打印在那个控制台（崩溃信息也留得住）；
- `DONLOG(...)` 宏另写 `<exe目录>/donsole-debug.log` 并**逐行 flush**（stdio 缓冲在 abort 时会丢）；
- 调试参数：`--dump-term out.json`、`--settings-snapshot out.png`、`--l2d-grab-test out.png`、`--snapshot out.png`。

## 7. 可执行文件图标与标题

- `assets/donsole.ico` + `assets/donsole.rc`（`IDI_ICON1 ICON "donsole.ico"`），
  `src/CMakeLists.txt` 在 `if(WIN32)` 下 `enable_language(RC)` 并加入 `target_sources`；
- 窗口标题由程序自己管理（不再跟随 shell 标题）：
  `○ Donsole-未连接` / `● Donsole-<会话名>` / 忙碌时用盲文点旋转帧；
- **状态色点画在窗口图标右下角**（跨平台）：红=未连接、黄=忙碌、绿=空闲。
  标题文字的颜色系统不给改（emoji 在标题栏会被渲染成单色字形），所以用图标承载状态色；
  实现见 `TermView::setBaseIcon()` / `updateTitleIcon()`，按状态缓存（`titleIconKey_`），
  状态不变不会重画图标；
- 会话名与状态通过 API 传入：

  ```json
  {"op":"session","name":"从 donsole 仓库构建 Windows 版本","state":"idle"}
  {"op":"session","state":"working"}
  ```

  `state`：`idle|done` → 绿点 + `●`，`working|thinking` → 黄点 + 旋转盲文，未设置 name → 红点 + `○`。

## 8. 构建与打包

- `build.ps1`：自动找 Qt / MSVC / cmake；所有外部调用都 `> build\logs\*.log`（避免管道挂死）；
  `-Dist` 复制 Qt 运行库、插件、WebEngine 运行时（`resources/`、`locales/`、
  `QtWebEngineProcess.exe`、`d3dcompiler_47.dll`、`opengl32sw.dll`）与 `assets/`；
- `DONSOLE_MANUAL_MOC=ON`：绕开 automoc 的子进程限制，由 `build.ps1` 先跑 moc；
- `sign.ps1` / `selfsign.ps1`：Authenticode 签名（PFX / PEM→PFX / 证书库指纹 / 自签名）；
- `fix-integrity.cmd`：把解压目录的完整性标签改回 Medium（见下）。

## 9. 子进程回收（Job Object）

GUI 进程启动时调用 `ensureChildrenDieWithUs()`：创建 job、设 `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`、
把自己 `AssignProcessToJobObject` 进去，句柄故意不关。

- 效果：窗口被 `taskkill` / 崩溃 / 被上层结束时，它拉起的 `QtWebEngineProcess`（渲染进程）
  和本地 ConPTY 的 shell 一起被终止，不再留孤儿（实测留过 1 GB 的 `QtWebEngineProcess`）。
- **只在 GUI 进程里建 job**：`--pty-host` 那个进程（管理员启动时的 High 半身）不能建，
  否则它用 `CreateProcessWithTokenW` 拉起的降权 GUI 会成为 job 成员，host 一退 GUI 就被杀。
  代码里 `ensureChildrenDieWithUs()` 放在 `runPtyHost(...)` 的分支之后，天然满足。
- 已经在别人的 job 里（沙箱、某些终端托管）时 `AssignProcessToJobObject` 会失败，
  Windows 8+ 允许嵌套 job，但失败不致命：记一行日志继续跑。

## 11. 界面呈现（跨平台）：窗口里只有一个不透明页面

**背景**：实时 L2D 用 QWebEngineView 显示页面。最初页面背景是透明的、终端文字画在一个
叠加在上面的半透明 Qt 控件（PaintOverlay）里。实测在 Windows 上，立绘连续动画时**整窗内容
会偶发丢失一帧（约 33ms，只剩壁纸）**——`--disable-direct-composition`、`--use-angle=d3d11`
都无效，而关掉 WebGL（`--disable-gpu`）就不闪，说明是"透明表面 + 父窗口 alpha 合成"这条路径的问题。

**现在的结构（跨平台，Linux/macOS 同样生效）**：

```
Qt TermView：只填底色，窗口加载页面期间不留白
QWebEngineView（不透明页面，覆盖整个窗口）
  ├─ #wall   CSS background-image 画壁纸（background-size: cover，等价 KeepAspectRatioByExpanding）
  ├─ #tint   背景染色（颜色 + 强度）
  ├─ #c      Live2D 画布（pixi + cubism）
  └─ #term   终端文字 / 选区 / 光标 / 输入法组合文字
```

- **不再有** `PaintOverlay` 这个半透明 Qt 控件；
- 页面背景色不透明（`QWebEnginePage::setBackgroundColor`，与 `baseColor` 一致）；
- 输入法组合文字走 `termPayload` 的 `pre` 字段，由页面画布绘制；
- 接口：`window.donsole.setBg({url,opacity,tint,strength,base})`、`setTerm(...)`、
  `setState(...)`、`setCursor(x,y)`、`setLayout({scale,offsetX,offsetY})`。

Qt 侧只在 `webMode_` 下跳过全部绘制（`paintEvent` 里 `if (webMode_) return;`）；壁纸路径由
`TermView::applyWebBackground()` 下发，设置界面改了透明度/染色会实时生效。

## 12. 已知环境坑

| 现象 | 原因 | 处理 |
|---|---|---|
| shell `whoami` 显示 Low，AppData 写不进 | 解压目录带 `Low Mandatory Level` 标签（在受限环境里生成/解压） | `icacls . /setintegritylevel Medium /t /c /q` 或解压到全新目录（如 `C:\donsole`） |
| 管理员窗口拖放无效 | UIPI 禁止 OLE 拖放进入 High 进程 | 用分裂方案（第 4 条），或 `Ctrl+Shift+V` 粘路径 |
| 降权进程里 WebEngine `NOTREACHED` | 缺少正确环境块 / 沙箱 | `CreateEnvironmentBlock` + `--no-sandbox`（第 4 条） |
| 窗口只剩壁纸，立绘和终端文字一起消失 | 页面进程死掉（两者都画在页面里）。`status=2` 崩溃 / `status=3` 被杀；立绘贴图解码就要 **592 MB/实例**（`texture_03` 8192×8192 单张 256 MB），内存紧张时 Chromium 直接杀掉渲染进程 | 少开实例；把贴图整体缩一半（约 150 MB/实例，`tools/downscale-l2d-textures.py`）；先关掉占内存的大户（实测一个 python 占了 12 GB 提交量） |
| 整窗每隔几秒闪一下（约 33ms，只剩壁纸） | 透明页面 + 叠加的半透明 Qt 控件参与父窗口合成，立绘连续动画时偶发丢帧（`--disable-direct-composition` / `--use-angle=d3d11` 均无效，关掉 WebGL 就不闪） | 页面改不透明、壁纸与输入法文字都交给页面画，删掉覆盖层（第 11 条）；该修法跨平台 |
| 立绘、终端正常但窗口 3 秒后闪退，事件日志 `ucrtbase.dll 0xc0000409` | 启动环境里残留了调试用的 `QTWEBENGINE_CHROMIUM_FLAGS`（例如 A/B 测试的 `--use-angle=d3d11`），非管理员启动会沿用该变量 | 清掉变量或新开终端：`Remove-Item Env:QTWEBENGINE_CHROMIUM_FLAGS` |
| MSYS2 (Git Bash) 不认 ConPTY | MSYS 默认不开 pcon | 子进程环境设 `MSYS=enable_pcon` |
| 打包后缺 Qt 平台插件 | 手工部署漏插件 | `-Dist` 复制 `platforms/styles/tls/imageformats/networkinformation` |

## 验收清单（Windows）

1. 普通启动：窗口 Medium 级别，L2D 有立绘，拖文件路径能插入，`Ctrl+Shift+V` 可粘文件路径；
2. 管理员启动：出现**两个** `donsole-t.exe`（一个 High 无窗口 = host，一个 Medium 窗口）；
   窗口标题不带系统"管理员"字样（显示 `● Donsole-<会话名>`）；
   窗口里 `whoami /groups | findstr Mandatory` → **High (12288)**；资源管理器拖文件进窗口可用；
3. API：`{"op":"session","name":"x","state":"working"}` 后标题变为旋转指示，`state:"idle"` 变绿点；
4. `tests/win_smoke_test.py`：info/subscribe/type/exec/resize/clear/stop 全通过；
5. 子进程回收：结束窗口进程（任务管理器 / `taskkill /F`）后，
   `Get-Process QtWebEngineProcess` 里不再残留属于这个实例的进程。

## 验收清单（Linux / macOS，跨平台部分）

1. `./build.sh`（cmake + Qt6 Widgets/Network/WebEngine）编译通过，产物 `build/donsole-t`；
2. 启动后窗口里是**一个不透明页面**在画：壁纸（含透明度/染色）、立绘、终端文字都正常；
3. 连续动画 + 鼠标反复进出窗口，**不应出现整窗闪一下**（第 11 条的结构）；
4. 设置 → 关于：标题是 `donsole 1.2.0 / Linux`（不再是写死的 Windows），
   且不出现 ConPTY 那行（仅 Windows）；
5. 设置 → 背景：预览（320×180）随背景包/时间模式/透明度/染色实时变化；
6. 标题栏/任务栏图标右下角有状态色点：红=未连接、黄=忙碌、绿=空闲；
7. 中文输入法：组合文字显示在光标处并带下划线（`termPayload.pre` → 页面画布）。

