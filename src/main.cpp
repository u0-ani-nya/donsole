// donsole-t —— 独立终端窗口（Qt6 / C++，跨 Linux、macOS、Windows）
#include "screen.h"
#include <QLocalServer>
#include <QLocalSocket>
#include <QThread>
#include <QRandomGenerator>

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

#else
// 非 Windows：没有 ANSI 代码页的概念，直接用本地编码兜底（mbcs_ 在 POSIX 下恒为 false）
static QString u16FromAnsi(const QByteArray &b) { return QString::fromLocal8Bit(b); }
static QByteArray ansiFromU16(const QString &s) { return s.toLocal8Bit(); }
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


#ifdef Q_OS_WIN
#include <windows.h>
#include <tlhelp32.h>
#include <userenv.h>

static FILE *donLogFile()
{
    static FILE *f = nullptr;
    static bool tried = false;
    if (tried) return f;
    tried = true;
    const QString path = QCoreApplication::applicationDirPath() + QStringLiteral("/donsole-debug.log");
    f = fopen(path.toLocal8Bit().constData(), "a");
    return f;
}
#define DONLOG(...) do { FILE *f_ = donLogFile(); if (f_) { fprintf(f_, __VA_ARGS__); fflush(f_); } fprintf(stderr, __VA_ARGS__); } while (0)

static DWORD curProcessIL()
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return 0;
    DWORD need = 0, rid = 0;
    GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &need);
    if (need) {
        QByteArray buf(int(need), 0);
        if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), need, &need)) {
            auto *tml = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(buf.data());
            if (tml->Label.Sid) {
                const DWORD *sub = GetSidSubAuthority(tml->Label.Sid, *GetSidSubAuthorityCount(tml->Label.Sid) - 1);
                if (sub) rid = *sub;
            }
        }
    }
    CloseHandle(tok);
    return rid;
}

static DWORD pidIL(DWORD pid)
{
    if (!pid) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    HANDLE tok = nullptr;
    DWORD rid = 0;
    if (OpenProcessToken(h, TOKEN_QUERY, &tok)) {
        DWORD need = 0;
        GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &need);
        if (need) {
            QByteArray buf(int(need), 0);
            if (GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), need, &need)) {
                auto *tml = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(buf.data());
                if (tml->Label.Sid) {
                    const DWORD *sub = GetSidSubAuthority(tml->Label.Sid, *GetSidSubAuthorityCount(tml->Label.Sid) - 1);
                    if (sub) rid = *sub;
                }
            }
        }
        CloseHandle(tok);
    }
    CloseHandle(h);
    return rid;
}

static DWORD findExplorerPid2()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring n(pe.szExeFile);
            for (auto &c : n) c = wchar_t(towlower(c));
            if (n == L"explorer.exe") { pid = pe.th32ProcessID; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

// 方法 B：复制 explorer(Medium) 令牌 + 当前用户的真实环境块 → Medium 进程
static bool launchUnelevated(const QString &exe, const QStringList &args)
{
    const DWORD pid = findExplorerPid2();
    if (!pid) { DONLOG("donsole-t: 找不到 explorer.exe\n"); return false; }
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) { DONLOG("donsole-t: OpenProcess(explorer) 失败 %lu\n", GetLastError()); return false; }
    HANDLE tok = nullptr, dup = nullptr;
    bool ok = OpenProcessToken(hp, TOKEN_DUPLICATE | TOKEN_QUERY, &tok) != 0;
    CloseHandle(hp);
    if (!ok) { DONLOG("donsole-t: OpenProcessToken 失败 %lu\n", GetLastError()); return false; }
    ok = DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &dup) != 0;
    CloseHandle(tok);
    if (!ok) { DONLOG("donsole-t: DuplicateTokenEx 失败 %lu\n", GetLastError()); return false; }

    LPVOID envBlock = nullptr;
    CreateEnvironmentBlock(&envBlock, dup, FALSE);

    QString cmd = QStringLiteral("\"%1\"").arg(exe);
    for (const QString &a : args) cmd += QStringLiteral(" \"%1\"").arg(a);
    std::wstring cmdW = cmd.toStdWString();
    const std::wstring exeW = exe.toStdWString();
    const std::wstring cwdW = QCoreApplication::applicationDirPath().toStdWString();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    ok = CreateProcessWithTokenW(dup, LOGON_WITH_PROFILE, exeW.c_str(), cmdW.data(),
                                 CREATE_UNICODE_ENVIRONMENT, envBlock, cwdW.c_str(), &si, &pi) != 0;
    if (envBlock) DestroyEnvironmentBlock(envBlock);
    if (ok) {
        DONLOG("donsole-t: 降权 GUI 已启动 pid=%lu\n", pi.dwProcessId);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    } else {
        DONLOG("donsole-t: CreateProcessWithTokenW 失败 %lu\n", GetLastError());
    }
    CloseHandle(dup);
    return ok;
}

// 把当前进程放进一个 “关掉 job 句柄就杀光成员” 的 job 对象。
// 只给 GUI 进程用：它启动的 QtWebEngineProcess / 本地 ConPTY shell 都会成为 job 成员，
// 于是进程被 taskkill、崩溃、或被上层杀掉时，这些子进程会跟着消失，不会留下孤儿
// （之前就留过 1 GB 的 QtWebEngineProcess，把可用内存压到 2 GB 以下）。
// 句柄故意不关：进程退出时系统关掉它 -> job 关闭 -> 成员全部终止。
static void ensureChildrenDieWithUs()
{
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        DONLOG("donsole-t: CreateJobObject 失败 %lu（不启用子进程回收）\n", GetLastError());
        return;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        DONLOG("donsole-t: SetInformationJobObject 失败 %lu\n", GetLastError());
        CloseHandle(job);
        return;
    }
    if (!AssignProcessToJobObject(job, GetCurrentProcess())) {
        // 常见于已经处在别人的 job 里（沙箱/终端托管）；Windows 8+ 支持嵌套 job，
        // 失败不影响功能，只是没有孤儿回收。
        DONLOG("donsole-t: AssignProcessToJobObject 失败 %lu（子进程不会随本进程回收）\n", GetLastError());
        CloseHandle(job);
        return;
    }
    DONLOG("donsole-t: Job Object 已启用：子进程随本进程退出\n");
}

// 崩溃时把异常码、地址和所在模块写进 donsole-debug.log（0xc0000409 这类 abort/fastfail
// 在事件查看器里只看到 ucrtbase.dll，看不出是哪段代码；有了模块+偏移才好定位）。
static LONG WINAPI donCrashFilter(EXCEPTION_POINTERS *ep)
{
    const DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
    void *addr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    wchar_t mod[MAX_PATH] = L"?";
    long long off = 0;
    HMODULE hm = nullptr;
    if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                       | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(addr), &hm)) {
        GetModuleFileNameW(hm, mod, MAX_PATH);
        off = static_cast<long long>(reinterpret_cast<char *>(addr) - reinterpret_cast<char *>(hm));
    }
    DONLOG("donsole-t: 未处理异常 code=0x%08lx addr=%p module=%ls +0x%llx\n",
           code, addr, mod, off);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

#ifndef Q_OS_WIN
#define DONLOG(...) do { } while (0)   // 非 Windows 没有 donsole-debug.log
#endif

// Qt 的 qWarning/qFatal 也写进同一个日志：qFatal 会 abort，日志里就留得下那句话。
static void donQtMessageHandler(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    DONLOG("donsole-t: qt[%d] %s\n", int(type), qPrintable(msg));
    if (type == QtFatalMsg) abort();
}



class Pty : public QObject {
    Q_OBJECT
public:
    explicit Pty(QObject *parent = nullptr) : QObject(parent) {}
    ~Pty() override { closePty(); }

    bool start(const QString &program, const QStringList &args, const QString &cwd,
               const QHash<QString, QString> &env, int rows, int cols);
    void write(const QByteArray &data);
    void resize(int rows, int cols);
    bool startRemote(const QString &pipeName);
    bool startServer(const QString &pipeName);
    // 分裂模式多窗格：所有窗格共用一个管道，帧里带 pane id
    bool attachShared(const QString &pipeName, int paneId);
    void setPaneId(int id) { paneId_ = id; }
    int paneId() const { return paneId_; }
    void sendFrame(char type, const QByteArray &payload = {});
    static QLocalSocket *&shared()
    {
        static QLocalSocket *s = nullptr;
        return s;
    }
    static QByteArray &sharedRx()
    {
        static QByteArray b;
        return b;
    }
    static QHash<int, Pty *> &peers()
    {
        static QHash<int, Pty *> h;
        return h;
    }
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
    // 分裂模式（管理员 High host + Medium GUI）：非空时按键/输出走命名管道，而不是本机 pty
    QLocalSocket *remote_ = nullptr;
    QByteArray rx_;
    int paneId_ = 1;
#ifdef Q_OS_WIN
    HANDLE pipeIn_ = nullptr, pipeOut_ = nullptr, hpc_ = nullptr;
    PROCESS_INFORMATION pi_{};
    QThread *reader_ = nullptr;
    static DWORD WINAPI readerThread(LPVOID param);
#endif
};


// ===== 分裂模式：命名管道帧协议 type(1)+pane(1)+len(u32 LE)+payload =====
// 'I' 输入 / 'D' 输出 / 'R' resize / 'X' 退出 / 'C' 新建窗格
void Pty::sendFrame(char type, const QByteArray &payload)
{
    QLocalSocket *sock = remote_ ? remote_ : shared();
    if (!sock || sock->state() != QLocalSocket::ConnectedState) return;
    QByteArray b;
    b.append(type);
    b.append(char(paneId_ & 0xff));
    const quint32 n = quint32(payload.size());
    b.append(char(n & 0xff)); b.append(char((n >> 8) & 0xff));
    b.append(char((n >> 16) & 0xff)); b.append(char((n >> 24) & 0xff));
    b.append(payload);
    sock->write(b);
    sock->flush();
}

// 共享管道的读循环：按 pane id 把输出/退出分发给各窗格的 Pty
static void ptyPumpShared()
{
    QLocalSocket *sock = Pty::shared();
    if (!sock) return;
    QByteArray &rx = Pty::sharedRx();
    rx += sock->readAll();
    while (rx.size() >= 6) {
        const char type = rx.at(0);
        const int pane = quint8(rx.at(1));
        const quint32 n = quint32(quint8(rx.at(2))) | (quint32(quint8(rx.at(3))) << 8)
                        | (quint32(quint8(rx.at(4))) << 16) | (quint32(quint8(rx.at(5))) << 24);
        if (quint32(rx.size()) < 6 + n) break;
        const QByteArray pl = rx.mid(6, int(n));
        rx.remove(0, 6 + int(n));
        Pty *p = Pty::peers().value(pane);
        if (!p) continue;
        if (type == 0x44) emit p->dataReady(pl);
        else if (type == 0x58) emit p->exited();
    }
}

bool Pty::attachShared(const QString &pipeName, int paneId)
{
    paneId_ = paneId;
    peers().insert(paneId_, this);
    if (!shared()) {
        auto *srv = new QLocalServer(this);
        srv->setSocketOptions(QLocalServer::WorldAccessOption);
        if (!srv->listen(pipeName)) {
            fprintf(stderr, "donsole-t: GUI listen %s failed: %s\n",
                    qPrintable(pipeName), qPrintable(srv->errorString()));
            peers().remove(paneId_);
            return false;
        }
        fprintf(stderr, "donsole-t: GUI listening %s, waiting for pty host...\n", qPrintable(pipeName));
        if (!srv->waitForNewConnection(20000)) {
            fprintf(stderr, "donsole-t: 等不到 pty host\n");
            peers().remove(paneId_);
            return false;
        }
        QLocalSocket *sock = srv->nextPendingConnection();
        if (!sock) { peers().remove(paneId_); return false; }
        shared() = sock;
        sharedRx().clear();
        QObject::connect(sock, &QLocalSocket::readyRead, srv, [] { ptyPumpShared(); });
        QObject::connect(sock, &QLocalSocket::disconnected, srv, [] {
            // host 没了：所有窗格都算退出
            const QList<int> ids = Pty::peers().keys();
            for (int id : ids) {
                if (Pty *p = Pty::peers().take(id)) emit p->exited();
            }
            Pty::shared() = nullptr;
        });
        fprintf(stderr, "donsole-t: pty host connected (shared)\n");
    }
    // 让 host 为这个窗格开一个 shell（第一个窗格 host 已经起好，重复无妨：host 会跳过已存在的 id）
    sendFrame(0x43);
    return true;
}

static void ptyPumpFrames(Pty *self, QLocalSocket *sock, QByteArray *rx)
{
    *rx += sock->readAll();
    while (rx->size() >= 5) {
        const char type = rx->at(0);
        const quint32 n = quint32(quint8(rx->at(1))) | (quint32(quint8(rx->at(2))) << 8)
                        | (quint32(quint8(rx->at(3))) << 16) | (quint32(quint8(rx->at(4))) << 24);
        if (quint32(rx->size()) < 5 + n) break;
        const QByteArray pl = rx->mid(5, int(n));
        rx->remove(0, 5 + int(n));
        if (type == 0x44) emit self->dataReady(pl);
        else if (type == 0x58) emit self->exited();
    }
}

bool Pty::startRemote(const QString &pipeName)
{
    remote_ = new QLocalSocket(this);
    for (int i = 0; i < 40; ++i) {
        remote_->connectToServer(pipeName);
        if (remote_->waitForConnected(500)) break;
        QThread::msleep(250);
    }
    if (remote_->state() != QLocalSocket::ConnectedState) {
        fprintf(stderr, "donsole-t: host 连不上 GUI 管道 %s\n", qPrintable(pipeName));
        delete remote_; remote_ = nullptr; return false;
    }
    fprintf(stderr, "donsole-t: host 已连上 GUI %s\n", qPrintable(pipeName));
    QObject::connect(remote_, &QLocalSocket::readyRead, this, [this] { ptyPumpFrames(this, remote_, &rx_); });
    QObject::connect(remote_, &QLocalSocket::disconnected, this, [this] { emit exited(); });
    return true;
}

bool Pty::startServer(const QString &pipeName)
{
    auto *srv = new QLocalServer(this);
    srv->setSocketOptions(QLocalServer::WorldAccessOption);
    if (!srv->listen(pipeName)) {
        fprintf(stderr, "donsole-t: GUI listen %s failed: %s\n",
                qPrintable(pipeName), qPrintable(srv->errorString()));
        return false;
    }
    fprintf(stderr, "donsole-t: GUI listening %s, waiting for pty host...\n", qPrintable(pipeName));
    if (!srv->waitForNewConnection(20000)) {
        fprintf(stderr, "donsole-t: 等不到 pty host\n");
        return false;
    }
    remote_ = srv->nextPendingConnection();
    if (!remote_) return false;
    fprintf(stderr, "donsole-t: pty host connected\n");
    QObject::connect(remote_, &QLocalSocket::readyRead, this, [this] { ptyPumpFrames(this, remote_, &rx_); });
    QObject::connect(remote_, &QLocalSocket::disconnected, this, [this] { emit exited(); });
    return true;
}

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
    if (remote_ || (shared() && peers().value(paneId_) == this)) { sendFrame(0x49, data); return; }
    if (fd_ >= 0) { ssize_t n = ::write(fd_, data.constData(), size_t(data.size())); Q_UNUSED(n); }
}

void Pty::resize(int rows, int cols)
{
    if (remote_ || (shared() && peers().value(paneId_) == this)) { QByteArray pl; pl.append(char(rows & 0xff)); pl.append(char((rows >> 8) & 0xff)); pl.append(char(cols & 0xff)); pl.append(char((cols >> 8) & 0xff)); sendFrame(0x52, pl); return; }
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
    if (remote_) { sendFrame(0x58); remote_->disconnectFromServer(); remote_->deleteLater(); remote_ = nullptr; return; }
    if (shared() && peers().value(paneId_) == this) {
        sendFrame(0x58);          // 让 host 关掉这个窗格的 shell
        peers().remove(paneId_);
        return;
    }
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
    if (remote_ || (shared() && peers().value(paneId_) == this)) { sendFrame(0x49, data); return; }
    if (pipeIn_) { DWORD n = 0; WriteFile(pipeIn_, data.constData(), DWORD(data.size()), &n, nullptr); }
}

void Pty::resize(int rows, int cols)
{
    if (remote_ || (shared() && peers().value(paneId_) == this)) { QByteArray pl; pl.append(char(rows & 0xff)); pl.append(char((rows >> 8) & 0xff)); pl.append(char(cols & 0xff)); pl.append(char((cols >> 8) & 0xff)); sendFrame(0x52, pl); return; }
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
    if (remote_) { sendFrame(0x58); remote_->disconnectFromServer(); remote_->deleteLater(); remote_ = nullptr; return; }
    if (shared() && peers().value(paneId_) == this) {
        sendFrame(0x58);          // 让 host 关掉这个窗格的 shell
        peers().remove(paneId_);
        return;
    }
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
    int wantRows_ = 30, wantCols_ = 100;   // resize 合并：等稳定后再应用
    QTimer resizeTimer_;
    QString title;

    explicit Terminal(QObject *parent = nullptr) : QObject(parent)
    {
        // 窗口最大化/拖拽时 Windows 会连续发很多 resize；每发一次都会让 shell 重画提示符，
        // 屏幕上就会堆满重复的 "PS ...>"。把 PTY 的 resize 合并成「停手 150ms 后一次」。
        resizeTimer_.setSingleShot(true);
        resizeTimer_.setInterval(150);
        QObject::connect(&resizeTimer_, &QTimer::timeout, this, [this] { applyPendingResize(); });
    }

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
    void setRemotePipe(const QString &n) { remotePipe_ = n; }
    void setRemotePane(int id) { remotePane_ = id; }
    Pty *rawPty() { return &pty_; }

    bool start(const QString &stateDir, const QString &shell = QString())
    {
        if (!remotePipe_.isEmpty()) {
            pty_.setPaneId(remotePane_);
            if (!pty_.attachShared(remotePipe_, remotePane_)) {
                fprintf(stderr, "donsole-t: pty host 不可用，回退本地 pty\n");
                remotePipe_.clear();
            } else {
                connect(&pty_, &Pty::dataReady, this, &Terminal::onData);
                connect(&pty_, &Pty::exited, this, &Terminal::exited);
                pty_.resize(rows, cols);
                return true;
            }
        }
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

    // 尺寸变化先记账，等不再变化（150ms）再真正 resize PTY，避免连续 resize 让 shell 刷屏
    void resizeTo(int r, int c)
    {
        r = qMax(2, r);
        c = qMax(4, c);
        if (r == rows && c == cols && !resizeTimer_.isActive()) return;
        wantRows_ = r;
        wantCols_ = c;
        resizeTimer_.start();
    }

    // 立即应用（启动时给 shell 一个正确初始大小，不能等）
    void resizeNow(int r, int c)
    {
        wantRows_ = qMax(2, r);
        wantCols_ = qMax(4, c);
        resizeTimer_.stop();
        applyPendingResize();
    }

    void applyPendingResize()
    {
        if (wantRows_ == rows && wantCols_ == cols) return;
        rows = wantRows_;
        cols = wantCols_;
        parser.screen.resize(rows, cols);
        pty_.resize(rows, cols);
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
                if (cellWidth(ch) == 2) ++c;   // 宽字符占两格，跳过续格（不要补空格，API 文本要干净）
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
    QString remotePipe_;
    int remotePane_ = 1;        // 分裂模式下的窗格 id（host 按它路由）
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
    QString termFg = QStringLiteral("#e2e8f4");
    QString termFontFamily;            // 字体族（黑体/微软雅黑/方正喵呜/华康少女…），空 = 系统等宽
    int termWeight = 400;              // 400 常规 / 500 中等 / 700 加粗
    bool termShadow = true;            // 文字阴影（不是全局黑底）
    double termShadowStrength = 0.9;   // 阴影不透明度 0..1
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
        s.termFg = t.value(QStringLiteral("fg")).toString(s.termFg);
        s.termFontFamily = t.value(QStringLiteral("font")).toString(s.termFontFamily);
        s.termWeight = t.value(QStringLiteral("weight")).toInt(s.termWeight);
        s.termShadow = t.value(QStringLiteral("shadow")).toBool(s.termShadow);
        s.termShadowStrength = t.value(QStringLiteral("shadowStrength")).toDouble(s.termShadowStrength);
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
                      {QStringLiteral("fg"), termFg},
                      {QStringLiteral("font"), termFontFamily},
                      {QStringLiteral("weight"), termWeight},
                      {QStringLiteral("shadow"), termShadow},
                      {QStringLiteral("shadowStrength"), termShadowStrength},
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
            l2dTouched_ = true;
            resetX_ = true;          // 复位位置：X 也要归零（Y 由滑杆带回 -18%）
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
        // 字体族：列出系统里装了的字体（黑体 / 微软雅黑 / 方正喵呜 / 华康少女…都能选）
        termFont_ = new QFontComboBox;
        if (!s_.termFontFamily.isEmpty()) termFont_->setCurrentFont(QFont(s_.termFontFamily));
        twL->addRow(QStringLiteral("字体"), termFont_);

        weight_ = new QComboBox;
        weight_->addItem(QStringLiteral("常规"), 400);
        weight_->addItem(QStringLiteral("中等"), 500);
        weight_->addItem(QStringLiteral("加粗"), 700);
        {
            const int idx = weight_->findData(s_.termWeight);
            weight_->setCurrentIndex(idx >= 0 ? idx : 0);
        }
        twL->addRow(QStringLiteral("字重"), weight_);

        auto *shadowRow = new QHBoxLayout;
        shadow_ = new QCheckBox(QStringLiteral("启用"));
        shadow_->setChecked(s_.termShadow);
        shadowSlider_ = new QSlider(Qt::Horizontal);
        shadowSlider_->setRange(0, 100);
        shadowSlider_->setValue(int(s_.termShadowStrength * 100));
        shadowLabel_ = new QLabel(QString::number(int(s_.termShadowStrength * 100)) + QStringLiteral("%"));
        shadowLabel_->setFixedWidth(48);
        shadowRow->addWidget(shadow_);
        shadowRow->addWidget(shadowSlider_, 1);
        shadowRow->addWidget(shadowLabel_);
        twL->addRow(QStringLiteral("文字阴影"), shadowRow);
        shadowSlider_->setEnabled(shadow_->isChecked());
        connect(shadow_, &QCheckBox::toggled, shadowSlider_, &QWidget::setEnabled);
        connect(shadowSlider_, &QSlider::valueChanged, this, [this](int v) {
            shadowLabel_->setText(QString::number(v) + QStringLiteral("%"));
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
        // 显式处理链接：默认浏览器 + （Windows）管理员权限下的 rundll32 兜底
        connect(credit, &QLabel::linkActivated, this, [](const QString &url) {
            const bool ok = QDesktopServices::openUrl(QUrl(url));
            fprintf(stderr, "donsole-t: open-url %s -> %d\n", qPrintable(url), ok ? 1 : 0);
            if (ok) return;
#ifdef Q_OS_WIN
            // 管理员权限下 ShellExecute 可能静默失败，再兜一层 rundll32（仅 Windows）
            QProcess::startDetached(QStringLiteral("rundll32.exe"),
                                    {QStringLiteral("url.dll,FileProtocolHandler"), url});
#else
            Q_UNUSED(url);
#endif
        });
        credit->setWordWrap(true);
        // 版本/平台跟着实际构建走（Linux 上不能再写 Windows）
        QString platName = QStringLiteral("Linux");
#ifdef Q_OS_WIN
        platName = QStringLiteral("Windows");
#elif defined(Q_OS_MACOS)
        platName = QStringLiteral("macOS");
#endif
        QString creditHtml = QStringLiteral(
            "<h3>donsole 1.5-fix / %1</h3>"
            "<p>制作：<a href=\"https://github.com/u0-ani-nya\">悠绫</a></p>"
            "<p>大肥鱼 Live2D 模型：<a href=\"https://space.bilibili.com/13737731\">@神宫凉子</a>"
            " 和 <a href=\"https://space.bilibili.com/3546725618813315\">@霓虹猫_NeonNeko</a></p>"
            "<p>背景：<a href=\"https://min-chi.material.jp/\">みんちりえ</a></p>"
            "<p style=\"color:#888\">Live2D Cubism Core、pixi-live2d-display 遵循各自许可").arg(platName);
#ifdef Q_OS_WIN
        creditHtml += QStringLiteral("；ConPTY 后端来自 Windows Terminal（MIT）");
#endif
        creditHtml += QStringLiteral("。</p>");
        credit->setText(creditHtml);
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
            if (resetX_) s.l2dOffsetX = 0.0;
        } else {
            s.l2dScale = s_.l2dScale;          // 没动过就保持当前（拖动调出来的）值
            s.l2dOffsetX = s_.l2dOffsetX;
            s.l2dOffsetY = s_.l2dOffsetY;
        }
        s.l2dCustom = (modelSel_->currentData().toString() == QLatin1String("custom"))
                          ? l2dCustom_->text().trimmed() : QString();
        s.fontSize = fontBox_->value();
        if (QColor(fgHex_->text()).isValid()) s.termFg = fgHex_->text().trimmed();
        s.termFontFamily = termFont_->currentFont().family();
        s.termWeight = weight_->currentData().toInt();
        s.termShadow = shadow_->isChecked();
        s.termShadowStrength = shadowSlider_->value() / 100.0;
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
    QSlider *opacity_ = nullptr, *scale_ = nullptr, *offset_ = nullptr;
    QLabel *scaleLabel_ = nullptr, *offsetLabel_ = nullptr;
    QFontComboBox *termFont_ = nullptr;
    QComboBox *weight_ = nullptr;
    QCheckBox *shadow_ = nullptr;
    QSlider *shadowSlider_ = nullptr;
    QLabel *shadowLabel_ = nullptr;
    QPushButton *fgBtn_ = nullptr, *tintBtn_ = nullptr;
    QLineEdit *fgHex_ = nullptr, *tintHex_ = nullptr;
    QSlider *tintStrength_ = nullptr;
    bool l2dTouched_ = false;
    bool resetX_ = false;
    QCheckBox *l2dOn_ = nullptr, *remember_ = nullptr;
    QDoubleSpinBox *fontBox_ = nullptr;
    QLabel *preview_ = nullptr;
};

// ============================================================ 视图
class TermView : public QWidget {
    Q_OBJECT
public:
    Terminal *term = nullptr;
    QPixmap wallpaper;
    QString wallpaperPath_;       // web 模式下把这张图交给页面当背景
    qreal wallpaperOpacity = 0.45;
    QString assetsDir;
    UiSettings uiSettings;
    L2dLayer *l2d_ = nullptr;
    QWebEngineView *webL2d_ = nullptr;   // 实时 l2d
    bool webMode_ = false;
    QString webStatePath_;
    QString webState_;
    bool firstStatePoll_ = true;
    QDateTime webStateMtime_;          // state 文件的最后生效时间（只认变化）
    QString appliedL2dModel_;          // 当前已下发的模型（""=内置大肥鱼）
    QTimer webPoll_;
    QTimer termPush_;
    QTimer fbPush_;
    QTimer cursorPush_;                // 视线跟随限流（30fps）
    qreal cursorX_ = 0, cursorY_ = -1;
    qreal cursorSentX_ = 1e9, cursorSentY_ = 1e9;
    QByteArray lastTermJson_;          // 上次推给页面的终端内容（没变化就不重画）
    bool termDirty_ = false;
    bool adjustMode_ = false;
    QPoint adjustLast_;
    QColor baseColor = QColor(14, 18, 32);
    // ---- 标题状态 ----
    QString sessionName_;      // 由 API 传入；空 = 未连接
    QString sessionState_;     // idle / working / thinking / done / offline
    QTimer titleTimer_;
    int spinnerFrame_ = 0;
    QString titleIconKey_;       // 当前图标状态（offline/busy/idle），避免每帧重画
    QIcon baseIcon_;             // 程序图标，状态色点画在它右下角
    QFont termFont;
    QString pendingKeys_;         // 首屏之前的按键缓冲
    QString preedit_;            // 输入法组合中的文字

    explicit TermView(Terminal *t, QWidget *parent = nullptr) : QWidget(parent), term(t)
    {
        setFocusPolicy(Qt::StrongFocus);
        setAcceptDrops(true);
        setAttribute(Qt::WA_InputMethodEnabled, true);   // 中文输入法
        setInputMethodHints(Qt::ImhNoPredictiveText);
        setMouseTracking(true);                 // 没有按键也要收到 mouseMove（视线跟随）
        setAttribute(Qt::WA_OpaquePaintEvent);
        setCursor(Qt::IBeamCursor);
        termFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        termFont.setPointSizeF(11.5);
        termFont.setStyleHint(QFont::Monospace);
        QFontMetricsF fm(termFont);
        cw_ = qMax(6.0, qMax(fm.averageCharWidth(), fm.horizontalAdvance(QLatin1Char('0'))));
        ch_ = qMax(10.0, fm.height());
        connect(term, &Terminal::updated, this, [this] {
            if (!pendingKeys_.isEmpty() && term->outSeq() > 0) {
                term->writeText(pendingKeys_);
                pendingKeys_.clear();
            }
            if (!webMode_) update();  // web 模式下文字由页面画
        });
        // 标题由 donsole 自己管理（会话名 + 状态指示），不再跟随 shell 标题
        titleTimer_.setInterval(120);
        connect(&titleTimer_, &QTimer::timeout, this, [this] { updateTitle(); });
        titleTimer_.start();
        updateTitle();
    }

    // 每个标签有自己的标题和状态；窗口标题/图标跟当前标签走。
    void setSessionName(const QString &name)
    {
        sessionName_ = name;
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) tabs_[activeTab_].title = name.trimmed();
        sceneDirty_ = true;
        updateTitle();
        pushScene();
    }
    QString sessionName() const { return sessionName_; }
    void setSessionState(const QString &state)
    {
        sessionState_ = state;
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) tabs_[activeTab_].state = state;
        sceneDirty_ = true;
        updateTitle();
        pushScene();
    }
    QString sessionState() const { return sessionState_; }

    // 标签条上的状态字形：○ 未连接 / ● 空闲 / 盲文点旋转 忙碌
    static QString tabMark(const QString &state, int frame)
    {
        static const char *kSpinner[] = { "\u280B", "\u2819", "\u2839", "\u2838", "\u283C",
                                          "\u2834", "\u2826", "\u2827", "\u2807", "\u280F" };
        const bool busy = (state == QLatin1String("working") || state == QLatin1String("thinking"));
        if (state.isEmpty()) return QStringLiteral("\u25CB");
        if (busy) return QString::fromUtf8(kSpinner[frame % 10]);
        return QStringLiteral("\u25CF");
    }

    void updateTitle()
    {
        // 多标签时窗口标题只写 Donsole（各标签各自带 [状态] Donsole-<标题>）；
        // 只剩一个标签时，把它的标题提升为窗口标题。
        const bool multi = tabs_.size() > 1;
        QString state = sessionState_;
        QString name = sessionName_;
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) {
            state = tabs_[activeTab_].state;
            name = tabs_[activeTab_].title;
        }
        const bool busy = (state == QLatin1String("working") || state == QLatin1String("thinking"));
        const bool offline = !multi && name.isEmpty();
        QString title;
        if (multi) {
            title = QStringLiteral("Donsole");
        } else {
            QString mark;
            if (offline) mark = QStringLiteral("\u25CB");
            else if (busy) mark = tabMark(state, spinnerFrame_++);
            else mark = QStringLiteral("\u25CF");
            const QString shown = offline ? QStringLiteral("\u672A\u8FDE\u63A5") : name;
            title = mark + QStringLiteral(" Donsole-") + shown;
        }
        if (title != windowTitle()) setWindowTitle(title);
        if (busy || multi) sceneDirty_ = true;   // 忙碌时让标签条上的旋转字形跟着动
        updateTitleIcon(busy, offline);
    }

    // 切换标签后把标题/状态同步回来（窗口标题、图标都跟当前标签）
    void syncActiveTabState()
    {
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) {
            sessionState_ = tabs_[activeTab_].state;
            sessionName_ = tabs_[activeTab_].title;
        }
        sceneDirty_ = true;
        updateTitle();
    }

    // 窗口图标就用原来那张 logo，不要再往上叠状态色点（会盖住画面）。
    // 连接/任务状态只体现在标题文字（[状态] Donsole-<标题>）和标签条上。
    void setBaseIcon(const QIcon &ic)
    {
        baseIcon_ = ic;
        titleIconKey_.clear();
        updateTitle();
    }

    void updateTitleIcon(bool busy, bool offline)
    {
        Q_UNUSED(busy);
        Q_UNUSED(offline);
        if (baseIcon_.isNull() || titleIconKey_ == QLatin1String("base")) return;
        titleIconKey_ = QStringLiteral("base");
        if (QApplication *a = qobject_cast<QApplication *>(QCoreApplication::instance()))
            a->setWindowIcon(baseIcon_);
    }

    // 输入法组合文字：非 web 模式由 Qt 直接画在光标处；web 模式随 termPayload 的
    // "pre" 字段推给页面，由页面画布绘制（这样窗口里只有一个 Chromium 表面，
    // 不再需要那个会跟 WebEngine 抢合成的透明覆盖层）。
    void drawPreedit(QPainter &p)
    {
        if (!term) return;
        const Screen &s = term->parser.screen;
        if (preedit_.isEmpty()) return;
        p.setFont(termFont);
        p.setPen(QColor(255, 255, 255, 235));
        const QRectF cur(s.cc * cw_, s.cr * ch_, cw_, ch_);
        p.drawText(cur, Qt::AlignVCenter | Qt::AlignLeft, preedit_);
        p.fillRect(QRectF(cur.left(), cur.bottom() - 1, preedit_.size() * cw_, 1),
                   QColor(140, 190, 255, 200));
    }


    void setWallpaper(const QString &path)
    {
        if (!wallpaper.load(path)) return;
        wallpaperPath_ = QFileInfo(path).absoluteFilePath();
        applyWebBackground();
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
            // 不透明页面：透明页面会走“独立表面 + 父窗口 alpha 合成”的路径，实测立绘连续
            // 动画时整窗内容会偶发丢失一帧（剩壁纸）。不透明后由 Chromium 自己出完整画面。
            pg->setBackgroundColor(QColor(14, 18, 32));   // 与 baseColor 一致
            pg->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessFileUrls, true);
            pg->settings()->setAttribute(QWebEngineSettings::LocalContentCanAccessRemoteUrls, false);
            // 页面进程（QtWebEngineProcess）死掉时，L2D 和终端文字会一起消失（两者都画在页面里）。
            // 这里只记录终止原因，不做任何“自动恢复”——原因查清楚之前不掩盖现象。
            QObject::connect(pg, &QWebEnginePage::renderProcessTerminated, this,
                             [](QWebEnginePage::RenderProcessTerminationStatus st, int code) {
                DONLOG("donsole-t: l2d 页面进程终止 status=%d exit=%d（2=崩溃 3=被杀；降权 GUI 的 stderr 在 donsole-gui.log）\n",
                       int(st), code);
            });
        }
        web->load(url);
        setFocus(Qt::OtherFocusReason);
        DONLOG("donsole-t: l2d 页面加载中 %s\n", qPrintable(url.toString()));

        webL2d_ = web;
        webMode_ = true;
        webStatePath_ = statePath;
        webState_ = QStringLiteral("idle");
        web->page()->runJavaScript(QStringLiteral("window.donsole && window.donsole.setState('idle')"));

        // 文字层不再用 Qt 控件（会被 WebEngine 的 GPU 层盖住），改为在页面里画（见 pushTerm）。
        // 输入法组合文字也一样进页面（termPayload 的 "pre" 字段）。不再创建叠加在
        // Chromium 表面之上的半透明 Qt 控件——它会和 WebEngine 抢合成，立绘逐帧刷新时
        // 整窗每隔几秒闪一下。

        QObject::connect(web, &QWebEngineView::loadFinished, this, [this](bool ok) {
            if (!ok) return;
            termDirty_ = false;
            lastScene_.clear();                // 新页面要完整重推一次
            relayout();
            pushScene(true);
            applyWebBackground();              // 背景也重新下发（页面刚加载完）
            applyTermStyle();                  // 字体/颜色/阴影也重新下发
            // 页面重新加载后是内置模型；设置里选了第三方模型就重新下发
            if (!uiSettings.l2dCustom.isEmpty())
                applyL2dModel(uiSettings.l2dCustom, true);
            else
                appliedL2dModel_.clear();
            const QString st = webState_;      // 页面就绪后重新下发当前状态
            webState_.clear();
            setL2dState(st.isEmpty() ? QStringLiteral("idle") : st);
            adjustApply(true);
        });
        fbPush_.setInterval(500);              // 兜底：内容没变时 pushScene 会自己跳过
        QObject::connect(&fbPush_, &QTimer::timeout, this, [this] { pushScene(); });
        fbPush_.start();
        termPush_.setInterval(40);
        QObject::connect(&termPush_, &QTimer::timeout, this, [this] {
            if (termDirty_) { termDirty_ = false; sceneDirty_ = true; }
            pushScene();
        });
        termPush_.start();

        // 视线跟随限流：mouseMove 只更新目标值，真正下发最多 30fps，且值不变不发。
        cursorPush_.setInterval(33);
        QObject::connect(&cursorPush_, &QTimer::timeout, this, &TermView::pushCursor);
        cursorPush_.start();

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

    // ===================== 多标签 / 分屏（照 Konsole 的语义） =====================
    // 结构：tabs_ 每项一棵分屏树（PaneNode）；叶子指向一个 Pane（一个 Terminal/PTY）。
    // 全部靠页面绘制：C++ 只算矩形，把 scene 推给页面（背景和立绘始终整窗，不参与切分）。
    struct ToolButton { QString id; QString label; QRect rect; };

    struct Pane {
        int id = 0;
        Terminal *term = nullptr;
        QRect rect;            // 终端内容区
        QRect headerRect;      // 分屏时的窗格标题条（Konsole 的 TerminalHeaderBar）
        QVector<ToolButton> headerButtons;
        QString headerTitle;
        int scroll = 0;        // 向上滚动了多少行（0 = 贴底）
        int histSeen = 0;      // 上次看到的回滚行数（用来在新输出时保持视图）
        // 每个窗格自己的选区（绝对行号），切标签/切窗格不会串到别的窗格
        QPoint selA{0, 0}, selB{0, 0};
        bool hasSel = false;
    };
    struct PaneNode {
        bool leaf = true;
        int paneId = -1;
        Qt::Orientation orient = Qt::Horizontal;   // Horizontal = 左右分屏
        qreal ratio = 0.5;
        PaneNode *a = nullptr, *b = nullptr;
    };
    struct TabInfo {
        PaneNode *root = nullptr;
        int activePane = -1;
        QString title;                 // 标签自己的标题（空 = 用活动窗格的 shell 标题）
        QString state;                 // idle/working/thinking/done；空 = 未连接
    };

    static const int kTabBarH = 28;
    static const int kGap = 4;
    static const int kToolbarH = 30;
    static const int kPaneHeaderH = 22;

    // 页面画布用 CSS 像素，Qt 窗口坐标是设备像素；150% 缩放下两者差 1.5 倍，
    // 所以布局内部按设备像素算，推给页面时再除回来。
    qreal dpr_ = 1.0;
    int dpx(qreal css) const { return qMax(1, qRound(css * dpr_)); }
    QJsonArray rj(const QRect &r) const
    {
        const qreal d = dpr_ > 0 ? dpr_ : 1.0;
        return QJsonArray{qRound(r.x() / d), qRound(r.y() / d),
                          qRound((r.x() + r.width()) / d) - qRound(r.x() / d),
                          qRound((r.y() + r.height()) / d) - qRound(r.y() / d)};
    }

    QVector<ToolButton> toolbarButtons_;

    QHash<int, Pane *> panes_;
    QVector<TabInfo> tabs_;
    int activeTab_ = 0;
    int maximizedPane_ = -1;       // 最大化中的窗格（-1 = 正常分屏）
    int nextPaneId_ = 1;
    QString stateDir_;
    QString shellOpt_;
    bool remoteMode_ = false;          // 管理员分裂模式：shell 由 High host 起，帧里带 pane id
    QString remotePipe_;               // 分裂模式的管道名
    bool sceneDirty_ = true;
    QByteArray lastScene_;
    QVector<QPair<QRect, PaneNode *>> separators_;
    QVector<QRect> tabRects_, tabCloseRects_;
    QRect newTabRect_;
    PaneNode *dragSep_ = nullptr;
    QRect dragSepRect_;

    // shell 常把标题设成可执行文件路径（powershell.exe 之类），标签上显示成 donsole 更友好
    static QString friendlyTitle(const QString &raw)
    {
        const QString s = raw.trimmed();
        if (s.isEmpty()) return QStringLiteral("donsole");
        const QString base = QFileInfo(s).fileName();
        const QString lower = base.toLower();
        if (lower.isEmpty() || lower == QLatin1String("powershell.exe") || lower == QLatin1String("pwsh.exe")
            || lower == QLatin1String("cmd.exe") || lower == QLatin1String("bash.exe")
            || lower == QLatin1String("bash") || lower == QLatin1String("powershell"))
            return QStringLiteral("donsole");
        return base;
    }

    Terminal *activeTerm() const
    {
        const int id = activePaneId();
        if (Pane *p = panes_.value(id)) return p->term;
        return term;
    }

    Terminal *termById(int id) const
    {
        Pane *p = panes_.value(id);
        return p ? p->term : nullptr;
    }

    int activePaneId() const
    {
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) return tabs_[activeTab_].activePane;
        return -1;
    }

    static PaneNode *newLeaf(int id)
    {
        auto *n = new PaneNode;
        n->leaf = true;
        n->paneId = id;
        return n;
    }

    static void freeTree(PaneNode *n)
    {
        if (!n) return;
        if (!n->leaf) { freeTree(n->a); freeTree(n->b); }
        delete n;
    }

    static void collectLeaves(PaneNode *n, QVector<int> *out)
    {
        if (!n) return;
        if (n->leaf) { out->append(n->paneId); return; }
        collectLeaves(n->a, out);
        collectLeaves(n->b, out);
    }

    static PaneNode *findParentOfNode(PaneNode *n, PaneNode *target)
    {
        if (!n || n->leaf) return nullptr;
        if (n->a == target || n->b == target) return n;
        if (PaneNode *r = findParentOfNode(n->a, target)) return r;
        return findParentOfNode(n->b, target);
    }

    static PaneNode *findLeaf(PaneNode *n, int paneId)
    {
        if (!n) return nullptr;
        if (n->leaf) return n->paneId == paneId ? n : nullptr;
        if (PaneNode *r = findLeaf(n->a, paneId)) return r;
        return findLeaf(n->b, paneId);
    }

    void hint(const QString &text)
    {
        QToolTip::showText(mapToGlobal(QPoint(width() / 2, dpx(kToolbarH) + (tabs_.size() > 1 ? dpx(kTabBarH) : 0) + dpx(8))),
                           text, this, QRect(), 2500);
    }

    void initPanes(const QString &stateDir, const QString &shellOpt, bool remote,
                   const QString &remotePipe = QString())
    {
        stateDir_ = stateDir;
        shellOpt_ = shellOpt;
        remoteMode_ = remote;
        remotePipe_ = remotePipe;
        auto *p = new Pane;
        p->id = nextPaneId_++;
        p->term = term;
        panes_.insert(p->id, p);
        if (term) {
            connect(term, &Terminal::updated, this, [this] { sceneDirty_ = true; });
        }
        TabInfo t;
        t.root = newLeaf(p->id);
        t.activePane = p->id;
        tabs_.append(t);
        activeTab_ = 0;
        relayout();
        pushScene(true);
    }

    Pane *createPane()
    {
        if (stateDir_.isEmpty()) return nullptr;
        auto *t = new Terminal(this);
        if (remoteMode_ && !remotePipe_.isEmpty()) {
            // 管理员分裂模式：新窗格的 shell 由 High host 起，帧里带 pane id 路由
            t->setRemotePipe(remotePipe_);
            t->setRemotePane(nextPaneId_);
        }
        if (!t->start(stateDir_, shellOpt_)) { delete t; return nullptr; }
        DONLOG("donsole-t: createPane id=%d remote=%d pipe=%s\n", nextPaneId_,
               remoteMode_ ? 1 : 0, qPrintable(remotePipe_));
        auto *p = new Pane;
        p->id = nextPaneId_++;
        p->term = t;
        panes_.insert(p->id, p);
        const int pid = p->id;
        connect(t, &Terminal::updated, this, [this] { sceneDirty_ = true; });
        connect(t, &Terminal::exited, this, [this, pid] {
            QTimer::singleShot(0, this, [this, pid] { closePaneById(pid); });
        });
        return p;
    }

    void computeNode(PaneNode *n, const QRect &r, bool splitTab)
    {
        if (!n) return;
        const int gap = dpx(kGap);
        const int hdrH = dpx(kPaneHeaderH);
        if (n->leaf) {
            Pane *p = panes_.value(n->paneId);
            if (!p) return;
            if (maximizedPane_ >= 0 && n->paneId != maximizedPane_) { p->rect = QRect(); return; }
            if (splitTab) {
                // 分屏时每个窗格带一条标题条（Konsole 的 TerminalHeaderBar）
                p->headerRect = QRect(r.x(), r.y(), r.width(), hdrH);
                p->rect = QRect(r.x(), r.y() + hdrH, r.width(), qMax(1, r.height() - hdrH));
            } else {
                p->rect = r;
            }
            return;
        }
        if (maximizedPane_ >= 0) {
            // 最大化：比例不动，只让目标窗格占满
            computeNode(n->a, r, splitTab);
            computeNode(n->b, r, splitTab);
            return;
        }
        if (n->orient == Qt::Horizontal) {
            int w = int((r.width() - gap) * n->ratio);
            w = qBound(80, w, qMax(80, r.width() - gap - 80));
            computeNode(n->a, QRect(r.x(), r.y(), w, r.height()), splitTab);
            separators_.append(qMakePair(QRect(r.x() + w, r.y(), gap, r.height()), n));
            computeNode(n->b, QRect(r.x() + w + gap, r.y(), r.width() - w - gap, r.height()), splitTab);
        } else {
            int h = int((r.height() - gap) * n->ratio);
            h = qBound(60, h, qMax(60, r.height() - gap - 60));
            computeNode(n->a, QRect(r.x(), r.y(), r.width(), h), splitTab);
            separators_.append(qMakePair(QRect(r.x(), r.y() + h, r.width(), gap), n));
            computeNode(n->b, QRect(r.x(), r.y() + h + gap, r.width(), r.height() - h - gap), splitTab);
        }
    }

    QRect subtreeRect(PaneNode *n) const
    {
        if (!n) return QRect();
        if (n->leaf) {
            Pane *p = panes_.value(n->paneId);
            return p ? p->rect : QRect();
        }
        return subtreeRect(n->a).united(subtreeRect(n->b));
    }

    void layoutToolbar()
    {
        toolbarButtons_.clear();
        const struct { const char *id; const char *label; int w; } defs[] = {
            {"newtab", "新建标签页", 100},
            {"split", "拆分视图 \u25BE", 108},
            {"copy", "复制", 56},
            {"paste", "粘贴", 56},
            {"settings", "设置", 52},
        };
        int x = 8;                     // CSS 像素累加，最后再按 DPI 放大
        for (const auto &d : defs) {
            const QRect r(dpx(x), dpx(3), dpx(d.w), dpx(kToolbarH - 6));
            toolbarButtons_.append(ToolButton{QString::fromUtf8(d.id), QString::fromUtf8(d.label), r});
            x += d.w + 6;
        }
    }

    void layoutPaneHeader(Pane *p)
    {
        p->headerButtons.clear();
        if (p->headerRect.isEmpty()) return;
        int bx = p->headerRect.x() + p->headerRect.width() - dpx(4);
        const char *ids[] = {"close", "max", "move"};   // 从右往左
        for (const char *id : ids) {
            bx -= dpx(20);
            p->headerButtons.append(ToolButton{QString::fromUtf8(id), QString(),
                                               QRect(bx, p->headerRect.y() + dpx(2),
                                                     dpx(20), dpx(kPaneHeaderH - 4))});
            bx -= dpx(2);
        }
        p->headerTitle = friendlyTitle(p->term ? p->term->title : QString());
    }

    void relayout()
    {
        separators_.clear();
        tabRects_.clear();
        tabCloseRects_.clear();
        newTabRect_ = QRect();
        for (auto *p : panes_) { p->rect = QRect(); p->headerRect = QRect(); p->headerButtons.clear(); }
        layoutToolbar();

        int top = dpx(kToolbarH);
        const bool showBar = tabs_.size() > 1;
        if (showBar) {
            int x = dpx(4);
            const int w = dpx(220);            // 放得下 "● Donsole-对话标题"
            for (int i = 0; i < tabs_.size(); ++i) {
                tabRects_.append(QRect(x, top + dpx(3), w, dpx(kTabBarH - 6)));
                tabCloseRects_.append(QRect(x + w - dpx(20), top + dpx(7), dpx(14), dpx(14)));
                x += w + dpx(2);
            }
            newTabRect_ = QRect(x + dpx(4), top + dpx(3), dpx(kTabBarH - 6), dpx(kTabBarH - 6));
            top += dpx(kTabBarH);
        }
        const QRect area(0, top, width(), qMax(1, height() - top));
        const bool splitTab = activeTab_ >= 0 && activeTab_ < tabs_.size()
                              && tabs_[activeTab_].root && !tabs_[activeTab_].root->leaf;
        if (maximizedPane_ >= 0 && (!splitTab || !findLeaf(tabs_[activeTab_].root, maximizedPane_)))
            maximizedPane_ = -1;
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) computeNode(tabs_[activeTab_].root, area, splitTab);
        for (auto *p : panes_) layoutPaneHeader(p);

        // 网格和绘制必须用同一组度量：之前这里 int(cw_) 截断（9.81→9），
        // 而 payload 的 cw 是 9.81，pty 列数比画得下的列数多 9%，右边被裁掉。
        // Konsole 的做法是 fontWidth/fontHeight 都取整数并同时用于网格与绘制。
        for (auto *p : panes_) {
            if (p->rect.isEmpty() || !p->term) continue;
            p->term->resizeTo(qMax(2, int(p->rect.height() / ch_)), qMax(4, int(p->rect.width() / cw_)));
        }
        updateTitle();      // 标签数量变化会改变窗口标题（多标签=Donsole，单标签=会话标题）
        sceneDirty_ = true;
    }

    QJsonObject termPayloadFor(Terminal *t, bool withUiState, int scrollOff = 0) const
    {
        QJsonObject o;
        if (!t) return o;
        const qreal d = dpr_ > 0 ? dpr_ : 1.0;
        const Screen &s = t->parser.screen;
        const int hist = t->parser.histSize();
        const int off = qBound(0, scrollOff, hist);
        const int start = hist - off;   // 可见窗口第一行在 (history + screen) 里的下标
        QJsonArray lines, colors;
        for (int r = 0; r < s.rows; ++r) {
            const int idx = start + r;
            const QVector<Cell> *row = nullptr;
            if (idx < hist) row = &t->parser.histLine(idx);
            else if (idx - hist >= 0 && idx - hist < s.rows) row = &s.grid[idx - hist];
            QString line;
            for (int c = 0; c < s.cols; ++c) {
                const Cell cell = row ? row->at(c) : Cell{};
                const int col = c;                 // 宽字符的颜色记在它自己的列上，不是补位空格那一列
                line += QString::fromUcs4(&cell.ch, 1);
                if (cellWidth(cell.ch) == 2) {
                    // 宽字符占两格：补空格，保证页面里「字符下标 == 单元格列号」
                    line += QLatin1Char(' ');
                    ++c;
                }
                const int fg = cell.fg ? int(cell.fg) : 0;
                const int bg = cell.bg ? int(cell.bg) : 0;
                if (fg || bg || cell.bold) colors.append(QJsonArray{r, col, fg, bg, cell.bold ? 1 : 0});
            }
            lines.append(line);
        }
        o = QJsonObject{
            {QStringLiteral("rows"), s.rows},
            {QStringLiteral("cols"), s.cols},
            {QStringLiteral("alt"), s.altscreen},
            {QStringLiteral("scroll"), QJsonObject{{QStringLiteral("off"), off},
                                                    {QStringLiteral("hist"), hist}}},
            {QStringLiteral("cw"), cw_ / d},
            {QStringLiteral("ch"), ch_ / d},
            {QStringLiteral("font"), termFont.family()},
            {QStringLiteral("size"), ch_ * 0.82 / d},
            {QStringLiteral("fg"), uiSettings.termFg},
            {QStringLiteral("weight"), termFont.weight()},
            {QStringLiteral("shadow"), uiSettings.termShadow},
            {QStringLiteral("shadowStrength"), uiSettings.termShadowStrength},
            {QStringLiteral("lines"), lines},
            {QStringLiteral("colors"), colors},
            {QStringLiteral("cur"), QJsonArray{s.cc, s.cr, (s.cursorVisible && off == 0) ? 1 : 0}},
        };
        if (withUiState) {
            // 选区按绝对行存（history + screen），推给页面时换算成当前可见窗口的行号，
            // 所以往回滚浏览历史时也能正常选中/高亮。
            QJsonArray sel;
            if (hasSel_) {
                const int visStart = hist - off;
                const bool fwd = selStart_.y() <= selEnd_.y();
                int r1 = (fwd ? selStart_.y() : selEnd_.y()) - visStart;
                int c1 = fwd ? selStart_.x() : selEnd_.x();
                int r2 = (fwd ? selEnd_.y() : selStart_.y()) - visStart;
                int c2 = fwd ? selEnd_.x() : selStart_.x();
                if (r2 >= 0 && r1 <= s.rows - 1) {
                    r1 = qMax(0, r1);
                    r2 = qMin(s.rows - 1, r2);
                    if (r1 <= r2) sel = QJsonArray{r1, c1, r2, c2};
                }
            }
            o.insert(QStringLiteral("sel"), sel);
            o.insert(QStringLiteral("pre"), (preedit_.isEmpty() || off > 0)
                 ? QJsonValue()
                 : QJsonValue(QJsonObject{{QStringLiteral("t"), preedit_},
                                          {QStringLiteral("c"), s.cc},
                                          {QStringLiteral("r"), s.cr}}));
        }
        return o;
    }

    QJsonObject termPayload() const { return termPayloadFor(activeTerm(), true); }

    QJsonObject sceneJson()
    {
        QJsonArray tabs;
        for (int i = 0; i < tabs_.size(); ++i) {
            const TabInfo &t = tabs_[i];
            const QString title = tabTitle(t);
            QJsonArray r;
            if (i < tabRects_.size()) r = rj(tabRects_[i]);
            QJsonArray cr;
            if (i < tabCloseRects_.size()) cr = rj(tabCloseRects_[i]);
            const QString offlineState = t.state.isEmpty() && t.title.isEmpty() ? QStringLiteral("offline")
                                                                               : (t.state.isEmpty() ? QStringLiteral("idle") : t.state);
            tabs.append(QJsonObject{{QStringLiteral("title"), t.title},     // API 给的对话标题（空 = 还没绑定会话）
                                    {QStringLiteral("label"), title},
                                    {QStringLiteral("state"), offlineState},
                                    {QStringLiteral("mark"), tabMark(offlineState, spinnerFrame_)},
                                    {QStringLiteral("active"), i == activeTab_},
                                    {QStringLiteral("rect"), r},
                                    {QStringLiteral("close"), cr}});
        }
        QJsonArray panes;
        // 有新输出顶进回滚缓冲时，保持用户当前的查看位置（跟着往下挪）
        for (auto *np : panes_) {
            if (!np || !np->term) continue;
            const int h = np->term->parser.histSize();
            const int dlt = h - np->histSeen;
            if (dlt != 0) {
                np->histSeen = h;
                np->scroll = (np->scroll > 0) ? qMin(np->scroll + qMax(0, dlt), h)
                                              : qMax(0, qMin(np->scroll, h));
            }
        }
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) {
            QVector<int> ids;
            collectLeaves(tabs_[activeTab_].root, &ids);
            for (int id : ids) {
                Pane *p = panes_.value(id);
                if (!p || p->rect.isEmpty()) continue;
                QJsonArray hr, hb;
                if (!p->headerRect.isEmpty()) hr = rj(p->headerRect);
                for (const auto &b : p->headerButtons)
                    hb.append(QJsonObject{{QStringLiteral("id"), b.id},
                                          {QStringLiteral("rect"), rj(b.rect)}});
                panes.append(QJsonObject{
                    {QStringLiteral("id"), id},
                    {QStringLiteral("rect"), rj(p->rect)},
                    {QStringLiteral("header"), hr},
                    {QStringLiteral("htitle"), p->headerTitle},
                    {QStringLiteral("hbtns"), hb},
                    {QStringLiteral("max"), id == maximizedPane_},
                    {QStringLiteral("active"), id == tabs_[activeTab_].activePane},
                    {QStringLiteral("term"), termPayloadFor(p->term, id == tabs_[activeTab_].activePane, p->scroll)}});
            }
        }
        QJsonArray seps;
        for (const auto &s : separators_) seps.append(rj(s.first));
        QJsonArray nt;
        if (!newTabRect_.isEmpty()) nt = rj(newTabRect_);
        QJsonArray tb;
        for (const auto &b : toolbarButtons_)
            tb.append(QJsonObject{{QStringLiteral("id"), b.id},
                                  {QStringLiteral("label"), b.label},
                                  {QStringLiteral("rect"), rj(b.rect)}});
        return QJsonObject{{QStringLiteral("tabBar"), tabs_.size() > 1 ? kTabBarH : 0},
                           {QStringLiteral("toolbarH"), kToolbarH},
                           {QStringLiteral("toolbar"), tb},
                           {QStringLiteral("tabs"), tabs},
                           {QStringLiteral("activeTab"), activeTab_},
                           {QStringLiteral("panes"), panes},
                           {QStringLiteral("seps"), seps},
                           {QStringLiteral("newTab"), nt}};
    }

    // 注意：不要用页面自报的 innerWidth 去反推坐标比例。Qt 的逻辑像素与 CSS 像素本来就是
    // 1:1；反推会在最大化/还原时因为页面尺寸滞后而算出错误比例，表现为字号忽大忽小、
    // 右边被裁掉。dpr_ 固定为 1.0。

    void pushScene(bool force = false)
    {
        if (!webMode_ || !webL2d_) return;
        if (!force && !sceneDirty_) return;
        sceneDirty_ = false;
        const QJsonObject o = sceneJson();
        const QByteArray json = QJsonDocument(o).toJson(QJsonDocument::Compact);
        if (!force && json == lastScene_) return;   // 内容没变不重画页面（防闪）
        lastScene_ = json;
        if (const QByteArray dump = qgetenv("DONSOLE_DUMP_SCENE"); !dump.isEmpty()) {
            QFile f(QString::fromLocal8Bit(dump));
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(json);
        }
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setScene(%1)")
                .arg(QString::fromUtf8(json)));
    }

    // 在活动窗格上分屏；existingPaneId > 0 表示复用别的标签页里已有的 session
    void splitActiveWith(Qt::Orientation orient, int existingPaneId = -1)
    {
        if (remoteMode_ && remotePipe_.isEmpty()) { hint(QStringLiteral("管理员模式下 pty host 不可用，无法新建窗格")); return; }
        const int id = activePaneId();
        if (id < 0 || activeTab_ < 0 || activeTab_ >= tabs_.size()) return;
        TabInfo &tab = tabs_[activeTab_];
        PaneNode *leaf = findLeaf(tab.root, id);
        if (!leaf) return;
        PaneNode *parent = (tab.root == leaf) ? nullptr : findParentOfNode(tab.root, leaf);
        Pane *np = (existingPaneId > 0) ? panes_.value(existingPaneId) : createPane();
        if (!np) { hint(QStringLiteral("新终端启动失败")); return; }
        auto *node = new PaneNode;
        node->leaf = false;
        node->orient = orient;
        node->a = leaf;
        node->b = newLeaf(np->id);
        if (!parent) tab.root = node;
        else if (parent->a == leaf) parent->a = node;
        else parent->b = node;
        savePaneSelection();
        tab.activePane = np->id;
        loadPaneSelection();
        relayout();
        pushScene(true);
    }

    void splitActive(Qt::Orientation orient) { splitActiveWith(orient); }

    // 自动：窗格偏宽就左右分，偏高就上下分
    static Qt::Orientation autoOrientation(const QRect &r)
    {
        return (r.width() >= r.height()) ? Qt::Horizontal : Qt::Vertical;
    }

    void splitAuto()
    {
        Pane *p = panes_.value(activePaneId());
        splitActive(autoOrientation(p ? p->rect : QRect(0, 0, width(), height())));
    }

    // 把下一个标签页的 session 拉进当前标签页做分屏（Konsole 的“与后一个标签页一组”）
    void splitWithNextTab(Qt::Orientation orient)
    {
        if (remoteMode_ && remotePipe_.isEmpty()) { hint(QStringLiteral("管理员模式下 pty host 不可用，无法新建窗格")); return; }
        if (activeTab_ + 1 >= tabs_.size()) { hint(QStringLiteral("没有下一个标签页可以并入")); return; }
        QVector<int> nids;
        collectLeaves(tabs_[activeTab_ + 1].root, &nids);
        if (nids.size() != 1) { hint(QStringLiteral("下一个标签页里有多个窗格，先别这样并")); return; }
        const int pid = nids.first();
        freeTree(tabs_[activeTab_ + 1].root);
        tabs_.remove(activeTab_ + 1);
        splitActiveWith(orient, pid);
    }

    void splitWithNextTabAuto()
    {
        if (activeTab_ + 1 >= tabs_.size()) { hint(QStringLiteral("没有下一个标签页可以并入")); return; }
        Pane *p = panes_.value(activePaneId());
        splitWithNextTab(autoOrientation(p ? p->rect : QRect(0, 0, width(), height())));
    }

    // 取消分组：把当前窗格从分屏里摘出来，单独放一个新标签页（与“与后一个标签页一组”互逆）
    void ungroupActivePane()
    {
        const int id = activePaneId();
        if (id < 0 || activeTab_ < 0 || activeTab_ >= tabs_.size()) return;
        TabInfo &tab = tabs_[activeTab_];
        if (!tab.root || tab.root->leaf) { hint(QStringLiteral("当前没有分屏分组")); return; }
        PaneNode *leaf = findLeaf(tab.root, id);
        if (!leaf) return;
        PaneNode *parent = findParentOfNode(tab.root, leaf);
        if (!parent) return;
        PaneNode *other = (parent->a == leaf) ? parent->b : parent->a;
        PaneNode *gp = findParentOfNode(tab.root, parent);
        if (!gp) tab.root = other;
        else if (gp->a == parent) gp->a = other;
        else gp->b = other;
        delete leaf;
        delete parent;
        QVector<int> ids;
        collectLeaves(tab.root, &ids);
        if (!ids.isEmpty() && !ids.contains(tab.activePane)) tab.activePane = ids.first();

        // 摘出来的窗格单独成一个标签页，放在当前标签页后面
        TabInfo nt;
        nt.root = newLeaf(id);
        nt.activePane = id;
        savePaneSelection();
        tabs_.insert(activeTab_ + 1, nt);
        activeTab_ = activeTab_ + 1;
        loadPaneSelection();
        syncActiveTabState();
        relayout();
        pushScene(true);
    }

    // 工具栏/右键菜单里的“拆分视图”下拉（Konsole 风格）
    void showSplitMenu()
    {
        QMenu menu(this);
        QAction *lr = menu.addAction(QStringLiteral("左右分屏"));
        lr->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+O")));
        QAction *tb = menu.addAction(QStringLiteral("上下分屏"));
        tb->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+E")));
        QAction *au = menu.addAction(QStringLiteral("自动分屏"));
        menu.addSeparator();
        QAction *g1 = menu.addAction(QStringLiteral("左右分屏（与后一个标签页一组）"));
        QAction *g2 = menu.addAction(QStringLiteral("上下分屏（与后一个标签页一组）"));
        QAction *g3 = menu.addAction(QStringLiteral("自动分屏（与后一个标签页一组）"));
        const bool canGroup = activeTab_ + 1 < tabs_.size();
        g1->setEnabled(canGroup);
        g2->setEnabled(canGroup);
        g3->setEnabled(canGroup);
        menu.addSeparator();
        QAction *ungroup = menu.addAction(QStringLiteral("取消分组（当前窗格移到新标签页）"));
        const bool grouped = activeTab_ >= 0 && activeTab_ < tabs_.size()
                             && tabs_[activeTab_].root && !tabs_[activeTab_].root->leaf;
        ungroup->setEnabled(grouped);
        QAction *chosen = menu.exec(QCursor::pos());
        if (!chosen) return;
        if (chosen == lr) splitActive(Qt::Horizontal);
        else if (chosen == tb) splitActive(Qt::Vertical);
        else if (chosen == au) splitAuto();
        else if (chosen == g1) splitWithNextTab(Qt::Horizontal);
        else if (chosen == g2) splitWithNextTab(Qt::Vertical);
        else if (chosen == g3) splitWithNextTabAuto();
        else if (chosen == ungroup) ungroupActivePane();
    }

    void toolbarAction(const QString &id)
    {
        if (id == QLatin1String("newtab")) newTab();
        else if (id == QLatin1String("split")) showSplitMenu();
        else if (id == QLatin1String("copy")) copySelection();
        else if (id == QLatin1String("paste")) pasteClipboard();
        else if (id == QLatin1String("settings")) openSettings();
    }

    void newTab()
    {
        if (remoteMode_ && remotePipe_.isEmpty()) { hint(QStringLiteral("管理员模式下 pty host 不可用，无法新建窗格")); return; }
        Pane *p = createPane();
        if (!p) { hint(QStringLiteral("新终端启动失败")); return; }
        TabInfo t;
        t.root = newLeaf(p->id);
        t.activePane = p->id;
        savePaneSelection();
        tabs_.append(t);
        activeTab_ = tabs_.size() - 1;
        loadPaneSelection();
        syncActiveTabState();
        relayout();
        pushScene(true);
    }

    void closePaneById(int id)
    {
        if (!panes_.contains(id)) return;
        if (panes_.size() <= 1) return;   // 至少留一个窗格
        int tabIdx = -1;
        for (int i = 0; i < tabs_.size(); ++i) {
            if (findLeaf(tabs_[i].root, id)) { tabIdx = i; break; }
        }
        if (tabIdx < 0) return;
        savePaneSelection();               // 关之前先把当前选区存回窗格
        TabInfo &tab = tabs_[tabIdx];
        PaneNode *leaf = findLeaf(tab.root, id);
        Pane *p = panes_.take(id);
        if (p) { if (p->term && p->term != term) p->term->deleteLater(); delete p; }

        if (tab.root == leaf) {
            freeTree(tab.root);
            tab.root = nullptr;
            tabs_.remove(tabIdx);
            activeTab_ = qBound(0, qMin(activeTab_, tabs_.size() - 1), qMax(0, tabs_.size() - 1));
        } else {
            PaneNode *parent = findParentOfNode(tab.root, leaf);
            if (parent) {
                PaneNode *other = (parent->a == leaf) ? parent->b : parent->a;
                PaneNode *gp = findParentOfNode(tab.root, parent);
                if (!gp) tab.root = other;
                else if (gp->a == parent) gp->a = other;
                else gp->b = other;
                delete leaf;
                delete parent;
            }
            QVector<int> ids;
            collectLeaves(tab.root, &ids);
            if (!ids.isEmpty() && !ids.contains(tab.activePane)) tab.activePane = ids.first();
        }
        if (tabs_.isEmpty()) return;   // 不应该发生（上面限制了 pane 数 > 1）
        loadPaneSelection();          // 换成新活动窗格的选区
        relayout();
        pushScene(true);
    }

    // 按“当前可见窗口”的行列选中（回看历史时也能选）；r/c 从 0 开始
    void selectVisible(int paneId, int r1, int c1, int r2, int c2)
    {
        Pane *p = panes_.value(paneId > 0 ? paneId : activePaneId());
        if (!p || !p->term) return;
        const int hist = p->term->parser.histSize();
        const int off = qBound(0, p->scroll, hist);
        const int base = hist - off;
        selStart_ = QPoint(c1, base + r1);
        selEnd_ = QPoint(c2, base + r2);
        hasSel_ = true;
        sceneDirty_ = true;
        pushScene(true);
    }

    // 回滚位置（API/脚本用）：0 = 贴底，越大越往历史里看
    void scrollPane(int paneId, int off)
    {
        Pane *p = panes_.value(paneId > 0 ? paneId : activePaneId());
        if (!p || !p->term) return;
        const int hist = p->term->parser.histSize();
        p->scroll = qBound(0, off, hist);
        p->histSeen = hist;
        sceneDirty_ = true;
        pushScene(true);
    }

    void closeActivePane(bool confirm = true)
    {
        const int id = activePaneId();
        if (id < 0) return;
        if (panes_.size() <= 1) {
            if (confirm) {
                QMessageBox box(QMessageBox::Question, QStringLiteral("donsole"),
                                QStringLiteral("这是最后一个终端，关闭窗口并退出？"),
                                QMessageBox::NoButton, this);
                QAbstractButton *win = box.addButton(QStringLiteral("关闭窗口"), QMessageBox::AcceptRole);
                box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
                box.exec();
                if (box.clickedButton() != win) return;
            }
            qApp->quit();
            return;
        }
        const bool singleInTab = (activeTab_ >= 0 && activeTab_ < tabs_.size()
                                  && tabs_[activeTab_].root && tabs_[activeTab_].root->leaf
                                  && tabs_[activeTab_].root->paneId == id);
        if (confirm) {
            const QString text = singleInTab
                ? QStringLiteral("关闭标签页「%1」？里面的终端会被结束。").arg(tabTitle(tabs_[activeTab_]))
                : QStringLiteral("关闭当前窗格？里面的终端会被结束。");
            if (QMessageBox::question(this, QStringLiteral("donsole"), text,
                                      QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
                return;
        }
        closePaneById(id);
    }

    void closeEvent(QCloseEvent *e) override
    {
        if (panes_.size() <= 1) { e->accept(); return; }
        QMessageBox box(QMessageBox::Question, QStringLiteral("donsole"),
                        QStringLiteral("此窗口中有 %1 个打开的终端，您确定要退出吗？")
                            .arg(panes_.size()),
                        QMessageBox::NoButton, this);
        QAbstractButton *all = box.addButton(QStringLiteral("关闭窗口"), QMessageBox::AcceptRole);
        QAbstractButton *tab = box.addButton(QStringLiteral("关闭当前标签页"), QMessageBox::ActionRole);
        box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
        box.exec();
        if (box.clickedButton() == all) { e->accept(); return; }
        if (box.clickedButton() == tab) closeActivePane(true);
        e->ignore();
    }

    void setActivePaneTitle(const QString &name)
    {
        if (activeTab_ < 0 || activeTab_ >= tabs_.size()) return;
        // 标签标题挂在标签上（不跟着分屏的活动窗格跑），空串表示回退到 shell 标题
        tabs_[activeTab_].title = name.trimmed();
        sceneDirty_ = true;
        pushScene(true);
    }

    QString tabTitle(const TabInfo &t) const
    {
        if (!t.title.isEmpty()) return t.title;
        Pane *p = panes_.value(t.activePane);
        return friendlyTitle(p && p->term ? p->term->title : QString());
    }

    // 给 API 用的窗格/标签快照
    QJsonObject panesInfo() const
    {
        QJsonArray tabs;
        for (int i = 0; i < tabs_.size(); ++i) {
            tabs.append(QJsonObject{{QStringLiteral("title"), tabTitle(tabs_[i])},
                                    {QStringLiteral("active"), i == activeTab_}});
        }
        QJsonArray panes;
        if (activeTab_ >= 0 && activeTab_ < tabs_.size()) {
            QVector<int> ids;
            collectLeaves(tabs_[activeTab_].root, &ids);
            for (int id : ids) {
                Pane *p = panes_.value(id);
                if (!p) continue;
                panes.append(QJsonObject{
                    {QStringLiteral("id"), id},
                    {QStringLiteral("active"), id == tabs_[activeTab_].activePane},
                    {QStringLiteral("header"), QJsonArray{p->headerRect.x(), p->headerRect.y(),
                                                          p->headerRect.width(), p->headerRect.height()}},
                    {QStringLiteral("rect"), QJsonArray{p->rect.x(), p->rect.y(),
                                                        p->rect.width(), p->rect.height()}}});
            }
        }
        return QJsonObject{{QStringLiteral("tabs"), tabs},
                           {QStringLiteral("activeTab"), activeTab_},
                           {QStringLiteral("panes"), panes},
                           {QStringLiteral("remote"), remoteMode_}};
    }

    void switchTab(int delta)
    {
        if (tabs_.size() < 2) return;
        savePaneSelection();
        activeTab_ = (activeTab_ + delta + tabs_.size()) % tabs_.size();
        loadPaneSelection();
        syncActiveTabState();
        relayout();
        pushScene(true);
    }

    void focusPane(int delta)
    {
        if (activeTab_ < 0 || activeTab_ >= tabs_.size()) return;
        QVector<int> ids;
        collectLeaves(tabs_[activeTab_].root, &ids);
        if (ids.size() < 2) return;
        int idx = ids.indexOf(tabs_[activeTab_].activePane);
        idx = (idx + delta + ids.size()) % ids.size();
        savePaneSelection();
        tabs_[activeTab_].activePane = ids[idx];
        loadPaneSelection();
        relayout();
        pushScene(true);
    }

    void toggleMaximizePane(int id)
    {
        const bool splitTab = activeTab_ >= 0 && activeTab_ < tabs_.size()
                              && tabs_[activeTab_].root && !tabs_[activeTab_].root->leaf;
        if (!splitTab) { hint(QStringLiteral("先分屏才能最大化窗格")); return; }
        maximizedPane_ = (maximizedPane_ == id) ? -1 : id;
        if (maximizedPane_ >= 0) {
            savePaneSelection();
            tabs_[activeTab_].activePane = id;
            loadPaneSelection();
        }
        relayout();
        pushScene(true);
    }

    // 选区在每个窗格里各存一份；切换标签/窗格时把成员变量换成该窗格的。
    void savePaneSelection()
    {
        if (Pane *p = panes_.value(activePaneId())) {
            p->selA = selStart_;
            p->selB = selEnd_;
            p->hasSel = hasSel_;
        }
    }

    void loadPaneSelection()
    {
        Pane *p = panes_.value(activePaneId());
        selStart_ = p ? p->selA : QPoint(0, 0);
        selEnd_ = p ? p->selB : QPoint(0, 0);
        hasSel_ = p ? p->hasSel : false;
    }

    void activatePane(int id)
    {
        if (activeTab_ < 0 || activeTab_ >= tabs_.size()) return;
        if (!findLeaf(tabs_[activeTab_].root, id)) return;
        if (id != tabs_[activeTab_].activePane) {
            savePaneSelection();
            tabs_[activeTab_].activePane = id;
            loadPaneSelection();
        }
        relayout();
        pushScene(true);
    }

    int paneAt(const QPoint &pt) const
    {
        if (activeTab_ < 0 || activeTab_ >= tabs_.size()) return -1;
        QVector<int> ids;
        collectLeaves(tabs_[activeTab_].root, &ids);
        for (int id : ids) {
            Pane *p = panes_.value(id);
            if (p && p->rect.contains(pt)) return id;
        }
        return -1;
    }

    PaneNode *separatorAt(const QPoint &pt) const
    {
        for (const auto &s : separators_)
            if (s.first.adjusted(-1, -1, 1, 1).contains(pt)) return s.second;
        return nullptr;
    }

    int tabAt(const QPoint &pt) const
    {
        for (int i = 0; i < tabRects_.size(); ++i)
            if (tabRects_[i].contains(pt)) return i;
        return -1;
    }

    // 返回绝对行号（history + screen），这样回看历史时选区也跟着内容走
    QPoint cellAtInPane(const QPoint &pt, int paneId) const
    {
        Pane *p = panes_.value(paneId);
        if (!p || p->rect.isEmpty() || !p->term) return QPoint(-1, -1);
        const int c = int((pt.x() - p->rect.x()) / qMax(1.0, cw_));
        const int rVis = int((pt.y() - p->rect.y()) / qMax(1.0, ch_));
        const Parser &parser = p->term->parser;
        const int hist = parser.histSize();
        const int off = qBound(0, p->scroll, hist);
        const int absR = hist - off + rVis;
        return QPoint(qBound(0, c, parser.screen.cols - 1),
                      qBound(0, absR, hist + parser.screen.rows - 1));
    }

    void pollWebState()
    {
        if (webStatePath_.isEmpty()) return;
        const QFileInfo fi(webStatePath_);
        if (!fi.exists()) return;
        // 只在 state 文件真的被重写过（mtime 变化）时才应用：否则 API 驱动的状态
        // （{"op":"session","state":...}）会被同一份旧文件每 120ms 盖回 idle。
        const QDateTime mtime = fi.lastModified();
        if (mtime == webStateMtime_) return;
        webStateMtime_ = mtime;
        QFile f(webStatePath_);
        if (!f.open(QIODevice::ReadOnly)) return;
        const QString s = QString::fromUtf8(f.readAll()).trimmed();
        f.close();
        // done 是瞬态（庆祝一下就该回 idle）：启动时读到上次残留的 done 直接忽略
        if (firstStatePoll_) {
            firstStatePoll_ = false;
            if (s == QLatin1String("done")) return;
        }
        if (!s.isEmpty() && s != webState_) setL2dState(s);
    }

    // 视线跟随：mouseMove 可能每秒几十上百次，每个事件跑一次 runJavaScript 太重，
    // 也会让页面不停重绘（失焦时看起来像闪）。这里只记目标值，由 30fps 的定时器
    // 统一发一次，并且值没变就不发。
    void setL2dCursor(qreal nx, qreal ny)
    {
        if (!webMode_ || !webL2d_) return;
        cursorX_ = nx;
        cursorY_ = ny;
    }

    void pushCursor()
    {
        if (!webMode_ || !webL2d_) return;
        if (qFuzzyCompare(cursorX_, cursorSentX_) && qFuzzyCompare(cursorY_, cursorSentY_)) return;
        cursorSentX_ = cursorX_;
        cursorSentY_ = cursorY_;
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setCursor(%1,%2)")
                .arg(cursorX_, 0, 'f', 3).arg(cursorY_, 0, 'f', 3));
    }

    void applyTermStyle()
    {
        if (!webL2d_ || !webMode_) return;
        // 文字样式：颜色 / 字体族 / 字重 / 阴影（不再有“整屏黑底”那种东西）
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setTermStyle("
                           "{fg:'%1',font:'%2',weight:%3,shadow:%4,shadowStrength:%5})")
                .arg(uiSettings.termFg, uiSettings.termFontFamily)
                .arg(uiSettings.termWeight)
                .arg(uiSettings.termShadow ? QStringLiteral("true") : QStringLiteral("false"))
                .arg(uiSettings.termShadowStrength, 0, 'f', 2));
    }

    // Live2D 模型选择：custom 为空 = 内置大肥鱼（assets/web/model/model.model3.json）。
    // 只有选择真的变了才下发，避免每次启动都重新加载几十 MB 的模型。
    void applyL2dModel(const QString &custom, bool force = false)
    {
        if (!webL2d_ || !webMode_) return;
        if (!force && custom == appliedL2dModel_) return;
        appliedL2dModel_ = custom;
        QString url;
        if (custom.isEmpty()) {
            const QString def = assetsDir + QStringLiteral("/web/model/model.model3.json");
            url = QFileInfo::exists(def)
                      ? QUrl::fromLocalFile(def).toString()
                      : QStringLiteral("model/model.model3.json");   // 页面内的相对默认值
        } else {
            url = QUrl::fromLocalFile(custom).toString();
        }
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.loadModel('%1')").arg(url));
    }

    // 壁纸 + 染色交给页面画（CSS background-image）。web 模式下 Qt 不再绘制壁纸，
    // 窗口里只有一个不透明的 Chromium 表面——这是闪屏的根治点。
    void applyWebBackground()
    {
        if (!webL2d_ || !webMode_) return;
        const QString url = (wallpaperPath_.isEmpty() || wallpaper.isNull())
            ? QString()
            : QUrl::fromLocalFile(wallpaperPath_).toString();
        webL2d_->page()->runJavaScript(
            QStringLiteral("window.donsole && window.donsole.setBg({url:'%1',opacity:%2,tint:'%3',"
                           "strength:%4,base:'%5'})")
                .arg(url)
                .arg(wallpaperOpacity, 0, 'f', 3)
                .arg(uiSettings.bgTint)
                .arg(uiSettings.bgTintStrength, 0, 'f', 3)
                .arg(baseColor.name()));
    }

    void setFontSize(double pt)
    {
        termFont.setPointSizeF(pt);
        QFontMetricsF fm(termFont);
        cw_ = qMax(6.0, qMax(fm.averageCharWidth(), fm.horizontalAdvance(QLatin1Char('0'))));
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
        if (!f.isEmpty() && pm.load(f)) {
            wallpaper = pm;
            wallpaperPath_ = QFileInfo(f).absoluteFilePath();
        }
        wallpaperOpacity = s.bgOpacity;
        applyWebBackground();   // web 模式下背景由页面画

        // 字体族 + 字重（会影响行列尺寸，所以先落到 termFont 再算字号）
        if (!s.termFontFamily.isEmpty()) termFont.setFamily(s.termFontFamily);
        termFont.setWeight(s.termWeight >= 600 ? QFont::Bold : QFont::Normal);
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
                // 模型选择：空字符串 = 内置大肥鱼。切回内置也要真的把模型换回去，
                // 否则会停在上一个第三方模型上。
                applyL2dModel(s.l2dCustom);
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
        // 入参是屏幕行号；内部存绝对行号（history + screen）
        const int hist = term ? term->parser.histSize() : 0;
        selStart_ = QPoint(c1, r1 + hist);
        selEnd_ = QPoint(c2, r2 + hist);
        hasSel_ = true;
        sceneDirty_ = true;
        update();
    }

    QString selectedText() const
    {
        Terminal *t = activeTerm();
        if (!hasSel_ || !t) return {};
        QPoint a = selStart_, b = selEnd_;
        if (a.y() > b.y() || (a.y() == b.y() && a.x() > b.x())) std::swap(a, b);
        const Screen &s = t->parser.screen;
        const int hist = t->parser.histSize();
        auto lineAt = [&](int absR) -> const QVector<Cell> * {
            if (absR < 0) return nullptr;
            if (absR < hist) return &t->parser.histLine(absR);
            const int sr = absR - hist;
            if (sr < 0 || sr >= s.rows) return nullptr;
            return &s.grid[sr];
        };
        QStringList lines;
        for (int r = qMax(0, a.y()); r <= b.y(); ++r) {
            const QVector<Cell> *row = lineAt(r);
            if (!row) continue;
            int from = (r == a.y()) ? a.x() : 0;
            int to = (r == b.y()) ? b.x() : s.cols - 1;
            from = qBound(0, from, s.cols - 1);
            to = qBound(0, to, s.cols - 1);
            if (to < from) continue;
            QString line;
            for (int c = from; c <= to; ++c) {
                const char32_t ch = row->at(c).ch;
                line += QString::fromUcs4(&ch, 1);
                if (cellWidth(ch) == 2) ++c;
            }
            while (line.endsWith(QLatin1Char(' '))) line.chop(1);
            lines << line;
        }
        return lines.join(QLatin1Char('\n'));
    }

    // 启动时给 shell 一个和窗口匹配的初始大小（标签条还没出来，按整窗算）
    void resizeToCells()
    {
        const int chrome = dpx(kToolbarH) + (tabs_.size() > 1 ? dpx(kTabBarH) : 0);
        const int c = qMax(20, int(width() / cw_));
        const int r = qMax(6, int((height() - chrome) / ch_));
        if (term) term->resizeNow(r, c);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        QRect rect = this->rect();
        p.fillRect(rect, baseColor);

        // web 模式：壁纸、染色、L2D、文字全都由页面负责，Qt 只留底色，
        // 这样窗口里只有页面一个不透明表面（不再有透明表面和父窗口的合成）。
        if (webMode_) return;

        // —— 与 Konsole 一致：先按 opacity 铺底，再画壁纸（全分辨率 pixmap）
        if (!wallpaper.isNull()) {
            p.setOpacity(wallpaperOpacity);
            p.drawPixmap(QRectF(rect), wallpaper, scaledSource(rect));
            p.setOpacity(1.0);
        }

        // 背景染色（类 Win7 玻璃）：可调颜色 + 强度
        if (uiSettings.bgTintStrength > 0.001) {
            QColor tint(uiSettings.bgTint);
            if (tint.isValid()) {
                tint.setAlphaF(qBound(0.0, uiSettings.bgTintStrength, 1.0));
                p.fillRect(rect, tint);
            }
        }

        if (l2d_) {
            if (QPixmap *pm = l2d_->frame()) {
                if (!pm->isNull()) {
                    const QRectF dst = l2d_->targetRect(rect.size());
                    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
                    p.drawPixmap(dst, *pm, QRectF(pm->rect()));
                }
            }
        }

        paintForeground(p);
    }

    // 文字/选区/光标（只在非 web 模式用；web 模式下这些都由页面画布绘制）
    void paintForeground(QPainter &p)
    {
        QRect rect = this->rect();
        const Screen &s = activeTerm()->parser.screen;

        // 先铺完所有单元格背景，再画文字：宽字符的字形会伸进下一格，
        // 如果边铺边画，续格的背景会把字形的右半边盖掉（中文标题/按钮被切一半）。
        for (int r = 0; r < s.rows; ++r) {
            const auto &row = s.grid[r];
            for (int c = 0; c < s.cols; ++c) {
                const Cell &cell = row[c];
                if (!cell.bg) continue;
                p.fillRect(QRectF(c * cw_, r * ch_, cw_, ch_), QColor(cell.bg));
            }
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

        p.setFont(termFont);
        for (int r = 0; r < s.rows; ++r) {
            const auto &row = s.grid[r];
            for (int c = 0; c < s.cols; ++c) {
                const Cell &cell = row[c];
                if (cell.ch == U' ') continue;
                qreal x = c * cw_;
                qreal y = r * ch_;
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
        drawPreedit(p);   // 非 web 模式：输入法组合文字直接由 Qt 画在光标处
    }

    void inputMethodEvent(QInputMethodEvent *e) override
    {
        const QString commit = e->commitString();
        if (!commit.isEmpty()) {
            if (Terminal *t = activeTerm()) t->writeText(commit);   // 已上屏的文字直接送进 pty
        }
        preedit_ = e->preeditString();
        if (webMode_) { termDirty_ = true; sceneDirty_ = true; }   // 由 40ms 的 pushScene 带进页面
        update();
        e->accept();
    }

    QVariant inputMethodQuery(Qt::InputMethodQuery q) const override
    {
        if (q == Qt::ImEnabled) return true;
        if (q == Qt::ImHints) return int(Qt::ImhNoPredictiveText);
        if (q == Qt::ImCursorRectangle && activeTerm()) {
            const Screen &s = activeTerm()->parser.screen;
            Pane *p = panes_.value(activePaneId());
            const QRect r = p ? p->rect : QRect(0, 0, 0, 0);
            return QRectF(r.x() + s.cc * cw_, r.y() + s.cr * ch_, cw_, ch_).toRect();
        }
        if (q == Qt::ImSurroundingText) return QString();
        return QWidget::inputMethodQuery(q);
    }

    void dragEnterEvent(QDragEnterEvent *e) override
    {
        if (e->mimeData()->hasUrls() || e->mimeData()->hasText()) e->acceptProposedAction();
    }

    void dropEvent(QDropEvent *e) override
    {
        QStringList parts;
        if (e->mimeData()->hasUrls()) {
            for (const QUrl &u : e->mimeData()->urls()) {
                if (!u.isLocalFile()) continue;
                QString p = QDir::toNativeSeparators(u.toLocalFile());
                if (p.contains(QLatin1Char(' '))) p = QLatin1Char('"') + p + QLatin1Char('"');
                parts << p;
            }
        }
        QString text = parts.isEmpty() ? e->mimeData()->text().trimmed() : parts.join(QLatin1Char(' '));
        if (text.isEmpty()) { e->ignore(); return; }
        if (Terminal *t = activeTerm()) t->writeText(text);
        setFocus(Qt::MouseFocusReason);
        e->acceptProposedAction();
    }

    bool focusNextPrevChild(bool) override { return false; }

    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->key() == Qt::Key_Escape && adjustMode_) { exitAdjustMode(); return; }
        const bool ctrl = e->modifiers() & Qt::ControlModifier;
        const bool shift = e->modifiers() & Qt::ShiftModifier;
        // 多标签 / 分屏快捷键（照 Konsole 的习惯）
        if (ctrl && shift) {
            switch (e->key()) {
            case Qt::Key_L: enterAdjustMode(); return;
            case Qt::Key_T: newTab(); return;
            case Qt::Key_W: closeActivePane(); return;
            case Qt::Key_O: splitActive(Qt::Horizontal); return;   // 左右分屏
            case Qt::Key_E: splitActive(Qt::Vertical); return;     // 上下分屏
            case Qt::Key_F: toggleMaximizePane(activePaneId()); return;   // 最大化窗格
            case Qt::Key_Right: focusPane(+1); return;
            case Qt::Key_Left:  focusPane(-1); return;
            case Qt::Key_Down:  focusPane(+1); return;
            case Qt::Key_Up:    focusPane(-1); return;
            case Qt::Key_Tab:   switchTab(+1); return;
            case Qt::Key_Backtab: switchTab(-1); return;
            default: break;
            }
        }
        if (ctrl && e->key() == Qt::Key_Comma) {
            openSettings();
            return;
        }
        if (!preedit_.isEmpty()) {          // 输入法正在组合：按键交给 IME
            e->ignore();
            return;
        }
        QByteArray out = encodeKey(e);
        if (!out.isEmpty()) {
            Terminal *t = activeTerm();
            if (!t) return;
            // shell 还没画出第一屏时先攒着：此时光标坐标还是 0,0，直接写会打到左上角
            const QString txt = QString::fromUtf8(out);
            if (t->outSeq() == 0 && pendingKeys_.size() < 256)
                pendingKeys_ += txt;
            else
                t->writeText(txt);
            // 一输入就回到底部（在历史里查找时这是常识行为）
            if (Pane *p = panes_.value(activePaneId())) {
                p->scroll = 0;
                p->histSeen = t->parser.histSize();
                sceneDirty_ = true;
            }
            e->accept();
        } else {
            QWidget::keyPressEvent(e);
        }
    }

    void resizeEvent(QResizeEvent *e) override
    {
        QWidget::resizeEvent(e);
        layoutLayers();
        relayout();
        pushScene(true);
    }

    void wheelEvent(QWheelEvent *e) override
    {
        if (adjustMode_) {
            uiSettings.l2dScale = qBound(0.3, uiSettings.l2dScale + e->angleDelta().y() / 1200.0, 5.0);
            adjustApply();
            e->accept();
            return;
        }
        // 滚轮回滚历史（滚轮在哪个窗格就滚哪个）
        int pid = paneAt(e->position().toPoint());
        if (pid < 0) pid = activePaneId();
        Pane *p = panes_.value(pid);
        if (!p || !p->term) { QWidget::wheelEvent(e); return; }
        const int hist = p->term->parser.histSize();
        if (hist <= 0) { QWidget::wheelEvent(e); return; }
        const int delta = e->angleDelta().y();
        if (delta == 0) { QWidget::wheelEvent(e); return; }
        p->scroll = qBound(0, p->scroll + (delta > 0 ? 3 : -3), hist);
        p->histSeen = hist;
        sceneDirty_ = true;
        pushScene();
        e->accept();
    }

    void mousePressEvent(QMouseEvent *e) override
    {
        setFocus(Qt::MouseFocusReason);   // IME 跟随焦点
        if (adjustMode_) {
            if (e->button() == Qt::LeftButton) adjustLast_ = e->pos();
            return;
        }
        const QPoint pos = e->pos();

        // —— 工具栏：新建标签页 / 拆分视图 / 复制 / 粘贴 / 设置
        if (pos.y() < dpx(kToolbarH)) {
            if (e->button() == Qt::LeftButton) {
                for (const auto &b : toolbarButtons_)
                    if (b.rect.contains(pos)) { toolbarAction(b.id); return; }
            }
            return;
        }
        // —— 标签条：点标签切标签、点 × 关窗格、点 + 新建标签
        if (tabs_.size() > 1 && pos.y() < dpx(kToolbarH) + dpx(kTabBarH)) {
            if (e->button() != Qt::LeftButton) return;
            if (newTabRect_.contains(pos)) { newTab(); return; }
            const int ti = tabAt(pos);
            if (ti >= 0) {
                if (ti < tabCloseRects_.size() && tabCloseRects_[ti].contains(pos)) {
                    savePaneSelection();
                    activeTab_ = ti;
                    loadPaneSelection();
                    syncActiveTabState();
                    closeActivePane();
                } else if (ti != activeTab_) {
                    savePaneSelection();
                    activeTab_ = ti;
                    loadPaneSelection();
                    syncActiveTabState();
                    relayout();
                    pushScene(true);
                }
            }
            return;
        }

        // —— 窗格标题条：按钮 = 移到新标签页 / 最大化 / 关闭；点空白处 = 选中窗格
        for (auto *p : panes_) {
            if (p->headerRect.isEmpty() || !p->headerRect.contains(pos)) continue;
            if (e->button() != Qt::LeftButton) return;
            for (const auto &b : p->headerButtons) {
                if (!b.rect.contains(pos)) continue;
                if (b.id == QLatin1String("move")) {
                    if (p->id != activePaneId()) activatePane(p->id);
                    ungroupActivePane();
                } else if (b.id == QLatin1String("max")) {
                    toggleMaximizePane(p->id);
                } else if (b.id == QLatin1String("close")) {
                    if (p->id != activePaneId()) activatePane(p->id);
                    closeActivePane();
                }
                return;
            }
            if (p->id != activePaneId()) activatePane(p->id);
            return;
        }

        // —— 分割条：按下开始拖动
        if (e->button() == Qt::LeftButton) {
            for (const auto &s : separators_) {
                if (s.first.adjusted(-1, -1, 1, 1).contains(pos)) {
                    dragSep_ = s.second;
                    dragSepRect_ = subtreeRect(dragSep_);
                    setCursor(Qt::SplitHCursor);
                    return;
                }
            }
        }

        // —— 窗格：先激活，再开始选区
        const int pid = paneAt(pos);
        if (pid >= 0 && pid != activePaneId()) activatePane(pid);
        if (e->button() == Qt::LeftButton && pid >= 0) {
            selecting_ = true;
            selStart_ = cellAtInPane(pos, pid);
            selEnd_ = selStart_;
            hasSel_ = true;
            sceneDirty_ = true;
            pushScene();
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
        // 拖动分割条改比例
        if (dragSep_ && (e->buttons() & Qt::LeftButton)) {
            const QRect r = dragSepRect_;
            if (dragSep_->orient == Qt::Horizontal) {
                if (r.width() > dpx(kGap))
                    dragSep_->ratio = qBound(0.10, (e->pos().x() - r.x()) / qreal(r.width() - dpx(kGap)), 0.90);
            } else {
                if (r.height() > dpx(kGap))
                    dragSep_->ratio = qBound(0.10, (e->pos().y() - r.y()) / qreal(r.height() - dpx(kGap)), 0.90);
            }
            relayout();
            pushScene();
            return;
        }
        if (!selecting_) return;
        const int pid = activePaneId();
        const QPoint c = cellAtInPane(e->pos(), pid);
        if (c != selEnd_) { selEnd_ = c; sceneDirty_ = true; pushScene(); }
    }

    void mouseReleaseEvent(QMouseEvent *e) override
    {
        if (adjustMode_) return;
        if (dragSep_) {
            dragSep_ = nullptr;
            setCursor(Qt::IBeamCursor);
            pushScene(true);
            return;
        }
        if (e->button() != Qt::LeftButton || !selecting_) return;
        selecting_ = false;
        if (selStart_ == selEnd_) hasSel_ = false;   // 单击 = 取消选中
        sceneDirty_ = true;                          // web 模式：让页面把旧高亮擦掉
        pushScene();
    }

    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        if (adjustMode_) { exitAdjustMode(); return; }
        const int pid = paneAt(e->pos());
        if (pid < 0) return;
        if (pid != activePaneId()) activatePane(pid);
        const QPoint c = cellAtInPane(e->pos(), pid);
        Terminal *t = activeTerm();
        if (!t) return;
        const Screen &s = t->parser.screen;
        const int hist = t->parser.histSize();
        const QVector<Cell> *row = nullptr;
        if (c.y() < hist) row = &t->parser.histLine(c.y());
        else if (c.y() - hist >= 0 && c.y() - hist < s.rows) row = &s.grid[c.y() - hist];
        if (!row) return;
        auto isWord = [](char32_t ch) {
            return (ch >= U'0' && ch <= U'9') || (ch >= U'a' && ch <= U'z') ||
                   (ch >= U'A' && ch <= U'Z') || ch == U'_' || ch == U'-' || ch == U'.' ||
                   ch == U'/' || ch == U':' ;
        };
        int a = c.x(), b = c.x();
        while (a > 0 && isWord(row->at(a - 1).ch)) --a;
        while (b < s.cols - 1 && isWord(row->at(b + 1).ch)) ++b;
        selStart_ = QPoint(a, c.y());
        selEnd_ = QPoint(b, c.y());
        hasSel_ = true;
        sceneDirty_ = true;
        pushScene();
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
        QAction *newTabA = menu.addAction(QStringLiteral("新建标签"));
        newTabA->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+T")));
        QAction *splitMenuA = menu.addAction(QStringLiteral("拆分视图…"));
        const bool groupedNow = activeTab_ >= 0 && activeTab_ < tabs_.size()
                                && tabs_[activeTab_].root && !tabs_[activeTab_].root->leaf;
        QAction *ungroupA = menu.addAction(QStringLiteral("取消分组"));
        ungroupA->setEnabled(groupedNow);
        QAction *closePaneA = menu.addAction(QStringLiteral("关闭当前窗格"));
        closePaneA->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+W")));
        menu.addSeparator();
        QAction *settings = menu.addAction(QStringLiteral("设置…"));
        settings->setShortcut(QKeySequence(QStringLiteral("Ctrl+,")));
        QAction *chosen = menu.exec(e->globalPos());
        if (chosen == copy) copySelection();
        else if (chosen == paste) pasteClipboard();
        else if (chosen == all) {
            Terminal *t = activeTerm();
            if (t) {
                const int hist = t->parser.histSize();
                selStart_ = QPoint(0, 0);
                selEnd_ = QPoint(t->parser.screen.cols - 1, hist + t->parser.screen.rows - 1);
                hasSel_ = true;
                sceneDirty_ = true;
            }
        } else if (chosen == clear) {
            if (Terminal *t = activeTerm()) t->write("\x0c");
        } else if (chosen == newTabA) {
            newTab();
        } else if (chosen == splitMenuA) {
            showSplitMenu();
        } else if (chosen == ungroupA) {
            ungroupActivePane();
        } else if (chosen == closePaneA) {
            closeActivePane();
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
            if (Terminal *t = activeTerm()) {
                const int hist = t->parser.histSize();
                selStart_ = QPoint(0, 0);
                selEnd_ = QPoint(t->parser.screen.cols - 1, hist + t->parser.screen.rows - 1);
                hasSel_ = true;
                sceneDirty_ = true;
            }
            return {};
        }

        switch (key) {
        case Qt::Key_Return: case Qt::Key_Enter: return "\r";
        case Qt::Key_Backspace: return "\x7f";
        case Qt::Key_Tab: return "\t";
        case Qt::Key_Backtab: return "\x1b[Z";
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
        // 兼容旧调用：先按窗格命中，再换算成该窗格内的单元格
        int pid = paneAt(pos);
        if (pid < 0) return QPoint(-1, -1);
        return cellAtInPane(pos, pid);
    }

    void copySelection()
    {
        const QString text = selectedText();
        if (!text.isEmpty()) QApplication::clipboard()->setText(text);
    }

    void pasteClipboard()
    {
        const QMimeData *md = QApplication::clipboard()->mimeData();
        if (md && md->hasUrls()) {
            QStringList parts;
            for (const QUrl &u : md->urls()) {
                if (!u.isLocalFile()) continue;
                QString p = QDir::toNativeSeparators(u.toLocalFile());
                if (p.contains(QLatin1Char(' '))) p = QLatin1Char('"') + p + QLatin1Char('"');
                parts << p;
            }
            if (!parts.isEmpty()) {
                if (Terminal *t = activeTerm()) t->writeText(parts.join(QLatin1Char(' ')));
                return;
            }
        }
        QString text = QApplication::clipboard()->text();
        if (text.isEmpty()) return;
        text.replace(QStringLiteral("\r\n"), QStringLiteral("\r"));
        text.replace(QLatin1Char('\n'), QLatin1Char('\r'));
        if (Terminal *t = activeTerm()) t->write(text.toUtf8());   // 让 readline 按“回车”处理
    }
};

// ============================================================ API（JSON over QLocalSocket）
class ApiServer : public QObject {
    Q_OBJECT
public:
    // 请求里带 {"pane":N} 就作用到那个窗格，否则用主窗格
    Terminal *termFor(const QJsonObject &req)
    {
        if (view_ && req.contains(QStringLiteral("pane"))) {
            if (Terminal *t = view_->termById(req.value(QStringLiteral("pane")).toInt())) return t;
        }
        return term_;
    }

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
            Terminal *t = termFor(req);
            reply(s, {{QStringLiteral("op"), QStringLiteral("screen")},
                      {QStringLiteral("pane"), t == term_ ? 1 : 0},
                      {QStringLiteral("text"), t->screenText()}});
        } else if (op == QLatin1String("clear")) {
            termFor(req)->parser.screen.eraseDisplay(2);
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("send")) {
            termFor(req)->writeText(req.value(QStringLiteral("data")).toString());
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("ping")) {
            Terminal *t = termFor(req);
            reply(s, {{QStringLiteral("op"), QStringLiteral("pong")},
                      {QStringLiteral("rows"), t->rows},
                      {QStringLiteral("cols"), t->cols}});
        } else if (op == QLatin1String("dump")) {
            Terminal *t = termFor(req);
            reply(s, {{QStringLiteral("op"), QStringLiteral("text")},
                      {QStringLiteral("text"), t->screenText()}});
        } else if (op == QLatin1String("type")) {
            termFor(req)->writeText(req.value(QStringLiteral("data")).toString());
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("resize")) {
            Terminal *t = termFor(req);
            t->resizeTo(req.value(QStringLiteral("rows")).toInt(t->rows),
                        req.value(QStringLiteral("cols")).toInt(t->cols));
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
        } else if (op == QLatin1String("session")) {
            if (view_) {
                if (req.contains(QStringLiteral("name"))) {
                    const QString nm = req.value(QStringLiteral("name")).toString();
                    view_->setSessionName(nm);   // 同时成为当前标签页的标题
                }
                if (req.contains(QStringLiteral("state")))
                    view_->setSessionState(req.value(QStringLiteral("state")).toString());
                // 同步 L2D：状态名原样传下去（idle=眼神跟随 / working=查阅书籍 /
                // thinking=深度思考 / done=脸红求夸）。不要把 working 折成 thinking——页面里
                // 这是两个不同动作；未知状态一律回落 idle。
                QString l2d = view_->sessionState();
                if (l2d != QLatin1String("idle") && l2d != QLatin1String("working")
                    && l2d != QLatin1String("thinking") && l2d != QLatin1String("done"))
                    l2d = QStringLiteral("idle");
                view_->setL2dState(l2d);
                reply(s, {{QStringLiteral("op"), QStringLiteral("session")},
                          {QStringLiteral("ok"), true},
                          {QStringLiteral("name"), view_->sessionName()},
                          {QStringLiteral("state"), view_->sessionState()},
                          {QStringLiteral("l2d"), l2d}});
                return;
            }
            reply(s, {{QStringLiteral("op"), QStringLiteral("error")},
                      {QStringLiteral("message"), QStringLiteral("no view")}});
        } else if (op == QLatin1String("panes")) {
            if (!view_) { reply(s, {{QStringLiteral("op"), QStringLiteral("error")},
                                    {QStringLiteral("message"), QStringLiteral("no view")}}); return; }
            QJsonObject out = view_->panesInfo();
            out.insert(QStringLiteral("op"), QStringLiteral("panes"));
            reply(s, out);
        } else if (op == QLatin1String("split")) {
            if (!view_) { reply(s, {{QStringLiteral("op"), QStringLiteral("error")},
                                    {QStringLiteral("message"), QStringLiteral("no view")}}); return; }
            const QString orient = req.value(QStringLiteral("orientation")).toString();
            view_->splitActive(orient == QLatin1String("h") || orient == QLatin1String("top-bottom")
                                   ? Qt::Vertical : Qt::Horizontal);
            QJsonObject out = view_->panesInfo();
            out.insert(QStringLiteral("op"), QStringLiteral("split"));
            reply(s, out);
        } else if (op == QLatin1String("select")) {
            if (view_) view_->selectVisible(req.value(QStringLiteral("pane")).toInt(0),
                                            req.value(QStringLiteral("r1")).toInt(0),
                                            req.value(QStringLiteral("c1")).toInt(0),
                                            req.value(QStringLiteral("r2")).toInt(0),
                                            req.value(QStringLiteral("c2")).toInt(-1));
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("selected")) {
            reply(s, {{QStringLiteral("op"), QStringLiteral("selected")},
                      {QStringLiteral("text"), view_ ? view_->selectedText() : QString()}});
        } else if (op == QLatin1String("scroll")) {
            if (view_) view_->scrollPane(req.value(QStringLiteral("pane")).toInt(0),
                                         req.value(QStringLiteral("off")).toInt(0));
            reply(s, {{QStringLiteral("op"), QStringLiteral("ack")}});
        } else if (op == QLatin1String("ungroup")) {
            if (!view_) { reply(s, {{QStringLiteral("op"), QStringLiteral("error")},
                                    {QStringLiteral("message"), QStringLiteral("no view")}}); return; }
            view_->ungroupActivePane();
            QJsonObject out = view_->panesInfo();
            out.insert(QStringLiteral("op"), QStringLiteral("ungroup"));
            reply(s, out);
        } else if (op == QLatin1String("tab-new") || op == QLatin1String("tab-close")
                   || op == QLatin1String("tab-next")) {
            if (!view_) { reply(s, {{QStringLiteral("op"), QStringLiteral("error")},
                                    {QStringLiteral("message"), QStringLiteral("no view")}}); return; }
            if (op == QLatin1String("tab-new")) view_->newTab();
            else if (op == QLatin1String("tab-close")) view_->closeActivePane(false);
            else view_->switchTab(+1);
            QJsonObject out = view_->panesInfo();
            out.insert(QStringLiteral("op"), op);
            reply(s, out);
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

#ifdef Q_OS_WIN
static int runPtyHost(QApplication &app, const QString &pipe, const QString &stateDir, const QString &shellOpt)
{
    QLocalSocket *peer = nullptr;
    for (int i = 0; i < 40 && !peer; ++i) {
        auto *cand = new QLocalSocket;
        cand->connectToServer(pipe);
        if (cand->waitForConnected(500)) peer = cand; else delete cand;
        if (!peer) QThread::msleep(250);
    }
    if (!peer) { DONLOG("donsole-t: host 等不到 GUI 管道 %s\n", qPrintable(pipe)); return 2; }

    auto send = [](QLocalSocket *sock, char type, int pane, const QByteArray &payload = {}) {
        if (!sock || sock->state() != QLocalSocket::ConnectedState) return;
        QByteArray b;
        b.append(type);
        b.append(char(pane & 0xff));
        const quint32 n = quint32(payload.size());
        b.append(char(n & 0xff)); b.append(char((n >> 8) & 0xff));
        b.append(char((n >> 16) & 0xff)); b.append(char((n >> 24) & 0xff));
        b.append(payload);
        sock->write(b); sock->flush();
    };

    // 多窗格：host 在 High 权限下为每个窗格起一个 shell，帧里带 pane id 路由。
    QHash<int, Terminal *> *panes = new QHash<int, Terminal *>;
    auto startPane = [&](int id) {
        if (panes->contains(id)) return;
        auto *t = new Terminal;
        if (!t->start(stateDir, shellOpt)) {
            DONLOG("donsole-t: host 启动窗格 %d 的 shell 失败\n", id);
            delete t;
            send(peer, 0x58, id);
            return;
        }
        DONLOG("donsole-t: host pane %d ready (shell IL=0x%x, self IL=0x%x)\n",
               id, pidIL(DWORD(t->rawPty()->shellPid())), curProcessIL());
        // dataReady 来自 ConPTY 读线程：必须让 Qt 队列投递到主线程再碰 socket
        QObject::connect(t->rawPty(), &Pty::dataReady, &app, [peer, id](const QByteArray &d) {
            if (!peer || peer->state() != QLocalSocket::ConnectedState) return;
            QByteArray b; b.append(char(0x44)); b.append(char(id & 0xff));
            const quint32 n = quint32(d.size());
            b.append(char(n & 0xff)); b.append(char((n >> 8) & 0xff));
            b.append(char((n >> 16) & 0xff)); b.append(char((n >> 24) & 0xff));
            b.append(d);
            peer->write(b); peer->flush();
        });
        QObject::connect(t->rawPty(), &Pty::exited, &app, [peer, id] {
            if (!peer || peer->state() != QLocalSocket::ConnectedState) return;
            QByteArray b; b.append(char(0x58)); b.append(char(id & 0xff));
            b.append(char(0)); b.append(char(0)); b.append(char(0)); b.append(char(0));
            peer->write(b); peer->flush();
        });
        panes->insert(id, t);
    };

    startPane(1);

    QByteArray *rx = new QByteArray;
    QObject::connect(peer, &QLocalSocket::readyRead, [&, rx] {
        *rx += peer->readAll();
        while (rx->size() >= 6) {
            const char type = rx->at(0);
            const int pane = quint8(rx->at(1));
            const quint32 n = quint32(quint8(rx->at(2))) | (quint32(quint8(rx->at(3))) << 8)
                            | (quint32(quint8(rx->at(4))) << 16) | (quint32(quint8(rx->at(5))) << 24);
            if (quint32(rx->size()) < 6 + n) break;
            const QByteArray pl = rx->mid(6, int(n));
            rx->remove(0, 6 + int(n));
            Terminal *t = panes->value(pane);
            if (type == 0x43) {                       // 'C' 新建窗格
                startPane(pane);
            } else if (type == 0x49 && t) {           // 'I' 输入
                t->rawPty()->write(pl);
            } else if (type == 0x52 && t && pl.size() >= 4) {   // 'R' resize
                t->resizeTo(quint8(pl[0]) | (quint8(pl[1]) << 8), quint8(pl[2]) | (quint8(pl[3]) << 8));
            } else if (type == 0x58) {                // 'X' 关闭窗格
                if (Terminal *old = panes->take(pane)) {
                    old->rawPty()->closePty();
                    old->deleteLater();
                }
                if (panes->isEmpty()) QCoreApplication::quit();
            }
        }
    });
    QObject::connect(peer, &QLocalSocket::disconnected, [] { QCoreApplication::quit(); });
    return app.exec();
}
#endif

int main(int argc, char **argv)
{
#ifdef Q_OS_WIN
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
        setvbuf(stderr, nullptr, _IONBF, 0);
    }
#endif
    // QtWebEngine 要求：必须在 QApplication 之前设置
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts, true);
    // 允许 file:// 页面读取任意本地文件 —— 第三方 Live2D 模型（任意路径的 model3.json）需要
    bool deElevatedGui = false;
    for (int i = 1; i < argc; ++i)
        if (qstrcmp(argv[i], "--pty-connect") == 0) deElevatedGui = true;
    if (deElevatedGui) {
        qputenv("QTWEBENGINE_DISABLE_SANDBOX", "1");
        qputenv("QTWEBENGINE_CHROMIUM_FLAGS", "--no-sandbox --allow-file-access-from-files --enable-unsafe-swiftshader");
    }
    if (qEnvironmentVariableIsEmpty("QTWEBENGINE_CHROMIUM_FLAGS")) {
        // file:// 下要读模型文件；虚拟化/远程桌面/黑名单 GPU 时软件 WebGL 需要显式允许
        qputenv("QTWEBENGINE_CHROMIUM_FLAGS",
                "--allow-file-access-from-files --enable-unsafe-swiftshader "
                "--ignore-gpu-blocklist --enable-webgl");
    }
    QApplication app(argc, argv);
    // 降权 GUI 没有控制台，stderr 会整段丢掉 —— Chromium 崩溃前的 FATAL/CHECK 行也就看不到。
    // 把它接到 <exe目录>/donsole-gui.log（追加写，每次启动都在同一个文件里）。
    {
        DONLOG("donsole-t: start pid=%d\n", int(QCoreApplication::applicationPid()));
        if (deElevatedGui) {
            // 降权的 GUI 是 GUI 子系统、又没有控制台，stderr 会全部丢掉 ——
            // Chromium 崩溃前打印的 FATAL/CHECK 行也就无从查看。接到文件里。
            const QByteArray guiLog =
                (QCoreApplication::applicationDirPath() + QStringLiteral("/donsole-gui.log")).toLocal8Bit();
            if (FILE *f = freopen(guiLog.constData(), "a", stderr)) {
                setvbuf(stderr, nullptr, _IONBF, 0);
                DONLOG("donsole-t: gui stderr -> %s\n", guiLog.constData());
            }
        }
    }
#ifdef Q_OS_WIN
    SetUnhandledExceptionFilter(donCrashFilter);   // 崩溃时把模块+偏移写进日志
#endif
    qInstallMessageHandler(donQtMessageHandler);   // qWarning/qFatal 也进日志
    QCommandLineParser p;
    p.addHelpOption();
    p.addOption({{QStringLiteral("pty-host")}, QStringLiteral("(internal) pty host"), QStringLiteral("pipe")});
    p.addOption({{QStringLiteral("pty-connect")}, QStringLiteral("(internal) GUI waits for host"), QStringLiteral("pipe")});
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

    // 不传 --dir 时原来是空字符串 → 状态路径变成 "/l2d/state"（Windows 上落到 C:\l2d）。
    // 默认取当前目录，和 donsole CLI 的 <项目>/.donsole 习惯一致。
    QString stateDirArg = p.value(QStringLiteral("dir"));
    if (stateDirArg.isEmpty()) stateDirArg = QDir::currentPath();
    const QString stateDir = QFileInfo(stateDirArg).absoluteFilePath();
    QString socketPath = p.value(QStringLiteral("socket"));
    if (socketPath.isEmpty()) {
        const QString id = QString::number(qHash(stateDir), 16);
#ifdef Q_OS_WIN
        socketPath = QStringLiteral("donsole-") + id;   // 命名管道，名字里不能带路径
#else
        socketPath = QDir::tempPath() + QStringLiteral("/donsole-") + id + QStringLiteral(".sock");
#endif
    }

    // Windows 的分裂/提权参数只在这个平台有意义；其它平台 connectPipe 保持空。
    QString connectPipe;
#ifdef Q_OS_WIN
    const QString hostPipe = p.value(QStringLiteral("pty-host"));
    if (!hostPipe.isEmpty()) return runPtyHost(app, hostPipe, stateDir, p.value(QStringLiteral("shell")));

    connectPipe = p.value(QStringLiteral("pty-connect"));
    if (connectPipe.isEmpty() && curProcessIL() >= SECURITY_MANDATORY_HIGH_RID) {
        const QString pipe = QStringLiteral("donsole-host-%1")
                                 .arg(QRandomGenerator::global()->generate64(), 16, 16, QLatin1Char('0'));
        QStringList childArgs{ QStringLiteral("--pty-connect"), pipe };
        childArgs += QCoreApplication::arguments().mid(1);
        DONLOG("donsole-t: admin -> split, self IL=0x%x pipe=%s\n", curProcessIL(), qPrintable(pipe));
        if (launchUnelevated(QCoreApplication::applicationFilePath(), childArgs)) {
            const int rc = runPtyHost(app, pipe, stateDir, p.value(QStringLiteral("shell")));
            if (rc != 2) return rc;
            DONLOG("donsole-t: GUI 没连上，回退单进程提权窗口\n");
        } else {
            DONLOG("donsole-t: 降权启动失败，继续提权窗口\n");
        }
    }

    // 走到这里的都是 GUI 进程（pty host 已经在上面 return 了）：把子进程（Chromium 的
    // QtWebEngineProcess、本地 ConPTY 的 shell）绑进一个 "关句柄就杀光" 的 job，
    // 这样进程被 taskkill / 崩溃时不会留下孤儿（之前留过 1 GB 的 QtWebEngineProcess）。
    ensureChildrenDieWithUs();
#endif

    Terminal term;
    const QString shellOpt = p.value(QStringLiteral("shell"));
    if (!connectPipe.isEmpty()) term.setRemotePipe(connectPipe);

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
            DONLOG("donsole-t: l2d(live) url=%s state=%s\n",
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
        if (!ic.isNull()) {
            app.setWindowIcon(ic);
            view.setBaseIcon(ic);   // 标题/任务栏图标上的状态色点基于它合成
            break;
        }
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
    DONLOG("donsole-t: shell 已启动，准备显示窗口\n");
    // 多标签/分屏：把第一个终端登记为 pane 1。管理员分裂模式下 pty 在 host 里，
    // 协议还没升级成多 pane，所以那边先禁用新建。
    view.initPanes(stateDir, shellOpt, !connectPipe.isEmpty(), connectPipe);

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
        // 调试快照：等页面/WebGL 加载完再抓，可用 DONSOLE_SNAPSHOT_DELAY 调
        const int snapDelay = qEnvironmentVariableIntValue("DONSOLE_SNAPSHOT_DELAY");
        QTimer::singleShot(snapDelay > 0 ? snapDelay : 900, &app, [&view, &p] {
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

    QObject::connect(&app, &QCoreApplication::aboutToQuit, [] { DONLOG("donsole-t: 退出\n"); });
    if (!p.isSet(QStringLiteral("headless"))) view.show();
    DONLOG("donsole-t: 窗口已显示，进入事件循环\n");
    return app.exec();
}

#include "main.moc"
