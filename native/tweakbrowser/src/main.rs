//! tweakbrowser: TweakBrowser on TweakOS Native. The browser itself is
//! tweakbrowser-shell (TweakBrowser's own engine: HTML, CSS, layout, paint,
//! HTTP and TLS 1.3); this program gives it a TweakDesktop window through
//! the TweakOS window protocol (TweakDesktop's include/tweakdesktop/twp.h)
//! and what it needs from the system:
//!
//! - TCP connections: the network service's socket service (tweak_rt::sock);
//! - files: `file:` URLs and paths typed into the address bar;
//! - the clock (certificate validity) and RDRAND/RDSEED (TLS key shares);
//! - trusted roots: /TweakOS/Share/ca-certificates.pem (Mozilla's list);
//! - fonts: TweakOS Gothic, built in, plus any .ttf/.otf in
//!   /TweakOS/Share/Fonts.
//!
//!   tweakbrowser [URL or path]

#![no_std]
#![no_main]

extern crate alloc;

mod twp;

use alloc::boxed::Box;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::sync::Arc;
use alloc::vec::Vec;
use tweak_rt::{fs, log, time};
use tweakbrowser_shell::{Browser, MOD_ALT, MOD_CTRL, MOD_SHIFT, Platform, Stream};
use tweakbrowser_text::FontSet;
use tweakbrowser_tls::x509::TrustStore;
use tweakbrowser_url::Url;

const ROOTS: &str = "/TweakOS/Share/ca-certificates.pem";
const FONT_DIR: &str = "/TweakOS/Share/Fonts";
const GOTHIC: &[u8] =
    include_bytes!("../../../../tweakbrowser/crates/tweakfont/fonts/TweakOS-Gothic.ttf");

struct Tcp(tweak_rt::sock::TcpStream);

impl Stream for Tcp {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, String> {
        self.0.read(buf)
    }
    fn write_all(&mut self, data: &[u8]) -> Result<(), String> {
        self.0.write_all(data)
    }
}

struct Native {
    roots: Option<Arc<TrustStore>>,
}

impl Platform for Native {
    fn connect(&mut self, host: &str, port: u16) -> Result<Box<dyn Stream>, String> {
        let s = tweak_rt::sock::TcpStream::connect(host, port)?;
        Ok(Box::new(Tcp(s)))
    }

    fn read_file(&mut self, path: &str) -> Result<Vec<u8>, String> {
        fs::File::open(path)
            .and_then(|f| f.read_all())
            .map_err(|e| format!("{}: {}", path, e.as_str()))
    }

    fn path_url(&self, path: &str) -> Result<Url, String> {
        Url::parse(&format!("file://{}", path)).map_err(|e| format!("{:?}", e))
    }

    fn now(&self) -> i64 {
        time::wall_ns()
            .map(|ns| (ns / 1_000_000_000) as i64)
            .unwrap_or(0)
    }

    fn entropy(&mut self) -> Result<[u8; 96], String> {
        let mut out = [0u8; 96];
        for chunk in out.chunks_mut(8) {
            let v = hw_random().ok_or("this CPU has no RDRAND/RDSEED")?;
            chunk.copy_from_slice(&v.to_le_bytes()[..chunk.len()]);
        }
        Ok(out)
    }

    fn roots(&mut self) -> Result<Arc<TrustStore>, String> {
        if let Some(r) = &self.roots {
            return Ok(r.clone());
        }
        let pem = fs::File::open(ROOTS)
            .and_then(|f| f.read_all())
            .map_err(|e| format!("{}: {}", ROOTS, e.as_str()))?;
        let mut store = TrustStore::new();
        if store.add_pem(&pem) == 0 {
            return Err(format!("{}: no certificates", ROOTS));
        }
        let r = Arc::new(store);
        self.roots = Some(r.clone());
        Ok(r)
    }

    fn log(&self, msg: &str) {
        log!("tweakbrowser: {}", msg);
    }
}

/// 64 random bits from the CPU (RDSEED, else RDRAND), retried as Intel
/// advises; None without either.
fn hw_random() -> Option<u64> {
    use core::arch::x86_64::{__cpuid, __cpuid_count};
    let rdrand = __cpuid(1).ecx & (1 << 30) != 0;
    let rdseed = __cpuid_count(7, 0).ebx & (1 << 18) != 0;
    for _ in 0..64 {
        let mut v = 0u64;
        let ok = if rdseed {
            unsafe { rdseed64(&mut v) }
        } else if rdrand {
            unsafe { rdrand64(&mut v) }
        } else {
            return None;
        };
        if ok {
            return Some(v);
        }
    }
    None
}

#[target_feature(enable = "rdseed")]
unsafe fn rdseed64(v: &mut u64) -> bool {
    core::arch::x86_64::_rdseed64_step(v) == 1
}

#[target_feature(enable = "rdrand")]
unsafe fn rdrand64(v: &mut u64) -> bool {
    core::arch::x86_64::_rdrand64_step(v) == 1
}

fn fonts() -> FontSet {
    let mut set = FontSet::new();
    if let Ok(entries) = fs::read_dir(FONT_DIR) {
        for e in entries {
            let lower = e.name.to_ascii_lowercase();
            if [".ttf", ".otf", ".ttc"].iter().any(|x| lower.ends_with(x)) {
                let p = format!("{}/{}", FONT_DIR, e.name);
                if let Ok(bytes) = fs::File::open(&p).and_then(|f| f.read_all()) {
                    set.add_file(Arc::from(bytes));
                }
            }
        }
    }
    set.add_file(Arc::from(GOTHIC));
    set.auto_generics();
    set
}

fn main() -> i32 {
    let platform = Native { roots: None };
    let start = match tweak_rt::start::args().nth(1) {
        Some(a) => match tweakbrowser_shell::address_to_url(a, &platform) {
            Ok(u) => u,
            Err(e) => {
                log!("tweakbrowser: {}: {}", a, e);
                Url::parse("about:home").expect("url")
            }
        },
        None => Url::parse("about:home").expect("url"),
    };
    let mut win = match twp::Window::open("TweakBrowser", 1100, 760) {
        Ok(w) => w,
        Err(e) => {
            tweak_rt::println!("tweakbrowser: {} (it runs inside TweakDesktop)", e);
            return 1;
        }
    };
    let (w, h) = win.size();
    let mut b = Browser::new(platform, fonts(), w, h, start);
    log!("tweakbrowser: window {}x{}", w, h);
    let mut title = String::new();
    let mut dirty = true;
    loop {
        if dirty {
            present(&mut win, &mut b, &mut title);
            dirty = false;
        }
        if b.has_pending() {
            b.load_pending();
            dirty = true;
            continue;
        }
        let events = win.events();
        if events.is_empty() {
            if win.closed() {
                return 0;
            }
            time::sleep_ticks(1);
            continue;
        }
        for e in events {
            if e.ty == twp::EV_CLOSE {
                return 0;
            }
            let mut mods = 0;
            if e.mods & 1 != 0 {
                mods |= MOD_SHIFT;
            }
            if e.mods & 2 != 0 {
                mods |= MOD_CTRL;
            }
            if e.mods & 4 != 0 {
                mods |= MOD_ALT;
            }
            match e.ty {
                twp::EV_KEY => {
                    // The desktop sends the held modifiers with each key
                    // (not always the modifier keys themselves).
                    if ![29, 97, 42, 54, 56, 100].contains(&e.a) {
                        b.set_mods(mods);
                    }
                    if b.key(e.a as u16, e.b != 0) {
                        return 0;
                    }
                }
                twp::EV_CHAR => {
                    b.set_mods(mods);
                    b.char_byte(e.a as u8);
                }
                twp::EV_MOTION => b.motion(e.a, e.b),
                twp::EV_BUTTON => b.button(e.a, e.b, (e.c & 0xff) as u32, e.c & 0x100 != 0),
                twp::EV_WHEEL => b.wheel(e.a, e.b, e.c),
                twp::EV_FOCUS if e.a == 0 => b.blur(),
                twp::EV_RESIZE if e.a > 0 && e.b > 0 => b.resize(e.a as u32, e.b as u32),
                _ => {}
            }
            dirty = true;
        }
    }
}

/// Draws the browser and hands the frame (and a changed title) to the desktop.
fn present(win: &mut twp::Window, b: &mut Browser<Native>, title: &mut String) {
    let t = b.window_title(twp::TITLE - 1);
    if t != *title {
        win.set_title(&t);
        *title = t.to_string();
    }
    let c = b.draw();
    win.present(c.width, c.height, |y, row| {
        let src = &c.pixels[y * c.width as usize * 4..][..row.len() * 4];
        for (d, s) in row.iter_mut().zip(src.chunks_exact(4)) {
            *d = u32::from(s[0]) << 16 | u32::from(s[1]) << 8 | u32::from(s[2]);
        }
    });
}

tweak_rt::entry!(main);
