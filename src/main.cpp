// donsole-t —— 独立终端窗口（Qt6 / C++，跨 Linux、macOS、Windows）
#include "screen.h"

#include <QtWidgets>
#include <QtNetwork>
#include <QtWebEngineWidgets>
#include <functional>

#ifdef Q_OS_WIN
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <vector>
#  include <string>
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

#ifdef Q_OS_WIN
// ConPTY 在中文 Windows 上按系统 ANSI 代码页(GBK)收发；用 Win32 API 显式转，
// 不要依赖 Qt 的 toLocal8Bit/fromLocal8Bit（Qt6 在 Windows 上默认按 UTF-8 处理）。
static QString u16FromAnsi(const QByteArray &b)
{
    if (b.isEmpty()) return {};
    const int n = MultiByteToWideChar(CP_ACP, 0, b.constData(), b.size(), nullptr, 0);
    QString out(n, Qt::Uninitialized);
    MultiByteToWideChar(CP_ACP, 0, b.constData(), b.size(),
                        reinterpret_cast<wchar_t *>(out.data()), n);
    return out;
}

static QByteArray ansiFromU16(const QString &s)
{
    if (s.isEmpty()) return {};
    const int n = WideCharToMultiByte(CP_ACP, 0, reinterpret_cast<const wchar_t *>(s.utf16()),
                                      s.size(), nullptr, 0, nullptr, nullptr);
    QByteArray out(n, Qt::Uninitialized);
    WideCharToMultiByte(CP_ACP, 0, reinterpret_cast<const wchar_t *>(s.utf16()), s.size(),
                        out.data(), n, nullptr, nullptr);
    return out;
}
#endif


#ifdef Q_OS_WIN
// 优先用 exe 旁边的 conpty.dll（Windows Terminal 的 OpenConsole 后端）：
// 系统 conhost.exe 在中文系统上对非 ASCII 输入的处理有坑，OpenConsole 是同一套开源实现的较新版本。
struct ConptyApi {
    HMODULE dll = nullptr;
    // 默认走系统 conhost，加载到 conpty.dll 才覆盖
    HRESULT (WINAPI *create)(COORD, HANDLE, HANDLE, DWORD, HPCON *) = ::CreatePseudoConsole;
    HRESULT (WINAPI *resize)(HPCON, COORD) = ::ResizePseudoConsole;
    void (WINAPI *close)(HPCON) = ::ClosePseudoConsole;
};

static ConptyApi &conptyApi()
{
    static ConptyApi api;
    static bool tried = false;
    if (tried) return api;
    tried = true;
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring dir(exePath);
    const size_t slash = dir.find_last_of(L'\\');
    if (slash == std::wstring::npos) return api;
    dir.resize(slash);
    api.dll = LoadLibraryW((dir + L"\\conpty.dll").c_str());
    if (!api.dll) return api;
    api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(api.dll, "CreatePseudoConsole"));
    auto resize = reinterpret_cast<decltype(api.resize)>(GetProcAddress(api.dll, "ResizePseudoConsole"));
    auto close = reinterpret_cast<decltype(api.close)>(GetProcAddress(api.dll, "ClosePseudoConsole"));
    if (!api.create || !resize || !close) {
        FreeLibrary(api.dll);
        api = ConptyApi{};
    } else {
        api.resize = resize;
        api.close = close;
        fprintf(stderr, "donsole-t: conpty backend = conpty.dll (OpenConsole)\n");
    }
    return api;
}
#endif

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
    static DWORD WINAPI readerThread(LPVOID param);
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

// 继承父进程环境 + 覆盖项，拼成 CreateProcessW 需要的 UTF-16 环境块
static std::wstring buildEnvBlock(const QHash<QString, QString> &overrides)
{
    QHash<QString, QString> env;
    LPWCH block = GetEnvironmentStringsW();
    if (block) {
        for (LPWCH p = block; *p; p += wcslen(p) + 1) {
            const QString item = QString::fromWCharArray(p);
            const int eq = item.indexOf(QLatin1Char('='));
            if (eq > 0) env.insert(item.left(eq).toUpper(), item.mid(eq + 1));
        }
        FreeEnvironmentStringsW(block);
    }
    for (auto it = overrides.constBegin(); it != overrides.constEnd(); ++it)
        env.insert(it.key().toUpper(), it.value());

    std::wstring out;
    QStringList keys = env.keys();
    keys.sort();
    for (const QString &k : std::as_const(keys)) {
        const QString line = k + QLatin1Char('=') + env.value(k);
        out += line.toStdWString();
        out.push_back(L'\0');
    }
    out.push_back(L'\0');
    return out;
}

DWORD WINAPI Pty::readerThread(LPVOID param)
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
    // 与官方 ConPTY 样例一致：管道句柄不可继承、CreateProcess 传 bInheritHandles=FALSE，
    // 子进程的 std 句柄指向交给 ConPTY 的那两个端。
    if (!CreatePipe(&inRead, &inWrite, nullptr, 0)) return false;
    if (!CreatePipe(&outRead, &outWrite, nullptr, 0)) return false;

    // ConPTY 必须通过 STARTUPINFOEX 的 PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 传给子进程
    COORD size{SHORT(cols), SHORT(rows)};
    HPCON hpc = nullptr;
    if (FAILED(conptyApi().create(size, inRead, outWrite, 0, &hpc))) {
        CloseHandle(inRead); CloseHandle(inWrite); CloseHandle(outRead); CloseHandle(outWrite);
        return false;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    si.StartupInfo.dwFlags = EXTENDED_STARTUPINFO_PRESENT | STARTF_USESTDHANDLES;
    // 按官方样例：子进程的 std 句柄就用交给 ConPTY 的那两个端（inRead / outWrite），
    // 并且必须等 CreateProcess 之后再在父进程里关掉，否则子进程接不上这个伪控制台。
    si.StartupInfo.hStdInput = inRead;
    si.StartupInfo.hStdOutput = outWrite;
    si.StartupInfo.hStdError = outWrite;

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<BYTE> attrBuf(attrSize);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attrSize) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   hpc, sizeof(HPCON), nullptr, nullptr)) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
        conptyApi().close(hpc);
        CloseHandle(inRead); CloseHandle(inWrite); CloseHandle(outRead); CloseHandle(outWrite);
        return false;
    }

    // 命令行：程序可能带空格，逐个加引号拼接（lpApplicationName 仍是原程序路径）
    std::wstring appPath = program.toStdWString();
    auto q = [](const std::wstring &a) -> std::wstring {
        if (a.find_first_of(L" \t\"") == std::wstring::npos) return a;   // cmd 不认带引号的 /k
        return L"\"" + a + L"\"";
    };
    std::wstring cmd = q(appPath);
    for (const QString &a : args)
        cmd += L" " + q(a.toStdWString());
    std::wstring wcwd = cwd.toStdWString();
    std::wstring envBlock = buildEnvBlock(env);

    const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
    const BOOL ok = CreateProcessW(appPath.c_str(), cmd.data(),
                                   nullptr, nullptr, FALSE, flags,
                                   envBlock.empty() ? nullptr : envBlock.data(),
                                   cwd.isEmpty() ? nullptr : wcwd.c_str(),
                                   &si.StartupInfo, &pi_);
    // 子进程已继承这两个端。注意：ConPTY 需要它们保持打开才有输入通道，
    // 这里不关闭（关闭后 shell 收不到键入）。
    if (qEnvironmentVariableIsSet("DONSOLE_DEBUG"))
        qWarning("donsole-t: shell pid=%lu", (unsigned long)pi_.dwProcessId);
    DeleteProcThreadAttributeList(si.lpAttributeList);
    if (!ok) {
        conptyApi().close(hpc);
        CloseHandle(inWrite); CloseHandle(outRead);
        return false;
    }

    hpc_ = hpc;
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
    if (hpc_) conptyApi().resize(hpc_, COORD{SHORT(cols), SHORT(rows)});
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
    if (hpc_) { conptyApi().close(hpc_); hpc_ = nullptr; }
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

    // 找到可用的 shell：$DONSOLE_SHELL > PATH 上的 bash > pwsh > powershell > cmd
    static QString resolveShell()
    {
        const QByteArray envShell = qgetenv("DONSOLE_SHELL");
        if (!envShell.isEmpty()) return QString::fromLocal8Bit(envShell);
#ifdef Q_OS_WIN
        // Windows 默认用 PowerShell（提示符更友好），bash 需要显式 --shell bash 或 DONSOLE_SHELL=bash
        // 默认 Git Bash：它是唯一在这套 ConPTY 上中文输入/输出都正确的 shell。
        // PowerShell / cmd 用 --shell 指定（中文输出会受 Windows 代码页转换影响）。
        for (const char *alt : {"pwsh", "powershell", "cmd"}) {
            const QString found = QStandardPaths::findExecutable(QString::fromLatin1(alt));
            if (!found.isEmpty()) return QDir::toNativeSeparators(found);
        }
        const QStringList bashCands{
            QStringLiteral("C:/Program Files/Git/bin/bash.exe"),
            QStringLiteral("C:/Program Files/Git/usr/bin/bash.exe"),
            QStringLiteral("C:/msys64/usr/bin/bash.exe"),
        };
        for (const QString &c : bashCands)
            if (QFileInfo::exists(c)) return QDir::toNativeSeparators(c);
        return QStringLiteral("cmd.exe");
#else
        const QString bash = QStandardPaths::findExecutable(QStringLiteral("bash"));
        if (!bash.isEmpty()) return bash;
        return QStringLiteral("bash");
#endif
    }

    // bash 才走 --rcfile（donsole 的 F5 bind -x 精确 exec 依赖 bash）
    bool usesRc() const { return rcLoaded_; }

    bool start(const QString &stateDir, const QString &shell = QString())
    {
        QString sh = shell.isEmpty() ? resolveShell() : shell;
        // Windows 的 CreateProcessW 给了 lpApplicationName 就必须是完整路径
        if (QFileInfo(sh).isRelative()) {
            const QString abs = QStandardPaths::findExecutable(sh);
            if (!abs.isEmpty()) sh = abs;
        }
        runDir_ = QDir::tempPath() + QStringLiteral("/donsole-t-") +
                  QString::number(qHash(stateDir), 16);
        QDir().mkpath(runDir_);

        QStringList args;
        const QString base = QFileInfo(sh).completeBaseName().toLower();
        rcLoaded_ = base.startsWith(QLatin1String("bash"));
#ifdef Q_OS_WIN
        mbcs_ = false;   // ConPTY 管道始终 UTF-8（见 conhost VtInputThread 的 til::u8u16）
#endif
        if (rcLoaded_) {
            writeRc(stateDir);
            args << QStringLiteral("--rcfile")
                 << runDir_ + QStringLiteral("/bashrc") << QStringLiteral("-i");
        } else if (base.startsWith(QLatin1String("pwsh"))) {
            args << QStringLiteral("-NoLogo");                 // pwsh 7 默认 UTF-8
        } else if (base.startsWith(QLatin1String("powershell"))) {
            // Windows PowerShell 5.1 默认按控制台代码页（GBK）输出，这里切到 UTF-8
            args << QStringLiteral("-NoLogo");
        } else if (base.startsWith(QLatin1String("cmd"))) {
        }

        QHash<QString, QString> env;
        env.insert(QStringLiteral("DONSOLE_DIR"), stateDir);
        env.insert(QStringLiteral("DONSOLE_RUN_DIR"), runDir_);
        env.insert(QStringLiteral("DONSOLE_SESSION"), QStringLiteral("1"));
        env.insert(QStringLiteral("TERM"), QStringLiteral("xterm-256color"));
#ifdef Q_OS_WIN
        if (rcLoaded_) {
            // MSYS2 默认关闭 ConPTY 支持；不打开的话 Git Bash 检测不到可用的控制台，
            // 会自己 AllocConsole 弹出一个新的控制台窗口（窗口里是 bash，donsole 窗口一片黑）。
            QString msys = QString::fromLocal8Bit(qgetenv("MSYS")).trimmed();
            if (!msys.contains(QLatin1String("enable_pcon")))
                msys = msys.isEmpty() ? QStringLiteral("enable_pcon")
                                      : msys + QStringLiteral(" enable_pcon");
            env.insert(QStringLiteral("MSYS"), msys);
        }
#endif
        fprintf(stderr, "donsole-t: shell=%s args=[%s] size=%dx%d\n",
                qPrintable(sh), qPrintable(args.join(QLatin1Char(' '))), cols, rows);
        if (!pty_.start(sh, args, QFileInfo(stateDir).absolutePath(), env, rows, cols))
            return false;
        connect(&pty_, &Pty::dataReady, this, &Terminal::onData);
        connect(&pty_, &Pty::exited, this, &Terminal::exited);
        return true;
    }

    void write(const QByteArray &bytes) { pty_.write(bytes); }

    // ConPTY 对「输入」按控制台代码页（中文系统是 GBK）解码，而输出是 UTF-8，
    // 所以给 cmd/powershell 打字时要按本地编码送，否则中文会变成"涓枃"这种乱码。
    void writeText(const QString &text)
    {
        if (text.isEmpty()) return;
        pty_.write(text.toUtf8());   // ConPTY 输入管道始终是 UTF-8（conhost VtInputThread: til::u8u16）
    }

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
                if (cellWidth(ch) == 2) {
                    // 宽字符占两格：补一个空格，让「字符下标 == 单元格下标」，
                    // 否则页面里按列号取字符的着色层会错位（中文叠字/方框）
                    line += QLatin1Char(' ');
                    ++c;
                }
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
    bool rcLoaded_ = false;
    bool mbcs_ = false;   // 非 bash：中文系统下 ConPTY 输入输出都是本地代码页(GBK)
    int outSeq_ = 0;
    QVector<QPair<int, QString>> outChunks_;

    void onData(const QByteArray &data)
    {
        static thread_local QStringDecoder dec(QStringDecoder::Utf8);
        const QString text = mbcs_ ? u16FromAnsi(data) : dec(data);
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
            "unset PROMPT_COMMAND\n"
            "PS1='\\[\\e[2m\\][donsole]\\[\\e[0m\\] \\W \\$ '\n"
            "export PS1\n"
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

// 把 Live2D 页面的 console 输出导到 stderr，方便在 Windows 上排查
class LoggingWebPage : public QWebEnginePage {
    Q_OBJECT
public:
    using QWebEnginePage::QWebEnginePage;
protected:
    void javaScriptConsoleMessage(JavaScriptConsoleMessageLevel lvl, const QString &msg,
                                  int line, const QString &src) override
    {
        fprintf(stderr, "l2d-js[%d] %s:%d %s\n", int(lvl),
                qPrintable(QFileInfo(src).fileName()), line, qPrintable(msg));
    }
};

// ============================================================ L2D 图层
// manifest.json 约定（放在 <l2dDir> 下）：
// {
//   "anchor": "right-bottom",        // right-bottom | left-bottom | center | right-top | left-top | center-bottom
//   "scale": 1.0,                    // 在 fit 之后再乘的倍率
//   "offset": [0, 0],                // 像素偏移（x 向右、y 向下）
//   "fit": { "mode": "height", "ratio": 0.8 },   // 按窗口高度的 80% 缩放；mode=none 时用原始尺寸
//   "default": "idle",
//   "states": {
//     "idle":     { "fps": 24, "loop": true,  "frames": ["idle/000.png", "idle/001.png"] },
//     "thinking": { "fps": 24, "loop": true,  "frames": ["thinking/000.png"] }
//   }
// }
// 状态文件：<l2dDir>/state —— 写入状态名即可切换（donsole l2d <state> 会写它）。
struct L2dClip {
    QStringList frames;
    int fps = 24;
    bool loop = true;
};

class L2dLayer : public QObject {
    Q_OBJECT
public:
    explicit L2dLayer(QObject *parent = nullptr) : QObject(parent)
    {
        timer_.setTimerType(Qt::PreciseTimer);
        connect(&timer_, &QTimer::timeout, this, &L2dLayer::tick);
        poll_.setInterval(150);
        connect(&poll_, &QTimer::timeout, this, &L2dLayer::pollState);
    }

    bool load(const QString &dir)
    {
        dir_ = dir;
        QFile mf(dir + QStringLiteral("/manifest.json"));
        if (!mf.open(QIODevice::ReadOnly)) return false;
        const QJsonObject root = QJsonDocument::fromJson(mf.readAll()).object();
        mf.close();

        anchor_ = root.value(QStringLiteral("anchor")).toString(anchor_);
        scale_ = root.value(QStringLiteral("scale")).toDouble(1.0);
        const QJsonArray off = root.value(QStringLiteral("offset")).toArray();
        if (off.size() == 2) offset_ = QPointF(off[0].toDouble(), off[1].toDouble());
        const QJsonObject fit = root.value(QStringLiteral("fit")).toObject();
        fitMode_ = fit.value(QStringLiteral("mode")).toString(QStringLiteral("height"));
        fitRatio_ = fit.value(QStringLiteral("ratio")).toDouble(0.8);
        defaultState_ = root.value(QStringLiteral("default")).toString(QStringLiteral("idle"));

        clips_.clear();
        auto addClip = [this](const QString &name, const QJsonObject &o) {
            L2dClip c;
            c.fps = qBound(1, o.value(QStringLiteral("fps")).toInt(24), 120);
            c.loop = o.value(QStringLiteral("loop")).toBool(true);
            for (const QJsonValue &v : o.value(QStringLiteral("frames")).toArray())
                c.frames << v.toString();
            if (!c.frames.isEmpty()) clips_.insert(name, c);
        };
        const QJsonObject states = root.value(QStringLiteral("states")).toObject();
        for (auto it = states.begin(); it != states.end(); ++it) addClip(it.key(), it.value().toObject());
        if (clips_.isEmpty() && root.contains(QStringLiteral("frames"))) addClip(QStringLiteral("default"), root);

        enabled_ = !clips_.isEmpty();
        cache_.clear();
        state_.clear();
        idx_ = 0;
        if (!enabled_) return false;

        stateFile_ = dir + QStringLiteral("/state");
        applyState(readStateFile().isEmpty() ? defaultState_ : readStateFile());
        poll_.start();
        return enabled_;
    }

    void setStateFile(const QString &p) { stateFile_ = p; }

    void setState(const QString &name)
    {
        if (!enabled_ || !clips_.contains(name)) return;
        if (name == state_) return;
        applyState(name);
    }

    QString state() const { return state_; }
    QStringList states() const { return clips_.keys(); }
    bool enabled() const { return enabled_; }
    QString dir() const { return dir_; }

    QPixmap *frame()
    {
        if (!enabled_) return nullptr;
        auto it = clips_.constFind(state_);
        if (it == clips_.constEnd() || it->frames.isEmpty()) return nullptr;
        const QString rel = it->frames.at(qBound(0, idx_, it->frames.size() - 1));
        return pixmap(rel);
    }

    QSizeF naturalSize()
    {
        QPixmap *pm = frame();
        return pm ? QSizeF(pm->size()) : QSizeF();
    }

    // 目标绘制矩形：fit 之后按 anchor / offset 摆放
    QRectF targetRect(const QSize &view)
    {
        QPixmap *pm = frame();
        if (!pm || pm->isNull()) return {};
        qreal w = pm->width(), h = pm->height();
        if (fitMode_ == QLatin1String("height") && h > 0 && view.height() > 0) {
            const qreal k = (view.height() * fitRatio_) / h;
            w *= k;
            h *= k;
        } else if (fitMode_ == QLatin1String("width") && w > 0 && view.width() > 0) {
            const qreal k = (view.width() * fitRatio_) / w;
            w *= k;
            h *= k;
        }
        w *= scale_;
        h *= scale_;
        qreal x, y;
        if (anchor_.startsWith(QLatin1String("right")))      x = view.width() - w;
        else if (anchor_.startsWith(QLatin1String("left")))  x = 0;
        else                                                 x = (view.width() - w) / 2.0;
        if (anchor_.contains(QLatin1String("top")))          y = 0;
        else if (anchor_ == QLatin1String("center"))         y = (view.height() - h) / 2.0;
        else                                                 y = view.height() - h;
        return QRectF(x + offset_.x(), y + offset_.y(), w, h);
    }

signals:
    void updated();

private:
    QString readStateFile() const
    {
        if (stateFile_.isEmpty()) return {};
        QFile f(stateFile_);
        if (!f.open(QIODevice::ReadOnly)) return {};
        const QString s = QString::fromUtf8(f.readAll()).trimmed();
        f.close();
        return s;
    }

    void applyState(const QString &name)
    {
        auto it = clips_.constFind(name);
        if (it == clips_.constEnd()) return;
        state_ = name;
        idx_ = 0;
        cache_.clear();
        timer_.setInterval(qMax(1, 1000 / it->fps));
        if (it->frames.size() > 1) timer_.start(); else timer_.stop();
        emit updated();
    }

    void tick()
    {
        auto it = clips_.constFind(state_);
        if (it == clips_.constEnd() || it->frames.size() <= 1) return;
        if (idx_ + 1 >= it->frames.size()) {
            if (it->loop) idx_ = 0;
            else { timer_.stop(); return; }
        } else {
            ++idx_;
        }
        emit updated();
    }

    void pollState()
    {
        const QString s = readStateFile();
        if (!s.isEmpty() && s != state_) setState(s);
    }

    QPixmap *pixmap(const QString &rel)
    {
        auto it = cache_.find(rel);
        if (it != cache_.end()) return &it.value();
        if (cache_.size() > 300) cache_.clear();
        QPixmap pm(dir_ + QLatin1Char('/') + rel);
        auto ins = cache_.insert(rel, pm);
        return &ins.value();
    }

    bool enabled_ = false;
    QString dir_, stateFile_, state_;
    QString defaultState_ = QStringLiteral("idle");
    QHash<QString, L2dClip> clips_;
    int idx_ = 0;
    QTimer timer_, poll_;
    qreal scale_ = 1.0, fitRatio_ = 0.8;
    QString anchor_ = QStringLiteral("right-bottom");
    QString fitMode_ = QStringLiteral("height");
    QPointF offset_{0, 0};
    QHash<QString, QPixmap> cache_;
};

// ============================================================ 设置
struct UiSettings {
    QString bgPack = QStringLiteral("文化系の部室");
    QString bgMode = QStringLiteral("auto");          // auto | day | evening | night | night_off
    QString bgCustom;
    double bgOpacity = 0.55;
    bool l2dEnabled = true;
    QString l2dAnchor = QStringLiteral("center-bottom");
    double l2dScale = 2.8;
    double l2dOffsetY = -0.18;
    double l2dOffsetX = 0.0;
    QString l2dCustom;                                 // 第三方 model3.json
    double fontSize = 11.5;
    double termGlass = 0.25;
    QString termFg = QStringLiteral("#e2e8f4");
    QString bgTint = QStringLiteral("#0a0e18");
    double bgTintStrength = 0.0;
    bool rememberWindow = true;

    static QString configPath()
    {
        return QDir::homePath() + QStringLiteral("/.config/donsole/settings.json");
    }

    static UiSettings load()
    {
        UiSettings s;
        QFile f(configPath());
        if (!f.open(QIODevice::ReadOnly)) return s;
        const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        const QJsonObject b = o.value(QStringLiteral("background")).toObject();
        const QJsonObject l = o.value(QStringLiteral("l2d")).toObject();
        const QJsonObject t = o.value(QStringLiteral("terminal")).toObject();
        s.bgPack = b.value(QStringLiteral("pack")).toString(s.bgPack);
        s.bgMode = b.value(QStringLiteral("mode")).toString(s.bgMode);
        s.bgCustom = b.value(QStringLiteral("custom")).toString();
        s.bgOpacity = b.value(QStringLiteral("opacity")).toDouble(s.bgOpacity);
        s.l2dEnabled = l.value(QStringLiteral("enabled")).toBool(s.l2dEnabled);
        s.l2dAnchor = l.value(QStringLiteral("anchor")).toString(s.l2dAnchor);
        s.l2dScale = l.value(QStringLiteral("scale")).toDouble(s.l2dScale);
        s.l2dOffsetY = l.value(QStringLiteral("offsetY")).toDouble(s.l2dOffsetY);
        s.l2dOffsetX = l.value(QStringLiteral("offsetX")).toDouble(s.l2dOffsetX);
        s.l2dCustom = l.value(QStringLiteral("customModel")).toString();
        s.fontSize = t.value(QStringLiteral("fontSize")).toDouble(s.fontSize);
        s.termGlass = t.value(QStringLiteral("glass")).toDouble(s.termGlass);
        s.termFg = t.value(QStringLiteral("fg")).toString(s.termFg);
        s.bgTint = b.value(QStringLiteral("tint")).toString(s.bgTint);
        s.bgTintStrength = b.value(QStringLiteral("tintStrength")).toDouble(s.bgTintStrength);
        s.rememberWindow = t.value(QStringLiteral("rememberWindow")).toBool(true);
        return s;
    }

    void save() const
    {
        QJsonObject b{{QStringLiteral("tint"), bgTint},
                      {QStringLiteral("tintStrength"), bgTintStrength},
                      {QStringLiteral("pack"), bgPack},
                      {QStringLiteral("mode"), bgMode},
                      {QStringLiteral("custom"), bgCustom},
                      {QStringLiteral("opacity"), bgOpacity}};
        QJsonObject l{{QStringLiteral("enabled"), l2dEnabled},
                      {QStringLiteral("anchor"), l2dAnchor},
                      {QStringLiteral("scale"), l2dScale},
                      {QStringLiteral("offsetY"), l2dOffsetY},
                      {QStringLiteral("offsetX"), l2dOffsetX},
                      {QStringLiteral("customModel"), l2dCustom}};
        QJsonObject t{{QStringLiteral("fontSize"), fontSize},
                      {QStringLiteral("rememberWindow"), rememberWindow}};
        QJsonObject o{{QStringLiteral("background"), b},
                      {QStringLiteral("l2d"), l},
                      {QStringLiteral("terminal"), t}};
        const QString dir = QFileInfo(configPath()).absolutePath();
        QDir().mkpath(dir);
        QFile f(configPath());
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
            f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    }

    // 依据"包 + 模式"解析出背景图
    QString backgroundFile(const QString &assetsDir) const
    {
        QString mode = bgMode;
        if (mode == QLatin1String("auto")) {
            const int h = QTime::currentTime().hour();
            mode = (h >= 6 && h < 16) ? QStringLiteral("day")
                 : (h >= 16 && h < 19) ? QStringLiteral("evening")
                                       : QStringLiteral("night");
        }
        if (bgPack == QLatin1String("custom") && !bgCustom.isEmpty()) return bgCustom;
        return QStringLiteral("%1/backgrounds/%2/%3.jpg").arg(assetsDir, bgPack, mode);
    }
};

// ============================================================ 设置对话框
class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    SettingsDialog(const UiSettings &in, const QString &assetsDir, QWidget *parent = nullptr)
        : QDialog(parent), s_(in), assets_(assetsDir)
    {
        setWindowTitle(QStringLiteral("donsole 设置"));
        resize(820, 560);
        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(10, 10, 10, 8);

        auto *body = new QHBoxLayout;
        root->addLayout(body, 1);

        nav_ = new QListWidget;
        nav_->setFixedWidth(160);
        body->addWidget(nav_);
        stack_ = new QStackedWidget;
        body->addWidget(stack_, 1);

        // ---- 背景 ----
        auto *bg = new QWidget;
        auto *bgL = new QFormLayout(bg);
        pack_ = new QComboBox;
        for (const QString &name : QStringList{QStringLiteral("文化系の部室"), QStringLiteral("一人部屋２"),
                                               QStringLiteral("一人部屋３"), QStringLiteral("custom")}) {
            pack_->addItem(name == QLatin1String("custom") ? QStringLiteral("自定义图片…") : name, name);
        }
        pack_->setCurrentIndex(qMax(0, pack_->findData(s_.bgPack)));
        bgL->addRow(QStringLiteral("背景包"), pack_);

        mode_ = new QComboBox;
        mode_->addItem(QStringLiteral("自动（按时间）"), QStringLiteral("auto"));
        mode_->addItem(QStringLiteral("白天"), QStringLiteral("day"));
        mode_->addItem(QStringLiteral("傍晚"), QStringLiteral("evening"));
        mode_->addItem(QStringLiteral("夜晚（开灯）"), QStringLiteral("night"));
        mode_->addItem(QStringLiteral("夜晚（关灯）"), QStringLiteral("night_off"));
        mode_->setCurrentIndex(qMax(0, mode_->findData(s_.bgMode)));
        bgL->addRow(QStringLiteral("时间"), mode_);

        auto *customRow = new QHBoxLayout;
        customPath_ = new QLineEdit(s_.bgCustom);
        auto *browse = new QPushButton(QStringLiteral("浏览…"));
        customRow->addWidget(customPath_, 1);
        customRow->addWidget(browse);
        bgL->addRow(QStringLiteral("自定义图片"), customRow);

        opacity_ = new QSlider(Qt::Horizontal);
        opacity_->setRange(0, 100);
        opacity_->setValue(int(s_.bgOpacity * 100));
        bgL->addRow(QStringLiteral("背景不透明度"), opacity_);

        auto *tintRow = new QHBoxLayout;
        tintBtn_ = new QPushButton;
        tintBtn_->setFixedWidth(36);
        tintHex_ = new QLineEdit(s_.bgTint);
        tintHex_->setFixedWidth(110);
        auto setTintBtn = [this] {
            QColor c(tintHex_->text());
            tintBtn_->setStyleSheet(QStringLiteral("background:%1;border:1px solid #666;border-radius:3px;")
                                        .arg(c.isValid() ? c.name() : QStringLiteral("#000000")));
        };
        setTintBtn();
        tintRow->addWidget(tintBtn_);
        tintRow->addWidget(tintHex_);
        tintRow->addStretch();
        bgL->addRow(QStringLiteral("背景染色"), tintRow);
        tintStrength_ = new QSlider(Qt::Horizontal);
        tintStrength_->setRange(0, 100);
        tintStrength_->setValue(int(s_.bgTintStrength * 100));
        bgL->addRow(QStringLiteral("染色强度"), tintStrength_);

        preview_ = new QLabel;
        preview_->setFixedSize(320, 180);
        preview_->setScaledContents(true);
        preview_->setStyleSheet(QStringLiteral("border:1px solid #444;border-radius:4px;"));
        bgL->addRow(QStringLiteral("预览"), preview_);
        stack_->addWidget(bg);
        nav_->addItem(QStringLiteral("背景"));

        // ---- L2D ----
        auto *lw = new QWidget;
        auto *lwL = new QFormLayout(lw);
        l2dOn_ = new QCheckBox(QStringLiteral("启用立绘（大肥鱼）"));
        l2dOn_->setChecked(s_.l2dEnabled);
        lwL->addRow(l2dOn_);
        auto *scaleRow = new QHBoxLayout;
        scale_ = new QSlider(Qt::Horizontal);
        scale_->setRange(5, 800);
        scale_->setValue(int(s_.l2dScale * 100));
        scaleLabel_ = new QLabel(QString::number(s_.l2dScale, 'f', 2));
        scaleLabel_->setFixedWidth(40);
        scaleRow->addWidget(scale_, 1);
        scaleRow->addWidget(scaleLabel_);
        lwL->addRow(QStringLiteral("大小（缩放）"), scaleRow);
        connect(scale_, &QSlider::valueChanged, this, [this](int v) {
            scaleLabel_->setText(QString::number(v / 100.0, 'f', 2));
            l2dTouched_ = true;
        });
        auto *offRow = new QHBoxLayout;
        offset_ = new QSlider(Qt::Horizontal);
        offset_->setRange(-50, 50);
        offset_->setValue(int(s_.l2dOffsetY * 100));
        offsetLabel_ = new QLabel(QString::number(int(s_.l2dOffsetY * 100)) + QStringLiteral("%"));
        offsetLabel_->setFixedWidth(48);
        offRow->addWidget(offset_, 1);
        offRow->addWidget(offsetLabel_);
        lwL->addRow(QStringLiteral("垂直位置"), offRow);
        connect(offset_, &QSlider::valueChanged, this, [this](int v) {
            offsetLabel_->setText(QString::number(v) + QStringLiteral("%"));
            l2dTouched_ = true;
        });

        auto *resetBtn = new QPushButton(QStringLiteral("复位位置与大小"));
        lwL->addRow(resetBtn);
        connect(resetBtn, &QPushButton::clicked, this, [this] {
            scale_->setValue(280);
            offset_->setValue(-18);
        });

        auto *adjustBtn = new QPushButton(QStringLiteral("拖动调节位置/大小…"));
        lwL->addRow(adjustBtn);
        connect(adjustBtn, &QPushButton::clicked, this, [this] {
            accept();                       // 先应用当前设置再进入调节模式
            if (auto *w = parentWidget())
                QMetaObject::invokeMethod(w, "enterAdjustMode", Qt::QueuedConnection);
        });

        modelSel_ = new QComboBox;
        modelSel_->addItem(QStringLiteral("大肥鱼（内置）"), QStringLiteral("builtin"));
        modelSel_->addItem(QStringLiteral("第三方模型…"), QStringLiteral("custom"));
        modelSel_->setCurrentIndex(s_.l2dCustom.isEmpty() ? 0 : 1);
        lwL->addRow(QStringLiteral("模型"), modelSel_);

        auto *wideRow = new QHBoxLayout;
        l2dCustom_ = new QLineEdit(s_.l2dCustom);
        l2dCustom_->setPlaceholderText(QStringLiteral("选择 xxx.model3.json（第三方）"));
        auto *pick = new QPushButton(QStringLiteral("浏览…"));
        wideRow->addWidget(l2dCustom_, 1);
        wideRow->addWidget(pick);
        lwL->addRow(QStringLiteral("模型路径"), wideRow);
        stack_->addWidget(lw);
        nav_->addItem(QStringLiteral("立绘"));

        // ---- 终端 ----
        auto *tw = new QWidget;
        auto *twL = new QFormLayout(tw);
        fontBox_ = new QDoubleSpinBox;
        fontBox_->setRange(7, 28);
        fontBox_->setSingleStep(0.5);
        fontBox_->setValue(s_.fontSize);
        twL->addRow(QStringLiteral("字号"), fontBox_);
        auto *glassRow = new QHBoxLayout;
        glass_ = new QSlider(Qt::Horizontal);
        glass_->setRange(0, 70);
        glass_->setValue(int(s_.termGlass * 100));
        glassLabel_ = new QLabel(QString::number(int(s_.termGlass * 100)) + QStringLiteral("%"));
        glassLabel_->setFixedWidth(48);
        glassRow->addWidget(glass_, 1);
        glassRow->addWidget(glassLabel_);
        twL->addRow(QStringLiteral("文字玻璃底"), glassRow);
        connect(glass_, &QSlider::valueChanged, this, [this](int v) {
            glassLabel_->setText(QString::number(v) + QStringLiteral("%"));
        });
        auto *fgRow = new QHBoxLayout;
        fgBtn_ = new QPushButton;
        fgBtn_->setFixedWidth(36);
        fgHex_ = new QLineEdit(s_.termFg);
        fgHex_->setFixedWidth(110);
        auto setFgBtn = [this] {
            QColor c(fgHex_->text());
            fgBtn_->setStyleSheet(QStringLiteral("background:%1;border:1px solid #666;border-radius:3px;")
                                      .arg(c.isValid() ? c.name() : QStringLiteral("#ffffff")));
        };
        setFgBtn();
        fgRow->addWidget(fgBtn_);
        fgRow->addWidget(fgHex_);
        fgRow->addStretch();
        twL->addRow(QStringLiteral("文字颜色"), fgRow);
        connect(fgBtn_, &QPushButton::clicked, this, [this, setFgBtn] {
            const QColor c = QColorDialog::getColor(QColor(fgHex_->text()), this, QStringLiteral("文字颜色"));
            if (c.isValid()) { fgHex_->setText(c.name()); setFgBtn(); }
        });
        connect(fgHex_, &QLineEdit::textChanged, this, setFgBtn);

        remember_ = new QCheckBox(QStringLiteral("记住窗口大小"));
        remember_->setChecked(s_.rememberWindow);
        twL->addRow(remember_);
        auto *hint = new QLabel(QStringLiteral("背景图来自 みんちりえ（一人部屋２/３、文化系の部室），\n按时间自动切换；立绘为 大肥鱼（DeepSeek-chan）。"));
        hint->setStyleSheet(QStringLiteral("color:#888;"));
        twL->addRow(hint);
        stack_->addWidget(tw);
        nav_->addItem(QStringLiteral("终端"));

        // 关于 / 版权
        auto *about = new QWidget;
        auto *aboutL = new QVBoxLayout(about);
        auto *credit = new QLabel;
        credit->setTextFormat(Qt::RichText);
        credit->setTextInteractionFlags(Qt::TextBrowserInteraction);
        credit->setOpenExternalLinks(false);
        // 显式处理链接：默认浏览器 + 两条兜底（管理员权限下 ShellExecute 可能失败）
            connect(credit, &QLabel::linkActivated, this, [](const QString &url) {
            // 用系统默认浏览器打开；管理员权限下 ShellExecute 可能静默失败，再兜一层 rundll32
            const bool ok = QDesktopServices::openUrl(QUrl(url));
            fprintf(stderr, "donsole-t: open-url %s -> %d\n", qPrintable(url), ok ? 1 : 0);
            if (ok) return;
            QProcess::startDetached(QStringLiteral("rundll32.exe"),
                                    {QStringLiteral("url.dll,FileProtocolHandler"), url});
        });
        credit->setWordWrap(true);
        credit->setText(QStringLiteral(
            "<h3>donsole 1.2.0 / Windows</h3>"
            "<p>制作：<a href=\"https://github.com/u0-ani-nya\">悠绫</a></p>"
            "<p>大肥鱼 Live2D 模型：<a href=\"https://space.bilibili.com/13737731\">@神宫凉子</a>"
            " 和 <a href=\"https://space.bilibili.com/3546725618813315\">@霓虹猫_NeonNeko</a></p>"
            "<p>背景：<a href=\"https://min-chi.material.jp/\">みんちりえ</a></p>"
            "<p style=\"color:#888\">Live2D Cubism Core、pixi-live2d-display 遵循各自许可；"
            "ConPTY 后端来自 Windows Terminal（MIT）。</p>"));
        aboutL->addWidget(credit);
        aboutL->addStretch(1);
        stack_->addWidget(about);
        nav_->addItem(QStringLiteral("关于"));

        connect(nav_, &QListWidget::currentRowChanged, stack_, &QStackedWidget::setCurrentIndex);
        nav_->setCurrentRow(0);

        // 预览实时刷新
        auto live = [this] { updatePreview(); };
        connect(pack_, &QComboBox::currentIndexChanged, this, live);
        connect(mode_, &QComboBox::currentIndexChanged, this, live);
        connect(customPath_, &QLineEdit::textChanged, this, live);
        connect(opacity_, &QSlider::valueChanged, this, live);
        connect(tintHex_, &QLineEdit::textChanged, this, live);
        connect(tintStrength_, &QSlider::valueChanged, this, live);
        updatePreview();

        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel | QDialogButtonBox::Apply);
        root->addWidget(bb);
        connect(bb, &QDialogButtonBox::accepted, this, [this] { emit apply(result()); accept(); });
        connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(bb->button(QDialogButtonBox::Apply), &QPushButton::clicked, this, [this] { emit apply(result()); });

        connect(tintBtn_, &QPushButton::clicked, this, [this, setTintBtn] {
            const QColor c = QColorDialog::getColor(QColor(tintHex_->text()), this, QStringLiteral("背景染色"));
            if (c.isValid()) { tintHex_->setText(c.name()); setTintBtn(); }
        });
        connect(tintHex_, &QLineEdit::textChanged, this, setTintBtn);
        connect(pack_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] { updatePreview(); });
        connect(mode_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] { updatePreview(); });
        connect(browse, &QPushButton::clicked, this, [this] {
            const QString f = QFileDialog::getOpenFileName(this, QStringLiteral("选择背景图片"), QString(),
                                                           QStringLiteral("图片 (*.jpg *.jpeg *.png *.webp)"));
            if (!f.isEmpty()) { customPath_->setText(f); pack_->setCurrentIndex(pack_->findData(QStringLiteral("custom"))); }
        });
        connect(modelSel_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
            l2dCustom_->setEnabled(modelSel_->currentData().toString() == QLatin1String("custom"));
        });
        l2dCustom_->setEnabled(!s_.l2dCustom.isEmpty());
        connect(pick, &QPushButton::clicked, this, [this] {
            const QString f = QFileDialog::getOpenFileName(this, QStringLiteral("选择 Live2D 模型"), QString(),
                                                           QStringLiteral("Live2D (*.model3.json)"));
            if (!f.isEmpty()) l2dCustom_->setText(f);
        });
        updatePreview();
    }

    UiSettings result() const
    {
        UiSettings s = s_;
        s.bgPack = pack_->currentData().toString();
        s.bgMode = mode_->currentData().toString();
        s.bgCustom = customPath_->text().trimmed();
        s.bgOpacity = opacity_->value() / 100.0;
        s.l2dEnabled = l2dOn_->isChecked();
        s.l2dAnchor = QStringLiteral("center-bottom");
        if (l2dTouched_) {
            s.l2dScale = scale_->value() / 100.0;
            s.l2dOffsetY = offset_->value() / 100.0;
        } else {
            s.l2dScale = s_.l2dScale;          // 没动过就保持当前（拖动调出来的）值
            s.l2dOffsetX = s_.l2dOffsetX;
            s.l2dOffsetY = s_.l2dOffsetY;
        }
        s.l2dCustom = (modelSel_->currentData().toString() == QLatin1String("custom"))
                          ? l2dCustom_->text().trimmed() : QString();
        s.fontSize = fontBox_->value();
        s.termGlass = glass_->value() / 100.0;
        if (QColor(fgHex_->text()).isValid()) s.termFg = fgHex_->text().trimmed();
        if (QColor(tintHex_->text()).isValid()) s.bgTint = tintHex_->text().trimmed();
        s.bgTintStrength = tintStrength_->value() / 100.0;
        s.rememberWindow = remember_->isChecked();
        return s;
    }

public:
    void selectPage(int i) { if (nav_ && i >= 0) nav_->setCurrentRow(i); }

signals:
    void apply(const UiSettings &s);

private:
    void updatePreview()
    {
        UiSettings tmp = result();
        tmp.bgMode = mode_->currentData().toString();
        tmp.bgPack = pack_->currentData().toString();
        tmp.bgCustom = customPath_->text().trimmed();
        const QString f = tmp.backgroundFile(assets_);
        QPixmap src;
        if (!src.load(f)) {
            preview_->setPixmap(QPixmap());
            preview_->setText(QStringLiteral("（没有这张图）"));
            return;
        }
        // 按主窗口的叠加方式合成：底色 → 图片(按不透明度) → 染色(按强度)
        const QSize sz = preview_->size();
        QPixmap out(sz);
        out.fill(QColor(14, 18, 32));
        QPainter qp(&out);
        qp.setRenderHint(QPainter::SmoothPixmapTransform, true);
        qp.setOpacity(qBound(0.0, tmp.bgOpacity, 1.0));
        qp.drawPixmap(out.rect(), src);
        qp.setOpacity(1.0);
        QColor tint(tmp.bgTint);
        if (tint.isValid() && tmp.bgTintStrength > 0.001) {
            tint.setAlphaF(qBound(0.0, tmp.bgTintStrength, 1.0));
            qp.fillRect(out.rect(), tint);
        }
        qp.end();
        preview_->setText(QString());
        preview_->setPixmap(out);
    }

    UiSettings s_;
    QString assets_;
    QListWidget *nav_ = nullptr;
    QStackedWidget *stack_ = nullptr;
    QComboBox *pack_ = nullptr, *mode_ = nullptr;
    QLineEdit *customPath_ = nullptr, *l2dCustom_ = nullptr;
    QComboBox *modelSel_ = nullptr;
    QSlider *opacity_ = nullptr, *scale_ = nullptr, *offset_ = nullptr, *glass_ = nullptr;
    QLabel *scaleLabel_ = nullptr, *offsetLabel_ = nullptr, *glassLabel_ = nullptr;
    QPushButton *fgBtn_ = nullptr, *tintBtn_ = nullptr;
    QLineEdit *fgHex_ = nullptr, *tintHex_ = nullptr;
    QSlider *tintStrength_ = nullptr;
    bool l2dTouched_ = false;
    QCheckBox *l2dOn_ = nullptr, *remember_ = nullptr;
    QDoubleSpinBox *fontBox_ = nullptr;
    QLabel *preview_ = nullptr;
};

// ============================================================ 文字覆盖层（web l2d 模式下叠在 QWebEngineView 之上）
class PaintOverlay : public QWidget {
public:
    std::function<void(QPainter &)> draw;

    explicit PaintOverlay(QWidget *parent = nullptr) : QWidget(parent)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        setAttribute(Qt::WA_TranslucentBackground);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        if (!draw) return;
        QPainter p(this);
        draw(p);
    }
};

// ============================================================ 视图
class TermView : public QWidget {
    Q_OBJECT
public:
    Terminal *term = nullptr;
    QPixmap wallpaper;
    qreal wallpaperOpacity = 0.45;
    QString assetsDir;
    UiSettings uiSettings;
    L2dLayer *l2d_ = nullptr;
    QWebEngineView *webL2d_ = nullptr;   // 实时 l2d
    PaintOverlay *overlay_ = nullptr;
    QTimer *overlayTimer_ = nullptr;
    bool webMode_ = false;
    QString webStatePath_;
    QString webState_;
    QTimer webPoll_;
    QTimer termPush_;
    QTimer fbPush_;
    bool termDirty_ = false;
    bool adjustMode_ = false;
    QPoint adjustLast_;
    QColor baseColor = QColor(14, 18, 32);
    QFont termFont;
    QString pendingKeys_;         // 首屏之前的按键缓冲
    QString preedit_;            // 输入法组合中的文字

    explicit TermView(Terminal *t, QWidget *parent = nullptr) : QWidget(parent), term(t)
    {
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_InputMethodEnabled, true);   // 中文输入法
        setInputMethodHints(Qt::ImhNoPredictiveText);
        setMouseTracking(true);                 // 没有按键也要收到 mouseMove（视线跟随）
        setAttribute(Qt::WA_OpaquePaintEvent);
        setCursor(Qt::IBeamCursor);
        termFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        termFont.setPointSizeF(11.5);
        termFont.setStyleHint(QFont::Monospace);
        QFontMetricsF fm(termFont);
        cw_ = qMax(6.0, fm.horizontalAdvance(QLatin1Char('M')));
        ch_ = qMax(10.0, fm.height());
        connect(term, &Terminal::updated, this, [this] {
            if (!pendingKeys_.isEmpty() && term->outSeq() > 0) {
                term->writeText(pendingKeys_);
                pendingKeys_.clear();
            }
            update();
        });
        connect(term, &Terminal::titleChanged, this, [this](const QString &t) { setWindowTitle(t); });
    }

    void setWallpaper(const QString &path)
    {
        if (!wallpaper.load(path)) return;
        update();
    }

    // —— L2D 图层（背景之上、文字之下）
    bool startL2d(const QString &dir)
    {
        if (!l2d_) {
            l2d_ = new L2dLayer(this);
            connect(l2d_, &L2dLayer::updated, this, qOverload<>(&QWidget::update));
        }
        const bool ok = l2d_->load(dir);
        update();
        return ok;
    }

    // web L2D 模式下，文字由页面绘制；选区/光标画在覆盖层上才看得见
    void drawSelectionLayer(QPainter &p)
    {
        if (!term) return;
        const Screen &s = term->parser.screen;
        if (hasSel_) {
            QPoint a = selStart_, b = selEnd_;
            if (a.y() > b.y() || (a.y() == b.y() && a.x() > b.x())) std::swap(a, b);
            const QColor hl(120, 170, 255, 110);
            for (int r = qMax(0, a.y()); r <= qMin(s.rows - 1, b.y()); ++r) {
                const int from = (r == a.y()) ? a.x() : 0;
                const int to = (r == b.y()) ? b.x() : s.cols - 1;
                if (to < from) continue;
                p.fillRect(QRectF(from * cw_, r * ch_, (to - from + 1) * cw_, ch_), hl);
            }
        }
        if (!preedit_.isEmpty()) {
            QFont f = termFont;
            p.setFont(f);
            p.setPen(QColor(255, 255, 255, 235));
            const QRectF cur(s.cc * cw_, s.cr * ch_, cw_, ch_);
            p.drawText(cur, Qt::AlignVCenter | Qt::AlignLeft, preedit_);
            p.fillRect(QRectF(cur.left(), cur.bottom() - 1, preedit_.size() * cw_, 1),
                       QColor(140, 190, 255, 200));
        }
        if (s.cursorVisible) {
            QRectF cur(s.cc * cw_, s.cr * ch_, cw_, ch_);
            QColor c = s.fg ? QColor(s.fg) : QColor(kDefaultFg);
            c.setAlpha(160);
            p.fillRect(cur, c);
        }
    }

    // —— 实时 L2D：QWebEngineView 叠在壁纸之上、文字之下
    bool startWebL2d(const QUrl &url, const QString &statePath)
    {
        if (webL2d_) return true;
        auto *web = new QWebEngineView(this);
        web->setPage(new LoggingWebPage(web));
        web->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        web->setContextMenuPolicy(Qt::NoContextMenu);
        web->setFocusPolicy(Qt::NoFocus);
        if (auto *pg = web->page()) {
            pg->setBackgroundColor(Qt::transparent);
            pg->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, true);
            pg->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls, false);
        }
        web->load(url);
        setFocus(Qt::OtherFocusReason);

        webL2d_ = web;
        webMode_ = true;
        webStatePath_ = statePath;
        webState_ = QStringLiteral("idle");
        web->page()->runJavaScript(QStringLiteral("window.donsole && window.donsole.setState('idle')"));

        // 文字层不再用 Qt 控件（会被 WebEngine 的 GPU 层盖住），改为在页面里画（见 pushTerm）

        // 终端文字：推到页面里画（页面内的画布在 webgl 画布之上，z 序天然正确）
        if (!overlay_) {
            overlay_ = new PaintOverlay(this);
            overlay_->draw = [this](QPainter &p) { drawSelectionLayer(p); };
        }
        overlay_->setGeometry(rect());
        overlay_->show();
        overlay_->raise();
        if (!overlayTimer_) {
            overlayTimer_ = new QTimer(this);
            overlayTimer_->setInterval(100);
            QObject::connect(overlayTimer_, &QTimer::timeout, this, [this] {
                if (overlay_) overlay_->update();
            });
            overlayTimer_->start();
        }

        QObject::connect(term, &Terminal::updated, this, [this] { termDirty_ = true; });
        QObject::connect(web, &QWebEngineView::loadFinished, this, [this](bool ok) {
            if (!ok) return;
            termDirty_ = false;
            pushTerm();
            const QString st = webState_;      // 页面就绪后重新下发当前状态
            webState_.clear();
            setL2dState(st.isEmpty() ? QStringLiteral("idle") : st);
            adjustApply(true);
        });
        fbPush_.setInterval(500);
        QObject::connect(&fbPush_, &QTimer::timeout, this, [this] { pushTerm(); });
        fbPush_.start();
        termPush_.setInterval(40);
        QObject::connect(&termPush_, &QTimer::timeout, this, [this] {
            if (termDirty_) { termDirty_ = false; pushTerm(); }
        });
        termPush_.start();

        webPoll_.setInterval(120);
        QObject::connect(&webPoll_, &QTimer::timeout, this, &TermView::pollWebState);
        webPoll_.start();
        update();
        return true;
    }

    bool l2dWebMode() const { return webMode_; }
    QWebEngineView *webView() const { return webL2d_; }

    void layoutLayers()
    {
        if (webL2d_) webL2d_->setGeometry(rect());
        if (overlay_) overlay_->setGeometry(rect());
    }

    void setL2dState(const QString &name)
    {
        if (webMode_) {
            webState_ = name;
            if (webL2d_) webL2d_->page()->runJavaScript(
                QStringLiteral("window.donsole && window.donsole.setState('%1')").arg(name));
            return;
        }
        if (l2d_) l2d_->setState(name);
    }

    QString l2dState() const { return webMode_ ? webState_ : (l2d_ ? l2d_->state() : QString()); }
    QStringList l2dStates() const
    {
        if (webMode_) return {QStringLiteral("idle"), QStringLiteral("working"),
                              QStringLiteral("thinking"), QStringLiteral("done")};
        return l2d_ ? l2d_->states() : QStringList();
    }
    bool l2dEnabled() const { return webMode_ || (l2d_ && l2d_->enabled()); }

    QJsonObject termPayload() const
    {
        const Screen &s = term->parser.screen;
        QJsonArray lines, colors;
        for (int r = 0; r < s.rows; ++r) {
            QString line;
            for (int c = 0; c < s.cols; ++c) {
                const Cell &cell = s.grid[r][c];
                line += QString::fromUcs4(&cell.ch, 1);
                if (cellWidth(cell.ch) == 2) {
                    // 宽字符占两格：补空格，保证页面里「字符下标 == 单元格列号」
                    // （着色层按列号取字符，不补就会叠字/画方框）
                    line += QLatin1Char(' ');
                    ++c;
                }
                const int fg = cell.fg ? int(cell.fg) : 0;
                const int bg = cell.bg ? int(cell.bg) : 0;
                if (fg || bg || cell.bold) {
                    QJsonArray item{r, c, fg, bg, cell.bold ? 1 : 0};
                    colors.append(item);
                }
            }
            lines.append(line);
        }
        QJsonObject o{
            {QStringLiteral("rows"), s.rows},
            {QStringLiteral("cols"), s.cols},
            {QStringLiteral("cw"), cw_},
            {QStringLiteral("ch"), ch_},
            {QStringLiteral("font"), termFont.family()},
            {QStringLiteral("size"), ch_ * 0.82},
            {QStringLiteral("fg"), uiSettings.termFg},
            {QStringLiteral("glass"), uiSettings.termGlass},
            {QStringLiteral("lines"), lines},
            {QStringLiteral("colors"), colors},
            {QStringLiteral("cur"), QJsonArray{s.cc, s.cr, s.cursorVisible ? 1 : 0}},
            {QStringLiteral("sel"), hasSel_
                 ? QJsonArray{selStart_.y(), selStart_.x(), selEnd_.y(), selEnd_.x()}
                 : QJsonArray{}},
        };
        return o;
    }

    void pushTerm()
    {
        if (!webMode_ || !webL2d_ || !term) return;
        const QJsonObject o = termPayload();
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setTerm(%1)")
                .arg(QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact))));
    }

    void pollWebState()
    {
        if (webStatePath_.isEmpty()) return;
        QFile f(webStatePath_);
        if (!f.open(QIODevice::ReadOnly)) return;
        const QString s = QString::fromUtf8(f.readAll()).trimmed();
        f.close();
        if (!s.isEmpty() && s != webState_) setL2dState(s);
    }

    void setL2dCursor(qreal nx, qreal ny)
    {
        if (!webMode_ || !webL2d_) return;
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setCursor(%1,%2)")
                .arg(nx, 0, 'f', 3).arg(ny, 0, 'f', 3));
    }

    void applyTermStyle()
    {
        if (!webL2d_ || !webMode_) return;
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setTermStyle({fg:'%1',glass:%2})")
                .arg(uiSettings.termFg).arg(uiSettings.termGlass));
    }

    void setFontSize(double pt)
    {
        termFont.setPointSizeF(pt);
        QFontMetricsF fm(termFont);
        cw_ = qMax(6.0, fm.horizontalAdvance(QLatin1Char('M')));
        ch_ = qMax(10.0, fm.height());
        resizeToCells();
        update();
    }

    void applySettings(const UiSettings &s)
    {
        uiSettings = s;

        // 背景
        const QString f = s.backgroundFile(assetsDir);
        QPixmap pm;
        if (!f.isEmpty() && pm.load(f)) wallpaper = pm;
        wallpaperOpacity = s.bgOpacity;

        // 字号
        setFontSize(s.fontSize);
        applyTermStyle();
        update();

        // 立绘
        if (webMode_ && webL2d_) {
            webL2d_->setVisible(s.l2dEnabled);
            if (!s.l2dEnabled) {
                update();
            } else {
                if (qAbs(s.l2dScale - lastLayoutScale_) > 1e-6
                    || qAbs(s.l2dOffsetX - lastLayoutX_) > 1e-6
                    || qAbs(s.l2dOffsetY - lastLayoutY_) > 1e-6) {
                    lastLayout_.clear();
                    adjustApply(true);
                }
                if (!s.l2dCustom.isEmpty())
                    webL2d_->page()->runJavaScript(
                        QStringLiteral("window.donsole && window.donsole.loadModel('%1')")
                            .arg(QUrl::fromLocalFile(s.l2dCustom).toString()));
            }
        }
        update();
    }

public slots:
    void enterAdjustMode()
    {
        if (!webMode_ || !webL2d_) return;
        adjustMode_ = true;
        setCursor(Qt::SizeAllCursor);
        QToolTip::showText(mapToGlobal(QPoint(width() / 2, 24)),
                           QStringLiteral("拖动 = 移动　滚轮 = 缩放　Esc = 退出并保存"), this, QRect(), 4000);
    }

    void exitAdjustMode()
    {
        if (!adjustMode_) return;
        adjustMode_ = false;
        setCursor(Qt::IBeamCursor);
        uiSettings.save();
        fprintf(stderr, "donsole-t: l2d 已保存 scale=%.2f offsetX=%.3f offsetY=%.3f\n",
                uiSettings.l2dScale, uiSettings.l2dOffsetX, uiSettings.l2dOffsetY);
    }

public:
    QString lastLayout_;
    double lastLayoutScale_ = -1, lastLayoutX_ = 0, lastLayoutY_ = 0;

    void adjustApply(bool force = false)
    {
        if (!webL2d_) return;
        const QString sig = QStringLiteral("%1|%2|%3")
                                .arg(uiSettings.l2dScale).arg(uiSettings.l2dOffsetX).arg(uiSettings.l2dOffsetY);
        if (!force && sig == lastLayout_) return;
        lastLayout_ = sig;
        lastLayoutScale_ = uiSettings.l2dScale;
        lastLayoutX_ = uiSettings.l2dOffsetX;
        lastLayoutY_ = uiSettings.l2dOffsetY;
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setLayout({scale:%1,offsetX:%2,offsetY:%3})")
                .arg(uiSettings.l2dScale).arg(uiSettings.l2dOffsetX).arg(uiSettings.l2dOffsetY));
    }

    void openSettings()
    {
        SettingsDialog dlg(uiSettings, assetsDir, this);
        connect(&dlg, &SettingsDialog::apply, this, [this](const UiSettings &s) {
            applySettings(s);
            s.save();
        });
        dlg.exec();
    }

    QSize cellSize() const { return QSize(int(cw_), int(ch_)); }

    void setSelection(int r1, int c1, int r2, int c2)
    {
        selStart_ = QPoint(c1, r1);
        selEnd_ = QPoint(c2, r2);
        hasSel_ = true;
        termDirty_ = true;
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

        // —— L2D 帧图层：壁纸之上、文字之下（web 模式由 QWebEngineView 自己画）
        // 背景染色（类 Win7 玻璃）：可调颜色 + 强度
        if (uiSettings.bgTintStrength > 0.001) {
            QColor tint(uiSettings.bgTint);
            if (tint.isValid()) {
                tint.setAlphaF(qBound(0.0, uiSettings.bgTintStrength, 1.0));
                p.fillRect(rect, tint);
            }
        }

        if (!webMode_ && l2d_) {
            if (QPixmap *pm = l2d_->frame()) {
                if (!pm->isNull()) {
                    const QRectF dst = l2d_->targetRect(rect.size());
                    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
                    p.drawPixmap(dst, *pm, QRectF(pm->rect()));
                }
            }
        }

        if (!webMode_) paintForeground(p);
    }

    // 文字/选区/光标（web l2d 模式下由 PaintOverlay 调用，保证在 QWebEngineView 之上）
    void paintForeground(QPainter &p)
    {
        QRect rect = this->rect();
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

    void inputMethodEvent(QInputMethodEvent *e) override
    {
        const QString commit = e->commitString();
        if (!commit.isEmpty()) {
            term->writeText(commit);   // 已上屏的文字直接送进 pty
        }
        preedit_ = e->preeditString();
        if (overlay_) overlay_->update();
        update();
        e->accept();
    }

    QVariant inputMethodQuery(Qt::InputMethodQuery q) const override
    {
        if (q == Qt::ImEnabled) return true;
        if (q == Qt::ImHints) return int(Qt::ImhNoPredictiveText);
        if (q == Qt::ImCursorRectangle && term) {
            const Screen &s = term->parser.screen;
            return QRectF(s.cc * cw_, s.cr * ch_, cw_, ch_).toRect();
        }
        if (q == Qt::ImSurroundingText) return QString();
        return QWidget::inputMethodQuery(q);
    }

    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->key() == Qt::Key_Escape && adjustMode_) { exitAdjustMode(); return; }
        if (e->modifiers() & Qt::ControlModifier && e->modifiers() & Qt::ShiftModifier
            && e->key() == Qt::Key_L) { enterAdjustMode(); return; }
        if (e->modifiers() & Qt::ControlModifier && e->key() == Qt::Key_Comma) {
            openSettings();
            return;
        }
        if (!preedit_.isEmpty()) {          // 输入法正在组合：按键交给 IME
            e->ignore();
            return;
        }
        QByteArray out = encodeKey(e);
        if (!out.isEmpty()) {
            // shell 还没画出第一屏时先攒着：此时光标坐标还是 0,0，直接写会打到左上角
            const QString txt = QString::fromUtf8(out);
            if (term->outSeq() == 0 && pendingKeys_.size() < 256)
                pendingKeys_ += txt;
            else
                term->writeText(txt);
            e->accept();
        } else {
            QWidget::keyPressEvent(e);
        }
    }

    void resizeEvent(QResizeEvent *e) override
    {
        QWidget::resizeEvent(e);
        resizeToCells();
        layoutLayers();
        termDirty_ = true;
    }

    void wheelEvent(QWheelEvent *e) override
    {
        if (adjustMode_) {
            uiSettings.l2dScale = qBound(0.3, uiSettings.l2dScale + e->angleDelta().y() / 1200.0, 5.0);
            adjustApply();
            e->accept();
            return;
        }
        QWidget::wheelEvent(e);
    }

    void mousePressEvent(QMouseEvent *e) override
    {
        setFocus(Qt::MouseFocusReason);   // IME 跟随焦点
        if (adjustMode_) {
            if (e->button() == Qt::LeftButton) adjustLast_ = e->pos();
            return;
        }
        if (e->button() == Qt::LeftButton) {
            selecting_ = true;
            selStart_ = cellAt(e->pos());
            selEnd_ = selStart_;
            hasSel_ = true;
        termDirty_ = true;
            update();
        } else if (e->button() == Qt::MiddleButton) {
            pasteClipboard();
        }
    }

    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (adjustMode_) {
            if (e->buttons() & Qt::LeftButton) {
                const QPoint d = e->pos() - adjustLast_;
                adjustLast_ = e->pos();
                uiSettings.l2dOffsetX += d.x() / qreal(qMax(1, width()));
                uiSettings.l2dOffsetY += d.y() / qreal(qMax(1, height()));
                adjustApply();
            }
            return;
        }
        if (webMode_ && width() > 0 && height() > 0) {
            const qreal nx = (e->pos().x() / qreal(width())) * 2.0 - 1.0;
            const qreal ny = 1.0 - (e->pos().y() / qreal(height())) * 2.0;   // Cubism：上为正
            setL2dCursor(nx, ny);
        }
        if (!selecting_) return;
        const QPoint c = cellAt(e->pos());
        if (c != selEnd_) { selEnd_ = c; update(); }
    }

    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (adjustMode_) return;
        if (e->button() != Qt::LeftButton || !selecting_) return;
        selecting_ = false;
        if (selStart_ == selEnd_) hasSel_ = false;   // 单击 = 取消选中
        update();
    }

    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        if (adjustMode_) { exitAdjustMode(); return; }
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
        termDirty_ = true;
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
        menu.addSeparator();
        QAction *settings = menu.addAction(QStringLiteral("设置…"));
        settings->setShortcut(QKeySequence(QStringLiteral("Ctrl+,")));
        QAction *chosen = menu.exec(e->globalPos());
        if (chosen == copy) copySelection();
        else if (chosen == paste) pasteClipboard();
        else if (chosen == all) {
            selStart_ = QPoint(0, 0);
            selEnd_ = QPoint(term->parser.screen.cols - 1, term->parser.screen.rows - 1);
            hasSel_ = true;
        termDirty_ = true;
            update();
        } else if (chosen == clear) {
            term->write("\x0c");
        } else if (chosen == settings) {
            openSettings();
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
        termDirty_ = true;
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
    ApiServer(Terminal *t, const QString &path, TermView *v = nullptr, QObject *parent = nullptr)
        : QObject(parent), term_(t), view_(v), path_(path)
    {
        QLocalServer::removeServer(path);
        server_ = new QLocalServer(this);
#ifdef Q_OS_WIN
        // 默认的 "仅当前用户" 管道在受限环境里建不起来（GetLastError=5）
        server_->setSocketOptions(QLocalServer::WorldAccessOption);
#endif
        if (!server_->listen(path)) {
            qWarning("donsole-t: listen failed: %s", qPrintable(server_->errorString()));
#ifdef Q_OS_WIN
            qWarning("donsole-t: GetLastError()=%lu", GetLastError());
#endif
        }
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
    TermView *view_ = nullptr;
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
            term_->writeText(req.value(QStringLiteral("data")).toString());
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("ping")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("pong")},
                      {QStringLiteral("rows"), term_->rows},
                      {QStringLiteral("cols"), term_->cols}});
        } else if (op == QLatin1String("dump")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("text")},
                      {QStringLiteral("text"), term_->screenText()}});
        } else if (op == QLatin1String("type")) {
            term_->writeText(req.value(QStringLiteral("data")).toString());
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("resize")) {
            term_->resizeTo(req.value(QStringLiteral("rows")).toInt(term_->rows),
                            req.value(QStringLiteral("cols")).toInt(term_->cols));
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("exec")) {
            startExec(s, req);
        } else if (op == QLatin1String("l2d-debug")) {
            if (!view_ || !view_->webView()) { reply(s, {{QStringLiteral("op"), QStringLiteral("l2d-debug")}}); return; }
            QPointer<QLocalSocket> sp(s);
            view_->webView()->page()->runJavaScript(
                QStringLiteral("JSON.stringify(window.donsole && window.donsole.debug())"),
                [this, sp](const QVariant &v) {
                    if (sp) reply(sp, {{QStringLiteral("op"), QStringLiteral("l2d-debug")},
                                       {QStringLiteral("json"), v.toString()}});
                });
        } else if (op == QLatin1String("l2d")) {
            QJsonObject out{{QStringLiteral("op"), QStringLiteral("l2d")}};
            if (view_) {
                const QString want = req.value(QStringLiteral("state")).toString();
                if (!want.isEmpty()) view_->setL2dState(want);
                QJsonArray arr;
                for (const QString &s : view_->l2dStates()) arr.append(s);
                out.insert(QStringLiteral("states"), arr);
                out.insert(QStringLiteral("state"), view_->l2dState());
                out.insert(QStringLiteral("enabled"), view_->l2dEnabled());
            } else {
                out.insert(QStringLiteral("enabled"), false);
            }
            reply(s, out);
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
        const int timeoutMs = int(req.value(QStringLiteral("timeout")).toDouble(60) * 1000);
        // 没有 bash rc（pwsh/cmd）或前台正忙时，只能"打字 + 收输出流"
        if (!term_->usesRc() || term_->foregroundBusy()) {
            startRawExec(s, cmd, timeoutMs);
            return;
        }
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
    // QtWebEngine 要求：必须在 QApplication 之前设置
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts, true);
    // 允许 file:// 页面读取任意本地文件 —— 第三方 Live2D 模型（任意路径的 model3.json）需要
    if (qEnvironmentVariableIsEmpty("QTWEBENGINE_CHROMIUM_FLAGS")) {
        // file:// 下要读模型文件；虚拟化/远程桌面/黑名单 GPU 时软件 WebGL 需要显式允许
        qputenv("QTWEBENGINE_CHROMIUM_FLAGS",
                "--allow-file-access-from-files --enable-unsafe-swiftshader "
                "--ignore-gpu-blocklist --enable-webgl");
    }
    QApplication app(argc, argv);
    QCommandLineParser p;
    p.addHelpOption();
    p.addOption({{QStringLiteral("dir")}, QStringLiteral("state dir"), QStringLiteral("dir")});
    p.addOption({{QStringLiteral("socket")}, QStringLiteral("unix socket"), QStringLiteral("sock")});
    p.addOption({{QStringLiteral("shell")}, QStringLiteral("shell program (bash/pwsh/cmd)"), QStringLiteral("path")});
    p.addOption({{QStringLiteral("wallpaper")}, QStringLiteral("wallpaper image"), QStringLiteral("path")});
    p.addOption({{QStringLiteral("l2d")}, QStringLiteral("l2d layer dir (manifest.json)"), QStringLiteral("dir")});
    p.addOption({{QStringLiteral("l2d-live")}, QStringLiteral("live l2d page (index.html) or http url"), QStringLiteral("path")});
    p.addOption({{QStringLiteral("l2d-dump")}, QStringLiteral("dump web l2d canvas to png after N ms (debug)"), QStringLiteral("png")});
    p.addOption({{QStringLiteral("assets")}, QStringLiteral("donsole assets dir (backgrounds/ etc)"), QStringLiteral("dir")});
    p.addOption({{QStringLiteral("l2d-grab-test")}, QStringLiteral("test offscreen grab of l2d page"), QStringLiteral("png")});
    p.addOption({{QStringLiteral("snapshot")}, QStringLiteral("render one frame to png"), QStringLiteral("png")});
    p.addOption({{QStringLiteral("dump-term")}, QStringLiteral("dump terminal payload json (debug)"), QStringLiteral("json")});
    p.addOption({{QStringLiteral("settings-snapshot")}, QStringLiteral("render settings dialog to png (debug)"), QStringLiteral("png")});
    p.addOption({{QStringLiteral("geometry")}, QStringLiteral("WxH"), QStringLiteral("geom")});
    p.addOption({{QStringLiteral("headless")}, QStringLiteral("no window")});
    p.addOption({{QStringLiteral("select")}, QStringLiteral("r1,c1,r2,c2 (test)"), QStringLiteral("sel")});
    p.addOption({{QStringLiteral("copy-out")}, QStringLiteral("print selection"), QStringLiteral("path")});
    p.process(app);

    const QString stateDir = QFileInfo(p.value(QStringLiteral("dir"))).absoluteFilePath();
    QString socketPath = p.value(QStringLiteral("socket"));
    if (socketPath.isEmpty()) {
        const QString id = QString::number(qHash(stateDir), 16);
#ifdef Q_OS_WIN
        socketPath = QStringLiteral("donsole-") + id;   // 命名管道，名字里不能带路径
#else
        socketPath = QDir::tempPath() + QStringLiteral("/donsole-") + id + QStringLiteral(".sock");
#endif
    }

    Terminal term;
    const QString shellOpt = p.value(QStringLiteral("shell"));

    TermView view(&term);
    if (!p.value(QStringLiteral("wallpaper")).isEmpty())
        view.setWallpaper(p.value(QStringLiteral("wallpaper")));

    // L2D 图层：显式 --l2d 优先，否则用 <stateDir>/l2d（有 manifest.json 才启用）
    QString l2dDir = p.value(QStringLiteral("l2d"));
    if (l2dDir.isEmpty()) {
        const QString def = stateDir + QStringLiteral("/l2d");
        if (QFileInfo::exists(def + QStringLiteral("/manifest.json"))) l2dDir = def;
    }
    view.assetsDir = p.value(QStringLiteral("assets"));
    if (view.assetsDir.isEmpty()) {
        // Windows 绿色版：assets 放在 exe 旁边（或源码树里的 assets/）
        const QString appDir = QCoreApplication::applicationDirPath();
        const QStringList cands{ appDir + QStringLiteral("/assets"),
                                 appDir + QStringLiteral("/../assets"),
                                 appDir + QStringLiteral("/../../assets") };
        for (const QString &c : cands) {
            if (QFileInfo::exists(c + QStringLiteral("/backgrounds"))) { view.assetsDir = c; break; }
        }
    }

    QString liveL2d = p.value(QStringLiteral("l2d-live"));
    if (liveL2d.isEmpty()) {
        // Windows 绿色版：assets/web/index.html 在就默认开 Live2D（等价于 Linux 启动脚本的行为）
        const QString cand = view.assetsDir + QStringLiteral("/web/index.html");
        if (!view.assetsDir.isEmpty() && QFileInfo::exists(cand)) liveL2d = cand;
    }
    QString resolvedL2dUrl;
    if (!liveL2d.isEmpty()) {
        const QUrl liveUrl = liveL2d.startsWith(QLatin1String("http"))
            ? QUrl(liveL2d) : QUrl::fromLocalFile(QFileInfo(liveL2d).absoluteFilePath());
        resolvedL2dUrl = liveUrl.toString();
        const QString statePath = stateDir + QStringLiteral("/l2d/state");
        QDir().mkpath(stateDir + QStringLiteral("/l2d"));
        if (view.startWebL2d(liveUrl, statePath))
            fprintf(stderr, "donsole-t: l2d(live) url=%s state=%s\n",
                    qPrintable(liveUrl.toString()), qPrintable(statePath));
    } else if (!l2dDir.isEmpty()) {
        if (!view.startL2d(l2dDir))
            qWarning("donsole-t: l2d 未启用（缺 manifest.json 或 states 为空）: %s", qPrintable(l2dDir));
        else
            fprintf(stderr, "donsole-t: l2d dir=%s state=%s states=%s\n", qPrintable(l2dDir),
                    qPrintable(view.l2dState()), qPrintable(view.l2dStates().join(QLatin1Char(','))));
    }

    // 窗口图标：用户提供的 donsole.png（assets/icon-donsole.png）
    for (const QString &cand : QList<QString>{
             view.assetsDir + QStringLiteral("/icon-donsole.png"),
             QCoreApplication::applicationDirPath() + QStringLiteral("/../assets/icon-donsole.png"),
             QCoreApplication::applicationDirPath() + QStringLiteral("/assets/icon-donsole.png")}) {
        if (!QFile::exists(cand)) continue;
        const QIcon ic(cand);
        if (!ic.isNull()) { app.setWindowIcon(ic); break; }
    }
    view.uiSettings = UiSettings::load();
    view.applySettings(view.uiSettings);
    view.setWindowTitle(QStringLiteral("donsole"));

    if (!p.value(QStringLiteral("geometry")).isEmpty()) {
        const QStringList wh = p.value(QStringLiteral("geometry")).split(QLatin1Char('x'));
        if (wh.size() == 2) view.resize(wh[0].toInt(), wh[1].toInt());
    } else {
        view.resize(1100, 700);
    }

    // 按窗口实际大小算行列再启动 shell：避免 ConPTY 先按 30x100 建立、再重排导致
    // PSReadLine 光标坐标错位（刚开窗口输入的字符会跑到左上角）
    view.resizeToCells();
    if (!term.start(stateDir, shellOpt)) {
        qCritical("donsole-t: 无法启动 shell");
        QMessageBox::critical(nullptr, QStringLiteral("donsole"),
                              QStringLiteral("无法启动 shell：%1\n\n可以用 --shell 指定，例如 --shell cmd.exe")
                                  .arg(shellOpt.isEmpty() ? Terminal::resolveShell() : shellOpt));
        return 2;
    }

    ApiServer api(&term, socketPath, &view);

    if (!p.value(QStringLiteral("settings-snapshot")).isEmpty()) {
        const QString out = p.value(QStringLiteral("settings-snapshot"));
        QTimer::singleShot(600, &app, [&view, out, &app] {
            auto *dlg = new SettingsDialog(view.uiSettings, view.assetsDir);
            const int page = qEnvironmentVariableIntValue("DONSOLE_SETTINGS_PAGE");
            dlg->selectPage(page);
            dlg->show();
            QTimer::singleShot(900, &app, [dlg, out, &app] {
                const QPixmap pm = dlg->grab();
                const bool ok = !pm.isNull() && pm.save(out);
                fprintf(stderr, "settings shot: %dx%d saved=%d -> %s\n",
                        pm.width(), pm.height(), ok ? 1 : 0, qPrintable(out));
                dlg->close();
                QCoreApplication::quit();
            });
        });
        return app.exec();
    }

    if (!p.value(QStringLiteral("dump-term")).isEmpty()) {
        const QString out = p.value(QStringLiteral("dump-term"));
        QTimer::singleShot(2500, &app, [&view, &term, &app, out] {
            term.writeText(QStringLiteral("echo 中文ABC你好\r"));
            QTimer::singleShot(1800, &app, [&view, out] {
                QFile f(out);
                if (f.open(QIODevice::WriteOnly | QIODevice::Truncate))
                    f.write(QJsonDocument(view.termPayload()).toJson(QJsonDocument::Indented));
                QCoreApplication::quit();
            });
        });
        return app.exec();
    }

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

    if (!p.value(QStringLiteral("l2d-grab-test")).isEmpty()) {
        auto *hidden = new QWebEngineView;
        hidden->setPage(new LoggingWebPage(hidden));
        hidden->resize(900, 600);
        hidden->page()->setBackgroundColor(Qt::transparent);
        hidden->page()->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, true);
        const QString grabTarget = resolvedL2dUrl.isEmpty()
            ? p.value(QStringLiteral("l2d-live")) : resolvedL2dUrl;
        hidden->load(QUrl(grabTarget));
        const QString out = p.value(QStringLiteral("l2d-grab-test"));
        QTimer::singleShot(7000, &app, [hidden, out] {
            const QPixmap pm = hidden->grab();
            const bool ok = !pm.isNull() && pm.save(out);
            fprintf(stderr, "grab: %dx%d null=%d saved=%d -> %s\n",
                    pm.width(), pm.height(), pm.isNull() ? 1 : 0, ok ? 1 : 0, qPrintable(out));
            QCoreApplication::quit();
        });
        return app.exec();
    }

    if (!p.value(QStringLiteral("l2d-dump")).isEmpty() && view.webView()) {
        const QString out = p.value(QStringLiteral("l2d-dump"));
        QTimer::singleShot(6000, &app, [&view, out] {
            view.webView()->page()->runJavaScript(
                QStringLiteral("(function(){try{return document.getElementById('c').toDataURL('image/png')}catch(e){return 'ERR '+e}})()"),
                [out](const QVariant &v) {
                    QString d = v.toString();
                    const int comma = d.indexOf(QLatin1Char(','));
                    if (comma > 0) d = d.mid(comma + 1);
                    QByteArray ba = QByteArray::fromBase64(d.toLatin1());
                    QFile f(out);
                    if (f.open(QIODevice::WriteOnly)) f.write(ba);
                    fprintf(stderr, "donsole-t: l2d canvas dumped %lld bytes -> %s\n",
                            (long long)ba.size(), qPrintable(out));
                    QCoreApplication::quit();
                });
        });
    }

    if (!p.isSet(QStringLiteral("headless"))) view.show();
    return app.exec();
}

#include "main.moc"
