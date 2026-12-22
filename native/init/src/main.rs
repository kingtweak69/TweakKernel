//! init: the first native TweakOS process.
//!
//! TweakKernel starts it from `TweakOS/System/init` once the boot checks
//! pass. It proves the native process model end to end (spawn with
//! arguments and environment, a stdout pipe, the exit code), then starts
//! the session program and restarts it if it exits. The session program is
//! `tsh` unless `TweakOS/Config/session` names another one (first line:
//! a program in the system directory, or a path, then arguments).

#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use tweak_rt::process::Command;
use tweak_rt::{log, pipe};

fn system_dir() -> String {
    alloc::format!("{}:/TweakOS/System/", tweak_rt::fs::root_volume())
}

fn self_test() -> bool {
    let (rd, wr) = match pipe::pipe() {
        Ok(p) => p,
        Err(e) => {
            log!("init: pipe failed: {}", e);
            return false;
        }
    };
    let path = alloc::format!("{}hello", system_dir());
    let root_env = alloc::format!("TWEAKOS_ROOT={}", tweak_rt::fs::root_volume());
    let child = Command::new(&path)
        .arg("world")
        .env("TWEAKOS=native")
        .env(&root_env)
        .handle(1, wr.0.raw())
        .spawn();
    drop(wr); // the child holds the only write end now, so EOF means it exited
    let child = match child {
        Ok(c) => c,
        Err(e) => {
            log!("init: spawn hello failed: {}", e);
            return false;
        }
    };
    log!("init: spawn ok pid-handle={}", child.handle());
    let mut out = Vec::new();
    let mut buf = [0u8; 512];
    loop {
        match rd.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => out.extend_from_slice(&buf[..n]),
            Err(e) => {
                log!("init: pipe read failed: {}", e);
                return false;
            }
        }
    }
    let text = String::from_utf8_lossy(&out);
    for line in text.lines() {
        log!("init: hello| {}", line);
    }
    let status = child.wait();
    let ok = matches!(status, Ok(s) if s.reason == 1 && s.code == 2)
        && text.contains("argv[1] = world")
        && text.contains("TWEAKOS = native");
    log!("init: pipe {}", if ok { "ok" } else { "FAILED" });
    ok
}

/// The session shell's terminal mode: `tsh --stdio` with a scripted stdin,
/// as TweakShell runs it. Its output must hold the command's result.
fn stdio_test() -> bool {
    let (in_rd, in_wr) = match pipe::pipe() {
        Ok(p) => p,
        Err(e) => {
            log!("init: pipe failed: {}", e);
            return false;
        }
    };
    let (out_rd, out_wr) = match pipe::pipe() {
        Ok(p) => p,
        Err(e) => {
            log!("init: pipe failed: {}", e);
            return false;
        }
    };
    let path = alloc::format!("{}tsh", system_dir());
    let root_env = alloc::format!("TWEAKOS_ROOT={}", tweak_rt::fs::root_volume());
    let child = Command::new(&path)
        .arg("--stdio")
        .env("TWEAKOS=native")
        .env(&root_env)
        .handle(0, in_rd.0.raw())
        .handle(1, out_wr.0.raw())
        .handle(2, out_wr.0.raw())
        .spawn();
    drop(in_rd);
    drop(out_wr);
    let child = match child {
        Ok(c) => c,
        Err(e) => {
            log!("init: spawn tsh --stdio failed: {}", e);
            return false;
        }
    };
    let script = b"echo terminal mode works\r\nexit\r\n";
    if pipe::write_all_raw(in_wr.0.raw(), script).is_err() {
        return false;
    }
    drop(in_wr);
    let mut out = Vec::new();
    let mut buf = [0u8; 512];
    while let Ok(n) = out_rd.read(&mut buf) {
        if n == 0 {
            break;
        }
        out.extend_from_slice(&buf[..n]);
    }
    let text = String::from_utf8_lossy(&out);
    let status = child.wait();
    let ok = matches!(status, Ok(s) if s.reason == 1 && s.code == 0)
        && text.contains("terminal mode works\r\n")
        && text.contains("\x1b[38;2;");
    log!("init: tsh --stdio {}", if ok { "ok" } else { "FAILED" });
    ok
}

fn main() -> i32 {
    let args: Vec<&str> = tweak_rt::start::args().collect();
    log!(
        "init: TweakOS Native pid={} args={:?} root={}",
        tweak_rt::process::id(),
        args,
        tweak_rt::start::var("TWEAKOS_ROOT").unwrap_or("?")
    );
    for v in tweak_rt::fs::volumes() {
        log!(
            "init: volume {} fat{} {} ({} MiB)",
            v.index,
            v.fs_type,
            v.label,
            v.bytes >> 20
        );
    }
    // A hardware clock in local time (Windows keeps it so): move the wall
    // clock to UTC as /TweakOS/Config/clock says.
    if let Some(ns) = tweak_rt::time::wall_ns() {
        let c = tweak_rt::time::clock_config();
        let fix = c.rtc_correction((ns / 1_000_000_000) as i64);
        if fix != 0 {
            match tweak_rt::time::adjust(fix) {
                Ok(_) => log!(
                    "init: hardware clock is local time ({}): moved {} s to UTC",
                    c.zone.as_deref().unwrap_or("?"),
                    fix
                ),
                Err(e) => log!("init: clock adjust failed: {}", e.as_str()),
            }
        }
    }
    match tweak_rt::time::wall_ns() {
        Some(ns) => {
            let (y, mo, d, h, mi, s) = tweak_rt::time::utc(ns / 1_000_000_000);
            log!(
                "init: wall clock {:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC",
                y,
                mo,
                d,
                h,
                mi,
                s
            );
        }
        None => log!("init: wall clock unknown"),
    }
    if !self_test() {
        log!("init: self-test FAILED");
        return 1;
    }
    if !stdio_test() {
        log!("init: self-test FAILED");
        return 1;
    }
    log!("init: self-test ok");
    // Saved network settings (a Wi-Fi network, a static address such as a
    // VPS's) or a remote link: start the network service, which connects,
    // stays connected (net, net get use it) and keeps trying while the
    // network is not there yet.
    let saved = [
        "wifi.conf",
        "net.conf",
        "remote.conf",
        "remote.tokenurl",
        "ssh/authorized_keys",
    ]
    .iter()
    .find(|f| {
        let p = alloc::format!("{}:/TweakOS/Config/{}", tweak_rt::fs::root_volume(), f);
        tweak_rt::fs::stat(&p).is_ok()
    });
    if let Some(why) = saved {
        let net = alloc::format!("{}:/TweakOS/System/net", tweak_rt::fs::root_volume());
        let root = alloc::format!("TWEAKOS_ROOT={}", tweak_rt::fs::root_volume());
        match tweak_rt::process::Command::new(&net)
            .arg("service")
            .arg("--retry")
            .env(&root)
            .spawn()
        {
            Ok(_) => log!("init: network service started ({})", why),
            Err(e) => log!("init: network service: {}", e.as_str()),
        }
    }
    // A sound chip: the audio service owns it and mixes what programs play.
    // (Without one, the service starts when a program first wants sound.)
    let sound = tweak_rt::pci::list().unwrap_or_default().iter().any(|(_, d)| {
        d.class_code == 0x04 && d.subclass == 0x03 && d.flags & tweak_rt::pci::CLAIMABLE != 0
    });
    if sound {
        let root = tweak_rt::fs::root_volume();
        match Command::new(&alloc::format!("{}:/TweakOS/System/audio", root))
            .arg("service")
            .env(&alloc::format!("TWEAKOS_ROOT={}", root))
            .spawn()
        {
            Ok(_) => log!("init: audio service started"),
            Err(e) => log!("init: audio service: {}", e.as_str()),
        }
    }
    let config = alloc::format!("{}:/TweakOS/Config/session", tweak_rt::fs::root_volume());
    let setting = tweak_rt::fs::read_to_string(&config).unwrap_or_default();
    let mut words = setting.lines().next().unwrap_or("").split_whitespace();
    let program = words.next().unwrap_or("tsh");
    let session_args: Vec<&str> = words.collect();
    let shell = if program.contains(':') || program.starts_with('/') {
        String::from(program)
    } else {
        alloc::format!("{}{}", system_dir(), program)
    };
    log!("init: session program {} {:?}", shell, session_args);
    let root = tweak_rt::fs::root_volume();
    let root_env = alloc::format!("TWEAKOS_ROOT={}", root);
    let home = alloc::format!("HOME={}:/Users", root);
    for attempt in 1..=3 {
        match Command::new(&shell)
            .args(&session_args)
            .env("TWEAKOS=native")
            .env(&root_env)
            .env(&home)
            .spawn()
        {
            Ok(c) => {
                log!("init: session started (attempt {})", attempt);
                match c.wait() {
                    Ok(s) => log!("init: session ended code={} reason={}", s.code, s.reason),
                    Err(e) => log!("init: session wait failed: {}", e),
                }
            }
            Err(e) => {
                log!("init: cannot start {}: {}", shell, e);
                break;
            }
        }
    }
    log!("init: no session, idling");
    loop {
        tweak_rt::time::sleep_ticks(1000);
    }
}

tweak_rt::entry!(main);
