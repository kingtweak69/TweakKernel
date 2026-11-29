//! TweakVNC: a VNC viewer whose main trick is typing the clipboard into
//! the remote machine (Ctrl+Shift+V), for consoles that have no clipboard
//! sharing (Contabo's VNC, QEMU, TweakOS).
#![cfg_attr(windows, windows_subsystem = "console")]

mod config;
#[cfg(any(windows, feature = "x11"))]
mod gui;
mod rfb;

use std::io::Write;

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.first().map(|a| a == "--headless").unwrap_or(false) {
        std::process::exit(headless(&args[1..]));
    }
    #[cfg(any(windows, feature = "x11"))]
    {
        gui::run(&args);
    }
    #[cfg(not(any(windows, feature = "x11")))]
    {
        eprintln!("the window is Windows-only here; use --headless HOST:PORT [--type TEXT] [--shot FILE.ppm]");
        std::process::exit(2);
    }
}

pub fn prompt(q: &str) -> String {
    print!("{q}");
    let _ = std::io::stdout().flush();
    let mut s = String::new();
    let _ = std::io::stdin().read_line(&mut s);
    s.trim_end_matches(['\r', '\n']).to_string()
}

/// For testing: connect, optionally type text, save a screenshot.
fn headless(args: &[String]) -> i32 {
    let mut addr = String::new();
    let mut text = None;
    let mut shot = None;
    let mut wait = 3.0f64;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--type" => text = it.next().cloned(),
            "--shot" => shot = it.next().cloned(),
            "--wait" => wait = it.next().and_then(|s| s.parse().ok()).unwrap_or(wait),
            _ => addr = a.clone(),
        }
    }
    let pw = std::env::var("TWEAKVNC_PASSWORD").unwrap_or_default();
    let (conn, _) = match rfb::Conn::connect(&addr, &mut || pw.clone()) {
        Ok(c) => c,
        Err(e) => {
            eprintln!("tweakvnc: {e}");
            return 1;
        }
    };
    let f = conn.frame.lock().unwrap();
    println!("tweakvnc: connected to \"{}\" {}x{}", conn.name, f.w, f.h);
    drop(f);
    std::thread::sleep(std::time::Duration::from_secs_f64(wait));
    println!(
        "tweakvnc: extended key events: {}",
        conn.ext_keys.load(std::sync::atomic::Ordering::SeqCst)
    );
    if let Some(t) = text {
        let t = t.replace("\\n", "\n");
        let skipped = conn.type_text(&t, config::DEFAULT_DELAY, &mut |_, _| {});
        println!(
            "tweakvnc: typed {} chars ({skipped} skipped)",
            t.chars().count()
        );
        std::thread::sleep(std::time::Duration::from_secs_f64(wait));
    }
    if let Some(e) = conn.error.lock().unwrap().clone() {
        eprintln!("tweakvnc: {e}");
        return 1;
    }
    if let Some(path) = shot {
        let f = conn.frame.lock().unwrap();
        let mut out = format!("P6\n{} {}\n255\n", f.w, f.h).into_bytes();
        for p in &f.px {
            out.extend_from_slice(&[(p >> 16) as u8, (p >> 8) as u8, *p as u8]);
        }
        std::fs::write(&path, out).unwrap();
        println!("tweakvnc: {} updates, screenshot {path}", f.serial);
    }
    0
}
