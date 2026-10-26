//! init: the first native TweakOS process.
//!
//! TweakKernel starts it from `TweakOS/System/init` once the boot checks
//! pass. It proves the native process model end to end (spawn with
//! arguments and environment, a stdout pipe, the exit code), then starts
//! the session shell and restarts it if it exits.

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
    if !self_test() {
        log!("init: self-test FAILED");
        return 1;
    }
    log!("init: self-test ok");
    let shell = alloc::format!("{}tsh", system_dir());
    let root = tweak_rt::fs::root_volume();
    let root_env = alloc::format!("TWEAKOS_ROOT={}", root);
    let home = alloc::format!("HOME={}:/Users", root);
    for attempt in 1..=3 {
        match Command::new(&shell)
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
