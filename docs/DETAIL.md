# donsole

用户和 agent 共用一个终端。你在终端里干活，agent 能在**同一个 pty** 里执行命令、
读屏幕、读输出流；你 ssh 到服务器之后，它也能在这个 ssh 会话里打字。

- 人在窗口里敲，agent 在同一个会话里跑——不是两块终端互相粘贴。
- 前台是 `ssh` / `vim` / `top` 时，agent 直接把命令打进去，和手动输入一样。
- agent 跑的命令会显示在你的屏幕上，你随时能看到它在干什么。

## 组成

| 部分 | 文件 | 作用 |
|---|---|---|
| CLI + 守护进程 | `bin/donsole`、`bin/donsole-d.py` | 状态（进度/任务/日志/提问）、pty 会话、Unix socket API |
| 原生窗口（可选） | `src/`（C++/Qt6） | 自带终端模拟器，壁纸全分辨率绘制，支持选中/复制/右键菜单 |
| 技能 | `SKILL.md` | 教 agent 什么时候、怎么用 donsole |

没有编译窗口程序时，`bin/donsole-d.py attach` 提供文本终端（真彩色），功能相同。

## 安装

作为 DSH 插件（注册技能）：

```bash
dsh plugin install <本目录或 npm 包>
```

或者手动装 CLI：

```bash
./install.sh            # 软链到 ~/.dsh/skills/donsole 和 ~/.local/bin/donsole
```

原生窗口（需要 Qt6）：

```bash
./build.sh
./build/donsole-t --dir ~/proj/.donsole
```

## 典型用法

```bash
cd 你的项目
donsole                      # 开窗口 / 进会话
donsole run 'pytest -q'      # agent 在同一个终端里执行
donsole look                 # agent 看屏幕
donsole output --since 0     # agent 读原始输出流
donsole info                 # busy=true 表示前台被 ssh/vim 占着
```

## 限制

- 需要 bash 4.4+ / python3 / jq（Linux、macOS；Windows 用 WSL）。
- 原生窗口在 Linux 已验证；macOS/Windows 的 pty 层（ConPTY）源码在 `src/main.cpp`，需自行编译验证。
- 仓库不附带任何壁纸素材，背景请用 `--wallpaper` 指定自己的图片。
- 一个状态目录对应一个会话。
