---
name: donsole
description: 你在用户终端里的“并排工位”。需要把过程/结果展示给用户看、需要执行高权限或破坏性操作、或任务较长需要用户中途拍板时，默认用它。
whenToUse: 用户提到“控制台 / 共享终端 / 一起用 / 你在我终端里跑 / 盯着进度”；有内容要展示给用户；要跑 sudo、装包、改系统配置、删数据这类高权限命令；或任务多步骤、超过一分钟。
---

# Donsole：和用户共用同一个终端

> 版本 1.5-fix：多了多标签与分屏。**每个标签 / 每个分屏窗格都是一个独立 session**，
> 标题显示 `[状态] Donsole-<对话标题>`。下面的命令默认作用于主窗格；要指定窗格，
> socket 请求里加 `"pane": N`（`{"op":"panes"}` 可以列出所有标签与窗格）。

`donsole` 把两样东西放进同一个项目：**一个两人共用的终端会话**（`donsole` 进窗口 /
`donsole shell` 进文本）和**一份共享状态**（进度、任务、日志、消息，存在 `.donsole/`）。

他在终端里跑起来之后：

- 他敲命令 → 你从 `donsole look` 看得到，从 `read` 收到他用 `:` 说的话。
- 你敲命令 → `donsole run '<cmd>'` 直接进他的终端，**他看得见**，你拿到输出和退出码。
- 你提问 → 终端里弹出问题，他按数字或 `:answer` 回答。
- 你留言 → `donsole tell`，消息出现在他提示符上方。

## 什么时候用（默认策略）

**只要命中下面任意一条，默认就用 donsole，不用等他开口：**

1. **有东西要给他看** —— 命令输出、diff、文件内容、生成结果、错误现场、进度。
   与其把大段内容贴进对话，不如在终端里跑给他看，你再补一句结论。
2. **高权限 / 破坏性 / 会影响他机器** —— `sudo`、装包、改系统或服务配置、删数据、
   动 `$HOME`、碰凭证/密钥、改网络或磁盘。这类**必须**走 donsole：
   在他的终端里执行、他看得见、要确认就 `ask`。不要在后台偷偷跑完再告诉他。
3. **多步骤长任务** —— 预计超过 1 分钟，或步骤 ≥3，或他会想知道进展。

他明确说“不用看”才跳过。

其它情况别硬用：改一行代码、答一个问题，直接回答。环境奇怪先跑 `donsole doctor`。

## 三条硬规则

1. **每个里程碑都要让状态往前走**：`task done <id>` + `prog <0-100>`。
   只做不说，他看到的是一块不动的进度条。
2. **阶段切换前先 `read`**：他敲的字不会推给你，只有 `read` / `wait` 会读到。
3. **拿不准就 `ask`**：覆盖文件、删数据、选方案、花长时间之前先问，别猜。

## 在会话里执行

```bash
donsole run 'pytest -q'                  # 在他终端里跑，返回输出 + 退出码（不留下注入痕迹）
donsole run 'sudo apt install -y jq' --timeout 300   # 高权限：他自己看着 sudo 提示
donsole run 'git status' --bg            # 只发出去，不等结果
donsole look -n 40                       # 抓当前屏幕（他看到的画面）
donsole type --cmd 'echo hi\n'           # 直接打字（\n \x7f \e[A 等转义有效）
donsole tell "我先把 R15 跑一遍，两分钟"   # 在他提示符上方出现一行
donsole ask "覆盖 R15-Full.xlsx 吗?" --opt 覆盖 --opt 另存 --wait 120
```

`run` 有两种模式，自动选择：

- **bash 提示符下**：走会话里预置的 `bind -x`（F5），拿得到精确输出和退出码。
- **前台是 ssh/vim/top 之类的程序**（`donsole info` 里 `busy:true`）：直接把这行命令
  “打”进那个程序（和用户手动输入完全一样），再从输出流里收结果。退出码拿不到
  （返回 `code:null`），但 ssh 里的 shell 照样能操作——这正是人和 agent 共用一个
  tty 的意义。

退出码：命令本身的退出码；`2` = 没有会话在跑；`3` = 超时（命令还在跑，他按 Ctrl-C
会返回 130）。命令是前台执行、会占住他的终端：长命令给足 `--timeout`，别连发一堆。

没有会话时 `run` 会直接失败——那就退回普通对话，并请他跑 `donsole`。

## 状态上报（有没有会话都该做）

```bash
donsole init                                  # 每个项目一次（幂等）
donsole phase "拆解需求"
donsole task add "读取 R15 源表格"              # 打印 #1
donsole task start 1
donsole log "开始读取 1,204 行" --level info
donsole task done 1 --note "1,204 行"
donsole prog 25 --msg "读取完成"
donsole prog 100 && donsole log "全部完成" --level ok
```

## 完整 API（全部命令与参数）

### 1. 会话 / 窗口

| 命令 | 说明 |
|---|---|
| `donsole` / `donsole shell` / `donsole sh` | 开会话并进入：有 `donsole-t` 开原生窗口，否则文本终端 |
| `donsole attach` / `at` | 接入已在运行的会话（可多端） |
| `donsole open` | 只在后台起会话，打印 socket 路径 |
| `donsole close` | 关闭会话 |
| `donsole doctor` | 环境检查（qt/python/socket/壁纸） |
| `donsole init` | 初始化 `.donsole/`（幂等） |
| `donsole path` | 打印状态目录 |
| `donsole reset --yes` | 清空状态目录 |
| `donsole version` / `-V` / `--version` | 版本 |

### 2. 执行与屏幕

| 命令 | 说明 |
|---|---|
| `donsole run '<cmd>' [--timeout 秒] [--bg]` | 在会话里执行，返回输出；`--bg` 只发出不等 |
| `donsole type --cmd '文本'` / `-c` | 直接注入按键；支持 `\n \t \r \e \xHH`（如 `\x7f` 退格） |
| `donsole look [-n N]` / `ls` | 抓当前屏幕文本（默认末 60 行） |
| `donsole l2d [状态名]` | 切 Live2D 图层状态；`donsole l2d --list` 看可用状态 |
| `donsole output [--since N] [--raw]` | 读**原始输出流**：seq 之后的全部字节（默认去 ANSI） |
| `donsole stream [--since N] [-t 秒]` | 持续订阅输出流（agent 可以边跑边看） |
| `donsole info` | 会话信息（pid / 尺寸 / 流 seq / uptime） |
| `donsole clear` | 清屏 |
| `donsole exec -- <命令>` | 在**我这边**执行，输出写进共享日志，不占他的终端 |

### 3. 进度 / 任务 / 日志

| 命令 | 说明 |
|---|---|
| `donsole prog <0-100>` / `progress` / `p` | 设进度；`--msg 当前动作`、`--phase 阶段` |
| `donsole phase <名称>` | 设阶段，并自动记一条 STEP 日志 |
| `donsole title <文本>` | 设“当前动作” |
| `donsole task add <标题> [--note 备注]` / `t add` | 加任务，打印 `#id` |
| `donsole task start\|done\|fail\|todo <id> [备注]` | 改状态 |
| `donsole task note <id> <备注>` | 只改备注 |
| `donsole task rm <id>` | 删任务 |
| `donsole task list [--json]` | 列任务 |
| `donsole log <文本> [--level info\|ok\|warn\|error\|step\|out]` / `l` | 共享日志；也接受 `--warn --err --ok --step --out` |
| `donsole tell <文本>` | 给用户留言（不等回答） |

### 4. 双向消息

| 命令 | 说明 |
|---|---|
| `donsole ask <问题> [--opt 选项]... [--wait 秒] [--async] [--id X]` | 提问；默认阻塞等回答，超时退 3 |
| `donsole ask-result <Q编号> [--wait 秒]` | 取异步提问的结果 |
| `donsole answer <Q编号> <回答>` / `ans` | 在别处回答问题 |
| `donsole read [--json]` | 读未读的用户消息（不阻塞，读完清） |
| `donsole wait [--timeout 秒] [--json]` | 阻塞等消息，超时退 3 |
| `donsole say <文本>` | 用户 → agent 消息（我在 TTY 里等价于 `tell`） |

### 5. 看板

| 命令 | 说明 |
|---|---|
| `donsole watch` / `w` | 全屏看板（真终端） |
| `donsole board` / `b` | 一次性快照，可管道 |
| `donsole status [--json]` / `st` | 四行摘要 / 完整状态 |
| `donsole tail [-n 20] [-f]` | 原始日志流 |

### 6. 全局参数与环境

- `--dir <路径>`：指定状态目录（优先级最高）。
- `--who agent|user`：覆盖身份判定；默认按是否 TTY 判断（TTY=user）。
- 环境变量：`DONSOLE_DIR`（状态目录）、`DONSOLE_WHO`（身份）、`DONSOLE_RUN_DIR`（会话执行目录，由会话设置）。
- 状态目录解析：`--dir` → `$DONSOLE_DIR` → 向上找最近的 `.donsole` → `./.donsole`。

### 7. 底层 socket 协议（逐行 JSON，增删改查都在这里）

socket 路径：`/tmp/donsole-<hash>.sock`（0600），hash 存在 `<状态目录>/shell/sockpath`。

**查（read）**

| 请求 | 响应 |
|---|---|
| `{"op":"info"}` | `{"op":"info","rows":R,"cols":C,"pid":P,"seq":S,"busy":B,"uptime":U}`；`busy=true` 表示前台被 ssh/vim 占用 |
| `{"op":"screen","lines":60}` / `{"op":"dump",...}` | `{"op":"screen","text":"..."}` / `{"op":"text",...}` |
| `{"op":"panes"}` | 列出标签与窗格：`{"tabs":[{"title":"…","active":true}],"activeTab":0,"panes":[{"id":1,"rect":[x,y,w,h],"active":true}]}` |
| `{"op":"output","since":N}` | `{"op":"output","seq":S,"data":"..."}`——原始输出流，**不丢字节** |
| `{"op":"ping"}` | `{"op":"pong"}` |

**改 / 输入（update）**

| 请求 | 响应 |
|---|---|
| `{"op":"type","data":"..."}` / `{"op":"send","data":"..."}` | `{"op":"ack"}`（原样写进 pty） |
| `{"op":"resize","rows":40,"cols":120}` | `{"op":"ack"}` |
| `{"op":"clear"}` | `{"op":"ack"}` |
| `{"op":"exec","cmd":"...","timeout":60}` | `{"op":"result","code":N,"output":"..."}`；前台被占时 `mode:"raw"`、`code:null` |

**窗格 / 标签（1.5）**

| 请求 | 响应 |
|---|---|
| `{"op":"split","orientation":"v"}` | 在活动窗格左右分屏（`"h"` / `"top-bottom"` 为上下），返回新的 `panes` |
| `{"op":"ungroup"}` | 把活动窗格从分屏摘出来，单独成一个标签页 |
| `{"op":"tab-new"}` / `{"op":"tab-close"}` / `{"op":"tab-next"}` | 新建 / 关闭 / 切到下一个标签 |
| `{"op":"session","name":"修复 xx"}` | 给**当前标签**命名（标签上显示 `[状态] Donsole-修复 xx`） |
| `{"op":"session","state":"working"}` | 当前标签状态：`idle` / `working` / `thinking` / `done` |
| `{"op":"scroll","off":N}` | 把窗格往回滚 N 行看历史（0 = 回到底部，用户滚轮也是这个） |
| `{"op":"select","r1":0,"c1":0,"r2":2,"c2":40}` | 按**当前可见行列**选中（回看历史时也能选），可带 `"pane"` |
| `{"op":"selected"}` | 取当前选区文本（配合 `select` 用，等于替用户复制一段） |
| 其它请求加 `"pane": N` | 作用到第 N 个窗格（`type`/`send`/`screen`/`dump`/`resize`/`ping`） |

> 用法建议：用户开了多个标签讨论多件事时，**先 `{"op":"panes"}` 看一眼**，再用 `"pane": N`
> 只在他正在看的那个窗格里执行；需要并排对照（例如左边改、右边验证）时用 `split`。

**订阅（stream）**

| 请求 | 响应 |
|---|---|
| `{"op":"subscribe"}` | `{"op":"subscribed","seq":S}`，之后持续推 `{"op":"output","seq":S,"data":"..."}` |
| `{"op":"unsubscribe"}` | `{"op":"unsubscribed"}` |

**删 / 关闭（delete）**

| 请求 | 响应 |
|---|---|
| `{"op":"stop"}` | `{"op":"bye"}`，会话退出 |

**客户端专用**：`attach`（附上后收 `rows` 帧）、`key`、`detach`。

任何 op 内部出错只回 `{"op":"error","message":...}`，不会带走服务端。

### 8. 守护进程子命令（底层，一般不用直接调）

`bin/donsole-d.py serve|attach|exec|dump|type|resize|ping|stop|sockpath --dir <状态目录> [--sock <路径>]`

## 退出码

- `run`：命令的退出码；2 = 无会话；3 = 超时。
- `ask`：0 已回答（stdout=答案），3 超时。
- `wait`：0 有新消息，3 超时。
- 其它：非 0 = 参数/状态错误，stderr 有中文说明。

## 写作与节奏

- 一条日志一件事，一句话，带数字。每个里程碑 1–2 条，别刷屏。
- 进度只增不减；回退就换 `--phase` 说明原因。
- 提问要具体，选项 ≤4 个。
- `run` 的输出他会看到；**不要**把密钥、token、密码打进去——高权限命令让他自己输入。
- 中文输出（跟用户语言一致），命令名保持英文。

## 注意

- `donsole-t` 窗口支持鼠标拖动选中、双击选词、右键菜单、`Ctrl+Shift+C/V/A` 复制粘贴全选，
  走系统剪贴板；文本客户端（无 GUI）没有选区。
- 背景：`donsole-t`（Qt6 原生窗口）用 QPainter 把壁纸画在文字层下面，和 Konsole 同思路，全分辨率；
  三层顺序是 **终端文字 | l2d 图层 | 背景**，l2d 由 `--l2d <目录>`（或 `<状态目录>/l2d`）的 `manifest.json` 驱动，
  用 `donsole l2d <状态名>` 按 agent 状态切换（thinking / idle / done …），详见 `docs/l2d.md`；
  没有编译 donsole-t 时退回文本客户端（真彩色马赛克）。两者共用同一套 socket API。
- 一个会话可以多个窗口/终端接入（`donsole attach`）。
- 远端子机：`ssh 主机 donsole open` 后，用 `ssh 主机 donsole run '...'` / `look` 操作同一台机器。
- 状态目录：`<项目>/.donsole/`，用 `--dir` / `$DONSOLE_DIR` 或最近的 `.donsole` 定位。
- 非 TTY 下你的命令自动是 `who=agent`；用户在终端里是 `who=user`。
- `.donsole/` 是运行时状态，建议加进 `.gitignore`；`donsole reset --yes` 清空。
