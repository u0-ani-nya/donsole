# 多标签 / 分屏：Konsole 源码研究 + donsole 落地方案

> 目标（用户要求）：**标签页和左右分屏不切分 Live2D 和背景**，只切分 UI（标签题头、分割框）
> 和 console（各自的 TTY）。窗口始终是「一个背景 + 一个立绘 + N 个终端区域」。

## 一、Konsole 是怎么做的（源码事实）

Konsole 的视图层次是「窗口 → 标签容器 → 分屏树 → 终端控件」，每个终端控件 pty 一对一：

```
MainWindow / ViewManager          一个窗口，管理标签与视图属性（ViewProperties）
└─ TabbedViewContainer : QTabWidget     ← src/widgets/ViewContainer.h
   ├─ tab0 → ViewSplitter : QSplitter   ← src/widgets/ViewSplitter.h（递归树）
   │         ├─ TerminalDisplay（叶子，1 个 Session/pty）
   │         └─ ViewSplitter（子分屏，同一 tab 内继续切）
   └─ tab1 → ViewSplitter ...
```

要点（都是从源码头文件读到的接口与语义）：

| Konsole 组件 | 职责 / 关键接口 |
|---|---|
| `TabbedViewContainer`（QTabWidget 子类） | `addView(TerminalDisplay*)`、`addSplitter(ViewSplitter*, index)`、`splitView(TerminalDisplay*, Qt::Orientation)`、`activeViewSplitter()`、`currentTabViewCount()`、`activateNextView/PreviousView/LastView()`、`renameTab()`、`moveTabLeft/Right()`、`tabDoubleClicked()`、上下文菜单；标签上还能显示活动色/图标/通知/进度/只读标记 |
| `ViewSplitter`（QSplitter 子类） | **递归**：子项既可以是 `TerminalDisplay`，也可以是子 `ViewSplitter`；`addTerminalDisplay(display, orientation, AddBehavior::AddBefore/AddAfter)` —— 插到**当前获得焦点的那个 splitter**，若方向与所在 splitter 相同就直接加，否则**新建一个子 splitter 再嵌套**；`activeSplitter()`、`activeTerminalDisplay()`、`focusUp/Down/Left/Right()`、`focusNext/Prev()`、`toggleMaximizeCurrentTerminal()`、`clearMaximized()`、`adjustActiveTerminalDisplaySize(%)`、`getChildWidgetsLayout()`（保存/恢复布局字符串）、`id()` |
| `ViewSplitterHandle`（QSplitterHandle 子类） | 拖拽改比例；鼠标按下/释放/移动/双击；双击用来在「最大化当前终端」与「恢复」之间切换（源码里有个计数器处理第一次双击丢事件的问题） |
| `TerminalDisplay` | 真正画字、处理键盘/鼠标/选区/滚动；由一个 `SessionController` 绑定到 `Session`（pty） |
| `DetachableTabBar`（QTabBar 子类） | 标签拖出成新窗口、重命名 |
| `TerminalHeaderBar` | 较新版本给**每个分屏**加了一条标题栏（标题 + 关闭 + 右键菜单），分屏后每个 pane 上方都有 |

**关键结论**：Konsole 能直接用 `QTabWidget` / `QSplitter`，是因为每个 `TerminalDisplay`
都是自己用 QPainter 画字的独立 QWidget。donsole 恰好相反——文字是**一个 WebEngine 页面**
画的，这个前提决定了我们不能照搬它的控件层次。

## 二、donsole 的约束

1. 立绘 + 背景 + 终端文字都在**同一个 Chromium 页面**里（这正是闪屏问题的解法：
   窗口里只有一个不透明表面）。
2. 每个 QWebEngineView 都会拉起自己的渲染进程，而大肥鱼贴图解压后 ~150 MB（降采样后）/
   792 MB（现在）。**一个 pane 一个 QWebEngineView 是不可接受的**。
3. 如果用 `QTabWidget` / `QSplitter` 包多个 Qt 控件叠在页面上，等于把刚删掉的
   「叠加控件 + 透明表面」问题请回来。

所以 donsole 的路线是：**Qt 只做窗口、输入和 PTY；页面做全部绘制（背景、立绘、每个 pane 的
文字、标签条、分屏框）；布局数据由 C++ 单一来源推给页面**。

## 三、donsole 目标架构

```
DonsoleWindow（QWidget，就是现在的 TermView）
├─ QWebEngineView（一整个窗口，不透明页面）
│   页面绘制顺序： #wall 壁纸 → #tint 染色 → #c Live2D → #panes 各终端文字 → #chrome 标签/分屏框
└─ 输入：键盘 → 当前 pane 的 Terminal；鼠标 → 命中测试（标签条 / 分屏手柄 / pane）

PaneManager（C++，纯数据）
├─ tabs: QVector<Tab>           每个 Tab = 一棵分屏树 + 标题
├─ Tab.tree: 节点 = Leaf{paneId} | Split{orientation, ratio, childA, childB}
└─ 布局计算：给定窗口矩形和标签条高度 → 每个 pane 的 QRect + 分隔条 QRect
```

### 3.1 数据模型

```cpp
struct Pane {                       // 一个 pty + 一块矩形
    int id;                         // 稳定 id，API 与页面都用它
    Terminal *term;                 // 现有 Terminal（pty + Screen）
    QString title;                  // 标题（shell 标题 / 用户重命名）
    QRect rect;                     // 由布局计算得出（页面坐标系，左上角=客户区）
    bool active;
    float splitRatio;               // 当前 pane 自己作为子节点时的比例（可选）
};

struct Node {                       // 分屏树
    enum Kind { Leaf, Split } kind;
    int paneId = -1;                // Leaf
    Qt::Orientation orientation;    // Split
    qreal ratio = 0.5;              // Split：第一个孩子占比
    Node *a = nullptr, *b = nullptr;
};

struct Tab { QString title; Node *root; int activePaneId; };
```

### 3.2 页面协议（一次推送整屏）

C++ 每次布局/内容变化推：

```js
window.donsole.setScene({
  chrome: { tabBar: 34, tabBarVisible: true, activeTab: 0 },
  tabs: [{ title: 'donsole', activity: false, modified: false }],
  panes: [
    { id: 1, rect: [0, 34, 800, 666], active: true,
      term: { rows, cols, cw, ch, font, size, fg, weight, shadow, shadowStrength,
              lines, colors, cur, sel, pre } },
    { id: 2, rect: [804, 34, 796, 666], active: false, term: {...} }
  ],
  separators: [ { rect: [800, 34, 4, 666], orientation: 'v' } ]
});
```

页面实现要点：
- 一个 `#panes` 画布，对每个 pane 做 `ctx.save(); ctx.beginPath(); ctx.rect(...); ctx.clip();`
  然后按现有逻辑画该 pane 的文字/选区/光标/输入法文字，最后 `restore()`；
- `#chrome` 画标签条（标题、活动标签高亮、关闭按钮、新建按钮）和分屏手柄（细分隔条 + hover 高亮）；
  全在页面里画，Qt 不出任何控件；
- 空闲时按 **内容 hash 去重**（沿用现有 `lastTermJson_` 的做法），不变化不重推、不重画，
  这是之前解决闪屏时验证过的节奏。

### 3.3 输入路由（Qt 侧）

| 事件 | 处理 |
|---|---|
| 键盘 | 送给 `Tab.activePane.term`；快捷键先被窗口拦截：`Ctrl+Shift+T` 新标签、`Ctrl+Shift+W` 关标签、`Ctrl+Shift+O` 左右分屏、`Ctrl+Shift+E` 上下分屏、`Ctrl+Shift+方向键` 焦点移动、`Ctrl+Shift+F` 最大化当前 pane（对应 Konsole 的 `toggleMaximizeCurrentTerminal`） |
| 鼠标按下 | 命中测试顺序：标签条 → 分割条 → pane；点标签=切标签，点关闭=关标签，拖分割条=改 ratio（拖动时按 16ms 节流重算布局并推 scene），点 pane=设为活动 pane |
| 鼠标移动 | 现有「视线跟随」保留（全局）；pane 内的选区按 pane 的 rect 反算单元格 |
| 滚轮 | 该 pane 的滚动（后续做 scrollback 时用） |
| 输入法 | 组合文字仍走 `termPayload.pre`，但只推给活动 pane（每个 pane 一个 pre 字段也可以，先做活动 pane） |

### 3.4 PTY 与分裂模式（管理员 High host + Medium GUI）

- 普通启动：每个 pane 一个 `Terminal`（各自 ConPTY），互不影响；
- 管理员分裂模式：pty 由 High host 创建，**协议要带 pane id**：
  ```
  type(1) | paneId(u8) | len(u32 LE) | payload
  ```
  新增控制帧：`'C'` 新建 pty（payload=shell 参数）、`'K'` 关闭 pty、`'R'` 已存在
  （resize 帧带 paneId）。GUI 侧 `PaneById` 路由到各自 `Terminal`；
- host 退出/断开时，GUI 关掉所有 pane 并显示提示（沿用现有 Job Object 保证子进程回收）。

### 3.5 API 扩展（给 `donsole run/look/type` 用）

```json
{"op":"panes"}                         → {"op":"panes","active":1,"panes":[{"id":1,"title":"...","active":true,"rect":[..]}]}
{"op":"type","pane":2,"data":"ls\n"}   → ack
{"op":"screen","pane":2}               → 该 pane 的屏幕文本
{"op":"split","orientation":"v"}       → 在当前 pane 右/下分屏
{"op":"close-pane","pane":2}
{"op":"tab-new"} / {"op":"tab-close"} / {"op":"tab-select","index":0}
```
不带 `pane` 时默认活动 pane，保持旧客户端兼容。

## 四、分阶段实施

| 阶段 | 内容 | 验收 |
|---|---|---|
| 1 | 把 `TermView` 拆成 `DonsoleWindow`（拥有页面）+ `Pane`（Terminal + rect）；先只支持 1 个 pane，行为与现在完全一致 | 现有功能全过：闪屏不出现、字体/字重/阴影、背景由页面画、模型切换、拖放、IME |
| 2 | 分屏树 + 页面画分隔条 + 鼠标拖拽改比例 + `Ctrl+Shift+O/E` + 焦点移动 + 最大化当前 pane | 左右/上下分屏、拖动比例、焦点切换、光标和选区跟着各自 pane |
| 3 | 标签：标签条绘制、新建/关闭/切换/重命名、活动标签高亮、标题来自 shell 标题 | 标签之间互不影响；标签不重建页面（立绘/背景不闪、不重载） |
| 4 | 分裂模式协议 v2（paneId + 新建/关闭帧）+ API 扩展（`panes`/`pane` 参数） | 管理员模式下多 pane 各自 pty；`donsole run --pane 2` 可用 |

## 五、从 Konsole 值得照搬的细节

- **分屏插入规则**：新分屏优先插到「当前活动的 splitter」；方向相同就并列，方向不同就新建
  子 splitter 嵌套（`ViewSplitter::addTerminalDisplay`）；
- **最大化当前终端**：保留布局比例，只隐藏其他 pane，再按一次恢复（`toggleMaximizeCurrentTerminal`）；
- **焦点导航**：`focusUp/Down/Left/Right` 按几何位置找相邻 pane，`focusNext/Prev` 按创建顺序；
- **布局序列化**：`getChildWidgetsLayout()` 的思路用于以后保存/恢复窗口布局（JSON 即可）；
- **标签活动指示**：非活动标签有输出时高亮（我们的 scene 里已经有 `activity` 字段）；
- **每个 pane 的标题栏**：Konsole 24+ 的 `TerminalHeaderBar`，我们对应在页面里画 pane 顶部细条，
  放标题、关闭按钮、右键菜单入口。

## 六、Konsole 关键算法（源码摘录，可直接照搬到 PaneTree）

源码在本地：`reference/konsole`（`src/widgets/ViewSplitter.cpp`、`src/widgets/ViewContainer.cpp`、
`src/ViewManager.cpp`）。下面是逐条摘出来的逻辑，我们的 `PaneTree` 照这个写即可。

### 7.1 新分屏插到哪（`ViewSplitter::addTerminalDisplay`）

```
splitter = activeSplitter()            // 从焦点控件往上找第一个 splitter
index    = splitter 里活动 pane 的下标（没有就用 count）
if splitter.count < 2:                 // 只有一叶：直接加，方向按请求设置
    insert(index + (after?1:0))
    splitter.orientation = requested
elif requested == splitter.orientation:// 同方向：并列插进同一个 splitter
    insert(index + (after?1:0))
else:                                  // 方向不同：新建子 splitter 包住「旧活动窗格 + 新窗格」
    newSplitter = Split(requested)
    newSplitter.add(after ? old : new)      // 顺序按 AddBefore/AddAfter
    newSplitter.add(after ? new : old)
    parent.replace(oldIndex, newSplitter)   // 占掉旧的槽位
    parent.restoreSizes()                   // 父层比例不变
updateSizes() = 等分
```

### 7.2 关闭一个 pane（`ViewSplitter::childEvent`）

```
移除后 count == 0: splitter 自己 deleteLater
移除后 count == 1:  // 只剩一个孩子 → 折叠，把父层里的自己替换成那个孩子
    parent.replaceWidget(parent.indexOf(this), this.widget(0))
    parent.restoreSizes()
    焦点给这个孩子
```
这两个分支是分屏「不留下空壳」的关键，我们操作 PaneTree 时同样处理：叶子上移、节点合并。

### 7.3 拖动分割条（`adjustActiveTerminalDisplaySize(percent)`）

```
sizes = parent.sizes()
old = sizes[activeIndex]
new = old * (1 + percent/100)
delta = (count == 1) ? 0 : (new - old) / (count - 1) * -1   // 其余窗格均摊
sizes[others] += delta；sizes[activeIndex] = new
parent.setSizes(sizes)
```
我们的布局是「二叉树 + ratio」，等价实现：拖动手柄时改该节点 `ratio`，兄弟节点自动补足。

### 7.4 方向键换焦点（`handleFocusDirection`）—— 几何命中，不用树结构

```
handleWidth = 手柄宽 + 3
start = 活动窗格左上角（映射到顶层层级）
向方向走一格：
  x = 右 ? start.x + w + hw : 左 ? start.x - hw : start.x + hw
  y = 下 ? start.y + h + hw : 上 ? start.y - hw : start.y + hw
child = topSplitter.childAt(新点)      // 命中谁就聚焦谁；命中手柄则取手柄另一侧的第一个窗格
```
不依赖方向键对应的树关系，随便怎么嵌套都对。

### 7.5 按顺序循环换焦点（`focusNext/focusPrev`）

```
terminals = topSplitter.findChildren<TerminalDisplay>()   // 创建顺序
target = (index + dir + n) % n
```

### 7.6 最大化当前窗格（`toggleMaximizeCurrentTerminal`）

```
每次切换只改可见性，不动布局比例：
maximize: hideRecurse(当前窗格) —— 递归隐藏其他叶子；整个子树都隐藏的 splitter 也隐藏
restore : 全部 setVisible(true)
（可选“缩放式最大化”：按 顶层尺寸/当前窗格尺寸 的比例放大字号，用 0.97 系数收一点）
```
对我们就是在 scene 里把其他 pane 的 `rect` 置空/隐藏，`ratio` 一律不改，退出最大化时原样恢复。

### 7.7 标签（`TabbedViewContainer`）

- 一个窗口一个 `QTabWidget`，**每个 tab 的 page 就是一棵 ViewSplitter 树**（不是每个 pane 一个 tab）；
- `splitView(TerminalDisplay *view, Qt::Orientation)`：在当前 tab 的树里分屏；
- 标签标题跟随活动窗格的会话标题，非活动标签有输出时显示活动色/图标（我们 scene 里的 `activity` 字段）；
- `activateNextView/PreviousView/LastView`、`moveTabLeft/Right`、双击重命名、拖出成新窗口。

## 七、本地源码位置与查阅方式

```
reference/konsole/                      # 23 MB / 663 文件
├── src/widgets/ViewSplitter.cpp        # 分屏树（上面的 7.1–7.6 全在这里）
├── src/widgets/ViewContainer.cpp       # 标签容器 + splitView()
├── src/widgets/DetachableTabBar.cpp    # 标签拖出 / 重命名
├── src/widgets/TerminalHeaderBar.cpp   # 每个分屏的标题条
├── src/session/SessionController.h     # 视图 ↔ Session（pty）绑定
└── src/ViewManager.cpp                 # 快捷键 action 集合（split-view / next-tab / …）
```

> 注：Konsole 的默认快捷键不硬编码在源码里（在 KDE 的 key scheme 配置里）。donsole 按常见习惯自选，
> 见 3.3 的快捷键表。

## 八、风险与对策

| 风险 | 对策 |
|---|---|
| pane 多时文字推送量 ×N | 每个 pane 独立 hash 去重；只有内容变化的 pane 才重画；页面按 pane clip 局部重绘 |
| 输入法（IME）与活动 pane 绑定 | IME 始终作用于活动 pane；切换 pane 时把 preedit 清掉并重发 |
| 分裂模式改动面大（协议加 paneId） | 协议版本号一起升，host/GUI 同版本才通信；旧单 pane 路径保留为 paneId=0 |
| 拖动分割条引起频繁重排 | 拖动期间 16ms 节流 + 只推 scene（不重载页面/模型），沿用现有 `setLayout` 的轻量做法 |
| 立绘/背景被切分（用户明确禁止） | 页面里 `#wall`/`#tint`/`#c` 始终铺满窗口，只有 `#panes` 的内容按 pane 矩形裁剪 |

## 九、第一版实现状态（2026-12-03）

已落地（普通启动，非管理员分裂模式）：

| 能力 | 状态 |
|---|---|
| 每个窗格一个独立 Terminal/PTY（= 一个 session） | ✅ |
| 左右分屏 / 上下分屏（可嵌套，第一版只做二元树） | ✅ 快捷键 / 右键菜单 / API |
| 拖动分割条改比例 | ✅（按下分割条拖动，10%–90% 夹取） |
| 多标签：新建 / 切换 / 关闭 / 点 × / 点 + | ✅ |
| 标签标题：API `session.name` 命名；未命名时取 shell 标题（`powershell.exe` 之类显示成 `donsole`） | ✅ 标题挂在**标签**上，不跟分屏的活动窗格跑 |
| 标签显示 `[状态] Donsole-<对话标题>`：绿点=空闲 / 黄点+旋转字形=忙碌 / 红圈=未连接 | ✅ 标签条由页面画，状态色跟着 API 的 `session.state` |
| 窗口标题规则：多标签时只写 `Donsole`；关到只剩一个标签时，自动提升该标签标题为窗口标题 | ✅ |
| 标签栏只在多标签时出现，单标签隐藏 | ✅ |
| 工具栏：新建标签页 / 拆分视图▾ / 复制 / 粘贴 / 设置（页面画按钮，C++ 命中测试） | ✅ |
| 拆分视图菜单：左右 / 上下 / 自动 / 与后一个标签页一组（左右·上下·自动） | ✅ |
| 关闭确认：关窗提示“此窗口中有 N 个打开的终端”，可选 关闭窗口 / 关闭当前标签页 / 取消；关标签/窗格也确认 | ✅ |
| 每个分屏窗格带标题条（Konsole 的 TerminalHeaderBar）：↗ 移到新标签页 / □ 最大化 / × 关闭，点标题条选中窗格 | ✅ |
| 取消分组：当前窗格从分屏里摘出来单独成标签页；`{"op":"ungroup"}` | ✅ |
| 坐标换算：Qt 逻辑像素与页面 CSS 像素 1:1，用页面 `innerWidth` 反推比例（正常 1.0），避免把 console 缩小 | ✅ |
| 背景 + Live2D 整窗不切分 | ✅ 只有终端内容按窗格裁剪 |
| 活动窗格高亮、焦点顺序切换 | ✅（`Ctrl+Shift+←/→/↑/↓`，按创建顺序循环） |
| API：`panes` / `split` / `tab-new` / `tab-close` / `tab-next` | ✅ |
| 页面协议：`window.donsole.setScene(scene)`；布局矩形全部由 C++ 计算 | ✅ |

还没做（下一版）：

- **管理员分裂模式下的多窗格**：pty 在 High host 里，需要协议加 `paneId`（第 3.4 节）；
  现在管理员启动时新建/分屏会提示“暂未支持”，仍是单窗格。
- 最大化当前窗格（Konsole 的 `toggleMaximizeCurrentTerminal`）；
- 方向键按几何找相邻窗格（现在按创建顺序循环）；
- 标签拖出成新窗口、标签重命名对话框、标签活动指示（有输出未读）；
- 每个窗格自己的标题条（TerminalHeaderBar 等价物）、滚动条 / scrollback；
- 关闭最后一个窗格 = 关闭窗口（目前保留至少一个）。

测试方式：

```
# 快捷键：Ctrl+Shift+T 新标签 / W 关窗格 / O 左右分屏 / E 上下分屏 / 方向键换焦点
# API：
{"op":"split","orientation":"v"}   # 左右分屏（"h" = 上下）
{"op":"tab-new"} / {"op":"tab-close"} / {"op":"tab-next"}
{"op":"panes"}                     # 列出标签与窗格矩形
{"op":"session","name":"主会话 1"}  # 给当前标签命名
```

