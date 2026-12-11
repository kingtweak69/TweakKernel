//! tsh: the first native TweakOS session shell.
//!
//! A framebuffer text console with keyboard line editing and a small
//! command language: browse volumes, read files, and run native programs
//! (their stdout/stderr arrive through a pipe) or Windows executables. Every
//! console line is mirrored to the kernel debug log as `tsh| ...` so the
//! session can be checked headlessly.
//!
//! This is the bring-up console. TweakShell's portable crates (terminal
//! core, UI, renderer) are the intended native terminal once its TweakKernel
//! backend lands; tsh then becomes a command interpreter behind it.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;
use tweak_rt::display::Framebuffer;
use tweak_rt::handle::wait_any;
use tweak_rt::input::{Key, Keyboard, Mouse, translate};
use tweak_rt::process::{Child, Command, IMAGE_IMPORTS, IMAGE_TLS, Image};
use tweak_rt::sys::{KeyEvent, PointerEvent};
use tweak_rt::{fs, log, pipe};

mod font {
    include!(concat!(env!("OUT_DIR"), "/font.rs"));
}

/// `N:/TweakOS/System/` on the root volume the kernel booted from.
fn system_dir() -> String {
    alloc::format!("{}:/TweakOS/System/", fs::root_volume())
}

fn root_env() -> String {
    alloc::format!("TWEAKOS_ROOT={}", fs::root_volume())
}
const CELL_W: u32 = 8;
const CELL_H: u32 = 16;
const FG: u32 = 0xE6E1D6;
const BG: u32 = 0x14161A;
const ACCENT: u32 = 0xE6C36A;
const ERR: u32 = 0xE57373;

struct Console {
    fb: Option<Framebuffer>,
    cols: u32,
    rows: u32,
    /// Cell size in pixels: CELL_W x CELL_H times `scale` (2 on very wide
    /// screens, so the text stays readable).
    cw: u32,
    chh: u32,
    scale: u32,
    /// What is on screen, cell by cell (character, colour): scrolling
    /// redraws from here and never reads the framebuffer, which is very
    /// slow on real hardware.
    cells: Vec<(u8, u32)>,
    cx: u32,
    cy: u32,
    fg: u32,
    bg: u32,
    mirror: String,
    /// While set, output goes here instead of the screen (`>` and `>>`).
    capture: Option<String>,
    /// `--stdio`: the stdout pipe handle (text with ANSI sequences, for a
    /// terminal such as TweakShell) instead of the framebuffer; 0 = none.
    out: i64,
    obuf: Vec<u8>,
}

impl Console {
    fn new(fb: Option<Framebuffer>, out: i64) -> Console {
        let scale = match &fb {
            Some(f) if f.width >= 2400 => 2,
            _ => 1,
        };
        let (cw, chh) = (CELL_W * scale, CELL_H * scale);
        let (cols, rows) = fb
            .as_ref()
            .map(|f| (f.width / cw, f.height / chh))
            .unwrap_or((80, 25));
        let mut c = Console {
            fb,
            cols,
            rows,
            cw,
            chh,
            scale,
            cells: vec![(b' ', FG); (cols * rows) as usize],
            cx: 0,
            cy: 0,
            fg: FG,
            bg: BG,
            mirror: String::new(),
            capture: None,
            out,
            obuf: Vec::new(),
        };
        c.clear();
        c
    }

    /// Sends buffered terminal output (`--stdio`).
    fn flush(&mut self) {
        if self.out != 0 && !self.obuf.is_empty() {
            let _ = pipe::write_all_raw(self.out, &self.obuf);
            self.obuf.clear();
        }
    }

    fn emit(&mut self, bytes: &[u8]) {
        self.obuf.extend_from_slice(bytes);
        if self.obuf.len() >= 1024 {
            self.flush();
        }
    }

    fn clear(&mut self) {
        if self.out != 0 {
            self.emit(b"\x1b[2J\x1b[H");
        }
        if let Some(fb) = &self.fb {
            fb.fill(0, 0, fb.width, fb.height, fb.color(BG));
        }
        for c in self.cells.iter_mut() {
            *c = (b' ', FG);
        }
        self.cx = 0;
        self.cy = 0;
    }

    fn set_cell(&mut self, col: u32, row: u32, ch: u8, fg: u32) {
        if col < self.cols && row < self.rows {
            self.cells[(row * self.cols + col) as usize] = (ch, fg);
        }
        self.glyph(col, row, ch, fg, self.bg);
    }

    fn glyph(&self, col: u32, row: u32, ch: u8, fg: u32, bg: u32) {
        let Some(fb) = &self.fb else { return };
        let g = &font::FONT[(ch & 0x7F) as usize];
        let (fg, bg) = (fb.color(fg), fb.color(bg));
        let s = self.scale;
        let x0 = col * self.cw;
        let y0 = row * self.chh;
        for (gy, bits) in g.iter().enumerate() {
            for dy in 0..2 * s {
                let y = y0 + gy as u32 * 2 * s + dy;
                for gx in 0..8 * s {
                    fb.put(
                        x0 + gx,
                        y,
                        if bits & (1 << (gx / s)) != 0 { fg } else { bg },
                    );
                }
            }
        }
    }

    fn newline(&mut self) {
        let line = core::mem::take(&mut self.mirror);
        /* the debug log mirrors the session; a terminal-hosted tsh is tagged
         * apart from the console one */
        if self.out != 0 {
            log!("tsh-stdio| {}", line);
        } else {
            log!("tsh| {}", line);
        }
        if self.out != 0 {
            self.emit(b"\r\n");
            return;
        }
        self.cx = 0;
        self.cy += 1;
        if self.cy >= self.rows {
            /* Up by half a screen, redrawn from `cells`: one redraw per
             * rows/2 lines, and no reads from video memory. */
            let keep = self.rows / 2;
            let drop = (self.rows - keep) as usize;
            let cols = self.cols as usize;
            self.cells.copy_within(drop * cols.., 0);
            let n = self.cells.len();
            for c in self.cells[keep as usize * cols..n].iter_mut() {
                *c = (b' ', FG);
            }
            for row in 0..self.rows {
                for col in 0..self.cols {
                    let (ch, fg) = self.cells[(row * self.cols + col) as usize];
                    self.glyph(col, row, ch, fg, self.bg);
                }
            }
            self.cy = keep;
        }
    }

    fn put(&mut self, ch: char) {
        if let Some(c) = &mut self.capture {
            c.push(ch);
            return;
        }
        match ch {
            '\n' => self.newline(),
            '\r' => self.cx = 0,
            '\t' => {
                for _ in 0..(4 - self.cx % 4) {
                    self.put(' ');
                }
            }
            c if self.out != 0 => {
                let mut tmp = [0u8; 4];
                self.emit(c.encode_utf8(&mut tmp).as_bytes());
                self.mirror.push(c);
            }
            c => {
                let b = if (' '..='~').contains(&c) {
                    c as u8
                } else {
                    b'?'
                };
                self.set_cell(self.cx, self.cy, b, self.fg);
                self.mirror.push(b as char);
                self.cx += 1;
                if self.cx >= self.cols {
                    self.newline();
                }
            }
        }
    }

    fn write(&mut self, s: &str) {
        for c in s.chars() {
            self.put(c);
        }
    }

    fn line(&mut self, s: &str) {
        self.write(s);
        self.put('\n');
    }

    fn colored(&mut self, color: u32, s: &str) {
        if self.out != 0 && self.capture.is_none() {
            let sgr = alloc::format!(
                "\x1b[38;2;{};{};{}m",
                color >> 16,
                (color >> 8) & 0xFF,
                color & 0xFF
            );
            self.emit(sgr.as_bytes());
            self.write(s);
            self.emit(b"\x1b[39m");
            return;
        }
        let old = self.fg;
        self.fg = color;
        self.write(s);
        self.fg = old;
    }

    fn backspace(&mut self) {
        if self.out != 0 {
            if self.mirror.pop().is_some() {
                self.emit(b"\x08 \x08");
            }
            return;
        }
        if self.cx > 0 {
            self.cx -= 1;
            self.set_cell(self.cx, self.cy, b' ', self.fg);
            self.mirror.pop();
        }
    }

    /// The bottom row, until the first key: what the input drivers have
    /// seen, refreshed every second.
    fn input_status(&self) {
        let Some(i) = tweak_rt::input::info() else {
            return;
        };
        let text = alloc::format!(
            "keyboard check: ps2 {} irq1 {} bytes {} | usb keyboards {} mice {} | keys {}   (press a key)",
            if i.ps2_present != 0 { "yes" } else { "no" },
            i.ps2_irqs,
            i.ps2_bytes,
            i.usb_keyboards,
            i.usb_mice,
            i.keys
        );
        let row = self.rows.saturating_sub(1);
        for (col, b) in text.bytes().enumerate().take(self.cols as usize) {
            self.glyph(col as u32, row, b, ACCENT, self.bg);
        }
    }

    fn clear_status(&self) {
        let row = self.rows.saturating_sub(1);
        if row == self.cy {
            return;
        }
        for col in 0..self.cols {
            let (ch, fg) = self.cells[(row * self.cols + col) as usize];
            self.glyph(col, row, ch, fg, self.bg);
        }
    }

    fn cursor(&self, on: bool) {
        if self.out != 0 {
            return; /* the terminal draws its own cursor */
        }
        self.glyph(
            self.cx,
            self.cy,
            if on { b'_' } else { b' ' },
            ACCENT,
            self.bg,
        );
    }
}

impl core::fmt::Write for Console {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        self.write(s);
        Ok(())
    }
}

macro_rules! out {
    ($c:expr, $($a:tt)*) => {{ let _ = core::fmt::Write::write_fmt($c, format_args!($($a)*)); }};
}

/// Resolves `p` against the current directory into "N:/a/b".
fn resolve(cwd: &str, p: &str) -> String {
    let (vol, rest, absolute) = if let Some((v, r)) = p.split_once(':') {
        (v.to_string(), r, true)
    } else {
        let (v, _) = cwd.split_once(':').unwrap_or(("0", "/"));
        (v.to_string(), p, p.starts_with(['/', '\\']))
    };
    let mut parts: Vec<&str> = Vec::new();
    if !absolute {
        let (_, base) = cwd.split_once(':').unwrap_or(("0", "/"));
        parts.extend(base.split(['/', '\\']).filter(|s| !s.is_empty()));
    }
    for seg in rest.split(['/', '\\']) {
        match seg {
            "" | "." => {}
            ".." => {
                parts.pop();
            }
            s => parts.push(s),
        }
    }
    let mut out = vol;
    out.push_str(":/");
    out.push_str(&parts.join("/"));
    out
}

/// Splits a command line into words; "double quotes" group spaces.
fn split_words(line: &str) -> Vec<String> {
    let mut out = Vec::new();
    let mut cur = String::new();
    let mut quoted = false;
    let mut any = false;
    for c in line.chars() {
        match c {
            '"' => {
                quoted = !quoted;
                any = true;
            }
            c if c.is_whitespace() && !quoted => {
                if any {
                    out.push(core::mem::take(&mut cur));
                    any = false;
                }
            }
            c => {
                cur.push(c);
                any = true;
            }
        }
    }
    if any {
        out.push(cur);
    }
    out
}

struct Shell {
    con: Console,
    kbd: Option<Keyboard>,
    cwd: String,
    /// `--stdio`: the stdin pipe handle (bytes typed in the terminal); 0 = none.
    stdin: i64,
    /// Input read while a program ran, not yet consumed.
    pending: Vec<u8>,
    /// The stdin pipe reached its end: never wait on it again (a closed
    /// pipe is always "ready", and waiting on it spun the CPU while a
    /// program ran).
    stdin_eof: bool,
    /// Programs started with a final "&", kept until the shell ends.
    background: Vec<Child>,
    /// Key events read but not yet consumed: typed ahead of the current
    /// line's Enter, or while a program ran. They start the next line.
    pending_keys: Vec<KeyEvent>,
    /// A key has arrived; until then a status line shows what the input
    /// drivers see (real machines whose keyboard does nothing).
    seen_key: bool,
}

impl Shell {
    fn prompt(&mut self) {
        let p = alloc::format!("{}> ", self.cwd);
        self.con.colored(ACCENT, &p);
    }

    fn error(&mut self, what: &str, e: tweak_rt::Error) {
        if self.con.capture.is_some() {
            let what = String::from(what);
            return self.on_screen(|sh| sh.error(&what, e));
        }
        let msg = alloc::format!("{}: {}", what, e);
        self.con.colored(ERR, &msg);
        self.con.put('\n');
    }

    /// Ctrl+C from the keyboard (or a 0x03 byte on stdin) while a program runs.
    fn interrupted(&mut self) -> bool {
        if self.stdin != 0 {
            let mut buf = [0u8; 256];
            let mut hit = false;
            while let Ok(Some(n)) = pipe::try_read_raw(self.stdin, &mut buf) {
                if n == 0 {
                    self.stdin_eof = true;
                    break;
                }
                for &b in &buf[..n] {
                    if b == 3 {
                        hit = true;
                    } else {
                        self.pending.push(b);
                    }
                }
            }
            return hit;
        }
        let Some(k) = &self.kbd else { return false };
        let mut ev = [KeyEvent::default(); 16];
        let mut hit = false;
        loop {
            let n = k.poll(&mut ev).unwrap_or(0);
            if n == 0 {
                break;
            }
            for e in &ev[..n] {
                if translate(e) == Some(Key::Char('\u{3}')) {
                    hit = true;
                } else {
                    self.pending_keys.push(*e); /* typed ahead: the next line gets it */
                }
            }
        }
        hit
    }

    /// Status and errors go to the screen even while output is redirected.
    fn on_screen(&mut self, f: impl FnOnce(&mut Shell)) {
        let cap = self.con.capture.take();
        f(self);
        self.con.capture = cap;
    }

    fn finish(&mut self, child: &Child) {
        let status = child.wait();
        self.on_screen(|sh| match status {
            Ok(s) if s.reason == 1 => out!(&mut sh.con, "[exit {}]\n", s.code),
            Ok(s) if s.reason == 2 => out!(&mut sh.con, "[crashed: vector {}]\n", s.detail),
            Ok(s) => out!(&mut sh.con, "[killed {}]\n", s.code),
            Err(e) => sh.error("wait", e),
        });
    }

    fn run_native(&mut self, path: &str, args: &[&str]) {
        // A last word "&": start it and go on without waiting (its output
        // is dropped). The remote link starts a program this way and looks
        // at the screen while it runs.
        let background = args.last() == Some(&"&");
        let args = if background { &args[..args.len() - 1] } else { args };
        let renv = root_env();
        let home = alloc::format!("HOME={}:/Users", fs::root_volume());
        let (rd, wr) = match pipe::pipe() {
            Ok(p) => p,
            Err(e) => return self.error("pipe", e),
        };
        // 0.20.2: an interactive program (claude) reads the terminal itself:
        // it gets the input as its stdin, and this shell stops reading it
        // (Ctrl+C included) until the program ends.
        let interactive = self.stdin != 0 && path.rsplit('/').next() == Some("claude");
        let mut cmd = Command::new(path);
        cmd.args(args).env("TWEAKOS=native").env(&renv).env(&home);
        // The terminal's size (an SSH session's sshd passes it on).
        let size: Vec<String> = ["TWEAKWIN_COLUMNS", "TWEAKWIN_LINES"]
            .iter()
            .filter_map(|k| tweak_rt::start::var(k).map(|v| alloc::format!("{}={}", k, v)))
            .collect();
        for kv in &size {
            cmd.env(kv);
        }
        if background {
            drop(wr);
            drop(rd);
            match cmd.spawn() {
                Ok(c) => {
                    self.con.line(&alloc::format!("[started in the background: handle {}]", c.handle()));
                    self.background.push(c);
                }
                Err(e) => self.error(path, e),
            }
            return;
        }
        cmd.handle(1, wr.0.raw()).handle(2, wr.0.raw());
        if interactive {
            cmd.handle(0, self.stdin);
        }
        let child = cmd.spawn();
        drop(wr);
        let child = match child {
            Ok(c) => c,
            Err(e) => return self.error(path, e),
        };
        let kh = if interactive {
            0
        } else if self.stdin != 0 {
            self.stdin
        } else {
            self.kbd.as_ref().map(|k| k.handle()).unwrap_or(0)
        };
        let mut buf = [0u8; 1024];
        let mut last_cr = false;
        // The debug log still mirrors the program's output line by line.
        let mut logline: Vec<u8> = Vec::new();
        loop {
            let kh = if kh == self.stdin && self.stdin_eof { 0 } else { kh };
            let hs = [rd.0.raw(), kh];
            let n = if kh != 0 { 2 } else { 1 };
            match wait_any(&hs[..n], None) {
                Ok(Some(1)) => {
                    if self.interrupted() {
                        let _ = child.kill(130);
                        self.con.line("^C");
                    }
                    continue;
                }
                Ok(_) => {}
                Err(e) => return self.error("wait", e),
            }
            match pipe::try_read_raw(rd.0.raw(), &mut buf) {
                Ok(Some(0)) => break,
                Ok(Some(n)) if self.con.out != 0 => {
                    /* A terminal over SSH: the bytes as the program wrote
                     * them (carriage returns, tabs, escape sequences, UTF-8
                     * split across reads). Only a bare LF becomes CR LF, as
                     * a Windows console moves to the line's start on LF.
                     * Claude Code's redraws need the CRs. */
                    for &b in &buf[..n] {
                        if b == b'\n' && !last_cr {
                            self.con.emit(b"\r\n");
                        } else {
                            self.con.emit(&[b]);
                        }
                        last_cr = b == b'\r';
                        self.con.cx = if b == b'\n' || b == b'\r' { 0 } else { 1 };
                        if b == b'\n' {
                            log!("tsh-stdio| {}", String::from_utf8_lossy(&logline));
                            logline.clear();
                        } else if b >= 0x20 && logline.len() < 512 {
                            logline.push(b);
                        }
                    }
                    self.con.flush();
                }
                Ok(Some(n)) => {
                    let text = String::from_utf8_lossy(&buf[..n]).into_owned();
                    self.con.write(&text);
                    self.con.flush();
                }
                Ok(None) => {}
                Err(e) => return self.error("read", e),
            }
        }
        if !logline.is_empty() {
            log!("tsh-stdio| {}", String::from_utf8_lossy(&logline));
        }
        if self.con.cx != 0 {
            self.con.put('\n');
        }
        self.finish(&child);
    }

    fn run_exe(&mut self, path: &str) {
        let img = match Image::load(path) {
            Ok(i) => i,
            Err(e) => return self.error(path, e),
        };
        let needs_loader = img.info.flags & (IMAGE_IMPORTS | IMAGE_TLS) != 0;
        let loader = if needs_loader {
            match Image::load(&alloc::format!("{}tkldr.dll", system_dir())) {
                Ok(l) => Some(l),
                Err(e) => return self.error("loader", e),
            }
        } else {
            None
        };
        let name = path.rsplit('/').next().unwrap_or("app.exe");
        out!(
            &mut self.con,
            "starting {} (Windows x64{}; output goes to the debug log)\n",
            name,
            if needs_loader { ", via tkldr.dll" } else { "" }
        );
        match img.run(name, loader.as_ref()) {
            Ok(child) => self.finish(&child),
            Err(e) => self.error(name, e),
        }
    }

    fn run(&mut self, target: &str, args: &[&str]) {
        // A bare name is looked up in the current directory, then in the
        // system directory; anything with a separator is a path.
        let path = if target.contains('/') || target.contains(':') {
            resolve(&self.cwd, target)
        } else {
            let here = resolve(&self.cwd, target);
            if fs::File::open(&here).is_ok() {
                here
            } else {
                alloc::format!("{}{}", system_dir(), target)
            }
        };
        if path.to_ascii_lowercase().ends_with(".exe") {
            self.run_exe(&path);
        } else {
            self.run_native(&path, args);
        }
    }

    fn ls(&mut self, arg: Option<&str>) {
        let dir = resolve(&self.cwd, arg.unwrap_or("."));
        match fs::read_dir(&dir) {
            Ok(entries) => {
                for e in entries.iter().filter(|e| e.name != "." && e.name != "..") {
                    if e.is_dir {
                        self.con.colored(ACCENT, &e.name);
                        self.con.line("/");
                    } else {
                        out!(&mut self.con, "{:<40} {:>10}\n", e.name, e.size);
                    }
                }
            }
            Err(e) => self.error(&dir, e),
        }
    }

    fn cat(&mut self, arg: &str) {
        let path = resolve(&self.cwd, arg);
        match fs::File::open(&path).and_then(|f| f.read_all()) {
            Ok(bytes) => {
                let text = String::from_utf8_lossy(&bytes).into_owned();
                self.con.write(&text);
                if !text.ends_with('\n') {
                    self.con.put('\n');
                }
            }
            Err(e) => self.error(&path, e),
        }
    }

    fn cd(&mut self, arg: Option<&str>) {
        let dir = resolve(&self.cwd, arg.unwrap_or("/"));
        match fs::read_dir(&dir) {
            Ok(_) => self.cwd = dir,
            Err(e) => self.error(&dir, e),
        }
    }

    fn help(&mut self) {
        self.con.line("commands:");
        self.con
            .line("  ls [dir]        list a directory          cd [dir]   change directory");
        self.con
            .line("  cat <file>      print a file              pwd        current directory");
        self.con
            .line("  vols            mounted volumes           echo ...   print text");
        self.con
            .line("  run <prog> ...  run a native program or a Windows .exe");
        self.con
            .line("  <prog> ...      run <prog> from here, else from the system directory");
        self.con.line(
            "  mkdir <dir>     make a directory          rm <path>  remove a file or empty dir",
        );
        self.con.line(
            "  mv <a> <b>      rename (same volume)      cp <a> <b> copy a file (any volumes)",
        );
        self.con
            .line("  sum <file>      CRC-32 of a file          stat <p>   size, type, time");
        self.con
            .line("  cmd > file      write output to a file    cmd >> f   append to a file");
        self.con
            .line("  snap [N:] [list | create <n> | delete <n> | rollback <n> [--boot] | cancel]");
        self.con
            .line("                  snapshots of the root (or volume N) and rolling back");
        self.con
            .line("  snap trial <n> [boots] | trial off | confirm   boot trial with fallback <n>");
        self.con
            .line("  mouse           show mouse motion and clicks until a key is pressed");
        self.con
            .line("  log [word]      the kernel log (lines with <word>; e.g. log gpu)");
        self.con
            .line("  sleep <s>       wait up to 60 seconds (keys typed meanwhile are kept)");
        self.con
            .line("  clock [zone <Area/City> | rtc local|utc | zones]   time zone, hardware clock");
        self.con.line(
            "  kernel update <file>   the next boot's kernel (no reinstall)   reboot   restart",
        );
        self.con
            .line("  say <message>   talk to Claude over the remote link; inbox   later answers");
        self.con
            .line("  chat            a conversation with Claude (each line is sent; exit leaves)");
        self.con.line("  uptime  date  clear  help  exit");
        self.con
            .line("paths: N:/dir/file (volume N), /dir (this volume), dir (relative)");
    }

    fn kernel_log(&mut self, word: Option<&str>) {
        let mut buf = vec![0u8; 64 * 1024];
        let Some(n) = tweak_rt::time::kernel_log(&mut buf) else {
            self.con
                .line("log: this kernel has no log to read (TweakKernel 0.17.0 or later)");
            return;
        };
        let text = String::from_utf8_lossy(&buf[..n]).into_owned();
        // The ring may start in the middle of a line: drop that part.
        let lines: Vec<&str> = text
            .lines()
            .skip(if n == buf.len() { 1 } else { 0 })
            .collect();
        match word {
            Some(w) => {
                for l in lines.iter().filter(|l| l.contains(w)) {
                    self.con.line(l);
                }
            }
            None => {
                for l in &lines[lines.len().saturating_sub(60)..] {
                    self.con.line(l);
                }
            }
        }
    }

    /// `clock`: the time zone and whether the hardware clock holds local
    /// time (as Windows keeps it). Changes apply at once and at every boot.
    fn clock(&mut self, args: &[&str]) {
        use tweak_rt::tz;
        let old = tweak_rt::time::clock_config();
        let mut new = old.clone();
        match args {
            [] => {}
            ["zones"] => {
                for (name, std, _) in tz::ZONES {
                    out!(&mut self.con, "  {:<20} UTC{:+}\n", name, std / 3600);
                }
                return;
            }
            ["zone", z] => match tz::canonical(z) {
                Some(c) => new.zone = Some(c.into()),
                None => {
                    out!(
                        &mut self.con,
                        "clock: unknown zone {} (clock zones lists them)\n",
                        z
                    );
                    return;
                }
            },
            ["rtc", "local"] => new.rtc_local = true,
            ["rtc", "utc"] => new.rtc_local = false,
            _ => {
                self.con
                    .line("usage: clock [zone <Area/City> | rtc local|utc | zones]");
                return;
            }
        }
        if new != old {
            if let Err(e) =
                fs::File::create(tz::CONFIG).and_then(|mut f| f.write_at(new.text().as_bytes(), 0))
            {
                out!(&mut self.con, "clock: {}: {}\n", tz::CONFIG, e.as_str());
                return;
            }
            // What the hardware clock read, then UTC from it the new way.
            if let Some(ns) = tweak_rt::time::wall_ns() {
                let w = (ns / 1_000_000_000) as i64;
                let reading = if old.rtc_local {
                    old.zone
                        .as_deref()
                        .and_then(|z| tz::offset(z, w))
                        .map(|o| w + o)
                        .unwrap_or(w)
                } else {
                    w
                };
                let delta = reading + new.rtc_correction(reading) - w;
                if delta != 0
                    && let Err(e) = tweak_rt::time::adjust(delta)
                {
                    out!(
                        &mut self.con,
                        "clock: could not move the clock: {}\n",
                        e.as_str()
                    );
                }
            }
        }
        match (tweak_rt::time::local_now(), tweak_rt::time::wall_ns()) {
            (Some(((y, mo, d, h, mi, sec), zone)), Some(ns)) => {
                let (_, _, _, uh, um, _) = tweak_rt::time::utc(ns / 1_000_000_000);
                out!(
                    &mut self.con,
                    "{:04}-{:02}-{:02} {:02}:{:02}:{:02} {}  (UTC {:02}:{:02})\n",
                    y,
                    mo,
                    d,
                    h,
                    mi,
                    sec,
                    zone,
                    uh,
                    um
                );
            }
            _ => self.con.line("clock: no clock was readable at boot"),
        }
        out!(
            &mut self.con,
            "hardware clock: {}\n",
            if new.rtc_local {
                "local time (as Windows keeps it)"
            } else {
                "UTC"
            }
        );
    }

    fn snap(&mut self, args: &[&str]) {
        let mut args = args;
        let mut vol = fs::root_volume();
        if let Some(v) = args
            .first()
            .and_then(|a| a.strip_suffix(':'))
            .and_then(|n| n.parse().ok())
        {
            vol = v;
            args = &args[1..];
        }
        let name = args.get(1).copied();
        let r = match (args.first().copied().unwrap_or("list"), name) {
            ("list" | "ls", _) => fs::snapshots(vol).map(|list| {
                if list.is_empty() {
                    self.con.line("no snapshots");
                }
                for s in list {
                    out!(
                        &mut self.con,
                        "{:>3}  {:<20} {}  {} KiB{}\n",
                        s.id,
                        s.name,
                        fmt_time(s.time),
                        s.blocks * 4,
                        if s.scheduled {
                            "  (rollback at next boot)"
                        } else {
                            ""
                        }
                    );
                    if let Some(left) = s.trial {
                        out!(
                            &mut self.con,
                            "     trial fallback: {} more unconfirmed boot{} allowed\n",
                            left,
                            if left == 1 { "" } else { "s" }
                        );
                    }
                }
            }),
            ("create" | "take", Some(n)) => fs::create_snapshot(vol, n)
                .map(|id| out!(&mut self.con, "snapshot {} taken (id {})\n", n, id)),
            ("delete" | "rm", Some(n)) => fs::find_snapshot(vol, n)
                .and_then(|s| fs::delete_snapshot(vol, s.id))
                .map(|_| out!(&mut self.con, "snapshot {} deleted\n", n)),
            ("rollback", Some(n)) if args.get(2) == Some(&"--boot") => fs::find_snapshot(vol, n)
                .and_then(|s| fs::rollback_at_boot(vol, Some(s.id)))
                .map(|_| out!(&mut self.con, "{} will be restored at the next boot\n", n)),
            ("rollback", Some(n)) => fs::find_snapshot(vol, n)
                .and_then(|s| fs::rollback(vol, s.id))
                .map(|_| out!(&mut self.con, "rolled back to {}\n", n)),
            ("cancel", _) => {
                fs::rollback_at_boot(vol, None).map(|_| self.con.line("no rollback scheduled"))
            }
            ("trial", Some("off")) => fs::trial(vol, None, 0).map(|_| self.con.line("no trial")),
            ("trial", Some(n)) => {
                let boots = args.get(2).and_then(|b| b.parse().ok()).unwrap_or(1);
                fs::find_snapshot(vol, n)
                    .and_then(|s| fs::trial(vol, Some(s.id), boots))
                    .map(|_| {
                        out!(
                            &mut self.con,
                            "trial armed: unless a boot is confirmed within {} boot{}, the next one restores {}\n",
                            boots,
                            if boots == 1 { "" } else { "s" },
                            n
                        )
                    })
            }
            ("confirm", _) => fs::confirm_boot(vol).map(|ended| {
                self.con.line(if ended {
                    "boot confirmed"
                } else {
                    "no trial to confirm"
                })
            }),
            _ => {
                self.con.line(
                    "usage: snap [N:] [list | create <n> | delete <n> | rollback <n> [--boot] | cancel | trial <n> [boots] | trial off | confirm]",
                );
                Ok(())
            }
        };
        if let Err(e) = r {
            self.error(name.unwrap_or("snap"), e);
        }
    }

    /// Totals mouse motion, wheel and clicks until a key is pressed (or 20 s).
    fn mouse(&mut self) {
        let m = match Mouse::open() {
            Ok(m) => m,
            Err(e) => return self.error("mouse", e),
        };
        let Some(kh) = self.kbd.as_ref().map(|k| k.handle()) else {
            return self.con.line("mouse: no keyboard to end it with");
        };
        self.con
            .line("move the mouse and click; press a key to finish (20 s at most)");
        let (mut x, mut y, mut wheel) = (0i64, 0i64, 0i64);
        // 0.20.2: a tablet's events are positions, not motion.
        let mut at: Option<(i32, i32)> = None;
        let mut clicks = [0u32; 3];
        let mut held = 0u8;
        let end = tweak_rt::time::ticks() + 20 * tweak_rt::time::HZ;
        let mut ev = [PointerEvent::default(); 32];
        let mut kev = [KeyEvent::default(); 16];
        loop {
            let now = tweak_rt::time::ticks();
            if now >= end || !matches!(wait_any(&[m.handle(), kh], Some(end - now)), Ok(Some(_))) {
                break;
            }
            let n = m.poll(&mut ev).unwrap_or(0);
            for e in &ev[..n] {
                if e.flags & tweak_rt::sys::POINTER_ABSOLUTE != 0 {
                    at = Some((e.dx, e.dy));
                } else {
                    x += e.dx as i64;
                    y += e.dy as i64;
                }
                wheel += e.wheel as i64;
                let down = e.buttons & !held;
                for (b, c) in clicks.iter_mut().enumerate() {
                    if down & (1 << b) != 0 {
                        *c += 1;
                    }
                }
                held = e.buttons;
            }
            let k = self
                .kbd
                .as_ref()
                .map_or(0, |k| k.poll(&mut kev).unwrap_or(0));
            if kev[..k].iter().any(|e| translate(e).is_some()) {
                break;
            }
        }
        out!(
            &mut self.con,
            "mouse: moved {:+},{:+}  wheel {:+}  clicks: left {} right {} middle {}\n",
            x,
            y,
            wheel,
            clicks[0],
            clicks[1],
            clicks[2]
        );
        if let Some((ax, ay)) = at {
            out!(&mut self.con, "mouse: tablet at {},{} (of 32767)\n", ax, ay);
        }
    }

    fn exec(&mut self, line: &str) -> bool {
        // `say` takes the rest of the line as typed (quotes, apostrophes).
        let trimmed = line.trim_start();
        if trimmed == "say" || trimmed.starts_with("say ") {
            self.say(trimmed[3..].trim());
            return true;
        }
        let owned = split_words(line);
        let words: Vec<&str> = owned.iter().map(String::as_str).collect();
        let redirect = words.iter().position(|w| *w == ">" || *w == ">>");
        let Some(at) = redirect else {
            return self.exec_words(&words);
        };
        let Some(target) = words.get(at + 1) else {
            self.con.line("usage: command > file");
            return true;
        };
        let append = words[at] == ">>";
        let path = resolve(&self.cwd, target);
        self.con.capture = Some(String::new());
        let keep = self.exec_words(&words[..at]);
        let text = self.con.capture.take().unwrap_or_default();
        let done = if append {
            fs::File::open_with(
                &path,
                tweak_rt::sys::OPEN_WRITE | tweak_rt::sys::OPEN_CREATE,
            )
            .and_then(|mut f| f.append(text.as_bytes()))
        } else {
            fs::File::create(&path).and_then(|mut f| f.write_at(text.as_bytes(), 0))
        };
        if let Err(e) = done {
            self.error(&path, e);
        }
        keep
    }

    /// 0.21.1 chat: the message goes to the remote link's outbox; the
    /// answer comes back to /TweakOS/Chat/inbox (see net's remote.rs).
    fn say(&mut self, msg: &str) {
        if msg.is_empty() {
            self.con.line("usage: say <message>   (inbox shows answers that came later)");
            return;
        }
        let _ = fs::create_dir("/TweakOS/Chat");
        let _ = fs::create_dir(CHAT_OUTBOX);
        let secs = tweak_rt::time::wall_ns()
            .map(|n| n / 1_000_000_000)
            .unwrap_or_else(|| tweak_rt::time::ticks() / tweak_rt::time::HZ);
        let name = alloc::format!("m{}.txt", secs);
        let path = alloc::format!("{}/{}", CHAT_OUTBOX, name);
        if let Err(e) = fs::File::create(&path).and_then(|mut f| f.write_at(msg.as_bytes(), 0)) {
            self.error(&path, e);
            return;
        }
        chat_history("you", msg);
        self.con.line("sent; waiting for the answer (Ctrl+C stops waiting, inbox shows it later)");
        let answer = alloc::format!("{}/{}", CHAT_INBOX, name);
        for _ in 0..600 {
            if fs::stat(&answer).is_ok() {
                self.show_answer(&answer);
                return;
            }
            if self.interrupted() {
                self.con.line("still on its way: type inbox later");
                return;
            }
            tweak_rt::time::sleep_ticks(tweak_rt::time::HZ);
        }
        self.con.line("no answer in 10 minutes yet: type inbox later");
    }

    fn show_answer(&mut self, path: &str) {
        let text = fs::read_to_string(path).unwrap_or_default();
        self.con.colored(0x00E6_C36A, "claude:");
        self.con.put('\n');
        for l in text.lines() {
            self.con.line(l);
        }
        chat_history("claude", &text);
        let _ = fs::remove(path);
    }

    /// `chat`: a conversation with Claude over the remote link. Every line
    /// typed is sent (as `say`); empty Enter shows answers that came later;
    /// `exit` leaves. The desktop's Claude app opens its CHAT tab with it.
    fn chat(&mut self) {
        self.con.colored(ACCENT, "Claude chat");
        self.con.line(" - type a message and press Enter. Enter alone checks for answers; exit leaves.");
        let hist = fs::read_to_string("/TweakOS/Chat/history.txt").unwrap_or_default();
        let lines: Vec<&str> = hist.lines().collect();
        let from = lines.len().saturating_sub(20);
        for l in &lines[from..] {
            if let Some(t) = l.strip_prefix("claude: ") {
                self.con.colored(0x00E6_C36A, "claude: ");
                self.con.line(t);
            } else {
                self.con.line(l);
            }
        }
        self.inbox_quiet();
        loop {
            self.con.colored(ACCENT, "you> ");
            let Some(line) = self.read_line() else { return };
            let t = line.trim();
            match t {
                "exit" | "quit" | "/exit" => return,
                "" => {
                    if !self.inbox_quiet() {
                        self.con.line("(no new answers)");
                    }
                }
                _ => self.say(t),
            }
        }
    }

    /// Shows answers waiting in the inbox; false when there were none.
    fn inbox_quiet(&mut self) -> bool {
        let mut names: Vec<String> = fs::read_dir(CHAT_INBOX)
            .map(|l| l.into_iter().filter(|e| !e.is_dir).map(|e| e.name).collect())
            .unwrap_or_default();
        names.sort();
        let any = !names.is_empty();
        for n in names {
            let p = alloc::format!("{}/{}", CHAT_INBOX, n);
            self.show_answer(&p);
        }
        any
    }

    fn inbox(&mut self) {
        let mut names: Vec<String> = fs::read_dir(CHAT_INBOX)
            .map(|l| l.into_iter().filter(|e| !e.is_dir).map(|e| e.name).collect())
            .unwrap_or_default();
        if names.is_empty() {
            self.con.line("no new answers (history: /TweakOS/Chat/history.txt)");
            return;
        }
        names.sort();
        for n in names {
            let p = alloc::format!("{}/{}", CHAT_INBOX, n);
            self.show_answer(&p);
        }
    }

    fn file_cmd(&mut self, what: &str, r: tweak_rt::Result<()>) {
        if let Err(e) = r {
            self.error(what, e);
        }
    }

    fn exec_words(&mut self, words: &[&str]) -> bool {
        let Some(&cmd) = words.first() else {
            return true;
        };
        let rest = &words[1..];
        match cmd {
            "help" | "?" => self.help(),
            "inbox" => self.inbox(),
            "chat" => self.chat(),
            "ls" | "dir" => self.ls(rest.first().copied()),
            "cd" => self.cd(rest.first().copied()),
            "pwd" => {
                let c = self.cwd.clone();
                self.con.line(&c);
            }
            "cat" | "type" => match rest.first() {
                Some(f) => self.cat(f),
                None => self.con.line("usage: cat <file>"),
            },
            "echo" => {
                let t = rest.join(" ");
                self.con.line(&t);
            }
            "vols" => {
                for v in fs::volumes() {
                    let kind = if v.fs_type == tweak_rt::sys::FS_TWEAKFS {
                        String::from("tweakfs")
                    } else {
                        alloc::format!("fat{}", v.fs_type)
                    };
                    let root = if v.index == fs::root_volume() {
                        "  (root)"
                    } else {
                        ""
                    };
                    out!(
                        &mut self.con,
                        "{}:  {}  {:<12} {} MiB {}{}\n",
                        v.index,
                        kind,
                        v.label,
                        v.bytes >> 20,
                        if v.writable { "rw" } else { "ro" },
                        root
                    );
                }
            }
            "mkdir" => match rest.first() {
                Some(d) => {
                    let p = resolve(&self.cwd, d);
                    let r = fs::create_dir(&p);
                    self.file_cmd(&p, r);
                }
                None => self.con.line("usage: mkdir <dir>"),
            },
            "rm" | "del" => match rest.first() {
                Some(d) => {
                    let p = resolve(&self.cwd, d);
                    let r = fs::remove(&p);
                    self.file_cmd(&p, r);
                }
                None => self.con.line("usage: rm <path>"),
            },
            "mv" | "ren" => match (rest.first(), rest.get(1)) {
                (Some(a), Some(b)) => {
                    let (a, b) = (resolve(&self.cwd, a), resolve(&self.cwd, b));
                    let r = fs::rename(&a, &b);
                    self.file_cmd(&a, r);
                }
                _ => self.con.line("usage: mv <from> <to>"),
            },
            "cp" | "copy" => match (rest.first(), rest.get(1)) {
                (Some(a), Some(b)) => {
                    let (a, b) = (resolve(&self.cwd, a), resolve(&self.cwd, b));
                    match fs::copy(&a, &b) {
                        Ok(n) => out!(&mut self.con, "copied {} bytes\n", n),
                        Err(e) => self.error(&a, e),
                    }
                }
                _ => self.con.line("usage: cp <from> <to>"),
            },
            "sum" => match rest.first() {
                Some(f) => {
                    let p = resolve(&self.cwd, f);
                    match fs::File::open(&p).and_then(|f| f.read_all()) {
                        Ok(bytes) => out!(&mut self.con, "{:08x}  {}\n", crc32(&bytes), f),
                        Err(e) => self.error(&p, e),
                    }
                }
                None => self.con.line("usage: sum <file>"),
            },
            "stat" => match rest.first() {
                Some(f) => {
                    let p = resolve(&self.cwd, f);
                    match fs::stat(&p) {
                        Ok(st) => out!(
                            &mut self.con,
                            "{}  {}  {} bytes  mtime {}  id {}\n",
                            p,
                            if st.kind == 2 { "directory" } else { "file" },
                            st.bytes,
                            st.mtime,
                            st.id
                        ),
                        Err(e) => self.error(&p, e),
                    }
                }
                None => self.con.line("usage: stat <path>"),
            },
            "snap" | "snapshot" => self.snap(rest),
            "mouse" => self.mouse(),
            "log" | "dmesg" => self.kernel_log(rest.first().copied()),
            "sleep" => match rest.first().and_then(|a| a.parse::<u64>().ok()) {
                Some(secs) if secs <= 60 => tweak_rt::time::sleep_ticks(secs * tweak_rt::time::HZ),
                _ => self.con.line("usage: sleep <seconds, 0-60>"),
            },
            "kernel" => match rest {
                ["update", file] => {
                    // 0.20.2: a new kernel for the next boot, without a reinstall.
                    let path = resolve(&self.cwd, file);
                    match fs::File::open(&path).and_then(|f| f.read_all()) {
                        Ok(img) => match tweak_rt::time::kernel_update(&img) {
                            Ok(()) => out!(
                                &mut self.con,
                                "kernel: {} bytes written; it starts at the next boot (reboot)\n",
                                img.len()
                            ),
                            Err(e) => self.error("kernel update", e),
                        },
                        Err(e) => self.error(file, e),
                    }
                }
                _ => self.con.line("kernel: usage: kernel update FILE"),
            },
            "reboot" => {
                self.con.line("reboot: restarting");
                tweak_rt::time::reboot();
            }
            "uptime" => {
                let t = tweak_rt::time::ticks();
                out!(
                    &mut self.con,
                    "up {}.{:02}s\n",
                    t / tweak_rt::time::HZ,
                    t % tweak_rt::time::HZ
                );
                let mut m = [0u64; 3];
                let r = unsafe {
                    tweak_rt::sys::call(tweak_rt::sys::MEM_INFO, m.as_mut_ptr() as u64, 0, 0)
                };
                if r == 0 {
                    out!(
                        &mut self.con,
                        "memory {} MiB, {} MiB free, kernel heap {} MiB\n",
                        m[0] / 256,
                        m[1] / 256,
                        m[2] / 256
                    );
                }
            }
            "clock" => self.clock(rest),
            "date" => match tweak_rt::time::wall_ns() {
                Some(ns) => {
                    let (y, mo, d, h, mi, s) = tweak_rt::time::utc(ns / 1_000_000_000);
                    out!(
                        &mut self.con,
                        "{:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC\n",
                        y,
                        mo,
                        d,
                        h,
                        mi,
                        s
                    );
                }
                None => self.con.line("date: no clock was readable at boot"),
            },
            "clear" => self.con.clear(),
            "exit" => return false,
            "run" => match rest.first() {
                Some(p) => self.run(p, &rest[1..]),
                None => self.con.line("usage: run <program> [args]"),
            },
            prog => self.run(prog, rest),
        }
        true
    }

    /// `--stdio`: a line from the stdin pipe, echoed and edited here (there
    /// is no terminal driver). Escape sequences (arrow keys) are skipped.
    fn read_line_stdio(&mut self) -> Option<String> {
        let mut line = String::new();
        let mut esc = 0u8; /* 1 after ESC, 2 inside a CSI/SS3 sequence */
        loop {
            self.con.flush();
            if self.pending.is_empty() {
                let mut buf = [0u8; 256];
                match pipe::read_raw(self.stdin, &mut buf) {
                    Ok(0) | Err(_) => return None,
                    Ok(n) => self.pending.extend_from_slice(&buf[..n]),
                }
            }
            let bytes = core::mem::take(&mut self.pending);
            for (i, &b) in bytes.iter().enumerate() {
                if esc == 1 {
                    esc = if b == b'[' || b == b'O' { 2 } else { 0 };
                    continue;
                }
                if esc == 2 {
                    if (0x40..=0x7E).contains(&b) {
                        esc = 0;
                    }
                    continue;
                }
                match b {
                    0x1B => esc = 1,
                    b'\r' | b'\n' => {
                        self.con.put('\n');
                        /* keep what was typed ahead; a CRLF pair is one Enter */
                        let rest = &bytes[i + 1..];
                        let rest = if b == b'\r' && rest.first() == Some(&b'\n') {
                            &rest[1..]
                        } else {
                            rest
                        };
                        self.pending.extend_from_slice(rest);
                        return Some(line);
                    }
                    0x7F | 0x08 if line.pop().is_some() => self.con.backspace(),
                    0x03 => {
                        self.con.line("^C");
                        return Some(String::new());
                    }
                    0x04 if line.is_empty() => return None,
                    b'\t' => {
                        line.push(' ');
                        self.con.put(' ');
                    }
                    0x20..=0x7E => {
                        line.push(b as char);
                        self.con.put(b as char);
                    }
                    _ => {}
                }
            }
        }
    }

    fn read_line(&mut self) -> Option<String> {
        if self.stdin != 0 {
            return self.read_line_stdio();
        }
        let mut line = String::new();
        let mut ev = [KeyEvent::default(); 32];
        self.con.cursor(true);
        loop {
            let n = match &self.kbd {
                /* keys typed ahead come first, in order */
                Some(_) if !self.pending_keys.is_empty() => {
                    let n = self.pending_keys.len().min(ev.len());
                    ev[..n].copy_from_slice(&self.pending_keys[..n]);
                    self.pending_keys.drain(..n);
                    n
                }
                Some(k) => loop {
                    match k.poll(&mut ev) {
                        Ok(0) => {}
                        Ok(n) => break n,
                        Err(_) => return None,
                    }
                    if self.seen_key {
                        let _ = tweak_rt::handle::wait(k.handle(), None);
                    } else {
                        self.con.input_status();
                        let _ = tweak_rt::handle::wait(k.handle(), Some(tweak_rt::time::HZ));
                    }
                },
                None => return None,
            };
            if !self.seen_key {
                self.seen_key = true;
                self.con.clear_status();
            }
            for (i, e) in ev[..n].iter().enumerate() {
                let Some(key) = translate(e) else { continue };
                self.con.cursor(false);
                match key {
                    Key::Enter => {
                        self.con.put('\n');
                        /* Keys after the Enter in this batch were typed ahead
                         * for the next line (the shell was busy and they
                         * piled up): keep them, ahead of any older leftovers. */
                        let rest = &ev[i + 1..n];
                        self.pending_keys.splice(0..0, rest.iter().copied());
                        return Some(line);
                    }
                    Key::Backspace if line.pop().is_some() => self.con.backspace(),
                    Key::Char('\u{3}') => {
                        self.con.line("^C");
                        self.pending_keys.splice(0..0, ev[i + 1..n].iter().copied());
                        return Some(String::new());
                    }
                    Key::Char(c) if (' '..='~').contains(&c) => {
                        line.push(c);
                        self.con.put(c);
                    }
                    Key::Tab => {
                        line.push(' ');
                        self.con.put(' ');
                    }
                    _ => {}
                }
                self.con.cursor(true);
            }
        }
    }
}

fn main() -> i32 {
    // `--stdio`: run inside a terminal (TweakShell): read stdin, write
    // stdout, leave the display and keyboard to the terminal.
    let stdio = tweak_rt::start::args().any(|a| a == "--stdio");
    let (stdin, stdout) = if stdio {
        (tweak_rt::start::inherited(0), tweak_rt::start::inherited(1))
    } else {
        (0, 0)
    };
    if stdio && (stdin == 0 || stdout == 0) {
        log!("tsh: --stdio needs stdin and stdout handles");
        return 2;
    }
    let fb = if stdio {
        None
    } else {
        match Framebuffer::open() {
            Ok(fb) => Some(fb),
            Err(e) => {
                log!("tsh: no display ({}), running on the debug log only", e);
                None
            }
        }
    };
    let kbd = if stdio { None } else { Keyboard::open().ok() };
    let mut sh = Shell {
        con: Console::new(fb, stdout),
        kbd,
        cwd: alloc::format!("{}:/", fs::root_volume()),
        stdin,
        pending: Vec::new(),
        stdin_eof: false,
        background: Vec::new(),
        pending_keys: Vec::new(),
        seen_key: false,
    };
    if let Some(fb) = &sh.con.fb {
        log!(
            "tsh: display {}x{} ({} x {} cells)",
            fb.width,
            fb.height,
            sh.con.cols,
            sh.con.rows
        );
    }
    sh.con.colored(ACCENT, "TweakOS Native");
    sh.con.line(" on TweakKernel. Type 'help' for commands.");
    sh.con.line("");
    if stdio {
        log!("tsh-stdio: ready");
    } else {
        log!("tsh: ready");
    }
    // The session is up with a keyboard: this boot works, so a running boot
    // trial (after an update) ends here and the update stays.
    if sh.kbd.is_some() {
        match fs::confirm_boot(fs::root_volume()) {
            Ok(true) => {
                log!("tsh: boot confirmed");
                sh.con
                    .line("Boot confirmed: the trial ended and the changes stay.");
            }
            Ok(false) => {}
            Err(e) => log!("tsh: boot confirm failed: {}", e),
        }
    }
    loop {
        sh.prompt();
        let Some(line) = sh.read_line() else {
            sh.con.flush();
            log!("tsh: no input, exiting");
            return if stdio { 0 } else { 1 };
        };
        if !sh.exec(line.trim()) {
            sh.con.flush();
            return 0;
        }
    }
}

tweak_rt::entry!(main);

/// CRC-32 (IEEE), as `sum` prints it.
fn crc32(data: &[u8]) -> u32 {
    let mut c = 0xFFFF_FFFFu32;
    for &b in data {
        c ^= b as u32;
        for _ in 0..8 {
            c = (c >> 1) ^ (0xEDB8_8320 & 0u32.wrapping_sub(c & 1));
        }
    }
    !c
}

/// "YYYY-MM-DD HH:MM" (UTC) from Unix seconds; "-" when unknown.
fn fmt_time(t: u64) -> String {
    if t == 0 {
        return String::from("-");
    }
    let days = (t / 86400) as i64;
    let secs = t % 86400;
    // Civil date from days since 1970-01-01 (Howard Hinnant's algorithm).
    let z = days + 719468;
    let era = z.div_euclid(146097);
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + if m <= 2 { 1 } else { 0 };
    alloc::format!(
        "{:04}-{:02}-{:02} {:02}:{:02}",
        y,
        m,
        d,
        secs / 3600,
        secs / 60 % 60
    )
}

const CHAT_OUTBOX: &str = "/TweakOS/Chat/outbox";
const CHAT_INBOX: &str = "/TweakOS/Chat/inbox";

fn chat_history(who: &str, text: &str) {
    let entry = alloc::format!("{}: {}\n", who, text.trim_end());
    let _ = fs::File::open_with(
        "/TweakOS/Chat/history.txt",
        tweak_rt::sys::OPEN_WRITE | tweak_rt::sys::OPEN_CREATE,
    )
    .and_then(|mut f| f.append(entry.as_bytes()));
}
