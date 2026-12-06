#!/usr/bin/env python3
"""Drive cpi's interactive TUI in a pty and print emulated screens (needs `pyte`).

Usage: tui_drive.py CPI_BIN CWD AGENT_DIR "step" ...
Steps: text to type; "<enter>", "<esc>", "<tab>", "<ctrl-c>", "<ctrl-d>", "<up>", "<shift-tab>",
       "<wait:SECONDS>", "<screen>" (print screen now).
"""
import os
import pty
import select
import sys
import time

import pyte

binary, cwd, agent = sys.argv[1:4]
steps = sys.argv[4:]
COLS, ROWS = 100, 30
screen = pyte.Screen(COLS, ROWS)
stream = pyte.ByteStream(screen)

pid, fd = pty.fork()
if pid == 0:
    os.chdir(cwd)
    os.environ["PI_CODING_AGENT_DIR"] = agent
    os.environ["TERM"] = "xterm-256color"
    os.environ["COLUMNS"], os.environ["LINES"] = str(COLS), str(ROWS)
    os.execv(binary, [binary])

import fcntl, struct, termios  # noqa: E402

fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))


def pump(t):
    end = time.time() + t
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                data = os.read(fd, 65536)
            except OSError:
                return False
            if not data:
                return False
            stream.feed(data)
    return True


def show(label):
    print(f"===== {label}")
    for line in screen.display:
        print(line.rstrip())


KEYS = {"<enter>": b"\r", "<esc>": b"\x1b", "<tab>": b"\t", "<ctrl-c>": b"\x03", "<ctrl-d>": b"\x04",
        "<up>": b"\x1b[A", "<down>": b"\x1b[B", "<shift-tab>": b"\x1b[Z", "<shift-enter>": b"\x1b[13;2u"}
pump(1.0)
for s in steps:
    if s.startswith("<wait:"):
        pump(float(s[6:-1]))
    elif s == "<screen>":
        show("screen")
    elif s in KEYS:
        os.write(fd, KEYS[s])
        pump(0.3)
    else:
        os.write(fd, s.encode())
        pump(0.2)
pump(0.5)
show("final")
try:
    os.kill(pid, 9)
except ProcessLookupError:
    pass
