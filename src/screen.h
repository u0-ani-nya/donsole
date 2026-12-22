// screen.h —— donsole 的终端屏幕模型
//
// 解析与屏幕状态机交给 libvterm（third_party/libvterm，MIT）：
// 它是一个成熟的 VT100/xterm 实现，SGR 256 色/真彩色、宽字符、备用屏、滚动区、
// 光标保存恢复、鼠标上报等都由它处理，不用自己维护状态机。
//
// 这里只做一层薄适配：把 libvterm 的单元格翻译成 donsole 画图用的 Cell 网格，
// 保持 main.cpp 里原有的 `parser.screen.grid[r][c]` 用法不变。
#pragma once

#include <QtCore>

extern "C" {
#include <vterm.h>
}

// 默认前景色（与 bin/donsole-d.py 的 DEFAULT_FG = (222, 226, 235) 一致）
constexpr quint32 kDefaultFg = 0xFFDEE2EBu;

inline quint32 rgb(quint32 r, quint32 g, quint32 b)
{
    return 0xFF000000u | ((r & 0xFF) << 16) | ((g & 0xFF) << 8) | (b & 0xFF);
}

struct Cell {
    char32_t ch = U' ';
    quint32 fg = 0;   // 0 = 默认色，否则 0xFFRRGGBB（QColor 需要 alpha 位）
    quint32 bg = 0;
    bool bold = false;
};

// 东亚洲宽字符判定：2 = 全角（占两格），1 = 普通
inline int cellWidth(char32_t ch)
{
    if (ch == 0)
        return 1;
    const uint u = uint(ch);
    if (u < 0x1100)
        return 1;
    const bool wide =
        (u >= 0x1100 && u <= 0x115F) ||
        (u >= 0x2E80 && u <= 0x303E) ||
        (u >= 0x3041 && u <= 0x33FF) ||
        (u >= 0x3400 && u <= 0x4DBF) ||
        (u >= 0x4E00 && u <= 0x9FFF) ||
        (u >= 0xA000 && u <= 0xA4CF) ||
        (u >= 0xAC00 && u <= 0xD7A3) ||
        (u >= 0xF900 && u <= 0xFAFF) ||
        (u >= 0xFE10 && u <= 0xFE19) ||
        (u >= 0xFE30 && u <= 0xFE6F) ||
        (u >= 0xFF00 && u <= 0xFF60) ||
        (u >= 0xFFE0 && u <= 0xFFE6) ||
        (u >= 0x1F000 && u <= 0x1FAFF) ||
        (u >= 0x20000 && u <= 0x3FFFD);
    return wide ? 2 : 1;
}

// 256 色表（与 Python 版 _256()/_BASIC 的取色一致）
inline quint32 color256(int n)
{
    static const quint32 basic[16] = {
        rgb(90, 96, 110),   rgb(240, 106, 106), rgb(126, 206, 154), rgb(214, 178, 110),
        rgb(128, 172, 240), rgb(198, 142, 222), rgb(112, 200, 212), rgb(214, 222, 238),
        rgb(240, 240, 240), rgb(255, 128, 128), rgb(150, 240, 180), rgb(240, 210, 140),
        rgb(150, 200, 255), rgb(230, 170, 255), rgb(140, 230, 240), rgb(255, 255, 255),
    };
    if (n < 0)
        n = 0;
    if (n < 16)
        return basic[n];
    if (n < 232) {
        n -= 16;
        const int r = n / 36, g = (n % 36) / 6, b = n % 6;
        auto f = [](int v) -> quint32 { return v == 0 ? 0 : quint32(55 + v * 40); };
        return rgb(f(r), f(g), f(b));
    }
    const quint32 v = quint32(8 + (n - 232) * 10);
    return rgb(v, v, v);
}

// 与 libvterm 同步后供绘制/取用的屏幕快照
class Parser;

class Screen {
public:
    Parser *owner = nullptr;
    int rows = 30;
    int cols = 100;
    QVector<QVector<Cell>> grid;
    int cr = 0;
    int cc = 0;
    bool cursorVisible = true;
    bool altscreen = false;   // 全屏程序（备用屏）用：渲染按列网格
    quint32 fg = 0;

    void resize(int r, int c);   // 转给 Parser（libvterm 才是真身）
    void eraseDisplay(int mode);

    void reset(int r, int c)
    {
        rows = qBound(2, r, 400);
        cols = qBound(10, c, 1000);
        grid.clear();
        grid.reserve(rows);
        for (int i = 0; i < rows; ++i)
            grid.append(QVector<Cell>(cols));
        cr = cc = 0;
    }
};

class Parser {
public:
    explicit Parser(int rows = 30, int cols = 100);
    ~Parser();
    Parser(const Parser &) = delete;
    Parser &operator=(const Parser &) = delete;

    Screen screen;
    QString title;

    // 回滚缓冲：libvterm 每次把一行顶出屏幕就通过 sb_pushline 回调交给我们
    QVector<QVector<Cell>> history;
    int histSize() const { return history.size(); }
    const QVector<Cell> &histLine(int i) const { return history.at(i); }
    static const int kHistMax = 5000;

    // 直接喂原始字节：libvterm 自己处理 UTF-8 与跨块的不完整序列
    void feed(const QByteArray &bytes);
    void feed(const QString &text) { feed(text.toUtf8()); }

    void resize(int rows, int cols);
    void eraseDisplay(int mode);

    // 把 libvterm 的屏幕状态同步到 screen.grid
    void sync();

private:
    VTerm *vt_ = nullptr;
    VTermScreen *vts_ = nullptr;
    VTermState *state_ = nullptr;
    VTermColor defFgV_{}, defBgV_{};   // 供回滚回调判断“默认色”

    static int onSettermprop(VTermProp prop, VTermValue *val, void *user);
    static int onDamage(VTermRect rect, void *user);
    static int onPushLine(int cols, const VTermScreenCell *cells, void *user);
};

inline Parser::Parser(int rows, int cols)
{
    screen.reset(rows, cols);
    screen.owner = this;
    vt_ = vterm_new(rows, cols);
    vterm_set_utf8(vt_, 1);
    state_ = vterm_obtain_state(vt_);
    vts_ = vterm_obtain_screen(vt_);
    // 必须打开备用屏：不开的话 libvterm 的 buffers[BUFIDX_ALTSCREEN] 是空的，
    // whiptail/vim/htop 的 ?1049h 会被静默忽略（内容画进主屏、退出后不恢复，
    // 而且 ALTSCREEN 的 settermprop 回调也不会触发）。
    vterm_screen_enable_altscreen(vts_, 1);
    static const VTermScreenCallbacks kCallbacks = [] {
        VTermScreenCallbacks c{};
        c.settermprop = &Parser::onSettermprop;
        c.sb_pushline = &Parser::onPushLine;
        return c;
    }();
    vterm_screen_set_callbacks(vts_, &kCallbacks, this);
    vterm_screen_reset(vts_, 1);
    sync();
}

inline Parser::~Parser()
{
    if (vt_)
        vterm_free(vt_);
}

inline int Parser::onSettermprop(VTermProp prop, VTermValue *val, void *user)
{
    auto *self = static_cast<Parser *>(user);
    if (prop == VTERM_PROP_TITLE && val->string.str) {
        self->title = QString::fromUtf8(val->string.str, int(val->string.len));
    } else if (prop == VTERM_PROP_CURSORVISIBLE) {
        self->screen.cursorVisible = val->boolean;
    } else if (prop == VTERM_PROP_ALTSCREEN) {
        self->screen.altscreen = val->boolean;
    }
    return 1;
}

inline int Parser::onDamage(VTermRect, void *)
{
    return 1;
}

inline void Parser::feed(const QByteArray &bytes)
{
    if (bytes.isEmpty())
        return;
    vterm_input_write(vt_, bytes.constData(), size_t(bytes.size()));
    vterm_screen_flush_damage(vts_);
    sync();
}

inline void Parser::resize(int rows, int cols)
{
    rows = qBound(2, rows, 400);
    cols = qBound(10, cols, 1000);
    screen.reset(rows, cols);
    vterm_set_size(vt_, rows, cols);
    vterm_screen_flush_damage(vts_);
    sync();
}

inline void Parser::eraseDisplay(int mode)
{
    const QByteArray seq = QStringLiteral("\x1b[%1J").arg(mode).toUtf8();
    vterm_input_write(vt_, seq.constData(), size_t(seq.size()));
    vterm_screen_flush_damage(vts_);
    sync();
}

inline quint32 Parser_colorOf(const VTermColor &c)
{
    if (VTERM_COLOR_IS_RGB(&c))
        return rgb(c.rgb.red, c.rgb.green, c.rgb.blue);
    if (VTERM_COLOR_IS_INDEXED(&c))
        return color256(c.indexed.idx);
    return 0;
}

// libvterm 把“默认前景/背景”存成具体的 RGB 值（通常是黑/白），
// 直接当颜色用会把整屏刷成黑底，把底色和壁纸盖住。与默认色相等的单元格
// 一律当作“未设置”（0），交给窗口的底色/壁纸去画。
inline bool Parser_sameColor(const VTermColor &a, const VTermColor &b)
{
    const uint at = a.type & VTERM_COLOR_TYPE_MASK;
    const uint bt = b.type & VTERM_COLOR_TYPE_MASK;
    if (at != bt)
        return false;
    if (VTERM_COLOR_IS_RGB(&a))
        return a.rgb.red == b.rgb.red && a.rgb.green == b.rgb.green && a.rgb.blue == b.rgb.blue;
    if (VTERM_COLOR_IS_INDEXED(&a))
        return a.indexed.idx == b.indexed.idx;
    return true;
}

inline void Parser::sync()
{
    int vtRows = 0, vtCols = 0;
    vterm_get_size(vt_, &vtRows, &vtCols);
    const int rows = vtRows;
    const int cols = vtCols;
    if (rows != screen.rows || cols != screen.cols || screen.grid.size() != rows)
        screen.reset(rows, cols);

    VTermColor defFg{}, defBg{};
    if (state_)
        vterm_state_get_default_colors(state_, &defFg, &defBg);
    defFgV_ = defFg;
    defBgV_ = defBg;

    for (int r = 0; r < rows; ++r) {
        QVector<Cell> &row = screen.grid[r];
        for (int c = 0; c < cols; ++c) {
            VTermScreenCell vc;
            // libvterm 的宽字符续格是 chars[0] == (uint32_t)-1 且 width 仍是 1；
            // 它的 pen 是默认色，会被当成“黑色背景”，所以必须按续格继承左格。
            if (!vterm_screen_get_cell(vts_, VTermPos{r, c}, &vc)
                || vc.width == 0 || vc.chars[0] == (uint32_t)-1) {
                Cell cont;
                if (c > 0) {
                    cont.fg = row[c - 1].fg;
                    cont.bg = row[c - 1].bg;
                    cont.bold = row[c - 1].bold;
                }
                row[c] = cont;
                continue;
            }
            Cell cell;
            cell.ch = char32_t(vc.chars[0] ? vc.chars[0] : ' ');
            cell.bold = vc.attrs.bold;
            quint32 fg = Parser_sameColor(vc.fg, defFg) ? 0 : Parser_colorOf(vc.fg);
            quint32 bg = Parser_sameColor(vc.bg, defBg) ? 0 : Parser_colorOf(vc.bg);
            if (vc.attrs.reverse) std::swap(fg, bg);
            cell.fg = fg;
            cell.bg = bg;
            row[c] = cell;
        }
    }

    VTermPos pos{};
    if (state_) {
        vterm_state_get_cursorpos(state_, &pos);
        screen.cr = qBound(0, pos.row, rows - 1);
        screen.cc = qBound(0, pos.col, cols - 1);
    }
}

// 一行被顶出屏幕 → 存进回滚缓冲（颜色照旧按“默认色=未设置”处理）
inline int Parser::onPushLine(int cols, const VTermScreenCell *cells, void *user)
{
    auto *self = static_cast<Parser *>(user);
    QVector<Cell> line(cols);
    for (int c = 0; c < cols; ++c) {
        const VTermScreenCell &vc = cells[c];
        if (vc.width == 0 || vc.chars[0] == (uint32_t)-1) {
            if (c > 0) {
                line[c].fg = line[c - 1].fg;
                line[c].bg = line[c - 1].bg;
                line[c].bold = line[c - 1].bold;
            }
            continue;
        }
        Cell cell;
        cell.ch = char32_t(vc.chars[0] ? vc.chars[0] : ' ');
        cell.bold = vc.attrs.bold;
        quint32 fg = Parser_sameColor(vc.fg, self->defFgV_) ? 0 : Parser_colorOf(vc.fg);
        quint32 bg = Parser_sameColor(vc.bg, self->defBgV_) ? 0 : Parser_colorOf(vc.bg);
        if (vc.attrs.reverse)
            std::swap(fg, bg);
        cell.fg = fg;
        cell.bg = bg;
        line[c] = cell;
    }
    self->history.append(line);
    if (self->history.size() > kHistMax)
        self->history.remove(0, self->history.size() - kHistMax);
    return 1;
}

inline void Screen::resize(int r, int c)
{
    if (owner)
        owner->resize(r, c);
    else
        reset(r, c);
}

inline void Screen::eraseDisplay(int mode)
{
    if (owner)
        owner->eraseDisplay(mode);
}
