#!/usr/bin/env python3
"""donsole 会话测试：Unix socket API + 内置客户端。

用法: python3 tests/session_test.py
"""
import fcntl
import json
import os
import pty
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import termios
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "bin", "donsole")
MOSAIC = os.path.join(ROOT, "assets", "mosaic.rgb")
PARENT = "/tmp/donsole-session-test"
PROJ = PARENT + "/proj"
WORK = PROJ + "/.donsole"

fails = []


def check(name, cond, detail=""):
    print(("  ok  " if cond else "  FAIL") + f"  {name}")
    if not cond:
        fails.append(name)
        if detail:
            print("      " + str(detail)[:1200].replace("\n", "\n      "))


def run(args, timeout=60):
    env = dict(os.environ, DONSOLE_DIR=WORK, DONSOLE_WHO="agent", TERM="xterm-256color")
    return subprocess.run([BIN] + args, env=env, capture_output=True, text=True, timeout=timeout)


def sock_path():
    env = dict(os.environ, DONSOLE_DIR=WORK)
    r = subprocess.run(["python3", os.path.join(ROOT, "bin", "donsole-d.py"), "sockpath", "--dir", WORK],
                       env=env, capture_output=True, text=True)
    return r.stdout.strip()


def plain(s):
    return re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", s)


def attach():
    pid, fd = pty.fork()
    if pid == 0:
        os.environ.update(DONSOLE_DIR=WORK, DONSOLE_WHO="user", TERM="xterm-256color",
                          COLORTERM="truecolor", LANG="C.UTF-8", LC_ALL="C.UTF-8")
        os.execv("/usr/bin/python3", ["python3", os.path.join(ROOT, "bin", "donsole-d.py"),
                                      "attach", "--dir", WORK, "--mosaic", MOSAIC])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
    return pid, fd


def pump(fd, seconds=1.0):
    out = b""
    end = time.time() + seconds
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if not r:
            continue
        try:
            data = os.read(fd, 1 << 16)
        except OSError:
            break
        if not data:
            break
        out += data
    return out.decode("utf-8", "replace")


def main():
    shutil.rmtree(PARENT, ignore_errors=True)
    os.makedirs(PROJ, exist_ok=True)
    run(["init"])
    run(["prog", "20", "--phase", "联调"])

    r = run(["open"])
    check("open 起会话", r.returncode == 0, r.stdout + r.stderr)
    sp = r.stdout.strip()
    check("socket 存在", os.path.exists(sp), sp)

    r = run(["run", "echo hello-api; pwd"])
    check("run 拿到输出", "hello-api" in r.stdout and PROJ in r.stdout, r.stdout + r.stderr)
    check("run 退出码 0", r.returncode == 0, r.returncode)

    r = run(["run", "exit 7"])
    check("run 透传退出码", r.returncode == 7, r.returncode)

    r = run(["run", 'printf "%s\\n" "a b" | tr a-z A-Z'])
    check("run 处理引号", "A B" in r.stdout, r.stdout + r.stderr)

    r = run(["run", "echo out; echo err >&2; exit 3"])
    check("run 合并 stderr", "out" in r.stdout and "err" in r.stdout, r.stdout)
    check("run stderr 命令退出码", r.returncode == 3, r.returncode)

    r = run(["look", "-n", "20"])
    check("look 看到执行记录", "echo hello-api" in r.stdout, r.stdout[-600:])
    check("look 没有注入标记", "__ds_run" not in r.stdout, r.stdout[-600:])

    # 原生 socket API：type 注入 + dump
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sp)
    s.sendall((json.dumps({"op": "type", "data": "echo RAW-SOCKET\n"}) + "\n").encode())
    s.recv(4096)
    time.sleep(0.6)
    s.sendall((json.dumps({"op": "dump", "lines": 30}) + "\n").encode())
    time.sleep(0.4)
    resp = ""
    try:
        s.settimeout(2)
        while True:
            chunk = s.recv(1 << 16)
            if not chunk:
                break
            resp += chunk.decode("utf-8", "replace")
            if '"op": "text"' in resp:
                break
    except OSError:
        pass
    s.close()
    check("socket API type 生效", "RAW-SOCKET" in resp, resp[:400])

    # 新 API：info / output 流 / 坏 op 不杀进程
    s2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s2.connect(sp)
    s2.sendall(b'{"op":"info"}\n')
    info = json.loads(s2.recv(65536).decode().split("\n")[0])
    check("info 返回 seq/尺寸", info.get("op") == "info" and "seq" in info, info)

    s2.sendall(b'{"op":"output","since":0}\n')
    out = json.loads(s2.recv(65536).decode().split("\n")[0])
    check("output 返回原始流", "[donsole]" in out.get("data", ""), str(out)[:200])

    s2.sendall(b'{"op":"resize","rows":"xx"}\n')
    err = json.loads(s2.recv(65536).decode().split("\n")[0])
    check("坏参数回 error 而不是崩", err.get("op") == "error", err)
    s2.close()
    check("坏 op 之后服务端仍在", run(["run", "echo AFTER-BAD-OP"]).returncode == 0)

    # 前台被占（嵌套 sh，模拟 ssh）：走原始注入
    def busy():
        env = dict(os.environ, DONSOLE_DIR=WORK)
        out = subprocess.run(["python3", os.path.join(ROOT, "bin", "donsole-d.py"),
                              "info", "--dir", WORK], env=env, capture_output=True, text=True).stdout
        try:
            return json.loads(out).get("busy", False)
        except Exception:
            return False

    run(["type", "--cmd", "sh\n"])
    for _ in range(30):
        if busy():
            break
        time.sleep(0.1)
    dbg = run(["look", "-n", "6"])
    check("进入前台程序后 info.busy=true", busy(), f"screen={dbg.stdout!r}")

    r = run(["run", "echo NESTED-INJECT"])
    check("前台程序里也能注入", "NESTED-INJECT" in r.stdout and r.returncode == 0, r.stdout + r.stderr)

    run(["type", "--cmd", "exit\n"])
    for _ in range(30):
        if not busy():
            break
        time.sleep(0.1)
    check("退出前台程序后回到 shell", not busy())

    # 客户端
    pid, fd = attach()
    out = pump(fd, 2.5)
    scr = plain(out)
    check("客户端显示提示符", "[donsole]" in scr, scr[-400:])
    check("客户端绘制背景", "48;2;" in out, out[:200])

    os.write(fd, b"echo FROM-USER\n")
    check("用户输入生效", "FROM-USER" in plain(pump(fd, 1.2)), "")

    r = run(["run", "echo FROM-AGENT"])
    seen = plain(pump(fd, 1.5))
    check("agent 命令在终端可见", "FROM-AGENT" in seen, seen[-400:])
    check("agent 命令返回输出", "FROM-AGENT" in r.stdout, r.stdout)

    os.write(fd, b"\x01d")
    time.sleep(0.8)
    check("Ctrl-A d 脱离", os.waitpid(pid, os.WNOHANG)[0] == pid, "")

    pid2, fd2 = attach()
    out2 = pump(fd2, 2.0)
    check("重新接入", "[donsole]" in plain(out2), plain(out2)[-300:])
    os.write(fd2, b"\x01d")
    time.sleep(0.6)
    try:
        os.kill(pid2, 9)
    except OSError:
        pass

    run(["close"])
    r = run(["run", "echo x"])
    check("close 后 run 明确报错", r.returncode == 2 and "没有正在运行的会话" in r.stderr, r.stderr)

    print()
    if fails:
        print(f"{len(fails)} 项失败: {', '.join(fails)}")
        return 1
    print("全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
