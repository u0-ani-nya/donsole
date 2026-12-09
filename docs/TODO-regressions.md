# 待办：选区双层 + 失焦闪屏（回归修复）

> 背景：为修复管理员拖放，源码一度回退到提交基线（`bb2fd7c`），把之前修好的
> "选区双层"和"失焦闪屏"一起带回来了。下面是**精确的三处修改**，照抄即可。
>
> **状态：已全部修完并通过自测（2026-12-02，见文末「完成情况」）。**

## 1. 删掉覆盖层的 100ms 定时重绘（闪屏主因）

`TermView` 构造函数/`startWebL2d` 附近有：

```cpp
if (!overlayTimer_) {
    overlayTimer_ = new QTimer(this);
    overlayTimer_->setInterval(100);
    QObject::connect(overlayTimer_, &QTimer::timeout, this, [this] {
        if (overlay_) overlay_->update();
    });
    overlayTimer_->start();
}
```

**整段删除**（连同成员 `QTimer *overlayTimer_ = nullptr;`）。
原因：半透明 Qt 控件压在 Chromium 表面上每 100ms 重绘，焦点切换时最容易闪。

## 2. 覆盖层不再画选区（消除"两层高亮"）

`drawSelectionLayer(QPainter &p)` 里把 `if (hasSel_) { ... }` 整段删掉，只保留
输入法组合文字与光标。选区高亮由页面 canvas 绘制（`app.js` 里已有），
否则会出现"一层在立绘上、一层在立绘下"。

```cpp
void drawSelectionLayer(QPainter &p)
{
    if (!term) return;
    const Screen &s = term->parser.screen;
    // 选区高亮由页面 canvas 绘制（唯一来源）
    if (preedit_.isEmpty()) return;
    p.setFont(termFont);
    p.setPen(QColor(255, 255, 255, 235));
    const QRectF cur(s.cc * cw_, s.cr * ch_, cw_, ch_);
    p.drawText(cur, Qt::AlignVCenter | Qt::AlignLeft, preedit_);
    p.fillRect(QRectF(cur.left(), cur.bottom() - 1, preedit_.size() * cw_, 1),
               QColor(140, 190, 255, 200));
}
```

## 3. web 模式下终端更新不重绘整窗

```cpp
connect(term, &Terminal::updated, this, [this] {
    if (!pendingKeys_.isEmpty() && term->outSeq() > 0) { ... }
    if (!webMode_) update();     // ← 加这个守卫
});
```

## 4. 拖动选区时通知页面刷新

`mouseMoveEvent` 里：

```cpp
if (c != selEnd_) { selEnd_ = c; termDirty_ = true; update(); }
```

## 5. L2D 状态同步（`session` API → L2D）

`ApiServer` 的 `op == "session"` 分支里，在 `reply(...)` 之前加：

```cpp
QString l2d = view_->sessionState();
if (l2d != "idle" && l2d != "working" && l2d != "thinking" && l2d != "done")
    l2d = "idle";
view_->setL2dState(l2d);   // 原样传：idle=眼神跟随 / working=查阅 / thinking=深度思考 / done=脸红求夸
```

并在 reply 里回显 `{"l2d": l2d}`。

> 注意：**不要**把 working 映射成 thinking——页面里这是两个不同动作。

## 验收

1. 拖选时只有**一层**高亮（在立绘之上）；
2. 点别的窗口再点回来，立绘不闪；
3. `{"op":"session","state":"working"}` → 立绘进入"查阅书籍"动作且**不跟随鼠标**；
   `thinking` → 脸红+眼神扫底部；`done` → 脸红+眼神重新追焦鼠标；
4. `idle` → 眼神跟随鼠标。

---

## 完成情况（2026-12-02）

五处改动全部落到 `src/main.cpp`，另外补了三个连带 bug：

| 项 | 结果 |
|---|---|
| 1. 删 100ms 定时重绘 | `overlayTimer_` 成员与整段 `QTimer` 初始化已删除（全文件无残留引用） |
| 2. 覆盖层不再画选区 | 覆盖层（`PaintOverlay`）后来**整体删掉了**：选区、光标、输入法文字全部由页面画布绘制（`termPayload` 的 `sel`/`cur`/`pre`），Qt 侧在 web 模式下不再绘制任何东西 |
| 3. web 模式不重绘整窗 | `connect(term, &Terminal::updated, ...)` 里是 `if (!webMode_) update();` |
| 4. 拖动选区通知页面 | `mouseMoveEvent` 里 `selEnd_` 变化时置 `termDirty_`（40ms 后 `pushTerm`） |
| 5. session → L2D | 状态名**原样透传**（working 不再折成 thinking），未知状态回落 `idle`，reply 里回显 `l2d` |

连带修掉的问题：

* **编译不过**：上一轮改 `drawSelectionLayer` 时只删了函数头，原函数尾部（`if (!hasSel_)`
  之后的 preedit / 光标两段 + 收尾大括号）还留在 `startL2d()` 后面，是**语法错误**。
  这段残留已删除——它也是"源码编译不出来"的直接原因。
* **单击取消选中后页面高亮不消失**：`mouseReleaseEvent` 里 `hasSel_=false` 后没有再
  `termDirty_`，页面收不到"没有选区"，旧高亮会一直留着。已补 `termDirty_ = true`。
* **`l2d/state` 文件会把 API 设的状态每 120ms 盖回 idle**：`pollWebState()` 原来拿文件
  内容和 `webState_` 比较，两者不同就覆盖。现在只在 state 文件**真的被重写过**
  （`lastModified` 变化）时才应用，`donsole l2d <状态>` 仍然有效，但不会再和
  `{"op":"session"}` 打架。
* **可移植性**：`remote_` / `rx_` 两个分裂模式成员原来被关在 `#ifdef Q_OS_WIN` 里，
  而 `sendFrame()` 无条件使用它们 → Linux/macOS 编不过。已移出 `#ifdef`。
* 注意：**没有**给分裂逻辑加任何绕过开关。管理员启动时 `High pty host + Medium GUI`
  的分裂是为了让 Medium 的 GUI 能接资源管理器拖放（拖文件转路径），必须保持原样。

### 自测

```powershell
# 需要完整权限（受限沙箱里 QtWebEngine 的 Chromium 会 STATUS_BREAKPOINT 直接退出）
.\build.ps1 -QtDir <Qt6 msvc2022_64>
powershell -ExecutionPolicy Bypass -File tools\check-regressions.ps1
```

`tools\check-regressions.ps1` 用命名管道直连 API，实际检查：

1. `session` 的 working/thinking/done/idle 四种状态 → 回复里的 `l2d` 与页面
   `window.donsole.debug().mode` **都等于原状态名**（working 不再变成 thinking）；
2. 未知状态 → `idle`；
3. 旧 `l2d/state`（内容是 idle）不再覆盖 API 设的 working；
4. 重写 `l2d/state` 为 thinking 后仍然生效；
5. `--select 2,3,6,30 --snapshot` 的快照里没有 Qt 画的蓝色选区带（蓝色像素 0.06%）。

四个状态的立绘实拍：`build/shots/l2d-states-4up.png`（idle / working / thinking / done，
done 是脸红+手放胸前）。失焦闪屏属肉眼观察项：100ms 重绘已删、web 模式下终端更新也不再
`update()` 整个窗口，代码层面已无周期性重绘来源。

