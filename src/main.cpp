// donsole-t —— 独立终端窗口（Qt6 / C++，跨 Linux、macOS、Windows）
#include "screen.h"

#include <QtWidgets>
#include <QtNetwork>

#ifdef Q_OS_WIN
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  ifdef Q_OS_MACOS
#    include <util.h>
#  else
#    include <pty.h>
#  endif
#  include <termios.h>
#  include <sys/ioctl.h>
#  include <unistd.h>
#  include <fcntl.h>
#endif

// ============================================================ 平台层：pty
class Pty : public QObject {
    Q_OBJECT
public:
    explicit Pty(QObject *parent = nullptr) : QObject(parent) {}
    ~Pty() override { closePty(); }

    bool start(const QString &program, const QStringList &args, const QString &cwd,
               const QHash<QString, QString> &env, int rows, int cols);
    void write(const QByteArray &data);
    void resize(int rows, int cols);
    qint64 shellPid() const { return pid_; }
    qint64 foregroundPgrp() const;
    bool isOpen() const {
#ifdef Q_OS_WIN
        return pipeIn_ != nullptr;
#else
        return fd_ >= 0;
#endif
    }
    void closePty();

signals:
    void dataReady(const QByteArray &data);
    void exited();

private:
    void readAvailable();
    int fd_ = -1;
    qint64 pid_ = 0;
    QSocketNotifier *notifier_ = nullptr;
#ifdef Q_OS_WIN
    HANDLE pipeIn_ = nullptr, pipeOut_ = nullptr, hpc_ = nullptr;
    PROCESS_INFORMATION pi_{};
    QThread *reader_ = nullptr;
#endif
};

#ifndef Q_OS_WIN

bool Pty::start(const QString &program, const QStringList &args, const QString &cwd,
                const QHash<QString, QString> &env, int rows, int cols)
{
    struct winsize ws{};
    ws.ws_row = rows;
    ws.ws_col = cols;
    int master = -1;
    pid_t pid = forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) return false;
    if (pid == 0) {
        if (!cwd.isEmpty()) { if (chdir(cwd.toLocal8Bit().constData()) != 0) { /* ignore */ } }
        for (auto it = env.constBegin(); it != env.constEnd(); ++it)
            setenv(it.key().toLocal8Bit().constData(), it.value().toLocal8Bit().constData(), 0);
        QByteArray prog = program.toLocal8Bit();
        QList<QByteArray> a;
        a.append(prog);
        for (const QString &s : args) a.append(s.toLocal8Bit());
        QList<char *> argv;
        for (auto &s : a) argv.append(s.data());
        argv.append(nullptr);
        execvp(prog.constData(), argv.data());
        _exit(127);
    }
    fd_ = master;
    pid_ = qint64(pid);
    fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL) | O_NONBLOCK);
    notifier_ = new QSocketNotifier(fd_, QSocketNotifier::Read, this);
    connect(notifier_, &QSocketNotifier::activated, this, &Pty::readAvailable);
    return true;
}

void Pty::readAvailable()
{
    char buf[65536];
    while (true) {
        ssize_t n = ::read(fd_, buf, sizeof(buf));
        if (n > 0) { emit dataReady(QByteArray(buf, int(n))); continue; }
        if (n == 0) { emit exited(); closePty(); }
        break;
    }
}

void Pty::write(const QByteArray &data)
{
    if (fd_ >= 0) { ssize_t n = ::write(fd_, data.constData(), size_t(data.size())); Q_UNUSED(n); }
}

void Pty::resize(int rows, int cols)
{
    if (fd_ < 0) return;
    struct winsize ws{};
    ws.ws_row = rows;
    ws.ws_col = cols;
    ioctl(fd_, TIOCSWINSZ, &ws);
}

qint64 Pty::foregroundPgrp() const
{
#ifdef Q_OS_WIN
    return 0;
#else
    if (fd_ < 0) return 0;
    pid_t fg = tcgetpgrp(fd_);
    return fg > 0 ? qint64(fg) : 0;
#endif
}

void Pty::closePty()
{
    if (notifier_) { notifier_->setEnabled(false); delete notifier_; notifier_ = nullptr; }
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
}

#else  // ---------------- Windows ConPTY ----------------

static DWORD WINAPI readerThread(LPVOID param)
{
    Pty *self = static_cast<Pty *>(param);
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(self->pipeOut_, buf, sizeof(buf), &got, nullptr) && got > 0)
        emit self->dataReady(QByteArray(buf, int(got)));
    emit self->exited();
    return 0;
}

bool Pty::start(const QString &program, const QStringList &args, const QString &cwd,
                const QHash<QString, QString> &env, int rows, int cols)
{
    HANDLE inRead = nullptr, inWrite = nullptr, outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, nullptr, 0)) return false;
    if (!CreatePipe(&outRead, &outWrite, nullptr, 0)) return false;
    COORD size{SHORT(cols), SHORT(rows)};
    if (FAILED(CreatePseudoConsole(size, inRead, outWrite, 0, &hpc_))) return false;
    CloseHandle(inRead);
    CloseHandle(outWrite);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.hStdInput = inWrite;
    si.hStdOutput = outWrite;
    si.hStdError = outWrite;
    si.dwFlags = STARTF_USESTDHANDLES;

    QString cmd = program;
    for (const QString &a : args) cmd += QLatin1Char(' ') + a;
    std::wstring wcmd = cmd.toStdWString();
    if (!CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, FALSE,
                        EXTENDED_STARTUPINFO_PRESENT, nullptr,
                        cwd.isEmpty() ? nullptr : reinterpret_cast<LPCWSTR>(cwd.utf16()),
                        &si, &pi_))
        return false;
    pipeIn_ = inWrite;
    pipeOut_ = outRead;
    reader_ = QThread::create([this] { readerThread(this); });
    reader_->start();
    return true;
}

void Pty::write(const QByteArray &data)
{
    if (pipeIn_) { DWORD n = 0; WriteFile(pipeIn_, data.constData(), DWORD(data.size()), &n, nullptr); }
}

void Pty::resize(int rows, int cols)
{
    if (hpc_) ResizePseudoConsole(hpc_, COORD{SHORT(cols), SHORT(rows)});
}

qint64 Pty::foregroundPgrp() const
{
#ifdef Q_OS_WIN
    return 0;
#else
    if (fd_ < 0) return 0;
    pid_t fg = tcgetpgrp(fd_);
    return fg > 0 ? qint64(fg) : 0;
#endif
}

void Pty::closePty()
{
    if (hpc_) { ClosePseudoConsole(hpc_); hpc_ = nullptr; }
    if (pipeIn_) { CloseHandle(pipeIn_); pipeIn_ = nullptr; }
    if (pipeOut_) { CloseHandle(pipeOut_); pipeOut_ = nullptr; }
}

#endif

// ============================================================ 终端模型
class Terminal : public QObject {
    Q_OBJECT
public:
    Parser parser;
    int rows = 30, cols = 100;
    QString title;

    explicit Terminal(QObject *parent = nullptr) : QObject(parent) {}

    bool start(const QString &stateDir, const QString &shell = QStringLiteral("bash"))
    {
        runDir_ = QDir::tempPath() + QStringLiteral("/donsole-t-") +
                  QString::number(qHash(stateDir), 16);
        QDir().mkpath(runDir_);
        writeRc(stateDir);
        QString rc = runDir_ + QStringLiteral("/bashrc");
        QHash<QString, QString> env;
        env.insert(QStringLiteral("DONSOLE_DIR"), stateDir);
        env.insert(QStringLiteral("DONSOLE_RUN_DIR"), runDir_);
        env.insert(QStringLiteral("DONSOLE_SESSION"), QStringLiteral("1"));
        env.insert(QStringLiteral("TERM"), QStringLiteral("xterm-256color"));
        if (!pty_.start(shell, {QStringLiteral("--rcfile"), rc, QStringLiteral("-i")},
                        QFileInfo(stateDir).absolutePath(), env, rows, cols))
            return false;
        connect(&pty_, &Pty::dataReady, this, &Terminal::onData);
        connect(&pty_, &Pty::exited, this, &Terminal::exited);
        return true;
    }

    void write(const QByteArray &bytes) { pty_.write(bytes); }

    void resizeTo(int r, int c)
    {
        if (r == rows && c == cols) return;
        rows = r; cols = c;
        parser.screen.resize(r, c);
        pty_.resize(r, c);
        emit updated();
    }

    QString screenText() const
    {
        QStringList out;
        const Screen &s = parser.screen;
        for (int r = 0; r < s.rows; ++r) {
            QString line;
            for (int c = 0; c < s.cols; ++c) {
                const char32_t ch = s.grid[r][c].ch;
                line += QString::fromUcs4(&ch, 1);
                if (cellWidth(ch) == 2) ++c;   // 宽字符占两格，跳过续格
            }
            out << line.trimmed();
        }
        while (!out.isEmpty() && out.last().isEmpty()) out.removeLast();
        return out.join(QLatin1Char('\n'));
    }

    QString runDir() const { return runDir_; }
    int outSeq() const { return outSeq_; }
    QString collectOutput(int since) const
    {
        QString out;
        for (const auto &pair : outChunks_)
            if (pair.first > since) out += pair.second;
        return out;
    }
    bool foregroundBusy() const
    {
        const qint64 fg = pty_.foregroundPgrp();
        return fg > 0 && fg != pty_.shellPid();
    }

signals:
    void updated();
    void outputAppended(const QString &data, int seq);
    void exited();
    void titleChanged(const QString &title);

private:
    Pty pty_;
    QString runDir_;
    int outSeq_ = 0;
    QVector<QPair<int, QString>> outChunks_;

    void onData(const QByteArray &data)
    {
        static thread_local QStringDecoder dec(QStringDecoder::Utf8);
        const QString text = dec(data);
        if (!text.isEmpty()) {
            ++outSeq_;
            outChunks_.append({outSeq_, text});
            if (outChunks_.size() > 2000) outChunks_.removeFirst();
            emit outputAppended(text, outSeq_);
        }
        parser.feed(text);
        if (!parser.title.isEmpty() && parser.title != title) {
            title = parser.title;
            emit titleChanged(title);
        }
        emit updated();
    }

    void writeRc(const QString &stateDir)
    {
        QFile f(runDir_ + QStringLiteral("/bashrc"));
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
        QString rc = QStringLiteral(
            "[ -f ~/.bashrc ] && . ~/.bashrc\n"
            "export DONSOLE_DIR=%1\n"
            "export DONSOLE_RUN_DIR=%2\n"
            "export DONSOLE_SESSION=1\n"
            "case \"$PS1\" in *\"[donsole]\"*) ;; *) PS1=\"\\[\\e[2m\\][donsole]\\[\\e[0m\\] $PS1\" ;; esac\n"
            "_ds_kick() {\n"
            "  local f=\"$DONSOLE_RUN_DIR/pending\" out=\"$DONSOLE_RUN_DIR/out\" code=\"$DONSOLE_RUN_DIR/code\"\n"
            "  [ -s \"$f\" ] || return 0\n"
            "  printf '\\n\\033[2m$ %s\\033[0m\\n' \"$(cat \"$f\")\"\n"
            "  ( . \"$f\" ) 2>&1 | tee \"$out\"\n"
            "  printf '%s' \"${PIPESTATUS[0]}\" > \"$code\"\n"
            "  rm -f \"$f\"\n"
            "}\n"
            "bind -x '\"\\e[15~\": _ds_kick' 2>/dev/null\n"
            "printf '\\033[2m  donsole 会话 · agent 也能在这里执行 · 拖动选中 · Ctrl+Shift+C/V 复制粘贴 · 右键菜单\\033[0m\\n'\n"
        ).arg(shellQuote(stateDir), shellQuote(runDir_));
        f.write(rc.toUtf8());
    }

    static QString shellQuote(const QString &s)
    {
        QString q = s;
        q.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
        return QLatin1Char('\'') + q + QLatin1Char('\'');
    }
};

// ============================================================ 视图
class TermView : public QWidget {
    Q_OBJECT
public:
    Terminal *term = nullptr;
    QPixmap wallpaper;
    qreal wallpaperOpacity = 0.45;
    QColor baseColor = QColor(14, 18, 32);
    QFont termFont;

    explicit TermView(Terminal *t, QWidget *parent = nullptr) : QWidget(parent), term(t)
    {
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setCursor(Qt::IBeamCursor);
        termFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        termFont.setPointSizeF(11.5);
        termFont.setStyleHint(QFont::Monospace);
        QFontMetricsF fm(termFont);
        cw_ = qMax(6.0, fm.horizontalAdvance(QLatin1Char('M')));
        ch_ = qMax(10.0, fm.height());
        connect(term, &Terminal::updated, this, qOverload<>(&QWidget::update));
        connect(term, &Terminal::titleChanged, this, [this](const QString &t) { setWindowTitle(t); });
    }

    void setWallpaper(const QString &path)
    {
        if (!wallpaper.load(path)) return;
        update();
    }

    QSize cellSize() const { return QSize(int(cw_), int(ch_)); }

    void setSelection(int r1, int c1, int r2, int c2)
    {
        selStart_ = QPoint(c1, r1);
        selEnd_ = QPoint(c2, r2);
        hasSel_ = true;
        update();
    }

    QString selectedText() const
    {
        if (!hasSel_ || !term) return {};
        QPoint a = selStart_, b = selEnd_;
        if (a.y() > b.y() || (a.y() == b.y() && a.x() > b.x())) std::swap(a, b);
        const Screen &s = term->parser.screen;
        QStringList lines;
        for (int r = qMax(0, a.y()); r <= qMin(s.rows - 1, b.y()); ++r) {
            int from = (r == a.y()) ? a.x() : 0;
            int to = (r == b.y()) ? b.x() : s.cols - 1;
            from = qBound(0, from, s.cols - 1);
            to = qBound(0, to, s.cols - 1);
            if (to < from) continue;
            QString line;
            for (int c = from; c <= to; ++c) {
                const char32_t ch = s.grid[r][c].ch;
                line += QString::fromUcs4(&ch, 1);
                if (cellWidth(ch) == 2) ++c;
            }
            while (line.endsWith(QLatin1Char(' '))) line.chop(1);
            lines << line;
        }
        return lines.join(QLatin1Char('\n'));
    }

    void resizeToCells()
    {
        int c = qMax(20, int(width() / cw_));
        int r = qMax(6, int(height() / ch_));
        term->resizeTo(r, c);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        QRect rect = this->rect();
        p.fillRect(rect, baseColor);

        // —— 与 Konsole 一致：先按 opacity 铺底，再画壁纸（全分辨率 pixmap）
        if (!wallpaper.isNull()) {
            p.setOpacity(wallpaperOpacity);
            p.drawPixmap(QRectF(rect), wallpaper, scaledSource(rect));
            p.setOpacity(1.0);
        }

        if (hasSel_) {
            QPoint a = selStart_, b = selEnd_;
            if (a.y() > b.y() || (a.y() == b.y() && a.x() > b.x())) std::swap(a, b);
            p.fillRect(QRectF(a.x() * cw_, a.y() * ch_, cw_, ch_), QColor(120, 170, 255, 90));
            for (int r = a.y() + 1; r < b.y(); ++r)
                p.fillRect(QRectF(0, r * ch_, width(), ch_), QColor(120, 170, 255, 90));
            if (b.y() > a.y())
                p.fillRect(QRectF(0, b.y() * ch_, (b.x() + 1) * cw_, ch_), QColor(120, 170, 255, 90));
            else
                p.fillRect(QRectF(a.x() * cw_, a.y() * ch_, (b.x() - a.x() + 1) * cw_, ch_),
                           QColor(120, 170, 255, 90));
        }

        const Screen &s = term->parser.screen;
        p.setFont(termFont);
        for (int r = 0; r < s.rows; ++r) {
            const auto &row = s.grid[r];
            for (int c = 0; c < s.cols; ++c) {
                const Cell &cell = row[c];
                qreal x = c * cw_;
                qreal y = r * ch_;
                if (cell.bg) {
                    p.fillRect(QRectF(x, y, cw_, ch_), QColor(cell.bg));
                }
                if (cell.ch == U' ') continue;
                QColor fg(cell.fg ? cell.fg : kDefaultFg);
                p.setPen(fg);
                QFont f = termFont;
                f.setBold(cell.bold);
                p.setFont(f);
                p.drawText(QRectF(x, y, cw_ * 2, ch_), Qt::AlignLeft | Qt::AlignVCenter,
                           QString::fromUcs4(&cell.ch, 1));
                p.setFont(termFont);
            }
        }

        if (hasFocus() && s.cursorVisible) {
            QRectF cur(s.cc * cw_, s.cr * ch_, cw_, ch_);
            QColor c = s.fg ? QColor(s.fg) : QColor(kDefaultFg);
            c.setAlpha(160);
            p.fillRect(cur, c);
        }
    }

    void keyPressEvent(QKeyEvent *e) override
    {
        QByteArray out = encodeKey(e);
        if (!out.isEmpty()) {
            term->write(out);
            e->accept();
        } else {
            QWidget::keyPressEvent(e);
        }
    }

    void resizeEvent(QResizeEvent *e) override
    {
        QWidget::resizeEvent(e);
        resizeToCells();
    }

    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton) {
            selecting_ = true;
            selStart_ = cellAt(e->pos());
            selEnd_ = selStart_;
            hasSel_ = true;
            update();
        } else if (e->button() == Qt::MiddleButton) {
            pasteClipboard();
        }
    }

    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!selecting_) return;
        const QPoint c = cellAt(e->pos());
        if (c != selEnd_) { selEnd_ = c; update(); }
    }

    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton || !selecting_) return;
        selecting_ = false;
        if (selStart_ == selEnd_) hasSel_ = false;   // 单击 = 取消选中
        update();
    }

    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        const QPoint c = cellAt(e->pos());
        const Screen &s = term->parser.screen;
        if (c.y() < 0 || c.y() >= s.rows) return;
        auto isWord = [](char32_t ch) {
            return (ch >= U'0' && ch <= U'9') || (ch >= U'a' && ch <= U'z') ||
                   (ch >= U'A' && ch <= U'Z') || ch == U'_' || ch == U'-' || ch == U'.' ||
                   ch == U'/' || ch == U':' ;
        };
        int a = c.x(), b = c.x();
        while (a > 0 && isWord(s.grid[c.y()][a - 1].ch)) --a;
        while (b < s.cols - 1 && isWord(s.grid[c.y()][b + 1].ch)) ++b;
        selStart_ = QPoint(a, c.y());
        selEnd_ = QPoint(b, c.y());
        hasSel_ = true;
        update();
    }

    void contextMenuEvent(QContextMenuEvent *e) override
    {
        QMenu menu(this);
        QAction *copy = menu.addAction(QStringLiteral("复制"));
        copy->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+C")));
        copy->setEnabled(hasSel_);
        QAction *paste = menu.addAction(QStringLiteral("粘贴"));
        paste->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+V")));
        menu.addSeparator();
        QAction *all = menu.addAction(QStringLiteral("全选"));
        QAction *clear = menu.addAction(QStringLiteral("清屏"));
        QAction *chosen = menu.exec(e->globalPos());
        if (chosen == copy) copySelection();
        else if (chosen == paste) pasteClipboard();
        else if (chosen == all) {
            selStart_ = QPoint(0, 0);
            selEnd_ = QPoint(term->parser.screen.cols - 1, term->parser.screen.rows - 1);
            hasSel_ = true;
            update();
        } else if (chosen == clear) {
            term->write("\x0c");
        }
    }

private:
    qreal cw_ = 8.0, ch_ = 17.0;
    bool selecting_ = false;
    bool hasSel_ = false;
    QPoint selStart_{0, 0};
    QPoint selEnd_{0, 0};

    QRectF scaledSource(const QRect &rect) const
    {
        // Crop 方式：等比放大填满（Konsole 的 Crop/KeepAspectRatioByExpanding）
        QSize view = rect.size();
        QSize pic = wallpaper.size();
        QSize scaled = pic.scaled(view, Qt::KeepAspectRatioByExpanding);
        double sx = double(pic.width()) / scaled.width();
        double sy = double(pic.height()) / scaled.height();
        double ox = (scaled.width() - view.width()) / 2.0;
        double oy = (scaled.height() - view.height()) / 2.0;
        return QRectF(ox * sx, oy * sy, view.width() * sx, view.height() * sy);
    }

    QByteArray encodeKey(QKeyEvent *e)
    {
        int key = e->key();
        Qt::KeyboardModifiers m = e->modifiers();
        bool ctrl = m & Qt::ControlModifier;
        bool alt = m & Qt::AltModifier;
        bool shift = m & Qt::ShiftModifier;

        // 复制/粘贴
        if (ctrl && shift && key == Qt::Key_C) {
            copySelection();
            return {};
        }
        if (ctrl && shift && key == Qt::Key_V) {
            pasteClipboard();
            return {};
        }
        if (ctrl && shift && key == Qt::Key_A) {
            selStart_ = QPoint(0, 0);
            selEnd_ = QPoint(term->parser.screen.cols - 1, term->parser.screen.rows - 1);
            hasSel_ = true;
            update();
            return {};
        }

        switch (key) {
        case Qt::Key_Return: case Qt::Key_Enter: return "\r";
        case Qt::Key_Backspace: return "\x7f";
        case Qt::Key_Tab: return "\t";
        case Qt::Key_Escape: return "\x1b";
        case Qt::Key_Up: return "\x1b[A";
        case Qt::Key_Down: return "\x1b[B";
        case Qt::Key_Right: return "\x1b[C";
        case Qt::Key_Left: return "\x1b[D";
        case Qt::Key_Home: return "\x1b[H";
        case Qt::Key_End: return "\x1b[F";
        case Qt::Key_PageUp: return "\x1b[5~";
        case Qt::Key_PageDown: return "\x1b[6~";
        case Qt::Key_Insert: return "\x1b[2~";
        case Qt::Key_Delete: return "\x1b[3~";
        case Qt::Key_F1: return "\x1bOP";
        case Qt::Key_F2: return "\x1bOQ";
        case Qt::Key_F3: return "\x1bOR";
        case Qt::Key_F4: return "\x1bOS";
        case Qt::Key_F5: return "\x1b[15~";
        case Qt::Key_F6: return "\x1b[17~";
        case Qt::Key_F7: return "\x1b[18~";
        case Qt::Key_F8: return "\x1b[19~";
        case Qt::Key_F9: return "\x1b[20~";
        case Qt::Key_F10: return "\x1b[21~";
        case Qt::Key_F11: return "\x1b[23~";
        case Qt::Key_F12: return "\x1b[24~";
        default: break;
        }

        if (ctrl && key >= Qt::Key_A && key <= Qt::Key_Z) {
            char c = char(key - Qt::Key_A + 1);
            if (alt) return QByteArray("\x1b") + QByteArray(1, c);
            return QByteArray(1, c);
        }

        QString text = e->text();
        if (text.isEmpty()) return {};
        QByteArray bytes = (alt && !ctrl) ? QByteArray("\x1b") + text.toUtf8() : text.toUtf8();
        Q_UNUSED(shift);
        return bytes;
    }

    QPoint cellAt(const QPoint &pos) const
    {
        int c = qBound(0, int(pos.x() / cw_), term->parser.screen.cols - 1);
        int r = qBound(0, int(pos.y() / ch_), term->parser.screen.rows - 1);
        return QPoint(c, r);
    }

    void copySelection()
    {
        const QString text = selectedText();
        if (!text.isEmpty()) QApplication::clipboard()->setText(text);
    }

    void pasteClipboard()
    {
        QString text = QApplication::clipboard()->text();
        if (text.isEmpty()) return;
        text.replace(QStringLiteral("\r\n"), QStringLiteral("\r"));
        text.replace(QLatin1Char('\n'), QLatin1Char('\r'));
        term->write(text.toUtf8());   // 让 readline 按“回车”处理
    }
};

// ============================================================ API（JSON over QLocalSocket）
class ApiServer : public QObject {
    Q_OBJECT
public:
    ApiServer(Terminal *t, const QString &path, QObject *parent = nullptr)
        : QObject(parent), term_(t), path_(path)
    {
        QLocalServer::removeServer(path);
        server_ = new QLocalServer(this);
        if (!server_->listen(path)) qWarning("donsole-t: listen failed: %s", qPrintable(server_->errorString()));
        connect(server_, &QLocalServer::newConnection, this, &ApiServer::newConnection);
        connect(term_, &Terminal::outputAppended, this, [this](const QString &data, int seq) {
            if (subs_.isEmpty()) return;
            const QByteArray frame = QJsonDocument(QJsonObject{
                {QStringLiteral("op"), QStringLiteral("output")},
                {QStringLiteral("seq"), seq},
                {QStringLiteral("data"), data}}).toJson(QJsonDocument::Compact) + "\n";
            for (QLocalSocket *s : std::as_const(subs_)) {
                if (s->state() == QLocalSocket::ConnectedState) s->write(frame);
            }
        });
    }

private:
    Terminal *term_;
    QString path_;
    QLocalServer *server_ = nullptr;
    QHash<QLocalSocket *, QByteArray> buffers_;
    QSet<QLocalSocket *> subs_;
    QHash<QLocalSocket *, QByteArray> execIds_;
    QHash<QLocalSocket *, QTimer *> execTimers_;

    void newConnection()
    {
        while (QLocalSocket *s = server_->nextPendingConnection()) {
            buffers_[s] = {};
            connect(s, &QLocalSocket::readyRead, this, [this, s] { readClient(s); });
            connect(s, &QLocalSocket::disconnected, this, [this, s] {
                buffers_.remove(s);
                s->deleteLater();
            });
        }
    }

    void readClient(QLocalSocket *s)
    {
        QByteArray &buf = buffers_[s];
        buf += s->readAll();
        int idx;
        while ((idx = buf.indexOf('\n')) >= 0) {
            QByteArray line = buf.left(idx);
            buf.remove(0, idx + 1);
            if (line.trimmed().isEmpty()) continue;
            QJsonObject req = QJsonDocument::fromJson(line).object();
            handle(s, req);
        }
    }

    void reply(QLocalSocket *s, QJsonObject obj)
    {
        s->write(QJsonDocument(obj).toJson(QJsonDocument::Compact) + "\n");
        s->flush();
    }

    void handle(QLocalSocket *s, const QJsonObject &req)
    {
        const QString op = req.value(QStringLiteral("op")).toString();
        if (op == QLatin1String("info")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("info")},
                      {QStringLiteral("rows"), term_->rows},
                      {QStringLiteral("cols"), term_->cols},
                      {QStringLiteral("seq"), term_->outSeq()},
                      {QStringLiteral("busy"), term_->foregroundBusy()}});
        } else if (op == QLatin1String("output")) {
            const int since = req.value(QStringLiteral("since")).toInt();
            reply(s, {{QStringLiteral("op"), QStringLiteral("output")},
                      {QStringLiteral("seq"), term_->outSeq()},
                      {QStringLiteral("data"), term_->collectOutput(since)}});
        } else if (op == QLatin1String("subscribe")) {
            subs_.insert(s);
            reply(s, {{QStringLiteral("op"), QStringLiteral("subscribed")},
                      {QStringLiteral("seq"), term_->outSeq()},
                      {QStringLiteral("busy"), term_->foregroundBusy()}});
        } else if (op == QLatin1String("unsubscribe")) {
            subs_.remove(s);
            reply(s, {{QStringLiteral("op"), QStringLiteral("unsubscribed")}});
        } else if (op == QLatin1String("screen")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("screen")},
                      {QStringLiteral("text"), term_->screenText()}});
        } else if (op == QLatin1String("clear")) {
            term_->parser.screen.eraseDisplay(2);
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("send")) {
            term_->write(req.value(QStringLiteral("data")).toString().toUtf8());
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("ping")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("pong")},
                      {QStringLiteral("rows"), term_->rows},
                      {QStringLiteral("cols"), term_->cols}});
        } else if (op == QLatin1String("dump")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("text")},
                      {QStringLiteral("text"), term_->screenText()}});
        } else if (op == QLatin1String("type")) {
            term_->write(req.value(QStringLiteral("data")).toString().toUtf8());
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("resize")) {
            term_->resizeTo(req.value(QStringLiteral("rows")).toInt(term_->rows),
                            req.value(QStringLiteral("cols")).toInt(term_->cols));
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("exec")) {
            startExec(s, req);
        } else if (op == QLatin1String("stop")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("bye")}});
            QTimer::singleShot(50, qApp, &QCoreApplication::quit);
        } else {
            reply(s, {{QStringLiteral("op"), QStringLiteral("error")},
                      {QStringLiteral("message"), QStringLiteral("unknown op")}});
        }
    }

    void startRawExec(QLocalSocket *s, const QString &cmd, int timeoutMs)
    {
        const int since = term_->outSeq();
        const qint64 started = QDateTime::currentMSecsSinceEpoch();
        term_->write(cmd.toUtf8() + "\r");
        auto *timer = new QTimer(this);
        timer->setInterval(60);
        QPointer<QLocalSocket> guard(s);
        int lastSeq = since;
        qint64 lastChange = started;
        connect(timer, &QTimer::timeout, this, [=]() mutable {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            if (term_->outSeq() != lastSeq) {
                lastSeq = term_->outSeq();
                lastChange = now;
                return;
            }
            const bool idle = (now - lastChange > 450) && (now - started > 350);
            if (!idle && now <= started + timeoutMs) return;
            timer->stop();
            timer->deleteLater();
            if (guard) {
                reply(guard, {{QStringLiteral("op"), QStringLiteral("result")},
                              {QStringLiteral("code"), QJsonValue::Null},
                              {QStringLiteral("mode"), QStringLiteral("raw")},
                              {QStringLiteral("output"), term_->collectOutput(since)}});
            }
        });
        timer->start();
    }

    void startExec(QLocalSocket *s, const QJsonObject &req)
    {
        const QString cmd = req.value(QStringLiteral("cmd")).toString();
        if (term_->foregroundBusy()) {
            startRawExec(s, cmd, int(req.value(QStringLiteral("timeout")).toDouble(60) * 1000));
            return;
        }
        const int timeoutMs = int(req.value(QStringLiteral("timeout")).toDouble(60) * 1000);
        const QString runDir = term_->runDir();
        QFile f(runDir + QStringLiteral("/pending"));
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) { f.write(cmd.toUtf8()); f.close(); }
        QFile::remove(runDir + QStringLiteral("/code"));
        QFile::remove(runDir + QStringLiteral("/out"));
        term_->write("\x1b[15~");

        auto *timer = new QTimer(this);
        timer->setInterval(40);
        const qint64 deadline = QDateTime::currentMSecsSinceEpoch() + timeoutMs;
        connect(timer, &QTimer::timeout, this, [this, s, timer, runDir, deadline] {
            QFile code(runDir + QStringLiteral("/code"));
            if (code.exists()) {
                timer->stop(); timer->deleteLater();
                int rc = 0;
                if (code.open(QIODevice::ReadOnly)) { rc = code.readAll().trimmed().toInt(); code.close(); }
                QFile out(runDir + QStringLiteral("/out"));
                QString text;
                if (out.open(QIODevice::ReadOnly)) { text = QString::fromUtf8(out.readAll()); out.close(); }
                reply(s, {{QStringLiteral("op"), QStringLiteral("result")},
                          {QStringLiteral("code"), rc},
                          {QStringLiteral("output"), text}});
            } else if (QDateTime::currentMSecsSinceEpoch() > deadline) {
                timer->stop(); timer->deleteLater();
                reply(s, {{QStringLiteral("op"), QStringLiteral("result")},
                          {QStringLiteral("code"), QJsonValue::Null},
                          {QStringLiteral("timeout"), true}});
            }
        });
        timer->start();
    }
};

// ============================================================ main
int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QCommandLineParser p;
    p.addHelpOption();
    p.addOption({{QStringLiteral("dir")}, QStringLiteral("state dir"), QStringLiteral("dir")});
    p.addOption({{QStringLiteral("socket")}, QStringLiteral("unix socket"), QStringLiteral("sock")});
    p.addOption({{QStringLiteral("wallpaper")}, QStringLiteral("wallpaper image"), QStringLiteral("path")});
    p.addOption({{QStringLiteral("snapshot")}, QStringLiteral("render one frame to png"), QStringLiteral("png")});
    p.addOption({{QStringLiteral("geometry")}, QStringLiteral("WxH"), QStringLiteral("geom")});
    p.addOption({{QStringLiteral("headless")}, QStringLiteral("no window")});
    p.addOption({{QStringLiteral("select")}, QStringLiteral("r1,c1,r2,c2 (test)"), QStringLiteral("sel")});
    p.addOption({{QStringLiteral("copy-out")}, QStringLiteral("print selection"), QStringLiteral("path")});
    p.process(app);

    const QString stateDir = QFileInfo(p.value(QStringLiteral("dir"))).absoluteFilePath();
    const QString socketPath = p.value(QStringLiteral("socket")).isEmpty()
        ? QDir::tempPath() + QStringLiteral("/donsole-") +
              QString::number(qHash(stateDir), 16) + QStringLiteral(".sock")
        : p.value(QStringLiteral("socket"));

    Terminal term;
    if (!term.start(stateDir)) {
        qCritical("donsole-t: 无法启动 shell");
        return 2;
    }

    TermView view(&term);
    if (!p.value(QStringLiteral("wallpaper")).isEmpty())
        view.setWallpaper(p.value(QStringLiteral("wallpaper")));
    view.setWindowTitle(QStringLiteral("donsole"));

    if (!p.value(QStringLiteral("geometry")).isEmpty()) {
        const QStringList wh = p.value(QStringLiteral("geometry")).split(QLatin1Char('x'));
        if (wh.size() == 2) view.resize(wh[0].toInt(), wh[1].toInt());
    } else {
        view.resize(1100, 700);
    }

    ApiServer api(&term, socketPath);

    if (!p.value(QStringLiteral("snapshot")).isEmpty() || p.isSet(QStringLiteral("select"))) {
        view.resize(1100, 700);
        view.show();
        QTimer::singleShot(900, &app, [&view, &p] {
            if (p.isSet(QStringLiteral("select"))) {
                const QStringList nums = p.value(QStringLiteral("select")).split(QLatin1Char(','));
                if (nums.size() == 4)
                    view.setSelection(nums[0].toInt(), nums[1].toInt(), nums[2].toInt(), nums[3].toInt());
            }
            const QString out = p.value(QStringLiteral("snapshot"));
            if (!out.isEmpty()) view.grab().save(out);
            if (p.isSet(QStringLiteral("select"))) {
                QTextStream(stdout) << view.selectedText() << Qt::endl;
            }
            QCoreApplication::quit();
        });
        return app.exec();
    }

    if (!p.isSet(QStringLiteral("headless"))) view.show();
    return app.exec();
}

#include "main.moc"
