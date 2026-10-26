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
use alloc::vec::Vec;
use tweak_rt::display::Framebuffer;
use tweak_rt::handle::wait_any;
use tweak_rt::input::{Key, Keyboard, translate};
use tweak_rt::process::{Child, Command, IMAGE_IMPORTS, IMAGE_TLS, Image};
use tweak_rt::sys::KeyEvent;
use tweak_rt::{fs, log, pipe};

mod font {
    include!(concat!(env!("OUT_DIR"), "/font.rs"));
}

const SYSTEM: &str = "0:/TweakOS/System/";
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
    cx: u32,
    cy: u32,
    fg: u32,
    bg: u32,
    mirror: String,
}

impl Console {
    fn new(fb: Option<Framebuffer>) -> Console {
        let (cols, rows) = fb
            .as_ref()
            .map(|f| (f.width / CELL_W, f.height / CELL_H))
            .unwrap_or((80, 25));
        let mut c = Console {
            fb,
            cols,
            rows,
            cx: 0,
            cy: 0,
            fg: FG,
            bg: BG,
            mirror: String::new(),
        };
        c.clear();
        c
    }

    fn clear(&mut self) {
        if let Some(fb) = &self.fb {
            fb.fill(0, 0, fb.width, fb.height, fb.color(BG));
        }
        self.cx = 0;
        self.cy = 0;
    }

    fn glyph(&self, col: u32, row: u32, ch: u8, fg: u32, bg: u32) {
        let Some(fb) = &self.fb else { return };
        let g = &font::FONT[(ch & 0x7F) as usize];
        let (fg, bg) = (fb.color(fg), fb.color(bg));
        let x0 = col * CELL_W;
        let y0 = row * CELL_H;
        for (gy, bits) in g.iter().enumerate() {
            for dy in 0..2u32 {
                let y = y0 + gy as u32 * 2 + dy;
                for gx in 0..8u32 {
                    fb.put(x0 + gx, y, if bits & (1 << gx) != 0 { fg } else { bg });
                }
            }
        }
    }

    fn newline(&mut self) {
        let line = core::mem::take(&mut self.mirror);
        log!("tsh| {}", line);
        self.cx = 0;
        self.cy += 1;
        if self.cy >= self.rows {
            if let Some(fb) = &self.fb {
                fb.copy_rows(0, CELL_H, (self.rows - 1) * CELL_H);
                fb.fill(
                    0,
                    (self.rows - 1) * CELL_H,
                    fb.width,
                    CELL_H,
                    fb.color(self.bg),
                );
            }
            self.cy = self.rows - 1;
        }
    }

    fn put(&mut self, ch: char) {
        match ch {
            '\n' => self.newline(),
            '\r' => self.cx = 0,
            '\t' => {
                for _ in 0..(4 - self.cx % 4) {
                    self.put(' ');
                }
            }
            c => {
                let b = if (' '..='~').contains(&c) {
                    c as u8
                } else {
                    b'?'
                };
                self.glyph(self.cx, self.cy, b, self.fg, self.bg);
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
        let old = self.fg;
        self.fg = color;
        self.write(s);
        self.fg = old;
    }

    fn backspace(&mut self) {
        if self.cx > 0 {
            self.cx -= 1;
            self.glyph(self.cx, self.cy, b' ', self.fg, self.bg);
            self.mirror.pop();
        }
    }

    fn cursor(&self, on: bool) {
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
}

impl Shell {
    fn prompt(&mut self) {
        let p = alloc::format!("{}> ", self.cwd);
        self.con.colored(ACCENT, &p);
    }

    fn error(&mut self, what: &str, e: tweak_rt::Error) {
        let msg = alloc::format!("{}: {}", what, e);
        self.con.colored(ERR, &msg);
        self.con.put('\n');
    }

    /// Ctrl+C from the keyboard while a program runs.
    fn interrupted(&mut self) -> bool {
        let Some(k) = &self.kbd else { return false };
        let mut ev = [KeyEvent::default(); 16];
        let n = k.poll(&mut ev).unwrap_or(0);
        ev[..n]
            .iter()
            .any(|e| translate(e) == Some(Key::Char('\u{3}')))
    }

    fn finish(&mut self, child: &Child) {
        match child.wait() {
            Ok(s) if s.reason == 1 => out!(&mut self.con, "[exit {}]\n", s.code),
            Ok(s) if s.reason == 2 => out!(&mut self.con, "[crashed: vector {}]\n", s.detail),
            Ok(s) => out!(&mut self.con, "[killed {}]\n", s.code),
            Err(e) => self.error("wait", e),
        }
    }

    fn run_native(&mut self, path: &str, args: &[&str]) {
        let (rd, wr) = match pipe::pipe() {
            Ok(p) => p,
            Err(e) => return self.error("pipe", e),
        };
        let child = Command::new(path)
            .args(args)
            .env("TWEAKOS=native")
            .env("HOME=0:/")
            .handle(1, wr.0.raw())
            .handle(2, wr.0.raw())
            .spawn();
        drop(wr);
        let child = match child {
            Ok(c) => c,
            Err(e) => return self.error(path, e),
        };
        let kh = self.kbd.as_ref().map(|k| k.handle()).unwrap_or(0);
        let mut buf = [0u8; 1024];
        loop {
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
                Ok(Some(n)) => {
                    let text = String::from_utf8_lossy(&buf[..n]).into_owned();
                    self.con.write(&text);
                }
                Ok(None) => {}
                Err(e) => return self.error("read", e),
            }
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
            match Image::load(&alloc::format!("{}tkldr.dll", SYSTEM)) {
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
                alloc::format!("{}{}", SYSTEM, target)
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
            .line("  <prog> ...      run <prog> from here, else from 0:/TweakOS/System/");
        self.con.line("  uptime  clear  help  exit");
        self.con
            .line("paths: N:/dir/file (volume N), /dir (this volume), dir (relative)");
    }

    fn exec(&mut self, line: &str) -> bool {
        let owned = split_words(line);
        let words: Vec<&str> = owned.iter().map(String::as_str).collect();
        let Some(&cmd) = words.first() else {
            return true;
        };
        let rest = &words[1..];
        match cmd {
            "help" | "?" => self.help(),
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
                    out!(
                        &mut self.con,
                        "{}:  fat{}  {:<12} {} MiB\n",
                        v.index,
                        v.fs_type,
                        v.label,
                        v.bytes >> 20
                    );
                }
            }
            "uptime" => {
                let t = tweak_rt::time::ticks();
                out!(
                    &mut self.con,
                    "up {}.{:02}s\n",
                    t / tweak_rt::time::HZ,
                    t % tweak_rt::time::HZ
                );
            }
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

    fn read_line(&mut self) -> Option<String> {
        let mut line = String::new();
        let mut ev = [KeyEvent::default(); 32];
        self.con.cursor(true);
        loop {
            let n = match &self.kbd {
                Some(k) => match k.read(&mut ev) {
                    Ok(n) => n,
                    Err(_) => return None,
                },
                None => return None,
            };
            for e in &ev[..n] {
                let Some(key) = translate(e) else { continue };
                self.con.cursor(false);
                match key {
                    Key::Enter => {
                        self.con.put('\n');
                        return Some(line);
                    }
                    Key::Backspace if line.pop().is_some() => self.con.backspace(),
                    Key::Char('\u{3}') => {
                        self.con.line("^C");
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
    let fb = match Framebuffer::open() {
        Ok(fb) => Some(fb),
        Err(e) => {
            log!("tsh: no display ({}), running on the debug log only", e);
            None
        }
    };
    let kbd = Keyboard::open().ok();
    let mut sh = Shell {
        con: Console::new(fb),
        kbd,
        cwd: String::from("0:/"),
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
    log!("tsh: ready");
    loop {
        sh.prompt();
        let Some(line) = sh.read_line() else {
            log!("tsh: no keyboard, exiting");
            return 1;
        };
        if !sh.exec(line.trim()) {
            return 0;
        }
    }
}

tweak_rt::entry!(main);
