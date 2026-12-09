#!/usr/bin/env python3
"""donsole-t（原生 Qt 窗口）的冒烟测试 —— 通过命名管道驱动窗口进程。

Windows 上 QLocalServer 用的是命名管道（\\\\.\\pipe\\<name>），协议与 Unix socket
完全一致：逐行 JSON。

注意：命名管道句柄是同步的，同一个句柄上不能同时阻塞读和写（会死锁），
所以这里单线程地用 PeekNamedPipe 轮询是否有数据，再决定读。

用法:
    python tests/win_smoke_test.py dist\\donsole-t.exe
    python tests/win_smoke_test.py dist\\donsole-t.exe --shell powershell.exe
"""
from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wt
import json
import msvcrt
import os
import subprocess
import sys
import time

_kernel32 = ctypes.windll.kernel32


class PipeClient:
    def __init__(self, name: str, timeout: float = 20.0):
        self.path = r"\\.\pipe\\" + name
        self.buf = b""
        self._file = None
        self.fd = -1
        self.handle = None
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                self._file = open(self.path, "r+b", buffering=0)
                break
            except OSError:
                time.sleep(0.2)
        if not self._file:
            raise TimeoutError(f"管道没有出现: {self.path}")
        self.fd = self._file.fileno()
        self.os_handle = msvcrt.get_osfhandle(self.fd)

    # -- 原始 IO ------------------------------------------------------
    def _available(self) -> int:
        avail = wt.DWORD(0)
        ok = _kernel32.PeekNamedPipe(
            ctypes.c_void_p(self.os_handle), None, 0, None, ctypes.byref(avail), None)
        return avail.value if ok else 0

    def send(self, **req):
        os.write(self.fd, (json.dumps(req) + "\n").encode())

    def _fill(self, deadline: float) -> bool:
        while time.time() < deadline:
            if self._available() > 0:
                try:
                    chunk = os.read(self.fd, 65536)
                except OSError:
                    return False
                if chunk:
                    self.buf += chunk
                    return True
                return False
            time.sleep(0.02)
        return False

    def recv(self, timeout: float = 10.0) -> dict:
        deadline = time.time() + timeout
        while time.time() < deadline:
            if b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                return json.loads(line.decode("utf-8", "replace"))
            if not self._fill(deadline):
                if b"\n" in self.buf:
                    continue
                break
        raise TimeoutError("等回复超时")

    def call(self, **req) -> dict:
        """发请求并等回复；跳过订阅推送的 output 帧。"""
        self.send(**req)
        want_output = req.get("op") == "output"   # output 的回复本身就是 output 帧
        deadline = time.time() + 20
        while time.time() < deadline:
            frame = self.recv(max(0.5, deadline - time.time()))
            if not want_output and frame.get("op") == "output" and "data" in frame:
                continue        # 订阅推送
            return frame
        raise TimeoutError(f"没有等到 {req.get('op')} 的回复")

    def wait_output(self, needle: str, timeout: float = 20.0) -> bool:
        """在订阅帧里等某个字符串出现。"""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                frame = self.recv(max(0.5, deadline - time.time()))
            except TimeoutError:
                return False
            if frame.get("op") == "output" and needle in frame.get("data", ""):
                return True
        return False


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("exe")
    ap.add_argument("--shell", default="", help="强制指定 shell（默认让 exe 自己找）")
    args = ap.parse_args()

    exe = os.path.abspath(args.exe)
    # 状态目录放在 exe 旁边（%TEMP% 在受限环境里可能不可写）
    state = os.path.join(os.path.dirname(exe), "smoke-state")
    os.makedirs(state, exist_ok=True)
    pipe_name = f"donsole-smoke-{os.getpid()}"
    log_path = os.path.join(state, "exe.log")
    log = open(log_path, "wb")

    cmdline = [exe, "--dir", state, "--socket", pipe_name, "--headless"]
    if args.shell:
        cmdline += ["--shell", args.shell]

    proc = subprocess.Popen(cmdline, stdout=log, stderr=log)
    failures = 0

    def check(label, ok, detail=""):
        nonlocal failures
        print(("PASS  " if ok else "FAIL  ") + label + (f"   {detail}" if detail and not ok else ""),
              flush=True)
        if not ok:
            failures += 1

    try:
        cli = PipeClient(pipe_name)
        info = cli.call(op="info")
        check("info 返回尺寸", info.get("op") == "info" and int(info.get("rows", 0)) > 0,
              json.dumps(info))

        # 第二个连接专门用来测订阅，这样推送帧和请求/回复互不干扰
        sub = PipeClient(pipe_name)
        sub_reply = sub.call(op="subscribe")
        check("subscribe 成功", sub_reply.get("op") == "subscribed", json.dumps(sub_reply))

        marker = "donsole-smoke-ok"
        ack = cli.call(op="type", data=f"echo {marker}\r")
        check("type 返回 ack", ack.get("op") == "ack", json.dumps(ack))

        text = ""
        deadline = time.time() + 30
        while time.time() < deadline:
            text = cli.call(op="screen").get("text", "")
            if text.count(marker) >= 2:   # 回显一次 + 输出一次
                break
            time.sleep(0.25)
        check("shell 经 ConPTY 执行并回显", text.count(marker) >= 2,
              "最后几行: " + " / ".join(text.splitlines()[-3:]) if text else "屏幕为空")

        out = cli.call(op="output", since=0)
        check("output 输出流有 seq", out.get("seq", 0) > 0 and marker in out.get("data", ""),
              str(out)[:160])

        cli.call(op="type", data="echo stream-frame\r")
        check("订阅收到 output 帧", sub.wait_output("stream-frame"), "订阅没收到 stream-frame")

        res = cli.call(op="resize", rows=24, cols=90)
        info2 = cli.call(op="info")
        check("resize 生效", res.get("op") == "ack" and info2.get("rows") == 24
              and info2.get("cols") == 90, json.dumps(info2))

        ex = cli.call(op="exec", cmd="echo exec-ok", timeout=20)
        check("exec 返回 result", ex.get("op") == "result", str(ex)[:200])

        cl = cli.call(op="clear")
        scr = cli.call(op="screen")
        check("clear 清屏", cl.get("op") == "ack" and marker not in scr.get("text", ""),
              scr.get("text", "")[:80])

        bye = cli.call(op="stop")
        check("stop 返回 bye", bye.get("op") == "bye", json.dumps(bye))
        try:
            proc.wait(timeout=10)
            check("进程退出", True)
        except subprocess.TimeoutExpired:
            check("进程退出", False, "10s 内没退出")
    finally:
        if proc.poll() is None:
            proc.kill()
        log.close()
        if failures:
            print("\n--- exe.log ---", flush=True)
            print(open(log_path, "rb").read().decode("utf-8", "replace"), flush=True)

    print("\n%d 项失败" % failures, flush=True)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
