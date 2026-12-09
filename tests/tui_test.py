#!/usr/bin/env python3
"""donsole TUI 冒烟测试：在真 pty 里跑 `donsole watch`，按真实按键驱动。

用法: python3 tests/tui_test.py
"""
import fcntl
import os
import pty
import re
import select
import shutil
import struct
import subprocess
import sys
import termios
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "bin", "donsole")
WORK = "/tmp/donsole-tui-test/.donsole"
PARENT = "/tmp/donsole-tui-test"

ROWS, COLS = 30, 100


def run(args, who="agent", check=True):
    env = dict(os.environ, DONSOLE_DIR=WORK, DONSOLE_WHO=who, TERM="xterm-256color")
    r = subprocess.run([BIN] + args, env=env, capture_output=True, text=True)
    if check and r.returncode != 0:
        raise SystemExit(f"command failed: {args}\n{r.stdout}\n{r.stderr}")
    return r


class Term:
    def __init__(self):
        self.buf = ""
        pid, fd = pty.fork()
        if pid == 0:
            os.environ.update(
                DONSOLE_DIR=WORK,
                DONSOLE_WHO="user",
                TERM="xterm-256color",
                LANG="C.UTF-8",
                LC_ALL="C.UTF-8",
            )
            os.execv(BIN, [BIN, "watch"])
        self.pid, self.fd = pid, fd
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))

    def pump(self, seconds=0.6):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.05)
            if not r:
                continue
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return
            if not data:
                return
            self.buf += data.decode("utf-8", "replace")

    def send(self, text):
        os.write(self.fd, text.encode())
        self.pump(0.5)

    def wait_exit(self, timeout=3.0):
        end = time.time() + timeout
        while time.time() < end:
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid == self.pid:
                return os.waitstatus_to_exitcode(status) if hasattr(os, "waitstatus_to_exitcode") else status
            self.pump(0.1)
        return None

    def last_frame(self):
        """最后一帧的纯文本（按 [1;1H 切分）。"""
        chunks = self.buf.split("\x1b[1;1H")
        tail = chunks[-1] if chunks else ""
        return re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", tail)

    def screen(self):
        """去掉 ANSI 控制序列后的纯文本（用于断言）。"""
        txt = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "\n", self.buf)
        return txt


def seed():
    shutil.rmtree(PARENT, ignore_errors=True)
    run(["init"])
    run(["prog", "62", "--phase", "生成报告"])
    for title in ("读取 R15 源表格", "生成汇总表", "写回 Excel"):
        run(["task", "add", title])
    run(["task", "start", "1"])
    run(["task", "done", "1"])
    run(["log", "解析完成 1,204 行", "--level", "ok"])
    run(["log", "发现 3 个空单元格", "--level", "warn"])
    run(["task", "start", "2"])
    return run(["ask", "是否覆盖已有的 R15-Full.xlsx?", "--opt", "覆盖", "--opt", "另存", "--async"], check=True)


def check(name, cond, detail=""):
    print(("  ok  " if cond else "  FAIL") + f"  {name}")
    if not cond:
        print(detail)
        failures.append(name)


failures = []


def main():
    os.makedirs(PARENT, exist_ok=True)
    seed()
    t = Term()
    t.pump(1.5)
    scr = t.screen()

    check("显示标题栏", "DONSOLE" in scr and "生成报告" in scr, scr[:2000])
    check("显示进度百分比", "62%" in scr)
    check("显示任务列表", "读取 R15 源表格" in scr and "生成汇总表" in scr)
    check("显示共享日志", "解析完成 1,204 行" in scr)
    check("显示待回答问题", "是否覆盖已有的 R15-Full.xlsx?" in scr and "另存" in scr)
    check("显示输入框", "> " in scr)
    check("使用备用屏幕", "\x1b[?1049h" in t.buf)
    check("隐藏光标后显示", "\x1b[?25l" in t.buf and "\x1b[?25h" in t.buf)

    # 按数字键回答待回答的问题
    t.send("2")
    t.pump(1.2)
    status = run(["ask-result", "Q1"], check=False).stdout.strip()
    check("数字键回答提问", status == "另存", f"result={status!r}")
    check("回答后提示消失", "← 输入或按数字回答" not in t.last_frame(), t.last_frame()[-600:])

    # 输入一行消息，回车发送 -> 应该变成 user 消息并出现在面板中
    t.send("hello agent\n")
    t.pump(1.0)
    ev = open(os.path.join(WORK, "events.jsonl"), encoding="utf-8").read()
    check("输入框发送消息", '"kind":"msg"' in ev and "hello agent" in ev, ev[-400:])
    scr = t.screen()
    check("消息回显在面板", "hello agent" in scr)

    # /log 命令
    t.send("/log 用户手动记一条\n")
    t.pump(0.8)
    ev = open(os.path.join(WORK, "events.jsonl"), encoding="utf-8").read()
    check("/log 写入共享日志", "用户手动记一条" in ev)

    # 刷新来自 agent 的新进度（模拟 agent 在另一个进程里上报）
    run(["prog", "88", "--msg", "正在写回工作表"])
    run(["log", "写回完成", "--level", "ok"])
    t.pump(1.2)
    scr = t.screen()
    check("实时反映 agent 进度", "88%" in scr and "写回完成" in scr)

    # 用户消息能被 agent 端 read 读到
    t.send("agent 你好\n")
    t.pump(1.0)
    r = run(["read"], check=False)
    check("agent 读到用户消息", "agent 你好" in r.stdout, r.stdout)

    # agent 阻塞提问 -> 用户在 TUI 里敲回答
    askp = subprocess.Popen(
        [BIN, "ask", "要覆盖吗?", "--opt", "覆盖", "--opt", "另存", "--wait", "15"],
        env=dict(os.environ, DONSOLE_DIR=WORK, DONSOLE_WHO="agent"),
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    time.sleep(0.6)
    t.pump(1.2)
    check("阻塞提问出现在界面", "要覆盖吗?" in t.last_frame(), t.last_frame()[-500:])
    t.send("1\n")
    out, err = askp.communicate(timeout=20)
    check("终端回答阻塞提问", out.strip() == "覆盖" and askp.returncode == 0, f"out={out!r} err={err!r}")

    # Ctrl-C 退出并恢复终端
    os.write(t.fd, b"\x03")
    t.pump(0.8)
    rc = t.wait_exit()
    check("Ctrl-C 退出", rc is not None, f"rc={rc}")
    check("退出恢复屏幕", "\x1b[?1049l" in t.buf)

    print()
    if failures:
        print(f"{len(failures)} 项失败: {', '.join(failures)}")
        return 1
    print("全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
