#!/usr/bin/env python3
"""Drive the TweakOS Native session in a running QEMU.

Waits for `tsh: ready` on the serial log, types each command through the
QEMU monitor (`sendkey`, which reaches the guest's PS/2 keyboard), waits for
the command's expected output on the serial mirror (`tsh| ...`), takes a
screenshot of the framebuffer (build/screen.ppm and build/screen.png), checks
that the screen shows console text, and quits QEMU.

usage: qemu-drive.py MONITOR_SOCKET SERIAL_LOG OUT_DIR TIMEOUT_SECONDS [SCRIPT]
SCRIPT names the boot of the same disk: `session` (the first, default),
`reboot` (after the session scheduled a rollback; it starts a boot trial and
breaks the shell), `broken` (the trial boot that cannot start a session) and
`recovered` (the boot that falls back). The broken boot ends when init's
self-test cannot start the session shell.
Exit status 0 when every step passed.
"""

import os
import socket
import struct
import sys
import time
import zlib

# (command typed, text that must then appear in the serial log)
BIG = bytes((i * 7 + (i >> 9)) & 0xFF for i in range(300 * 1024 + 123))  # mkdata.py's big.bin
BIG_CRC = f"{zlib.crc32(BIG) & 0xFFFFFFFF:08x}"
NET_BIG = bytes((i * 13 + (i >> 11)) & 0xFF for i in range(2 << 20))  # qemu.sh's www/big.bin
NET_BIG_CRC = f"{zlib.crc32(NET_BIG) & 0xFFFFFFFF:08x}"

# (command typed, text(s) that must then appear in the serial log, in order)
# A command starting with "?dns " runs only when TWEAKOS_QEMU_DNS=1 (qemu.sh's
# DNS responder is up). A command starting with "!" is a list of monitor commands (";"-separated)
# instead of typed keys.
SCRIPT = [
    ("vols", ["tsh| 0:  fat32  TWEAKGAMES", "tsh| 2:  tweakfs  TWEAKOS", "rw  (root)"]),
    # 0.17.0: the kernel log, filtered: QEMU's standard VGA from the GPU survey.
    ("log gpu", ["tsh| gpu: 0:1.0 QEMU 1234:1111 class 0300", "tsh| gpu: the screen"]),
    # 0.18.0: the ATI card is free for a driver; the screen's VGA is not.
    ("gpu", ["(the screen)", "1002:5046", "(free)"]),
    # Claimed, decoding on, its MMIO BAR mapped uncached: CONFIG_MEMSIZE.
    ("gpu peek 1 2 0xf8", ["tsh| gpu: device 1 claimed", "tsh| gpu: bar2 +0xf8 = 0x01000000"]),
    # gpu exited: the device is free again.
    ("gpu", ["1002:5046", "(free)"]),
    ("gpu nvidia", ["tsh| gpu: no NVIDIA GPU", "fmc-570.144.bin: missing"]),
    # 0.18.1: DMA memory for the claimed device.
    ("gpu dmatest 1", ["tsh| gpu: dma 16 pages", "tsh| gpu: dma ok"]),
    # 0.19.0: the e1000, DHCP from QEMU's user network, then HTTP from the host.
    ("net", ["tsh| net: Intel e1000 mac 52:54:00:12:34:56", "tsh| net: link up", "tsh| net: DHCP address 10.0.2.15/24"]),
    # 0.20.0: the network service keeps the connection: no new DHCP.
    ("net", "tsh| net: up on the Intel e1000: address 10.0.2.15 gateway 10.0.2.2"),
    ("net get 10.0.2.2:18080/redirect", ["tsh| net: HTTP/1.1 302 Found", "tsh| net: redirected to http://10.0.2.2:18080/tweakos.txt",
                                          "tsh| net: HTTP/1.1 200 OK", "tsh| net| hello from the QEMU host"]),
    ("net get http://10.0.2.2:18080/chunked", "tsh| net| chunked hello from the QEMU host"),
    # A kernel log line can land inside a progress line on serial, so match
    # the progress without its "tsh| " prefix.
    ("net get http://10.0.2.2:18080/big.bin -o /Users/big.bin", ["net: 2 MiB", f"tsh| net: saved {len(NET_BIG)} bytes to /Users/big.bin"]),
    ("sum /Users/big.bin", f"tsh| {NET_BIG_CRC}  /Users/big.bin"),
    ("rm /Users/big.bin", None),
    # HTTPS: the host's certificate is from a test CA, so it fails until the
    # CA is trusted with --ca.
    ("net get https://10.0.2.2:18443/tweakos.txt", "tsh| net: TLS: invalid peer certificate: UnknownIssuer"),
    ("net get 10.0.2.2:18080/test-ca.pem -o /Users/test-ca.pem", "tsh| net: saved"),
    ("net get https://10.0.2.2:18443/tweakos.txt --ca /Users/test-ca.pem",
     ["tsh| net: TLS handshake done, certificate valid for 10.0.2.2", "tsh| net: HTTP/1.1 200 OK", "tsh| net| hello from the QEMU host"]),
    # DNS from the host's responder (when it could bind port 53).
    ("?dns net dns tweakos.test --dns 10.0.2.2", "tsh| net: tweakos.test is 10.0.2.2"),
    ("?dns net get https://tweakos.test:18443/chunked --ca /Users/test-ca.pem --dns 10.0.2.2",
     ["tsh| net: TLS handshake done, certificate valid for tweakos.test", "tsh| net| chunked hello from the QEMU host"]),
    ("?dns net dns nosuch.test --dns 10.0.2.2", "tsh| net: DNS: Failed"),
    # The remote link against the host's stand-in for GitHub's API: it runs
    # remote-cmd.txt's commands and uploads the output (qemu.sh checks it).
    ("net remote --token test-token --repo test/remote --api 10.0.2.2:18443 --ca /Users/test-ca.pem",
     "tsh| net: remote link: polling test/remote"),
    ("sleep 15", None),
    ("cat /TweakOS/Config/remote.last", "tsh| t1"),
    # 0.20.2: the service rereads the setting instead of restarting (a
    # restart dropped SSH sessions).
    ("net remote off", ["tsh| net: the remote link is off", "tsh| net: remote link: off"]),
    # The token from a file (the VNC console cannot paste).
    ("net remote --token-url http://10.0.2.2:18080/remote-token.txt",
     ["tsh| net: token saved; you can delete the file now", "tsh| net: remote link: polling kingtweak69/TweakOS-remote"]),
    ("net remote off", ["tsh| net: the remote link is off", "tsh| net: remote link: off"]),
    ("rm /Users/test-ca.pem", None),
    # Wi-Fi: QEMU has no MT7922; the command is there and says so.
    ("net down", "tsh| net: network service stopped"),
    ("net wifi", "wifi: stopped: no MediaTek MT7922 Wi-Fi chip"),
    ("net wifi scan", "wifi: stopped: no MediaTek MT7922 Wi-Fi chip"),
    ("net wifi connect Home --password correcthorse", "wifi: stopped: no MediaTek MT7922 Wi-Fi chip"),
    ("net wifi connect Home", "usage: net wifi connect NAME --password PASSWORD"),
    ("net wifi forget", "wifi: no saved network now"),
    # 0.20.0: the time zone and a local-time hardware clock (CLOCK_ADJUST),
    # then back to UTC so the later boots' checks are unchanged.
    ("clock zone America/New_York", ["America/New_York", "hardware clock: UTC"]),
    ("clock rtc local", "hardware clock: local time"),
    ("log clock", "clock: moved"),
    ("clock rtc utc", "hardware clock: UTC"),
    # M12: this boot has a USB keyboard (M13: behind a USB hub) and a USB
    # mouse; everything is typed on the USB keyboard, and the mouse moves
    # and clicks.
    ("mouse", "tsh| move the mouse and click"),
    # 0.17.1: the mouse is read in report protocol, so the wheel arrives too.
    ("!mouse_move 30 -12;mouse_button 1;mouse_button 0;mouse_move 5 5;mouse_button 2;mouse_button 0;mouse_move 0 0 -2", None),
    ("q", "tsh| mouse: moved +35,-7  wheel -1  clicks: left 1 right 1 middle 0"),
    ('ls "0:/games/tweak test"', "Hello World.exe"),
    ('cat "0:/Games/Tweak Test/Data/readme.txt"', "tsh| TweakKernel M7 data volume."),
    ("hello one two", "tsh| [exit 3]"),
    ("cd 0:/games/tweakt~1", None),
    ("pwd", "tsh| 0:/games/tweakt~1"),
    ('run "Hello World.exe"', "tsh| [exit 119]"),
    ("run imports.exe", "tsh| [exit 120]"),
    ("cd 2:/", None),
    ("nosuchprogram", "tsh| 2:/TweakOS/System/nosuchprogram: not found"),
    # Typing ahead: two commands typed while `sleep` runs pile up in the
    # input queue, so one read returns the end of the first line, its Enter
    # and the start of the second. None of it may be lost.
    ("sleep 3", None),
    ("echo ahead one", None),
    ("echo ahead two", ["tsh| ahead one", "tsh| ahead two"]),
    # TweakFS, the writable native root.
    ("mkdir /Users/test", None),
    ("ls /Users", "tsh| test/"),
    ("echo hello tweakfs > /Users/test/note.txt", None),
    ("echo second line >> /Users/test/note.txt", None),
    ("cat /Users/test/note.txt", ["tsh| hello tweakfs", "tsh| second line"]),
    ('cp "0:/Games/Tweak Test/Data/big.bin" /Users/test/big.bin', "tsh| copied 307323 bytes"),
    ('sum "0:/Games/Tweak Test/Data/big.bin"', f"tsh| {BIG_CRC}  0:/Games/Tweak Test/Data/big.bin"),
    ("sum /Users/test/big.bin", f"tsh| {BIG_CRC}  /Users/test/big.bin"),
    ("mv /Users/test/note.txt /Users/test/notes.txt", None),
    ("rm /Users/test/big.bin", None),
    ("ls /Users/test", "tsh| notes.txt"),
    ("stat /Users/test/notes.txt", "file  26 bytes  mtime"),
    ("rm /Users/test", "directory not empty"),
    ("hello > /Users/test/hello.out", None),
    ("cat /Users/test/hello.out", "tsh|   argv[0] = hello"),
    ("sum /Users/test/hello.out", "/Users/test/hello.out"),
    # M10: snapshots. Take one, change things, roll back now; then schedule
    # a rollback for the next boot (checked by the `reboot` script).
    ("snap", "tsh| no snapshots"),
    ("snap create base", "tsh| snapshot base taken (id 1)"),
    ("echo changed > /Users/test/notes.txt", None),
    ("mkdir /Users/test/scratch", None),
    ("cat /Users/test/notes.txt", "tsh| changed"),
    ("snap list", "tsh|   1  base"),
    ("snap create Base", "already exists"),
    ("snap rollback base", "tsh| rolled back to base"),
    ("cat /Users/test/notes.txt", ["tsh| hello tweakfs", "tsh| second line"]),
    ("snap create extra", "tsh| snapshot extra taken (id 2)"),
    ("snap delete extra", "tsh| snapshot extra deleted"),
    ("snap rollback base --boot", "tsh| base will be restored at the next boot"),
    ("echo only until the next boot > /Users/test/temp.txt", None),
    ("cat /Users/test/temp.txt", "tsh| only until the next boot"),
    ("snap", "(rollback at next boot)"),
    # M13: hot-plug. A mouse appears behind the hub and the first one goes;
    # the new one must work. A keyboard appears on a root port and the hub's
    # keyboard goes; typing must go on. Then the whole hub goes.
    ("!device_add usb-mouse,bus=xhci.0,port=2.2,id=mouse1;device_del mouse0", "usb: port 6.2 full-speed 0627:0001 mouse"),
    ("mouse", "tsh| move the mouse and click"),
    ("!mouse_move -7 9;mouse_button 4;mouse_button 0", None),
    ("q", "tsh| mouse: moved -7,+9  wheel +0  clicks: left 0 right 0 middle 1"),
    ("!device_add usb-kbd,bus=xhci.0,port=4,id=kbd1", "usb: port 8 high-speed 0627:0001 keyboard"),
    ("!device_del kbd0", "usb: port 6.1 disconnected"),
    ("echo typed on the hot-plugged keyboard", "tsh| typed on the hot-plugged keyboard"),
    ("!device_del hub", "usb: port 6 disconnected"),
    ("echo TweakOS Native session ok", "tsh| TweakOS Native session ok"),
]

# The second boot of the same disk: the scheduled rollback has happened.
REBOOT = [
    ("cat /Users/test/temp.txt", "/Users/test/temp.txt: not found"),
    ("cat /Users/test/notes.txt", ["tsh| hello tweakfs", "tsh| second line"]),
    ("snap", "tsh|   1  base"),
    ("snap delete base", "tsh| snapshot base deleted"),
    ("snap", "tsh| no snapshots"),
    # M11: a boot trial, then an "update" that breaks the session shell.
    ("snap create good", "tsh| snapshot good taken (id 3)"),
    ("snap trial good", "tsh| trial armed: unless a boot is confirmed within 1 boot, the next one restores good"),
    ("snap", "trial fallback: 1 more unconfirmed boot allowed"),
    ("cp /TweakOS/System/version.txt /TweakOS/System/tsh", "tsh| copied"),
    ("echo TweakOS Native reboot ok", "tsh| TweakOS Native reboot ok"),
]

# The fallback boot: the kernel restored `good` while mounting.
RECOVERED = [
    ("snap", "tsh|   3  good"),
    ("snap trial good 2", "within 2 boots, the next one restores good"),
    ("snap confirm", "tsh| boot confirmed"),
    ("snap confirm", "tsh| no trial to confirm"),
    ("echo TweakOS Native recovered", "tsh| TweakOS Native recovered"),
]

# M16: TweakOS on a USB stick (EFI partition + TweakFS root), on a PC whose
# own NVMe drive holds something else. Everything below reads and writes the
# stick through USB mass storage.
USBROOT = [
    ("vols", ["tsh| 0:  fat16  TWEAKKERNEL", "tsh| 2:  tweakfs  TWEAKOS", "rw  (root)"]),
    ("mkdir /Users/me", None),
    ("echo written to the stick > /Users/me/note.txt", None),
    ('cp "/Games/Hello World.exe" /Users/me/copy.exe', "tsh| copied"),
    ('sum "/Games/Hello World.exe"', "/Games/Hello World.exe"),
    ("sum /Users/me/copy.exe", "/Users/me/copy.exe"),
    ('run "/Games/Hello World.exe"', "tsh| [exit 119]"),
    ("snap create stick", "tsh| snapshot stick taken"),
    ("cat /Users/me/note.txt", "tsh| written to the stick"),
    ("echo TweakOS from USB ok", "tsh| TweakOS from USB ok"),
]

# The same stick booted again: what was written is there.
USBROOT2 = [
    ("cat /Users/me/note.txt", "tsh| written to the stick"),
    ("snap", "tsh|   1  stick"),
    ("echo TweakOS from USB again", "tsh| TweakOS from USB again"),
]

# Ventoy (simulated): the root is inside an image file, read and written in
# place on the "Ventoy stick" (normal mode), or a copy in memory (memdisk).
VENTOY = [
    ("vols", ["tweakfs  TWEAKOS", "rw  (root)"]),
    ("mkdir /Users/me", None),
    ("echo written through ventoy > /Users/me/note.txt", None),
    ("cat /Users/me/note.txt", "tsh| written through ventoy"),
    ("echo TweakOS Native from Ventoy ok", "tsh| TweakOS Native from Ventoy ok"),
]
VENTOYRAM = [
    ("echo hello from memory > /Users/x.txt", None),
    ("cat /Users/x.txt", "tsh| hello from memory"),
    ("echo TweakOS Native from Ventoy memdisk ok", "tsh| TweakOS Native from Ventoy memdisk ok"),
]

# 0.20.0: a KVM VPS (Contabo's kind): PC BIOS, the image on virtio-scsi, a
# virtio-net card.
# Sound (scripts/qemu-audio.sh, which then checks what was played and
# recorded): QEMU's HD Audio controller and codec.
AUDIO = [
    ("audio", ["tsh| audio: output Speakers (QEMU)", "tsh| audio: input Microphone (QEMU)", "tsh| audio: volume 70"]),
    ("audio codec", "tsh| path Speakers:"),
    ("audio volume 100", "tsh| audio: volume 100"),
    ("audio tone 1000 3", ["tsh| audio: 1000 Hz for 3 s", "tsh| audio: done, 0 frames late"]),
    ("audio record /Users/rec.wav 3", ["tsh| audio: recording 3 s", "tsh| audio: saved /Users/rec.wav: 144000 frames"]),
    # Two programs at once.
    ("audio tone 500 3 &", None),
    ("audio tone 3000 2", "tsh| audio: done, 0 frames late"),
    ("sleep 2", None),
    ("audio play /Users/rec.wav", "tsh| audio: done, 0 frames late"),
    ("audio mute", None),
    ("audio", "tsh| audio: volume 100, muted"),
    ("audio unmute", None),
    ("audio stop", "audio: service stopped"),
    # Started again by the first program that wants it, volume kept.
    ("audio", ["tsh| audio: output Speakers (QEMU)", "tsh| audio: volume 100"]),
]

WINAUDIO = [
    ("audio volume 100", "tsh| audio: volume 100"),
    ("tweakwin run /Users/sound.exe C:/Users/rec.wav", ["sound: plays on Speakers", "sound: records from Microphone", "sound: WASAPI", "sound: done"]),
]

VPS = [
    ("vols", ["tweakfs  TWEAKOS", "rw  (root)"]),
    ("echo written on the vps > /Users/vps.txt", None),
    ("cat /Users/vps.txt", "tsh| written on the vps"),
    ("net", ["tsh| net: VirtIO net mac 52:54:00:12:34:56", "tsh| net: link up", "tsh| net: DHCP address 10.0.2.15/24"]),
    ("net get 10.0.2.2:18080/tweakos.txt", ["tsh| net: HTTP/1.1 200 OK", "tsh| net| hello from the QEMU host"]),
    # A static address, saved (some VPSes have no DHCP), then DHCP again.
    ("net config --ip 10.0.2.15/24 --gw 10.0.2.2 --dns 10.0.2.3", "tsh| net: saved to /TweakOS/Config/net.conf"),
    ("net get 10.0.2.2:18080/tweakos.txt", ["tsh| net: static address 10.0.2.15/24 gateway 10.0.2.2 dns 10.0.2.3",
                                            "tsh| net| hello from the QEMU host"]),
    # --gw auto (Contabo shows no gateway): the address alone, the gateway
    # found by trying, then saved.
    ("net config --ip 10.0.2.15 --gw auto --dns 10.0.2.3", "tsh| net: saved to /TweakOS/Config/net.conf"),
    ("net get 10.0.2.2:18080/tweakos.txt", ["tsh| net: looking for the gateway",
                                            "tsh| net: gateway 10.0.2.2 answers; saved address 10.0.2.15/24 gateway 10.0.2.2",
                                            "tsh| net| hello from the QEMU host"]),
    ("net config", "tsh| net: static address 10.0.2.15/24 gateway 10.0.2.2"),
    # 0.20.1: another program's TCP connection through the network service's
    # sockets (tweak_rt::sock): HTTP by hand, a name lookup, a refusal.
    ('nc 10.0.2.2 18080 "GET /tweakos.txt HTTP/1.0\\r\\nHost: x\\r\\n\\r\\n"',
     ["tsh| nc: connected to 10.0.2.2:18080", "tsh| HTTP/1.1 200 OK", "tsh| hello from the QEMU host", "bytes received"]),
    ("nc 10.0.2.2 1", "tsh| nc: 10.0.2.2:1: connection refused"),
    # UDP: between two sockets here, then to the host's echo server and back.
    ("nc -ut", "tsh| nc: udp: 200 datagrams, 147100 bytes, all correct"),
    ("nc -u 10.0.2.2 18081 over-udp", "bytes from 10.0.2.2:18081: echo over-udp"),
    ("net config dhcp", "tsh| net: DHCP from now on"),
    # 0.20.0: the VNC console's mouse is a PS/2 mouse (with a wheel).
    ("mouse", "tsh| move the mouse and click"),
    ("!mouse_move 30 -12;mouse_button 1;mouse_button 0;mouse_move 5 5;mouse_button 2;mouse_button 0;mouse_move 0 0 -2", None),
    ("q", "tsh| mouse: moved +35,-7  wheel -1  clicks: left 1 right 1 middle 0"),
    # 0.20.2: Contabo's VMs have no USB tablet; their VNC pointer is
    # QEMU's vmmouse (the VMware backdoor next to the PS/2 mouse), switched
    # to absolute positions.
    ("dmesg vmmouse", "tsh| ps2: vmmouse: absolute pointer"),
    # 0.20.2: the VNC console's pointer is a USB tablet on a UHCI
    # controller: absolute positions, so the pointer is where the viewer's
    # cursor is.
    ("dmesg uhci", ["tsh| uhci: port 1 full-speed 0627:0001 tablet ep 1 mps 8",
                    "tsh| uhci: tablet x 0..32767 y 0..32767, 3 buttons, wheel yes",
                    "tsh| uhci: controllers=1 keyboards=0 mice=0 tablets=1"]),
    ("mouse", "tsh| move the mouse and click"),
    ('@' + ';;'.join([
        '{"execute": "input-send-event", "arguments": {"events": [{"type": "abs", "data": {"axis": "x", "value": 16384}}, {"type": "abs", "data": {"axis": "y", "value": 8192}}]}}',
        '{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"down": true, "button": "left"}}]}}',
        '{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"down": false, "button": "left"}}]}}',
        '{"execute": "input-send-event", "arguments": {"events": [{"type": "abs", "data": {"axis": "x", "value": 32767}}, {"type": "abs", "data": {"axis": "y", "value": 0}}]}}',
    ]), None),
    ("q", ["tsh| mouse: moved +0,+0  wheel +0  clicks: left 1 right 0 middle 0",
           "tsh| mouse: tablet at 32767,0 (of 32767)"]),
    ("dmesg pci", "tsh| pci: 00:01.2 8086:7020 class 0c.03.00"),
    ("echo TweakOS on a VPS ok", "tsh| TweakOS on a VPS ok"),
]

# (log line that means the boot is as far as it gets, commands)
SCRIPTS = {
    "session": ("tsh: ready", None),
    "reboot": ("tsh: ready", REBOOT),
    "broken": ("init: self-test FAILED", []),
    "recovered": ("tsh: ready", RECOVERED),
    # A PC that is not set up for TweakOS: the final report must be on screen.
    "laptop": ("Hold the power button to turn off.", []),
    "usbroot": ("tsh: ready", USBROOT),
    "usbroot2": ("tsh: ready", USBROOT2),
    "ventoy": ("tsh: ready", VENTOY),
    "ventoyram": ("tsh: ready", VENTOYRAM),
    "vps": ("tsh: ready", VPS),
    "audio": ("tsh: ready", AUDIO),
    "winaudio": ("tsh: ready", WINAUDIO),
}

KEYS = {
    " ": "spc", "\n": "ret", "-": "minus", "=": "equal", "/": "slash", "\\": "backslash",
    ".": "dot", ",": "comma", ";": "semicolon", "'": "apostrophe", "`": "grave_accent",
    "[": "bracket_left", "]": "bracket_right",
}
SHIFTED = {
    ":": "semicolon", "_": "minus", "+": "equal", "?": "slash", "|": "backslash", ">": "dot",
    "<": "comma", '"': "apostrophe", "~": "grave_accent", "!": "1", "@": "2", "#": "3",
    "$": "4", "%": "5", "^": "6", "&": "7", "*": "8", "(": "9", ")": "0", "{": "bracket_left",
    "}": "bracket_right",
}


def keyname(ch: str) -> str:
    if ch.isdigit() or ("a" <= ch <= "z"):
        return ch
    if "A" <= ch <= "Z":
        return "shift-" + ch.lower()
    if ch in KEYS:
        return KEYS[ch]
    if ch in SHIFTED:
        return "shift-" + SHIFTED[ch]
    raise SystemExit(f"no key for {ch!r}")


class Monitor:
    def __init__(self, path: str, deadline: float) -> None:
        while True:
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(path)
                break
            except OSError:
                if time.time() > deadline:
                    raise SystemExit("monitor socket never appeared")
                time.sleep(0.2)
        self.s.settimeout(5)
        self._drain()

    def _drain(self) -> str:
        out = b""
        try:
            while True:
                chunk = self.s.recv(65536)
                if not chunk:
                    break
                out += chunk
                if out.endswith(b"(qemu) "):
                    break
        except socket.timeout:
            pass
        return out.decode("utf-8", "replace")

    def cmd(self, line: str) -> str:
        self.s.sendall(line.encode() + b"\n")
        return self._drain()


class Qmp:
    """QEMU's JSON monitor (0.20.2), for what the text monitor cannot do:
    absolute pointer positions (a USB tablet, as a VNC console sends)."""

    def __init__(self, path: str, deadline: float) -> None:
        while True:
            try:
                self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                self.s.connect(path)
                break
            except OSError:
                if time.time() > deadline:
                    raise SystemExit("QMP socket never appeared")
                time.sleep(0.2)
        self.s.settimeout(5)
        self.f = self.s.makefile("rwb")
        self.f.readline()  # greeting
        self.cmd('{"execute": "qmp_capabilities"}')

    def cmd(self, line: str) -> str:
        self.f.write(line.encode() + b"\n")
        self.f.flush()
        while True:
            reply = self.f.readline().decode("utf-8", "replace")
            if not reply or '"return"' in reply or '"error"' in reply:
                if '"error"' in reply:
                    raise SystemExit(f"QMP error: {reply.strip()}")
                return reply


def log_text(path: str) -> str:
    try:
        with open(path, "rb") as f:
            return f.read().decode("utf-8", "replace")
    except OSError:
        return ""


def wait_for(path: str, needle: str, deadline: float, start: int = 0) -> int:
    while time.time() < deadline:
        text = log_text(path)
        i = text.find(needle, start)
        if i >= 0:
            return i + len(needle)
        time.sleep(0.2)
    return -1


def read_ppm(path: str):
    data = open(path, "rb").read()
    parts = data.split(maxsplit=4)
    if parts[0] != b"P6":
        raise SystemExit("screendump is not P6")
    w, h, maxv = int(parts[1]), int(parts[2]), int(parts[3])
    pix = parts[4]
    if maxv != 255 or len(pix) < w * h * 3:
        raise SystemExit("unexpected screendump format")
    return w, h, pix[: w * h * 3]


def write_png(path: str, w: int, h: int, rgb: bytes) -> None:
    raw = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(tag: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")
    open(path, "wb").write(png)


def main() -> int:
    mon_path, log_path, out_dir, timeout = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
    which = sys.argv[5] if len(sys.argv) > 5 else "session"
    ready, script = SCRIPTS[which]
    script = SCRIPT if script is None else script
    deadline = time.time() + timeout
    mon = Monitor(mon_path, deadline)
    pos = wait_for(log_path, ready, deadline)
    if pos < 0:
        print(f"drive: never saw {ready!r}", file=sys.stderr)
        mon.cmd("quit")
        return 1
    print(f"drive: {which} ready after {timeout - (deadline - time.time()):.1f}s")
    ok = True
    dns = os.environ.get("TWEAKOS_QEMU_DNS") == "1"
    qmp = None
    for command, expect in script:
        # "?dns ": only when qemu.sh's DNS responder is up.
        if command.startswith("?dns "):
            if not dns:
                print(f"drive: skipped (no DNS responder): {command[5:]}")
                continue
            command = command[5:]
        if command.startswith("@"):
            # "@": QMP commands, ";;" between them (TWEAKOS_QMP: its socket).
            if qmp is None:
                qmp = Qmp(os.environ["TWEAKOS_QMP"], deadline)
            for c in command[1:].split(";;"):
                qmp.cmd(c)
                time.sleep(0.15)
        elif command.startswith("!"):
            for c in command[1:].split(";"):
                mon.cmd(c)
                time.sleep(0.15)
        else:
            for ch in command + "\n":
                mon.cmd("sendkey " + keyname(ch))
                time.sleep(0.03)
        if expect is None:
            time.sleep(0.5)
            continue
        step_deadline = min(deadline, time.time() + 30)
        for want in [expect] if isinstance(expect, str) else expect:
            end = wait_for(log_path, want, step_deadline, pos)
            if end < 0:
                print(f"drive: '{command}' did not produce '{want}'", file=sys.stderr)
                ok = False
                break
            pos = end
        if not ok:
            break
        print(f"drive: ok  {command!r}")
    time.sleep(0.5)
    if which not in ("session", "laptop", "usbroot"):
        mon.cmd("quit")
        return 0 if ok else 1
    shot = "screen" if which == "session" else which
    ppm = f"{out_dir}/{shot}.ppm"
    mon.cmd(f"screendump {ppm}")
    time.sleep(1)
    try:
        w, h, pix = read_ppm(ppm)
        write_png(f"{out_dir}/{shot}.png", w, h, pix)
        # The session console draws 0xE6E1D6 on 0x14161A; the kernel's own
        # console (no session: the laptop boot) 0xE6C36A on black.
        fgc, bgc = (b"\xe6\xc3\x6a", b"\x00\x00\x00") if which == "laptop" else (b"\xe6\xe1\xd6", b"\x14\x16\x1a")
        fg = sum(1 for i in range(0, len(pix), 3) if pix[i:i + 3] == fgc)
        bgs = (bgc, b"\x10\x11\x0e") if which == "laptop" else (bgc,)  # kernel console: black, or its own after a redraw
        bg = sum(1 for i in range(0, len(pix), 3 * 7) if pix[i:i + 3] in bgs) * 7
        print(f"drive: screenshot {w}x{h}: {fg} text pixels, ~{bg} background pixels")
        if fg < 2000 or bg < (w * h) // 2:
            print("drive: the screen does not show the console", file=sys.stderr)
            ok = False
    except (OSError, SystemExit) as e:
        print(f"drive: screenshot failed: {e}", file=sys.stderr)
        ok = False
    mon.cmd("quit")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
