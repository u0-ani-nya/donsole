# donsole Windows：管理员分裂（Medium GUI + High shell）—— 实现交接

> 本文件是"当前进度 + 精确步骤"的快照，避免依赖长对话上下文。

## 目标架构（验收标准）

```
donsole-t.exe 以管理员身份启动（High）
  └─ 立即退居幕后当 pty host（无窗口）
       ├─ 创建 ConPTY + 启动 cmd/powershell  → 这两者是 High（能跑特权命令）
       └─ 用 explorer 的 Medium 令牌拉起第二个 donsole-t（GUI）

GUI（Medium）：画背景/Live2D/文字，接收资源管理器拖放，通过命名管道收发按键与输出
```

| 检查项 | 期望 |
|---|---|
| GUI 窗口标题 | 不带"管理员" |
| GUI 进程完整性 | Medium (0x2000) |
| GUI 里 shell 的 `whoami /groups \| findstr Mandatory` | **High (12288)** |
| 从资源管理器拖文件进窗口 | 路径能插入 |
| 普通（非管理员）启动 | 单进程，Medium，L2D 正常，拖放正常 |

## 已实测结论（不要重复验证）

| 降权方法 | 结果 |
|---|---|
| `Shell.Application` 的 `ShellExecute`（Explorer 代理） | 得到 **High**，不降权 ❌ |
| explorer 令牌 + `DuplicateTokenEx` + `CreateProcessWithTokenW` | 得到 **Medium** ✅（方法 B，采用这个） |
| Chromium 在 High 进程里 | 正常（L2D 可跑） |
| Chromium 在被方法 B 拉起的 Medium 进程里 | 曾出现 `FATAL check.cc NOTREACHED`（原因未定位；用 `QTWEBENGINE_DISABLE_SANDBOX=1` + `--no-sandbox` + 干净环境块再试） |

## 2026-12-03 复查结论（已定位）

- **Medium GUI 里的 `NOTREACHED` / 渲染进程被杀**：不是权限、也不是分裂设计，是**内存**。
  大肥鱼立绘的 5 张贴图解码后要 **592 MB/实例**（`texture_03` 是 8192×8192，单张 256 MB，
  含 mipmap 约 790 MB）；内存紧张时 Chromium 直接杀掉渲染进程
  （`renderProcessTerminated status=3`），立绘和终端文字一起消失，窗口只剩 Qt 画的壁纸。
  处理：减少同时开的实例数；把贴图整体缩一半（→ 约 150 MB/实例）。
- **pty host 崩 `0xc0000374` / `QObject: Cannot create children for a parent that is in a
  different thread`**：`Pty::dataReady` 从 ConPTY 读线程发出，host 侧转发时没有指定主线程
  接收者，于是在读线程里写主线程的 `QLocalSocket`。已改为 `connect(..., &app, ...)`。
- **孤儿 `QtWebEngineProcess`**：窗口被强杀后渲染进程还活着（实测残留 1 GB）。
  GUI 进程现在启动时建立 Job Object（`KILL_ON_JOB_CLOSE`），子进程随父进程退出。
- `main()` 里的分裂代码块补上了 `#ifdef Q_OS_WIN`（之前 Linux/macOS 会编译失败）。


降权进程务必用 `CreateEnvironmentBlock(&env, dup, FALSE)` 提供**当前用户真实环境**（`userenv.lib`，cmake 里需 `target_link_libraries(donsole-t PRIVATE userenv)`）。

## 文件状态

| 路径 | 说明 |
|---|---|
| `C:\donsole\` | **稳定构建**（v44-stable，可用）：无分裂代码；管理员/普通启动都能出窗口 + L2D；拖放仅普通窗口可用；`Ctrl+Shift+V` 可把剪贴板文件插成路径 |
| `donsole-up\src\main.cpp` | 与稳定版一致的源码（可编译），含：拖放、Tab/Shift+Tab、剪贴板文件→路径、`AttachConsole` 控制台日志 |
| `donsole-up\src\main.cpp.split-v2-wip` | 分裂 v2 草稿（Pty 管道协议、launchUnelevated 方法B、runPtyHost、管理员自动触发），**编译未通过**，仅作参考 |
| `donsole-up\src\main.cpp.split-wip` | 更早一版草稿（废弃） |

## 实现方式（只追加，绝不动文件头）

> 教训：之前反复往文件头插 `#include`/宏，把 `windows.h`、`DONLOG`、`curProcessIL` 的先后顺序搞乱导致编译失败。**新代码一律整块插入在既有 include 之后、`class Pty` 之前**（或类后），不要修改文件头。

### 步骤 1：Pty 增加管道传输（类内声明 + 实现）

- 声明：`startRemote(pipe)` / `startServer(pipe)` / `sendFrame(type,payload)`；成员 `QLocalSocket *remote_ = nullptr; QByteArray rx_;`
- 实现插在 `#ifndef Q_OS_WIN\n\nbool Pty::start(` 之前（该处已包含 windows.h 上下文）
- 帧格式：`type(1) + len(u32 LE) + payload`；`'I'`=输入、`'D'`=输出、`'R'`=resize、`'X'`=退出
- `write/resize/closePty` 开头加 `if (remote_) {...; return;}`（三个函数各有一处，Linux/Windows 各一份，注意用 replace 全部）

### 步骤 2：Terminal 接入

- 成员 `QString remotePipe_;`，方法 `setRemotePipe()`、`Pty *rawPty()`
- `Terminal::start()` 开头：若 `remotePipe_` 非空 → `pty_.startServer(remotePipe_)`，失败则回退本地 pty；成功后 `pty_.resize(rows, cols)` 并 return true

### 步骤 3：helpers（整块插在 `class Pty` 之前）

`#ifdef Q_OS_WIN` 包裹：`donLogFile()`+`DONLOG` 宏、`curProcessIL()`、`findExplorerPid2()`、`launchUnelevated()`（方法 B + `CreateEnvironmentBlock`，cwd 设为 exe 目录）

### 步骤 4：`runPtyHost()`（整块插在 `int main` 之前，需 Terminal 已定义）

连 GUI 管道（40 次 × 500ms）→ 失败 `return 2`（回退单进程窗口）→ 成功则 `Terminal::start()`（High 下起 High shell）→ 双向转发帧；GUI 断开即退出

### 步骤 5：main 接入（`Terminal term;` 之前）

```cpp
const QString hostPipe = p.value("pty-host");
if (!hostPipe.isEmpty()) return runPtyHost(...);

const QString connectPipe = p.value("pty-connect");
if (connectPipe.isEmpty() && curProcessIL() >= SECURITY_MANDATORY_HIGH_RID) {
    pipe = "donsole-host-" + random;
    childArgs = { "--pty-connect", pipe } + 原始参数;
    if (launchUnelevated(exePath, childArgs)) {
        int rc = runPtyHost(...);
        if (rc != 2) return rc;      // 2 = GUI 没连上 → 回退
    }
}
// Terminal term; 之后：
if (!connectPipe.isEmpty()) term.setRemotePipe(connectPipe);
```

选项：`--pty-host`、`--pty-connect`。

### 步骤 6：降权 GUI 的 Chromium 开关（用 argv 判断，不用 `QCoreApplication::arguments()`）

```cpp
bool deElevatedGui = false;
for (int i = 1; i < argc; ++i) if (qstrcmp(argv[i], "--pty-connect") == 0) deElevatedGui = true;
if (deElevatedGui) {
    qputenv("QTWEBENGINE_DISABLE_SANDBOX", "1");
    qputenv("QTWEBENGINE_CHROMIUM_FLAGS", "--no-sandbox --allow-file-access-from-files --enable-unsafe-swiftshader");
}
```

## 构建 / 部署命令

```powershell
cd C:\Users\mark\Documents\deepseek-harness\default-workspace\donsole-up
$env:PSExecutionPolicyPreference='Bypass'
.\build.ps1 -QtDir 'C:\Users\mark\Documents\deepseek-harness\default-workspace\.tool\Qt\6.9.3\msvc2022_64' -Dist
# 部署到独立目录，别覆盖稳定版
tar.exe -a -c -f donsole-1.2.0-windows-x64-vN.zip -C dist .
tar.exe -x -f donsole-1.2.0-windows-x64-vN.zip -C C:\donsole2
```

编译错误看 `donsole-up\build\logs\compile.log`（只 grep `error`）。

## 环境要点

- Qt：`.tool\Qt\6.9.3\msvc2022_64`；MSVC 2022；`build.ps1` 会自动找
- **Agents 默认在 Low 沙箱**：写工作区/编译需 `danger-full-access`（会弹审批）；本会话策略已是 danger-full-access
- 工作区目录现在是 **Medium 标签**：从里面直接运行的 exe 会是 Medium；测试 High 行为要"以管理员身份"启动
- 日志：`AttachConsole(ATTACH_PARENT_PROCESS)` 让 cmd/PowerShell 里能直接看到 stderr；`DONLOG` 另写 `<exe目录>\donsole-debug.log` 并逐行 flush（stdio 缓冲在崩溃时会丢）
- 运行测试目录请用 `C:\donsole`（稳定）与 `C:\donsole2`（分裂实验），不要用工作区内的解压目录
