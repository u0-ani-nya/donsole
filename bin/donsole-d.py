#!/usr/bin/env python3
"""donsole-d — donsole 的终端会话守护：自带终端模拟器 + Unix socket API。

子命令:
  serve            在当前目录起一个后台会话（bash on a pty）
  attach           接入已有会话（客户端，接管当前终端）
  exec '<cmd>'     在会话里执行命令，打印输出，返回退出码
  dump [-n N]      打印会话当前屏幕
  type '<keys>'    直接往会话里打字（不做命令包装）
  resize R C       调整会话尺寸
  ping / stop      探活 / 关闭

协议：Unix socket 上逐行 JSON。
"""
from __future__ import annotations

import argparse
import codecs
import re
import collections
import fcntl
import hashlib
import json
import os
import pty
import select
import signal
import socket
import struct
import sys
import termios
import time
import tty

# --------------------------------------------------------------------------
# 终端模拟器
# --------------------------------------------------------------------------

DEFAULT_FG = (222, 226, 235)


class Screen:
    """一个够用的 VT100/xterm 子集：SGR、光标移动、擦除、滚屏、备用屏。"""

    def __init__(self, rows: int, cols: int):
        self.rows, self.cols = rows, cols
        self.grid = [self._blank_row() for _ in range(rows)]
        self.main = None
        self.r = self.c = 0
        self.wrap = False
        self.fg = None
        self.bg = None
        self.bold = False
        self.visible = True
        self.dirty = set(range(rows))
        self.title = ""

    def _blank_row(self):
        return [[" ", None, None, False] for _ in range(self.cols)]

    # -- 基础操作 -----------------------------------------------------
    def mark(self, r):
        if 0 <= r < self.rows:
            self.dirty.add(r)

    def mark_all(self):
        self.dirty = set(range(self.rows))

    def scroll_up(self):
        self.grid.pop(0)
        self.grid.append(self._blank_row())
        self.mark_all()

    def put(self, ch):
        w = _width(ch)
        if self.wrap or (self.c + w > self.cols):
            self.c = 0
            self.r += 1
            self.wrap = False
            if self.r >= self.rows:
                self.scroll_up()
                self.r = self.rows - 1
        row = self.grid[self.r]
        row[self.c] = [ch, self.fg, self.bg, self.bold]
        self.mark(self.r)
        if w == 2 and self.c + 1 < self.cols:
            row[self.c + 1] = ["", self.fg, self.bg, self.bold]
        self.c += w
        if self.c >= self.cols:
            self.c = self.cols - 1
            self.wrap = True

    def erase_line(self, mode):
        row = self.grid[self.r]
        if mode == 0:
            for i in range(self.c, self.cols):
                row[i] = [" ", None, None, False]
        elif mode == 1:
            for i in range(0, min(self.c + 1, self.cols)):
                row[i] = [" ", None, None, False]
        else:
            for i in range(self.cols):
                row[i] = [" ", None, None, False]
        self.mark(self.r)

    def erase_display(self, mode):
        if mode == 2:
            self.grid = [self._blank_row() for _ in range(self.rows)]
            self.mark_all()
        elif mode == 0:
            self.erase_line(0)
            for r in range(self.r + 1, self.rows):
                self.grid[r] = self._blank_row()
                self.mark(r)
        elif mode == 1:
            for r in range(0, self.r):
                self.grid[r] = self._blank_row()
                self.mark(r)
            self.erase_line(1)

    def resize(self, rows, cols):
        rows = max(2, min(rows, 400))
        cols = max(10, min(cols, 1000))
        new = []
        for r in range(rows):
            if r < self.rows:
                old = self.grid[r][:cols]
                old += [[" ", None, None, False] for _ in range(cols - len(old))]
                new.append(old)
            else:
                new.append([[" ", None, None, False] for _ in range(cols)])
        self.grid = new
        self.rows, self.cols = rows, cols
        self.r = min(self.r, rows - 1)
        self.c = min(self.c, cols - 1)
        self.mark_all()

    # -- 解析 ---------------------------------------------------------
    def feed(self, text: str):
        i = 0
        n = len(text)
        while i < n:
            ch = text[i]
            if ch == "\x1b":
                i = self._escape(text, i)
                continue
            if ch == "\r":
                self.c = 0
                self.wrap = False
            elif ch == "\n":
                self.c = 0
                self.r += 1
                self.wrap = False
                if self.r >= self.rows:
                    self.scroll_up()
                    self.r = self.rows - 1
            elif ch == "\b":
                self.c = max(0, self.c - 1)
                self.wrap = False
            elif ch == "\t":
                self.c = min(self.cols - 1, (self.c // 8 + 1) * 8)
            elif ch == "\x07":
                pass
            elif ch >= " ":
                self.put(ch)
            i += 1

    def _escape(self, text, i):
        n = len(text)
        if i + 1 >= n:
            return n
        nxt = text[i + 1]
        if nxt == "[":
            j = i + 2
            while j < n and not ("@" <= text[j] <= "~"):
                j += 1
            if j >= n:
                return n
            params = text[i + 2:j]
            final = text[j]
            self._csi(params, final)
            return j + 1
        if nxt == "]":
            j = i + 2
            while j < n and text[j] not in "\x07":
                j += 1
            if j < n:
                try:
                    self.title = text[i + 2:j].split(";", 1)[-1]
                except Exception:
                    pass
            return j + 1
        if nxt in "()":
            return i + 3
        if nxt == "7":
            self.saved = (self.r, self.c)
            return i + 2
        if nxt == "8":
            if hasattr(self, "saved"):
                self.r, self.c = self.saved
            return i + 2
        return i + 2

    def _csi(self, params, final):
        priv = params.startswith("?")
        nums = []
        body = params[1:] if priv else params
        for part in body.split(";"):
            if part == "":
                nums.append(0)
            else:
                try:
                    nums.append(int(part.split(":")[0]))
                except ValueError:
                    nums.append(0)
        p = nums or [0]

        def arg(idx, default=1):
            if idx < len(p) and p[idx] != 0:
                return p[idx]
            return default

        if final == "H" or final == "f":
            self.r = min(self.rows - 1, max(0, arg(0) - 1))
            self.c = min(self.cols - 1, max(0, arg(1) - 1))
            self.wrap = False
        elif final == "A":
            self.r = max(0, self.r - arg(0))
        elif final == "B":
            self.r = min(self.rows - 1, self.r + arg(0))
        elif final == "C":
            self.c = min(self.cols - 1, self.c + arg(0))
        elif final == "D":
            self.c = max(0, self.c - arg(0))
        elif final == "G":
            self.c = min(self.cols - 1, max(0, arg(0) - 1))
        elif final == "d":
            self.r = min(self.rows - 1, max(0, arg(0) - 1))
        elif final == "J":
            self.erase_display(p[0] if p else 0)
        elif final == "K":
            self.erase_line(p[0] if p else 0)
        elif final == "m":
            self._sgr(p)
        elif final == "h" and priv:
            for v in p:
                if v == 1049:
                    self._enter_alt()
                elif v == 25:
                    self.visible = True
        elif final == "l" and priv:
            for v in p:
                if v == 1049:
                    self._leave_alt()
                elif v == 25:
                    self.visible = False
        # 其它序列忽略

    def _sgr(self, p):
        i = 0
        while i < len(p):
            v = p[i]
            if v == 0:
                self.fg, self.bg, self.bold = None, None, False
            elif v == 1:
                self.bold = True
            elif v == 2:
                self.fg = (140, 150, 175)
            elif v == 22:
                self.bold = False
            elif 30 <= v <= 37:
                self.fg = _BASIC[v - 30]
            elif v == 39:
                self.fg = None
            elif 40 <= v <= 47:
                self.bg = _BASIC[v - 40]
            elif v == 49:
                self.bg = None
            elif 90 <= v <= 97:
                self.fg = _BASIC[v - 90 + 8]
            elif 100 <= v <= 107:
                self.bg = _BASIC[v - 100 + 8]
            elif v == 38 and i + 1 < len(p):
                if p[i + 1] == 2 and i + 4 < len(p):
                    self.fg = (p[i + 2], p[i + 3], p[i + 4])
                    i += 4
                elif p[i + 1] == 5 and i + 2 < len(p):
                    self.fg = _256(p[i + 2])
                    i += 2
            elif v == 48 and i + 1 < len(p):
                if p[i + 1] == 2 and i + 4 < len(p):
                    self.bg = (p[i + 2], p[i + 3], p[i + 4])
                    i += 4
                elif p[i + 1] == 5 and i + 2 < len(p):
                    self.bg = _256(p[i + 2])
                    i += 2
            i += 1

    def _enter_alt(self):
        if self.main is None:
            self.main = (self.grid, self.r, self.c)
            self.grid = [self._blank_row() for _ in range(self.rows)]
            self.r = self.c = 0
            self.mark_all()

    def _leave_alt(self):
        if self.main is not None:
            self.grid, self.r, self.c = self.main
            self.main = None
            self.mark_all()

    # -- 导出 ---------------------------------------------------------
    def snapshot(self):
        rows = []
        for i in sorted(self.dirty):
            rows.append([i, self.grid[i]])
        return {
            "op": "rows",
            "rows": rows,
            "cursor": [self.r, self.c],
            "visible": self.visible,
            "size": [self.rows, self.cols],
        }

    def text(self, lines=None):
        out = []
        for row in self.grid:
            out.append("".join(cell[0] for cell in row).rstrip())
        while out and not out[-1].strip():
            out.pop()
        if lines:
            out = out[-lines:]
        return "\n".join(out)

    def clear_dirty(self):
        self.dirty = set()


_BASIC = [
    (90, 96, 110), (240, 106, 106), (126, 206, 154), (214, 178, 110),
    (128, 172, 240), (198, 142, 222), (112, 200, 212), (214, 222, 238),
]


def _256(n):
    if n < 16:
        return _BASIC[n] if n < 8 else (240, 240, 240)
    if n < 232:
        n -= 16
        r, g, b = n // 36, (n % 36) // 6, n % 6
        f = lambda v: 0 if v == 0 else 55 + v * 40
        return (f(r), f(g), f(b))
    v = 8 + (n - 232) * 10
    return (v, v, v)


def _width(ch):
    o = ord(ch)
    if o < 0x1100:
        return 1
    import unicodedata
    return 2 if unicodedata.east_asian_width(ch) in "WF" else 1


# --------------------------------------------------------------------------
# 服务端
# --------------------------------------------------------------------------

class Server:
    def __init__(self, state_dir: str, sock_path: str = ""):
        self.dir = state_dir
        self.run_dir = os.environ.get("DONSOLE_RUN_DIR") or os.path.join("/tmp", "donsole-run-" + _hash(state_dir))
        os.makedirs(self.run_dir, exist_ok=True)
        self.sock_path = sock_path or _sock_path(state_dir)
        self.rows, self.cols = 32, 110
        self.screen = Screen(self.rows, self.cols)
        self.pty_fd = None
        self.pid = 0
        self.started = time.time()
        self.clients = {}
        self.subscribers = set()
        self.pending = None      # (sock, cmd, deadline)
        self.raw_exec = None     # 原始注入状态（前台是 ssh/vim 时用）
        self.out_seq = 0         # 输出流序号
        self.out_chunks = collections.deque(maxlen=4000)
        self.last_out_ts = time.time()
        # errors="replace"：PTY 里可能出现 GBK/latin-1 字节，严格模式会直接抛
        # UnicodeDecodeError 并把整个 serve 进程打死。
        self.decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")

    # -- pty ----------------------------------------------------------
    def spawn(self):
        rc = os.path.join(self.run_dir, "bashrc")
        _write_rc(rc, self.dir, self.run_dir)
        pid, fd = pty.fork()
        if pid == 0:
            for extra in range(3, 256):
                try:
                    os.close(extra)
                except OSError:
                    pass
            os.chdir(os.path.dirname(self.dir) or os.path.expanduser("~"))
            os.environ.update({
                "DONSOLE_DIR": self.dir,
                "DONSOLE_RUN_DIR": self.run_dir,
                "DONSOLE_SESSION": "1",
                "TERM": os.environ.get("TERM", "xterm-256color"),
            })
            try:
                os.execvp("bash", ["bash", "--rcfile", rc, "-i"])
            except Exception:
                os._exit(127)
        self.pid = pid
        self.pty_fd = fd
        self._set_size(self.rows, self.cols)

    def _set_size(self, rows, cols):
        fcntl.ioctl(self.pty_fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))

    def resize(self, rows, cols):
        rows, cols = max(2, rows), max(10, cols)
        self.rows, self.cols = rows, cols
        self.screen.resize(rows, cols)
        self._set_size(rows, cols)

    # -- socket -------------------------------------------------------
    def serve(self):
        if os.path.exists(self.sock_path):
            os.unlink(self.sock_path)
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(self.sock_path)
        os.chmod(self.sock_path, 0o600)
        srv.listen(8)
        self.listener = srv
        self.spawn()
        self.loop()

    def loop(self):
        while True:
            rlist = [self.listener, self.pty_fd] + list(self.clients)
            try:
                ready, _, _ = select.select(rlist, [], [], 0.1)
            except OSError:
                break
            for fd in ready:
                if fd == self.listener:
                    conn, _ = self.listener.accept()
                    conn.setblocking(False)
                    self.clients[conn] = {"buf": b"", "attached": False}
                elif fd == self.pty_fd:
                    self._read_pty()
                elif fd in self.clients:
                    self._read_client(fd)
            self._tick()

    def _read_pty(self):
        try:
            data = os.read(self.pty_fd, 65536)
        except OSError:
            data = b""
        if not data:
            self.shutdown(1)
            return
        try:
            text = self.decoder.decode(data)
        except Exception as exc:   # 理论上不会发生（errors=replace），兜底
            _err(f"decode failed: {exc!r}; dropped {len(data)} bytes")
            return
        self._append_output(text)
        try:
            self.screen.feed(text)
        except Exception as exc:   # 一帧坏了不该带走整个会话
            _err(f"feed failed: {exc!r}; dropped {len(data)} bytes")
            return
        self.broadcast()

    def _append_output(self, text):
        if not text:
            return
        self.out_seq += 1
        self.out_chunks.append((self.out_seq, text))
        self.last_out_ts = time.time()
        if not self.subscribers:
            return
        frame = (json.dumps({"op": "output", "seq": self.out_seq, "data": text},
                            ensure_ascii=False) + "\n").encode("utf-8")
        for conn in list(self.subscribers):
            try:
                conn.send(frame)
            except OSError:
                self.subscribers.discard(conn)

    def _collect_output(self, since):
        return "".join(chunk for seq, chunk in self.out_chunks if seq > since)

    def _read_client(self, conn):
        state = self.clients.get(conn)
        if state is None:
            return
        try:
            chunk = conn.recv(65536)
        except OSError:
            chunk = b""
        if not chunk:
            self._drop(conn)
            return
        state["buf"] += chunk
        while b"\n" in state["buf"]:
            line, state["buf"] = state["buf"].split(b"\n", 1)
            try:
                msg = json.loads(line.decode("utf-8", "replace"))
            except Exception:
                continue
            self._handle(conn, msg)

    def _handle(self, conn, msg):
        try:
            self._dispatch(conn, msg)
        except Exception as exc:
            _err(f"op {msg.get('op')!r} failed: {exc!r}")
            try:
                self._send(conn, {"op": "error", "message": str(exc),
                                  "code": "internal"})
            except Exception:
                pass

    def _dispatch(self, conn, msg):
        op = msg.get("op")
        if op == "attach":
            self.clients[conn]["attached"] = True
            self.resize(int(msg.get("rows", self.rows)), int(msg.get("cols", self.cols)))
            self._send(conn, {"op": "welcome", "rows": self.rows, "cols": self.cols})
            self.screen.mark_all()
            self.broadcast()
        elif op == "key":
            self._write(msg.get("data", ""))
        elif op == "resize":
            self.resize(int(msg.get("rows", self.rows)), int(msg.get("cols", self.cols)))
            self._send(conn, {"op": "ack"})
            self.broadcast()
        elif op == "detach":
            self._drop(conn)
        elif op == "exec":
            self._start_exec(conn, msg)
        elif op == "dump":
            self._send(conn, {"op": "text", "text": self.screen.text(int(msg.get("lines") or 0))})
        elif op == "type":
            self._write(msg.get("data", ""))
            self._send(conn, {"op": "ack"})
        elif op == "info":
            self._send(conn, {"op": "info", "rows": self.rows, "cols": self.cols,
                              "pid": self.pid, "seq": self.out_seq,
                              "busy": self._foreground_busy(),
                              "uptime": int(time.time() - self.started)})
        elif op == "output":
            since = int(msg.get("since") or 0)
            self._send(conn, {"op": "output", "seq": self.out_seq,
                              "data": self._collect_output(since)})
        elif op == "subscribe":
            self.subscribers.add(conn)
            self._send(conn, {"op": "subscribed", "seq": self.out_seq})
        elif op == "unsubscribe":
            self.subscribers.discard(conn)
            self._send(conn, {"op": "unsubscribed"})
        elif op == "screen":
            self._send(conn, {"op": "screen", "text": self.screen.text(int(msg.get("lines") or 0)),
                              "rows": self.rows, "cols": self.cols})
        elif op == "clear":
            self.screen.erase_display(2)
            self.screen.mark_all()
            self.broadcast()
            self._send(conn, {"op": "ack"})
        elif op == "send":
            self._write(msg.get("data", ""))
            self._send(conn, {"op": "ack"})
        elif op == "ping":
            self._send(conn, {"op": "pong", "pid": os.getpid(), "rows": self.rows, "cols": self.cols})
        elif op == "stop":
            self._send(conn, {"op": "bye"})
            self.shutdown(0)

    def _write(self, text):
        try:
            n = os.write(self.pty_fd, text.encode("utf-8"))
            _dbg(f"write {n}B pty={self.pty_fd}")
        except OSError as e:
            _dbg(f"write failed: {e}")

    def _foreground_busy(self):
        """前台进程组不是 shell 本身时，说明正跑着 ssh/vim 之类的程序。"""
        try:
            fg = os.tcgetpgrp(self.pty_fd)
        except OSError:
            return False
        return fg > 0 and fg != self.pid

    def _start_exec(self, conn, msg):
        cmd = msg.get("cmd", "")
        if self._foreground_busy():
            # 前台是 ssh/vim 之类的程序：把命令当成“打字”送进去，
            # 再从屏幕差分读回它的输出（拿不到退出码，但人和 agent 仍然共享同一个 tty）。
            self._start_raw_exec(conn, cmd, float(msg.get("timeout") or 60))
            return
        timeout = float(msg.get("timeout") or 60)
        with open(os.path.join(self.run_dir, "pending"), "w", encoding="utf-8") as fh:
            fh.write(cmd)
        for name in ("out", "code"):
            try:
                os.unlink(os.path.join(self.run_dir, name))
            except OSError:
                pass
        _dbg(f"exec start cmd={cmd!r} run_dir={self.run_dir}")
        self._write("\x1b[15~")     # F5 -> bash 里的 bind -x
        self.pending = (conn, cmd, msg.get("id"), timeout, time.time() + timeout)

    def _start_raw_exec(self, conn, cmd, timeout):
        if self.raw_exec is not None:
            self._send(conn, {"op": "result", "code": None, "output": "",
                              "busy": True, "message": "已有一次原始注入在进行"})
            return
        self.raw_exec = {
            "conn": conn,
            "since": self.out_seq,
            "last_ts": time.time(),
            "started": time.time(),
            "deadline": time.time() + max(1.0, timeout),
        }
        self._write(cmd + "\r")

    def _tick_raw(self):
        r = self.raw_exec
        if r is None:
            return
        idle = time.time() - max(r["last_ts"], self.last_out_ts)
        done = (idle > 0.45 and time.time() - r["started"] > 0.35) or time.time() > r["deadline"]
        if not done:
            return
        out = self._collect_output(r["since"])
        self.raw_exec = None
        self._send(r["conn"], {"op": "result", "code": None, "mode": "raw",
                               "output": out, "seq": self.out_seq})

    def _tick(self):
        self._tick_raw()
        if not self.pending:
            return
        conn, cmd, mid, timeout, deadline = self.pending
        code_path = os.path.join(self.run_dir, "code")
        if os.path.exists(code_path):
            try:
                code = int(open(code_path, encoding="utf-8").read().strip() or "0")
            except Exception:
                code = 1
            try:
                out = open(os.path.join(self.run_dir, "out"), encoding="utf-8", errors="replace").read()
            except OSError:
                out = ""
            os.unlink(code_path)
            self.pending = None
            self._send(conn, {"op": "result", "id": mid, "code": code, "output": out})
        elif time.time() > deadline:
            self.pending = None
            self._send(conn, {"op": "result", "id": mid, "code": None, "output": "", "timeout": True})

    def broadcast(self):
        if not self.screen.dirty:
            return
        frame = self.screen.snapshot()
        self.screen.clear_dirty()
        data = (json.dumps(frame, ensure_ascii=False) + "\n").encode("utf-8")
        for conn, st in list(self.clients.items()):
            if not st.get("attached"):
                continue
            try:
                sent = conn.send(data)
            except (BrokenPipeError, ConnectionResetError):
                self._drop(conn)
                continue
            except BlockingIOError:
                # 这个客户端不读了（卡死/网络断），丢掉它，别拖住整个会话
                _err("client buffer full, dropping")
                self._drop(conn)
                continue
            except OSError:
                self._drop(conn)
                continue
            if sent < len(data):
                _err("client slow, dropping")
                self._drop(conn)

    def _send(self, conn, obj):
        try:
            conn.sendall((json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8"))
        except OSError:
            self._drop(conn)

    def _drop(self, conn):
        self.clients.pop(conn, None)
        try:
            conn.close()
        except OSError:
            pass

    def shutdown(self, code=0):
        try:
            os.unlink(self.sock_path)
        except OSError:
            pass
        try:
            os.close(self.pty_fd)
        except Exception:
            pass
        try:
            os.kill(self.pid, signal.SIGHUP)
        except Exception:
            pass
        sys.exit(code)


# --------------------------------------------------------------------------
# 客户端
# --------------------------------------------------------------------------

class Client:
    def __init__(self, sock_path, mosaic_path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(sock_path)
        self.buf = b""
        self.mosaic = _load_mosaic(mosaic_path)
        self.rows, self.cols = _term_size()
        self.cells = {}
        self.cursor = (0, 0)
        self.visible = True
        self._prefix = False
        self._winch = False
        self.quit = False

    def run(self):
        self._send({"op": "attach", "rows": self.rows, "cols": self.cols})
        fd = sys.stdin.fileno()
        old = termios.tcgetattr(fd)
        tty.setraw(fd)
        signal.signal(signal.SIGWINCH, self._on_winch)
        os.write(sys.stdout.fileno(), b"\x1b[?1049h\x1b[?25l\x1b[2J")
        try:
            while not self.quit:
                ready, _, _ = select.select([self.sock, fd], [], [], 0.05)
                if self.sock in ready:
                    self._read()
                if fd in ready:
                    if not self._input(fd):
                        break
                if getattr(self, "_winch", False):
                    self._winch = False
                    self.rows, self.cols = _term_size()
                    self._send({"op": "resize", "rows": self.rows, "cols": self.cols})
                    os.write(sys.stdout.fileno(), b"\x1b[2J")
        finally:
            try:
                self._send({"op": "detach"})
            except Exception:
                pass
            os.write(sys.stdout.fileno(), b"\x1b[?25h\x1b[?1049l")
            termios.tcsetattr(fd, termios.TCSADRAIN, old)

    def _on_winch(self, *_):
        self._winch = True

    def _read(self):
        try:
            chunk = self.sock.recv(1 << 20)
        except OSError:
            self.quit = True
            return
        if not chunk:
            self.quit = True
            return
        self.buf += chunk
        while b"\n" in self.buf:
            line, self.buf = self.buf.split(b"\n", 1)
            try:
                msg = json.loads(line.decode("utf-8", "replace"))
            except Exception:
                continue
            self._handle(msg)

    def _handle(self, msg):
        op = msg.get("op")
        if op == "welcome":
            self.rows, self.cols = msg["rows"], msg["cols"]
            os.write(sys.stdout.fileno(), b"\x1b[2J")
        elif op == "rows":
            size = msg.get("size")
            if size and (size[0] != self.rows or size[1] != self.cols):
                self.rows, self.cols = size
                os.write(sys.stdout.fileno(), b"\x1b[2J")
            for r, cells in msg["rows"]:
                self._draw_row(r, cells)
            self.cursor = msg.get("cursor", self.cursor)
            self.visible = msg.get("visible", True)
            self._place_cursor()

    def _bg(self, r, c):
        if not self.mosaic:
            return (16, 20, 34)
        w, h, data = self.mosaic
        y = min(h - 1, int(r * h / max(1, self.rows)))
        x = min(w - 1, int(c * w / max(1, self.cols)))
        i = (y * w + x) * 3
        return (data[i], data[i + 1], data[i + 2])

    def _draw_row(self, r, cells):
        out = ["\x1b[%d;1H" % (r + 1)]
        last_fg = last_bg = None
        for c, cell in enumerate(cells):
            if isinstance(cell, list):
                ch, fg, bg, bold = (cell + [None, None, False])[:4]
            else:
                ch, fg, bg, bold = cell, None, None, False
            if bg is None:
                bg = self._bg(r, c)
            if fg != last_fg or bold:
                if fg:
                    out.append("\x1b[%s38;2;%d;%d;%dm" % ("1;" if bold else "", fg[0], fg[1], fg[2]))
                else:
                    out.append("\x1b[%s39m" % ("1;" if bold else ""))
                last_fg = fg
            if bg != last_bg:
                out.append("\x1b[48;2;%d;%d;%dm" % bg)
                last_bg = bg
            out.append(ch if ch else " ")
        out.append("\x1b[0m")
        os.write(sys.stdout.fileno(), "".join(out).encode("utf-8", "replace"))

    def _place_cursor(self):
        r, c = self.cursor
        if self.visible:
            os.write(sys.stdout.fileno(), b"\x1b[?25h\x1b[%d;%dH" % (r + 1, c + 1))
        else:
            os.write(sys.stdout.fileno(), b"\x1b[?25l")

    def _input(self, fd):
        try:
            data = os.read(fd, 4096)
        except OSError:
            return False
        if not data:
            return False
        out = []
        i = 0
        while i < len(data):
            b = data[i:i + 1]
            if self._prefix:
                self._prefix = False
                if b == b"d":
                    if out:
                        self._send({"op": "key", "data": b"".join(out).decode("utf-8", "replace")})
                    return False
                out.append(b)
            elif b == b"\x01":
                self._prefix = True
            else:
                out.append(b)
            i += 1
        if out:
            self._send({"op": "key", "data": b"".join(out).decode("utf-8", "replace")})
        return True

    def _send(self, obj):
        try:
            self.sock.sendall((json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8"))
        except OSError:
            self.quit = True


# --------------------------------------------------------------------------
# 工具
# --------------------------------------------------------------------------

def _err(msg):
    print(f"[donsole-d] {msg}", file=sys.stderr, flush=True)


def _dbg(msg):
    if os.environ.get("DONSOLE_DEBUG"):
        print(msg, file=sys.stderr, flush=True)


def _hash(text: str) -> str:
    return hashlib.sha1(text.encode("utf-8")).hexdigest()[:8]


def _sock_path(state_dir: str) -> str:
    marker = os.path.join(state_dir, "shell", "sockpath")
    try:
        with open(marker, encoding="utf-8") as fh:
            path = fh.read().strip()
        if path:
            return path
    except OSError:
        pass
    return os.path.join("/tmp", "donsole-" + _hash(state_dir) + ".sock")


def _term_size():
    fd = sys.stdout.fileno()
    try:
        size = os.get_terminal_size(fd)
        return size.lines, size.columns
    except OSError:
        return 32, 110


def _load_mosaic(path):
    try:
        with open(path, "rb") as fh:
            w, h = struct.unpack("<II", fh.read(8))
            data = fh.read()
        if len(data) < w * h * 3:
            return None
        return (w, h, data)
    except OSError:
        return None


def _write_rc(path, state_dir, run_dir):
    rc = f'''[ -f ~/.bashrc ] && . ~/.bashrc
export DONSOLE_DIR={_q(state_dir)}
export DONSOLE_RUN_DIR={_q(run_dir)}
export DONSOLE_SESSION=1
case "$PS1" in *"[donsole]"*) ;; *) PS1="\\[\\e[2m\\][donsole]\\[\\e[0m\\] $PS1" ;; esac
_ds_kick() {{
  local f="$DONSOLE_RUN_DIR/pending" out="$DONSOLE_RUN_DIR/out" code="$DONSOLE_RUN_DIR/code"
  [ -s "$f" ] || return 0
  printf '\\n\\033[2m$ %s\\033[0m\\n' "$(cat "$f")"
  ( . "$f" ) 2>&1 | tee "$out"
  printf '%s' "${{PIPESTATUS[0]}}" > "$code"
  rm -f "$f"
}}
bind -x '"\\e[15~": _ds_kick' 2>/dev/null
printf '\\033[2m  donsole 会话 · agent 也能在这里执行 · Ctrl-A d 脱离\\033[0m\\n'
'''
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(rc)


def _strip_ansi(text):
    return re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", text)


def _utf8safe(text: str) -> str:
    """argv/文件里可能带非法 UTF-8 字节（surrogateescape），JSON 装不下，替换掉。"""
    try:
        return text.encode("utf-8", "surrogateescape").decode("utf-8", "replace")
    except Exception:
        return text.encode("utf-8", "replace").decode("utf-8", "replace")


def _unescape(text):
    out = []
    i = 0
    while i < len(text):
        ch = text[i]
        if ch == "\\" and i + 1 < len(text):
            nxt = text[i + 1]
            if nxt == "n":
                out.append("\n"); i += 2; continue
            if nxt == "t":
                out.append("\t"); i += 2; continue
            if nxt == "e":
                out.append("\x1b"); i += 2; continue
            if nxt == "r":
                out.append("\r"); i += 2; continue
            if nxt == "x" and i + 3 < len(text):
                try:
                    out.append(chr(int(text[i + 2:i + 4], 16))); i += 4; continue
                except ValueError:
                    pass
        out.append(ch); i += 1
    return "".join(out)


def _q(s):
    return "'" + s.replace("'", "'\\''") + "'"


def _rpc(sock_path, msg, wait_for=None, timeout=120):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock_path)
    s.sendall((json.dumps(msg, ensure_ascii=False) + "\n").encode("utf-8"))
    buf = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        ready, _, _ = select.select([s], [], [], 0.2)
        if not ready:
            continue
        chunk = s.recv(1 << 20)
        if not chunk:
            break
        buf += chunk
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            try:
                obj = json.loads(line.decode("utf-8", "replace"))
            except Exception:
                continue
            if wait_for is None or obj.get("op") == wait_for:
                return obj
    return None


# --------------------------------------------------------------------------
# 入口
# --------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(prog="donsole-d")
    ap.add_argument("cmd", choices=["serve", "attach", "exec", "dump", "type", "resize", "ping", "stop",
                                    "sockpath", "info", "output", "stream", "screen", "clear", "send"])
    ap.add_argument("args", nargs="*")
    ap.add_argument("--dir", default=os.environ.get("DONSOLE_DIR", os.path.join(os.getcwd(), ".donsole")))
    ap.add_argument("--timeout", type=float, default=120)
    ap.add_argument("--lines", type=int, default=0)
    ap.add_argument("--mosaic", default="")
    ap.add_argument("--cmd", dest="command", default="")
    ap.add_argument("--sock", default="")
    ap.add_argument("--since", type=int, default=0)
    ap.add_argument("--raw", action="store_true")
    a = ap.parse_args()

    state = os.path.abspath(a.dir)
    sock = a.sock or _sock_path(state)

    if a.cmd == "sockpath":
        print(sock)
        return 0
    if a.cmd == "serve":
        # 不把父进程（可能是管道）的 fd 带进守护进程
        for fd in range(3, 256):
            try:
                os.close(fd)
            except OSError:
                pass
        Server(state, sock).serve()
        return 0
    if a.cmd == "attach":
        Client(sock, a.mosaic).run()
        return 0
    if not os.path.exists(sock):
        print("donsole: 会话没有在运行（先 donsole shell 或 donsole open）", file=sys.stderr)
        return 2
    if a.cmd == "exec":
        cmd = _utf8safe(a.command or " ".join(a.args))
        r = _rpc(sock, {"op": "exec", "cmd": cmd, "timeout": a.timeout}, wait_for="result", timeout=a.timeout + 5)
        if not r:
            print("donsole: 会话没有响应", file=sys.stderr)
            return 2
        sys.stdout.write(r.get("output") or "")
        if r.get("mode") == "raw":
            return 0
        if r.get("timeout"):
            print(f"donsole: 超时（{a.timeout}s）", file=sys.stderr)
            return 3
        return int(r.get("code") or 0)
    if a.cmd == "info":
        r = _rpc(sock, {"op": "info"}, wait_for="info", timeout=5)
        print(json.dumps(r or {"ok": False}, ensure_ascii=False))
        return 0 if r else 1
    if a.cmd in ("output", "stream"):
        since = int(a.since or 0)
        raw = a.raw
        if a.cmd == "output":
            r = _rpc(sock, {"op": "output", "since": since}, wait_for="output", timeout=10)
            if not r:
                return 2
            sys.stdout.write(r.get("data") if raw else _strip_ansi(r.get("data") or ""))
            return 0
        # stream：订阅，持续打印
        sck = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sck.connect(sock)
        sck.sendall((json.dumps({"op": "subscribe"}) + "\n").encode())
        deadline = time.time() + (a.timeout if a.timeout else 3600)
        buf = b""
        try:
            while time.time() < deadline:
                ready, _, _ = select.select([sck], [], [], 0.5)
                if not ready:
                    continue
                chunk = sck.recv(1 << 16)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    try:
                        obj = json.loads(line.decode("utf-8", "replace"))
                    except Exception:
                        continue
                    if obj.get("op") == "output":
                        data = obj.get("data") or ""
                        sys.stdout.write(data if raw else _strip_ansi(data))
                        sys.stdout.flush()
        except KeyboardInterrupt:
            pass
        finally:
            sck.close()
        return 0
    if a.cmd == "screen":
        r = _rpc(sock, {"op": "screen", "lines": a.lines}, wait_for="screen", timeout=5)
        if r:
            print(r.get("text", ""))
        return 0
    if a.cmd == "clear":
        _rpc(sock, {"op": "clear"}, wait_for="ack", timeout=5)
        return 0
    if a.cmd == "send":
        _rpc(sock, {"op": "send", "data": _unescape(_utf8safe(a.command))}, wait_for="ack", timeout=5)
        return 0
    if a.cmd == "dump":
        r = _rpc(sock, {"op": "dump", "lines": a.lines}, wait_for="text", timeout=5)
        if r:
            print(r.get("text", ""))
        return 0
    if a.cmd == "type":
        text = _utf8safe(a.command or " ".join(a.args))
        _rpc(sock, {"op": "type", "data": _unescape(text)}, wait_for="ack", timeout=5)
        return 0
    if a.cmd == "resize":
        rows, cols = int(a.args[0]), int(a.args[1])
        _rpc(sock, {"op": "resize", "rows": rows, "cols": cols}, wait_for="ack", timeout=5)
        return 0
    if a.cmd == "ping":
        r = _rpc(sock, {"op": "ping"}, wait_for="pong", timeout=2)
        print(json.dumps(r or {"ok": False}, ensure_ascii=False))
        return 0 if r else 1
    if a.cmd == "stop":
        _rpc(sock, {"op": "stop"}, wait_for="bye", timeout=5)
        return 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
