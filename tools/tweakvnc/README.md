# TweakVNC

A small VNC viewer for Windows that types your clipboard into the remote
screen. Consoles like Contabo's VNC (and QEMU, and TweakOS) have no
clipboard sharing, so ordinary paste does nothing; TweakVNC presses the
keys for you.

- **Ctrl+Shift+V**, or **Tweak > Paste as typing**: types the clipboard
  (US keyboard layout; a newline presses Enter). The title bar shows
  progress.
- **Tweak > Typing slower** if letters get lost; **faster** to speed up.
- **Ctrl+Shift+T**, or **Tweak > Open Terminal**: opens a Terminal on
  TweakOS (sends Ctrl+Alt+T, which Windows or the viewer might otherwise
  keep), no mouse needed.
- **Tweak > Send Ctrl+Alt+Del**.
- Keyboard and mouse are forwarded; with QEMU servers keys go as raw
  scancodes (QEMU extended key events), so the layout on the remote side
  is what counts.
- Remembers the last server, password and typing speed in
  `%APPDATA%\TweakVNC\config.txt` (the password is stored in plain text).

Run `TweakVNC.exe` and enter the server (`IP:port`) and VNC password, or
pass the server on the command line: `TweakVNC.exe 203.0.113.10:5900`.

Encodings: ZRLE, CopyRect, Raw, DesktopSize. Security: None and VNC
password.

## Build

    rustup target add x86_64-pc-windows-gnu   # plus mingw-w64
    cargo build --release --target x86_64-pc-windows-gnu

Testing on Linux: `cargo build --release --features x11` builds the same
window for X11; `tweakvnc --headless HOST:PORT [--type TEXT] [--shot
FILE.ppm]` connects without a window (password from `TWEAKVNC_PASSWORD`).
