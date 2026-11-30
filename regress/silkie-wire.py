#!/usr/bin/env python3
"""Exercise applications in two PTYs using only the outer terminal byte stream."""
import base64
import fcntl
import json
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
import tty
from urllib.parse import quote, unquote

ST = b"\x1b\\"
EXT = "actions.1,selection.1,flow.1,a11y.1,speech.1,display.1"


def frame(selector, body):
    return f"\x1b]777;{selector};v=1:op={body}".encode() + ST


def fields(data, selector, operation):
    result = []
    for payload in re.findall(rb"\x1b\]777;" + selector.encode() + rb";([^\x1b\x07]+)(?:\x1b\\|\x07)", data):
        item = dict(pair.split("=", 1) for pair in payload.decode().split(":"))
        if item.get("op") == operation:
            result.append(item)
    return result


def child(path):
    tty.setraw(0)
    with path.with_suffix(".in").open("rb", buffering=0) as commands, path.open("wb", buffering=0) as out:
        while True:
            ready, _, _ = select.select([0, commands], [], [])
            if commands in ready:
                data = commands.read(65536)
                if not data:
                    return
                while data:
                    data = data[os.write(1, data):]
            if 0 in ready:
                out.write(os.read(0, 65536))


def run(root):
    exe = os.getenv("GV", str(Path(__file__).resolve().parents[1] / "odin-seat"))
    common = [exe, "-S", str(root / "socket")]
    env = dict(os.environ, TERM="xterm-kitty", XDG_CONFIG_HOME=str(root),
               SSH_CONNECTION="192.0.2.1 2000 192.0.2.2 22", ODIN_SEAT_KITTY_MEDIUM="shm")
    env.pop("ODIN_SEAT_SESSION", None)
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 32, 100, 1000, 640))
    a, b = root / "a", root / "b"
    for path in (a, b):
        os.mkfifo(path.with_suffix(".in"))
    commands = {path: os.open(path.with_suffix(".in"), os.O_RDWR) for path in (a, b)}
    args = [sys.executable, __file__, "child"]
    client = subprocess.Popen(common + ["--tmux", "new-session", "--", *args, str(a)],
                              env=env, stdin=slave, stdout=slave, stderr=slave)
    os.close(slave)
    seen = bytearray()

    def wait(fn):
        deadline = time.monotonic() + 8
        while True:
            value = fn()
            if value:
                return value
            assert time.monotonic() < deadline, (seen[-1000:], log(a)[-800:], log(b)[-800:])
            if select.select([master], [], [], .02)[0]:
                seen.extend(os.read(master, 65536))

    def log(path):
        return path.read_bytes() if path.exists() else b""

    def output(path, data):
        while data:
            data = data[os.write(commands[path], data):]

    def upgrade():
        subprocess.run(common + ["upgrade"], env=env, capture_output=True, check=True, timeout=15)

    def on_host(selector, op):
        return fields(seen, selector, op)

    try:
        wait(lambda: b"op=query:id=17349533" in seen)
        os.write(master, frame("caps", f"cap:id=17349523:caps=3:ext={EXT}:format=24,32,100,201:media=d,f,t,s,g"))
        os.write(master, frame("display", "cap:id=17349524:mode=0:kind=lcd:color=rgb:bits=8:appearance=dark:languages=en-GB"))
        os.write(master, b"\x1b_Gi=31;OK" + ST + b"\x1b[6;20;10t\x1b[8;32;100t\x1b[?62c")
        wait(lambda: a.exists())
        output(a, frame("caps", "query:id=9") + frame("display", "query:id=10"))
        caps = wait(lambda: fields(log(a), "caps", "cap"))[0]
        assert set(EXT.split(",")) <= set(caps["ext"].split(",")) and caps["media"] == "d"
        assert wait(lambda: fields(log(a), "display", "cap"))[-1]["languages"] == "en-GB"
        subprocess.run(common + ["split-window", "-h", "--", *args, str(b)], check=True,
                       capture_output=True, timeout=10, env=env)
        wait(lambda: b.exists())
        for path in (a, b):
            output(path, b"\x1b[?1049h" + frame("actions", "mode:save=1") + frame("speech", "query:id=7"))
            wait(lambda: len(on_host("speech", "query")) >= (1 if path == a else 2))
        queries = on_host("speech", "query")
        assert queries[0]["id"] != queries[1]["id"]
        upgrade()  # Outstanding request IDs belong to the original PTYs.
        for item, engine in zip(reversed(queries), ("avspeech", "none")):
            os.write(master, frame("speech", f'cap:id={item["id"]}:available=1:engine={engine}'))
        for path, engine in ((a, "none"), (b, "avspeech")):
            reply = wait(lambda: fields(log(path), "speech", "cap"))[0]
            assert reply["id"] == "7" and reply["engine"] == engine
        os.write(master, frame("actions", "event:action=save:t=123"))
        wait(lambda: fields(log(b), "actions", "event"))
        assert not fields(log(a), "actions", "event")
        output(b, frame("selection", "set:text=aMOpbGxv"))
        wait(lambda: on_host("selection", "set") and on_host("selection", "set")[-1].get("text") == "aMOpbGxv")
        output(b, b"\x1b[?2048h" + frame("flow", "set:inline=down:line=left:id=11") + b"\x1b[18t")
        state = wait(lambda: fields(log(b), "flow", "state"))[-1]
        assert state["inline"] == "down" and state["line"] == "left"
        wait(lambda: re.search(rb"\x1b\[48;\d+;\d+;\d+;\d+t", log(b)))
        output(b, frame("flow", "set:inline=right:line=down") + b"\x1b[HHi" +
               frame("a11y", "set-text:range=2:row=1:column=1:end_row=1:end_column=3:role=prompt:label=Hello:id=12"))
        span = wait(lambda: on_host("a11y", "set-text"))[0]
        assert int(span["column"]) > 1 and span["label"] == "Hello"
        view = dict(text="a🌍b" + " editor text" * 1024, revision=1, name="Editor", focused=True, caret=2,
                    selection=None, visible=[0, 3], frame=[1, 1, 8, 2], rects=[])
        for path in (a, b):
            output(path, frame("a11y", "view:view=1:data=" + quote(json.dumps(view, ensure_ascii=False), safe="")))
            wait(lambda: len({v['view'] for v in on_host("a11y", "view")}) >= (1 if path == a else 2))
        left, right = sorted(on_host("a11y", "view"), key=lambda v: json.loads(unquote(v["data"]))["frame"][0])
        assert left["view"] != right["view"]
        update = dict(edit=[1, 2, "é"], revision=2)
        output(b, frame("a11y", "view:view=1:data=" + quote(json.dumps(update, ensure_ascii=False), safe="")))
        wait(lambda: any(json.loads(unquote(v["data"])).get("edit") == [1, 2, "é"] for v in on_host("a11y", "view")))
        upgrade()  # The frontend still knows the original view ID.
        os.write(master, frame("a11y", f'reveal:view={right["view"]}:revision=2:offset=1'))
        assert wait(lambda: fields(log(b), "a11y", "reveal"))[-1]["view"] == "1"
        assert not fields(log(a), "a11y", "reveal")
        output(b, b"\x1b[HBy" + frame("a11y", "clear-text:range=2:id=35"))
        wait(lambda: any(v.get("id") == "35" and v.get("status") == "ENOENT" for v in fields(log(b), "a11y", "ack")))
        svg = b'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 8 8"><circle cx="4" cy="4" r="4"/></svg>'
        output(b, b"\x1b_Ga=q,f=201,i=70;" + base64.b64encode(svg) + ST +
               b"\x1b_Ga=q,f=201,i=71;bm90LXN2Zw==" + ST +
               b"\x1b_Ga=T,f=201,i=72,p=3;" + base64.b64encode(svg) + ST +
               frame("a11y", "set-image:i=72:p=3:name=Circle"))
        wait(lambda: b"i=70;OK" in log(b) and b"i=71;EINVAL" in log(b))
        wait(lambda: on_host("a11y", "set-image"))
        assert base64.b64encode(svg) in seen and not re.search(rb"\x1b_Ga=t,[^;]*,t=[sftg]", seen)
        before = len(re.findall(rb"\x1b\[48;[0-9;]+t", log(b)))
        os.write(master, frame("display", "event:t=222:kind=lcd:color=rgb:bits=8:appearance=light:languages=fr-CA"))
        wait(lambda: len(re.findall(rb"\x1b\[48;[0-9;]+t", log(b))) > before)
        output(b, frame("display", "query:id=91"))
        wait(lambda: any(r.get("languages") == "fr-CA" and r.get("id") == "91" for r in fields(log(b), "display", "cap")))
        output(b, frame("selection", "clear"))
        wait(lambda: on_host("selection", "clear"))
    finally:
        subprocess.run(common + ["kill-server"], env=env, capture_output=True, timeout=10)
        for fd in commands.values():
            os.close(fd)
        os.close(master)
        client.wait(timeout=10)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        child(Path(sys.argv[2]))
    else:
        with tempfile.TemporaryDirectory(prefix="odin-wire-", dir="/tmp") as tmp:
            run(Path(tmp))
        print("regress/silkie-wire.py: ok")
