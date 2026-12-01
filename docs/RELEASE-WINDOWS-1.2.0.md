# donsole 1.2.0 — Windows 发行包

基于上游 `b125ce2`（1.2.0），VS2022 + Qt 6.9.3 (msvc2022_64) 构建。

## 相对 Linux 版需要补的东西

1. `src/screen.h`：上游仍未提交（`main.cpp` 依然 `#include "screen.h"`）。
   这里用 libvterm（MIT，`third_party/libvterm/`）实现，`Screen::resize/eraseDisplay`
   转发给 `Parser`，`feed(QString)` 重载一个转 UTF-8 的入口。
2. ConPTY 启动修正：`STARTUPINFOEXW` + `PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE`；
   管道句柄不可继承、`bInheritHandles=FALSE`，std 句柄指向 `inRead/outWrite`；
   `lpApplicationName` 要完整路径。
3. shell 回退链：`$DONSOLE_SHELL` > bash > pwsh > powershell > cmd；无 bash 时 `exec` 走 raw 模式。
   （1.2.0 上游去掉了 `--shell`，这里加回来了。）
4. API 走命名管道 `\\.\pipe\donsole-<hash>`；`QLocalServer` 显式 `WorldAccessOption`（默认值在受限环境下建不起来）。
5. GUI 子系统、`/utf-8`、`DONSOLE_MANUAL_MOC`（避开 automoc 的 libuv 子进程）。
6. `assets` 默认在 exe 旁边查找；`assets/web/index.html` 存在时默认开 Live2D。

## 验证

* `tests/win_smoke_test.py`：11/11 通过（info/subscribe/type/ConPTY 执行/output/resize/exec/clear/stop/退出）
* 截图：`docs/windows-1.2.0.png`（背景生效）
* Live2D 本体需在非沙箱环境验证（WebEngine 的 Chromium IPC 用命名管道，沙箱会拒绝）
