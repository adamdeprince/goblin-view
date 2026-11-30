#!/usr/bin/env python3
"""Exercise both window modes through a real client, server and PTYs."""
import errno
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import signal
import struct
import subprocess
import tempfile
import termios
import time

GV = os.path.abspath(os.environ.get("GV", Path(__file__).resolve().parents[1] / "odin-seat"))


def run(root):
    server = [GV, "-S", str(root / "socket")]
    env = dict(os.environ, TERM="xterm-kitty", SHELL="/bin/sh", XDG_CONFIG_HOME=str(root))
    for key in ("ODIN_SEAT_SOCK", "ODIN_SEAT_SESSION", "TMUX"):
        env.pop(key, None)

    def command(*args, success=True):
        result = subprocess.run(server + list(args), env=env, capture_output=True,
                                text=True, timeout=10)
        assert (result.returncode == 0) == success, (args, result.stdout, result.stderr)
        return result.stdout

    def panes(session="0"):
        found = {}
        for line in command("list-windows", "-s", session).splitlines():
            match = re.fullmatch(r"[^:]+:(\d+): .* \((\d+)x(\d+)\) (-?\d+),(-?\d+) z=-?\d+(.*)", line)
            assert match, line
            found[int(match[1])] = (tuple(map(int, match.groups()[1:5])), match[6])
        return found

    def focus():
        return next((key for key, (_, flags) in panes().items() if " focused" in flags), None)

    def groups():
        return {key: int(match[1]) for key, (_, flags) in panes().items()
                if (match := re.search(r" tab=(\d+)", flags))}

    def captured(pane, text):
        return text in command("capture-window", "-w", str(pane), "-S", "-")

    def set_size(fd, cols, rows):
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    master, slave = pty.openpty()
    set_size(slave, 90, 31)
    pidfile = root / "first-pane-pid"
    client = subprocess.Popen(server + ["--tmux", "new-session", "--", "/bin/sh",
                              "-c", 'echo "$$" > "$1"; exec /bin/cat', "sh", str(pidfile)],
                              env=env, stdin=slave, stdout=slave, stderr=slave)
    os.close(slave)
    screen = bytearray()

    def pump():
        if select.select([master], [], [], .05)[0]:
            try:
                screen.extend(os.read(master, 65536))
            except OSError as error:
                if error.errno != errno.EIO:
                    raise

    def wait_for(predicate):
        end = time.monotonic() + 8
        while time.monotonic() < end:
            pump()
            if predicate():
                return
        assert False, screen[-2000:]

    def key(data):
        os.write(master, data)

    def alt(word):
        key(b"\x1b[57443;3:1u\x1b[57443;1:3u" + word)

    def mouse(code, x, y, release=False):
        return f"\x1b[<{code};{x + 1};{y + 1}{'m' if release else 'M'}".encode()

    def drag(start, end, mods=0):
        hold = b"\x1b[57443;3:1u" if mods & 8 else b""
        release = b"\x1b[57443;1:3u" if mods & 8 else b""
        key(hold + mouse(mods, *start) + mouse(32 | mods, *end) +
            mouse(mods, *end, release=True) + release)

    try:
        wait_for(lambda: b"0:/bin/sh*" in screen and pidfile.exists())
        first_pid = int(pidfile.read_text())
        assert panes()[1][0] == (90, 30, 0, 0)
        start = len(screen)
        alt(b"?")
        wait_for(lambda: all(word in screen[start:] for word in (
            b"% split right", b'" split below', b"K force-kill",
            b"P promote a pane", b"J then R/B join", b"Ctrl-arrow resize",
            b"o cycle panes", b"x close the active pane", b"Up/Down scroll")))
        start = len(screen)
        key(b"\x1b[B" * 20)
        wait_for(lambda: b"Ghostty" in screen[start:] and b"reloads" in screen[start:])
        command("menu", "esc")
        key(b"first-process\r")
        wait_for(lambda: captured(1, "first-process"))
        # A structured prefix and command from a kitty-keyboard terminal.
        key(b"\x1b[98;5:1u\x1b[98;1:3u\x1b[37;1:1u\x1b[37;1:3u")
        wait_for(lambda: focus() == 2)
        assert {p: value[0] for p, value in panes().items()} == {
            1: (44, 30, 0, 0), 2: (45, 30, 45, 0)}
        key(b'\x02"')
        wait_for(lambda: focus() == 3)
        assert panes()[3][0] == (45, 15, 45, 15), panes()
        key(b"\x02\x1b[D")
        wait_for(lambda: focus() == 1)

        key(b"\x02c")
        wait_for(lambda: focus() == 4)
        assert panes()[4][0] == (90, 30, 0, 0)
        assert " hidden" in panes()[1][1]
        key(b"\x02z")
        wait_for(lambda: " zoomed" in panes()[4][1])
        alt(b"g")
        wait_for(lambda: panes()[4][0] == (90, 31, 0, 0))
        alt(b"g")
        wait_for(lambda: panes()[4][0] == (90, 30, 0, 0))
        key(b"\x02l")
        wait_for(lambda: focus() == 1)
        assert groups() == {1: 0, 2: 0, 3: 0, 4: 1}
        key(b"\x02z")
        wait_for(lambda: panes()[1][0] == (90, 30, 0, 0))
        key(b"\x02z")
        wait_for(lambda: panes()[1][0] == (44, 30, 0, 0))

        # A terminal can shrink below the space needed by its splits.
        set_size(master, 1, 1)
        client.send_signal(signal.SIGWINCH)
        wait_for(lambda: panes()[1][0] == (1, 1, 0, 0))
        assert " hidden" in panes()[2][1] and set(panes()) == {1, 2, 3, 4}
        set_size(master, 90, 31)
        client.send_signal(signal.SIGWINCH)
        wait_for(lambda: panes()[1][0] == (44, 30, 0, 0))

        command("break-pane", "-w", "2", success=False)
        command("join-pane", "-w", "4", "-t", "1", success=False)
        alt(b"g")
        wait_for(lambda: set(groups()) == {1, 2, 3})
        assert all(" hidden" not in flags for _, flags in panes().values())
        native = {p: value[0] for p, value in panes().items()}
        alt(b"g")
        wait_for(lambda: len(groups()) == 4)
        alt(b"g")
        wait_for(lambda: set(groups()) == {1, 2, 3})
        assert {p: value[0] for p, value in panes().items()} == native
        command("menu", "2")
        alt(b"p")
        wait_for(lambda: set(groups()) == {1, 3})
        assert focus() == 2
        command("join-pane", "-v", "-w", "2", "-t", "1")
        assert set(groups()) == {1, 2, 3}
        command("menu", "4")
        alt(b"j")
        key(b"r3\r")
        wait_for(lambda: len(groups()) == 4 and len(set(groups().values())) == 1)
        os.kill(first_pid, 0)
        command("send-keys", "-w", "1", r"alive\r")
        wait_for(lambda: captured(1, "alive"))

        command("set-mode", "tmux")
        command("menu", "s")
        command("menu", "1")
        command("menu", "enter")
        assert focus() == 1
        key(b"\x02\x1b[1;5C")
        wait_for(lambda: panes()[1][0][0] == 45)
        before = panes()
        command("upgrade")
        wait_for(lambda: panes() == before)
        assert captured(1, "alive")
        os.kill(first_pid, 0)
        command("kill-window", "-w", "4")
        assert set(groups()) == {1, 2, 3}
        assert panes()[3][0] == (44, 30, 46, 0), panes()

        # Real SGR mouse reports move both divider orientations. The window
        # shrinks its descendant panes with it and respects their minimums.
        drag((45, 5), (52, 5))
        wait_for(lambda: panes()[3][0] == (37, 30, 53, 0))
        drag((52, 5), (89, 5))
        wait_for(lambda: panes()[3][0] == (1, 30, 89, 0))
        drag((88, 5), (52, 5))
        wait_for(lambda: panes()[3][0] == (37, 30, 53, 0))
        drag((10, 14), (10, 19))
        wait_for(lambda: panes()[1][0][1] == 19 and panes()[2][0][3] == 20)
        drag((10, 26), (88, 14), mods=8)
        wait_for(lambda: panes()[2][0][2] > panes()[3][0][2])
        assert set(groups().values()) == {0} and panes()[1][0][1] == 30
        drag((80, 10), (80, 30), mods=8)
        wait_for(lambda: groups() == {1: 0, 2: 1, 3: 0})
        assert focus() == 2

        alt(b"g")
        wait_for(lambda: set(groups()) == {1, 3})
        command("menu", "r")
        command("menu", "left")
        alt(b"%")
        wait_for(lambda: focus() == 4)
        drag((22, 8), (30, 8))
        wait_for(lambda: panes()[2][0] == (28, 29, 0, 0))
        alt(b'"')
        wait_for(lambda: focus() == 5)
        assert groups()[2] == groups()[4] == groups()[5]

        # Esc cancels a drop with a preview up. A real drop moves just the
        # dragged leaf into the other split group.
        x, y = panes()[5][0][2:]
        tx, ty = panes()[3][0][2:]
        tx = max(46, tx + 1)
        start = len(screen)
        key(mouse(8, x + 2, y + 2) + mouse(40, tx, ty + 4))
        wait_for(lambda: b"Release to place pane" in screen[start:])
        key(b"\x1b")
        time.sleep(.1)  # The host waits to distinguish a lone Esc from a CSI.
        key(mouse(8, tx, ty + 4, release=True))
        assert groups()[5] == groups()[2]
        drag((x + 2, y + 2), (tx, ty + 4), mods=8)
        wait_for(lambda: groups()[5] == groups()[3])
        assert groups()[4] == groups()[2] != groups()[5]
        command("menu", "4")  # Bring pane 4's overlapping group forward.
        rects = [value[0] for value in panes().values()]
        backdrop = next((x, y) for y in range(30, -1, -1)
                        for x in range(89, -1, -1)
                        if not any(px <= x < px + w + 2 and py <= y < py + h + 2
                                   for w, h, px, py in rects))
        x, y = panes()[4][0][2:]
        drag((x + 2, y + 2), backdrop, mods=8)
        wait_for(lambda: 4 not in groups() and focus() == 4)

        command("send-keys", "-w", "5", r"exit\r")
        wait_for(lambda: 5 not in panes())
        command("kill-pane", "-f", "-w", "4")
        assert 4 not in panes()
        command("split-pane", "-v", "-w", "2", "--", "/bin/cat")
        assert set(panes()) == {1, 2, 3, 4}
        before_pane_split = panes()
        command("split-pane", "-f", "-h", "-w", "4", success=False)
        command("split-pane", "-h", "-w", "4", "--", "/bin/cat")
        assert panes()[5][0][1] == before_pane_split[4][0][1]
        assert panes()[2][0] == before_pane_split[2][0]
        os.kill(first_pid, 0)

        # Persist mode and structure with an independent detached session.
        arg_report = root / "restored-args"
        command("--tmux", "new-session", "-s", "saved", "-d", "--", "/bin/sh", "-c",
                'printf "%s:%s" "${#1}" "$#" > "$2"; exec /bin/cat', "sh",
                "x" * 3000, str(arg_report), *["tail"] * 80)
        wait_for(lambda: arg_report.exists() and arg_report.read_text() == "3000:82")
        command("split-window", "-s", "saved", "-h", "--", "/bin/cat")
        command("menu", "-s", "saved", "e")
        command("menu", "-s", "saved", "b")
        before = panes("saved")
        assert before[1][0] == (39, 23, 0, 0)
        assert before[2][0] == (40, 11, 40, 0) and before[3][0] == (40, 11, 40, 12)
        save = str(root / "sessions")
        command("save", "-f", save)
        command("kill-session", "saved")
        arg_report.unlink()
        command("restore", "-f", save)
        wait_for(lambda: arg_report.exists() and arg_report.read_text() == "3000:82")
        promoted = panes("saved")
        assert all(" tab=0" in value[1] for value in promoted.values())
        assert {p: value[0] for p, value in promoted.items()} == {
            p: value[0] for p, value in before.items()}
    finally:
        if (root / "socket").exists():
            command("kill-server")
        os.close(master)
        try:
            client.wait(timeout=5)
        except subprocess.TimeoutExpired:
            client.kill()
            client.wait()


with tempfile.TemporaryDirectory(prefix="odin-tmux-", dir="/tmp") as directory:
    run(Path(directory))
print("tmux mode: layout, shortcuts, mouse moves and resizing, logout and persistence passed")
