#!/usr/bin/env python3
"""Two paired mice and keyboards, two real child PTYs, one display client."""
import base64
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import struct
import subprocess
import sys
import tempfile
import termios
import time


def frame(body, selector=b"keyboard-participants"):
    return b"\x1b]777;" + selector + b";v=1:op=" + body + b"\x1b\\"


def child(path, aware):
    import tty
    tty.setraw(0)
    os.write(1, b"\x1b[?1004h")
    if aware:
        os.write(1, frame(b"mode:mode=1:mouse=1"))
        for selector in (b"tablet-pointer", b"gesture", b"scroll"):
            os.write(1, frame(b"mode:mode=1", selector))
    else:
        os.write(1, b"\x1b[?1002h\x1b[?1006h")
    with open(path, "wb", buffering=0) as output:
        while data := os.read(0, 8192):
            output.write(data)


def test(root):
    exe = os.getenv("GV", str(Path(__file__).resolve().parents[1] / "odin-seat"))
    common = [exe, "-S", str(root / "socket")]
    env = dict(os.environ, TERM="xterm-kitty", XDG_CONFIG_HOME=str(root))
    env.pop("ODIN_SEAT_SESSION", None)
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 32, 100, 1000, 640))
    a, b = root / "a", root / "b"
    child_args = [sys.executable, __file__, "child"]
    client = subprocess.Popen(common + ["--tmux", "new-session", "--", *child_args, str(a), "legacy"],
                              stdin=slave, stdout=slave, stderr=slave, env=env)
    os.close(slave)
    screen = bytearray()

    def wait(check):
        end = time.monotonic() + 8
        while not check():
            assert time.monotonic() < end, (screen[-400:], [p.read_bytes()[-300:] for p in (a, b) if p.exists()])
            if select.select([master], [], [], .02)[0]:
                screen.extend(os.read(master, 65536))

    def send(body, selector=b"keyboard-participants"):
        data = frame(body, selector)
        while data:
            data = data[os.write(master, data):]

    def mouse(n, px, code, press, buttons):
        send(f"mouse:participant={n}:px={px}:py=50:code={code}:press={press}:buttons={buttons}:steps=1".encode())

    def key(n, key_report):
        send(f"key:participant={n}:data=".encode() + base64.b64encode(key_report))

    try:
        wait(lambda: frame(b"query:id=17349533") in screen)
        send(b"cap:id=17349523:caps=1:ext=keyboard-participants.1,tablet-pointer.1,gesture.1,scroll.1", b"caps")
        for selector, query in ((b"tablet-pointer", 17349531), (b"gesture", 17349526), (b"scroll", 17349530)):
            send(f"cap:id={query}:caps=1:mode=0".encode(), selector)
        send(b"cap:id=17349533:caps=1:mode=0:mouse=1")
        os.write(master, b"\x1b[6;20;10t\x1b[8;32;100t\x1b[?62c")
        wait(lambda: frame(b"mode:mode=1:mouse=1") in screen and a.exists())
        subprocess.run(common + ["split-window", "-h", "--", *child_args, str(b), "aware"],
                       env=env, check=True, capture_output=True, timeout=10)
        wait(lambda: b.exists() and frame(b"reset") in b.read_bytes())
        send(b"reset")
        first, second = 2**64-1, 9
        send(f"join:participant={first}".encode())
        send(f"join:participant={second}".encode())
        mouse(first, 25, 0, 1, 1)
        mouse(second, 725, 0, 1, 1)
        mouse(second, 25, 32, 1, 1)
        mouse(first, 725, 32, 1, 1)
        mouse(second, 25, 0, 0, 0)
        mouse(first, 725, 0, 0, 0)
        text = "hé🌍" * 600
        report = ("\x1b[104;;" + ":".join(str(ord(c)) for c in text) + "u").encode()
        key(first, report)
        key(second, report)
        key(first, b"\x1b[97;1:3u")
        key(second, b"\x1b[97;1:3u")
        wait(lambda: text.encode() in a.read_bytes() and base64.b64encode(b"\x1b[97;1:3u") in b.read_bytes())
        legacy = a.read_bytes()
        assert legacy.endswith(text.encode()) and b"keyboard-participants" not in legacy
        assert legacy.rfind(b"\x1b[I") > legacy.rfind(b"\x1b[O"), legacy[:100]
        assert re.search(rb"\x1b\[<0;\d+;\d+M\x1b\[<32;\d+;\d+M\x1b\[<0;\d+;\d+m", legacy), legacy[:200]
        aware = b.read_bytes()
        assert aware.count(b"op=mouse:") == 3 and aware.count(b"op=key:") == 2
        assert b"op=mouse:participant=2:px=-" in aware and base64.b64encode(report) in aware
        assert b"op=leave:participant=1" in aware
        subprocess.run(common + ["upgrade"], env=env, check=True, capture_output=True, timeout=15)
        key(first, b"\x1b[117;;117u")
        wait(lambda: a.read_bytes().endswith(b"u"))
        mouse(first, 725, 0, 1, 1)
        mouse(first, 725, 0, 0, 0)
        key(first, b"\x1b[122;;122u")
        key(second, b"\x1b[121;;121u")
        wait(lambda: frame(b"key:participant=2:data=" + base64.b64encode(b"\x1b[121;;121u")) in b.read_bytes())
        assert frame(b"key:participant=1:data=" + base64.b64encode(b"\x1b[122;;122u")) in b.read_bytes()
        subprocess.run(common + ["upgrade"], env=env, check=True, capture_output=True, timeout=15)
        mouse(first, 25, 0, 1, 1)
        mouse(first, 25, 0, 0, 0)
        release = frame(b"key:participant=1:data=" + base64.b64encode(b"\x1b[122;1:3u"))
        wait(lambda: release in b.read_bytes())
        key(first, b"\x1b[122;1:2;122u")
        key(first, b"\x1b[122;1:3u")
        key(first, b"\x1b[122;;122u")
        key(first, b"\x1b[46;;46u")
        wait(lambda: a.read_bytes().endswith(b"."))
        assert a.read_bytes().endswith(b"mz."), a.read_bytes()[-100:]
        # A pen down moves its keyboard to the pen's target. The captured
        # stroke and gesture end stay there across the divider.
        for selector in (b"tablet-pointer", b"gesture", b"scroll"):
            for phase, x in ((1, 725), (3, 25)) if selector != b"scroll" else ((1, 725),):
                event = f"event:participant={first}:kind=1:phase={phase}:x={x*256}:y={50*256}".encode()
                send(event + (b":dy=100" if selector == b"scroll" else b":device=3:contact=0"), selector)
            key(first, b"\x1b[105;;105u")
            pattern = rb"\x1b\]777;" + selector + rb";v=1:op=event:participant=1:kind=1:phase=" + str(phase).encode()
            wait(lambda: re.search(pattern, b.read_bytes()))
        wait(lambda: b.read_bytes().count(base64.b64encode(b"\x1b[105;;105u")) == 3)
        mouse(second, 725, 0, 1, 1)
        send(f"event:participant={second}:kind=1:phase=1:device=3:contact=0:x={725*256}:y={50*256}".encode(),
             b"tablet-pointer")
        send(f"leave:participant={second}".encode())
        wait(lambda: frame(b"leave:participant=2") in b.read_bytes())
        assert re.search(rb"tablet-pointer;[^\x1b]*phase=4:[^\x1b]*participant=2", b.read_bytes())
        assert frame(b"key:participant=2:data=" + base64.b64encode(b"\x1b[121;1:3u")) in b.read_bytes()
        assert b":press=0:buttons=0" in b.read_bytes().split(b"op=mouse:participant=2:")[-1].split(b"\x1b")[0]
        send(b"reset")
        wait(lambda: b.read_bytes().endswith(frame(b"leave:participant=1")))
    finally:
        subprocess.run(common + ["kill-server"], env=env, capture_output=True, timeout=10)
        os.close(master)
        client.wait(timeout=10)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        child(sys.argv[2], sys.argv[3] == "aware")
    else:
        with tempfile.TemporaryDirectory(prefix="odin-participants-", dir="/tmp") as directory:
            test(Path(directory))
        print("regress/participants.py: ok")
