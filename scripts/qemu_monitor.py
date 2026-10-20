#!/usr/bin/env python3
"""Drive a running QEMU through its human monitor socket, keyed off the
serial log. Used by scripts/qemu.sh (no third-party tools).

  qemu_monitor.py SOCKET LOG [WAIT_FOR ACTION ...]

Each pair waits until the serial log contains WAIT_FOR, then runs ACTION:
  keys:a,b,ret      sendkey each key in order
  screendump:FILE   write the screen as a PPM file
  sleep:SECONDS     pause
Gives up quietly after the timeout (the serial checks report what's missing).
"""

import os
import socket
import sys
import time

TIMEOUT = float(os.environ.get("QEMU_MONITOR_TIMEOUT", "60"))


def wait_for_text(log, text, deadline):
    while time.time() < deadline:
        try:
            with open(log, "rb") as f:
                if text.encode() in f.read():
                    return True
        except FileNotFoundError:
            pass
        time.sleep(0.1)
    return False


def connect(path, deadline):
    while time.time() < deadline:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(path)
            s.settimeout(2)
            return s
        except OSError:
            time.sleep(0.1)
    return None


def command(sock, line):
    sock.sendall(line.encode() + b"\n")
    time.sleep(0.15)
    try:
        sock.recv(65536)
    except socket.timeout:
        pass


def main():
    if len(sys.argv) < 3 or len(sys.argv) % 2 != 1:
        raise SystemExit(__doc__)
    sock_path, log = sys.argv[1], sys.argv[2]
    pairs = list(zip(sys.argv[3::2], sys.argv[4::2]))
    deadline = time.time() + TIMEOUT
    sock = connect(sock_path, deadline)
    if sock is None:
        return
    try:
        sock.recv(65536)  # banner
    except socket.timeout:
        pass
    for wait_text, action in pairs:
        if wait_text and not wait_for_text(log, wait_text, deadline):
            return
        kind, _, arg = action.partition(":")
        if kind == "keys":
            for key in arg.split(","):
                command(sock, "sendkey " + key)
                time.sleep(0.05)
        elif kind == "screendump":
            command(sock, "screendump " + arg)
            time.sleep(0.5)
        elif kind == "sleep":
            time.sleep(float(arg))
    sock.close()


if __name__ == "__main__":
    main()
