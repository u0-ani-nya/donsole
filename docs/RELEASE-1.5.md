# donsole 1.5 — 发行说明

1.5 是一次功能版：多标签、分屏、工具栏、每窗格标题条，管理员高权限模式下也能多窗格。
完整改动见仓库根目录 `CHANGELOG.md`。

## 包内容

* `donsole-t.exe` — 主程序（GUI）
* `assets/` — Live2D 模型与页面（`assets/web/`）
* `resources/`、`translations/`、`plugins/` — Qt 运行所需
* `*.dll` — Qt 6.9.3 / WebEngine 运行库

## 运行

直接双击 `donsole-t.exe`。首次启动会在程序旁生成设置文件与日志。

* 多标签：`Ctrl+Shift+T` 新建、`Ctrl+Shift+W` 关闭、`Ctrl+Shift+Tab` 切换
* 分屏：`Ctrl+Shift+O` 左右、`Ctrl+Shift+E` 上下、`Ctrl+Shift+F` 最大化当前窗格
* 焦点：`Ctrl+Shift+←/→/↑/↓`
* 工具栏：新建标签页 / 拆分视图▾ / 复制 / 粘贴 / 设置
* 每个分屏窗格右上角：`↗` 移到新标签页、`□` 最大化、`×` 关闭

## 管理员模式

以管理员身份运行时，程序会把「高权限 pty host」和「降权 GUI」拆成两个进程：

* host 负责创建 shell（高权限，拖文件进窗口能直接拿到真实路径）；
* GUI 负责窗口与渲染（中等权限，能正常拖放）。

1.5 起管道协议按 `paneId` 路由，**管理员模式下同样可以分屏/多标签**，每个窗格的 shell 都由 host 创建。

## 已知限制

* 多显示器不同缩放比例时，窗口跨屏后 UI 尺寸要等一次重排（调整窗口大小即可）。
* 标签拖出成新窗口、标签重命名对话框、每窗格滚动条（scrollback）尚未实现。
* Linux 版请在同一份源码上用 `./build.sh` 自行构建（Qt 6 WebEngine）。

## 校验

发行包内提供 `sha256sum.txt`。
