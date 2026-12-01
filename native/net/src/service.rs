//! The network service: one long-running `net service` owns the network
//! chip (wired, or the saved Wi-Fi network) and the TCP/IP stack, so the
//! connection stays up between commands, as on any other OS. `net`,
//! `net dns` and `net get` are clients: they ask the service and print what
//! it says, starting it first when it is not running.
//!
//! The channel is a named shared section, `net.service`: a header, a
//! request area and an output ring the service writes the command's output
//! into; the named mutex `net.client` lets one client in at a time. Both
//! sides poll (10 ms ticks). The section disappears with the service.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use tweak_rt::shm::{Mutex, Shared};
use tweak_rt::{fs, print, println, time};

const NAME: &str = "net.service";
const MUTEX: &str = "net.client";
const SIZE: usize = 256 * 1024;

// Header (offsets in the section).
const MAGIC: usize = 0; // u32 "TWNS"
const STATE: usize = 4; // u32: 1 starting, 2 ready, 3 failed
const BEAT: usize = 8; // u64: the service's tick count, while it is alive
const REQ_SEQ: usize = 16; // u32: bumped by the client after writing a request
const RESP_SEQ: usize = 20; // u32: set to REQ_SEQ by the service when done
const EXIT: usize = 24; // u32: the request's exit code
const REQ_LEN: usize = 28; // u32
const HEAD: usize = 32; // u32: output bytes written (wrapping)
const TAIL: usize = 36; // u32: output bytes read by the client (wrapping)
const QUIT: usize = 40; // u32: set by `net down`
const REQ: usize = 64;
const REQ_MAX: usize = 4096 - REQ;
const RING: usize = 4096;
const RING_LEN: usize = SIZE - RING;

const MAGIC_VALUE: u32 = u32::from_le_bytes(*b"TWNS");
const STARTING: u32 = 1;
const READY: u32 = 2;
const FAILED: u32 = 3;

fn a32(base: *mut u8, off: usize) -> &'static AtomicU32 {
    unsafe { &*(base.add(off) as *const AtomicU32) }
}
fn a64(base: *mut u8, off: usize) -> &'static AtomicU64 {
    unsafe { &*(base.add(off) as *const AtomicU64) }
}

// ------------------------------------------------------------ service

static mut BASE: usize = 0;

/// The stdout hook while serving: append to the output ring (dropped when
/// full; a client drains it as it goes).
fn ring_write(bytes: &[u8]) {
    let base = unsafe { BASE } as *mut u8;
    if base.is_null() {
        return;
    }
    let head = a32(base, HEAD).load(Ordering::Acquire);
    let tail = a32(base, TAIL).load(Ordering::Acquire);
    let free = RING_LEN - head.wrapping_sub(tail) as usize;
    let n = bytes.len().min(free);
    for (i, &b) in bytes[..n].iter().enumerate() {
        let at = (head as usize + i) % RING_LEN;
        unsafe { *base.add(RING + at) = b };
    }
    a32(base, HEAD).store(head.wrapping_add(n as u32), Ordering::Release);
}

/// Marks the service alive (from every network poll, so long requests do
/// not look like a hang). Nothing outside the service.
// 0.20.3: what the service keeps doing while one of its own requests runs
// (a long `net get`): the SSH sessions and other programs' connections,
// which would otherwise freeze until the request ends. Set by `serve` to
// its own state; `background` is called from the transfer loops.
static mut BG_SSHD: *mut Option<crate::sshd::Sshd> = core::ptr::null_mut();
static mut BG_SOCKD: *mut Option<crate::sockd::Sockd> = core::ptr::null_mut();
static mut BG_BUSY: bool = false;
static mut BG_LAST: u64 = 0;

/// Runs the SSH server and the socket service for a moment from inside a
/// request (at most once per tick; never nested).
pub fn background(n: &mut crate::Net) {
    unsafe {
        if BG_BUSY || BG_SSHD.is_null() || BG_LAST == time::ticks() {
            return;
        }
        BG_BUSY = true;
        BG_LAST = time::ticks();
        beat();
        if let Some(sd) = (*BG_SOCKD).as_mut() {
            sd.tick(n);
        }
        if let Some(s) = (*BG_SSHD).as_mut() {
            s.tick(n);
        }
        BG_BUSY = false;
    }
}

pub fn beat() {
    let base = unsafe { BASE } as *mut u8;
    if !base.is_null() {
        a64(base, BEAT).store(time::ticks(), Ordering::Release);
    }
}

/// Where a first boot finds the remote link's token: a URL (the image
/// carries this, never the token itself). Fetched, saved to remote.conf,
/// then this file goes.
pub const TOKEN_URL: &str = "/TweakOS/Config/remote.tokenurl";
const RETRY_TICKS: u64 = 3000; // 30 s

/// `net service`: runs until `net down`. With `retry` (started at boot) a
/// failed connection is tried again every 30 s instead of ending the
/// service: an unattended server comes online when its network does.
pub fn serve(retry: bool) -> i32 {
    let _mutex = match Mutex::create(MUTEX) {
        Ok(m) => m,
        Err(tweak_rt::Error::State) => {
            println!("net: the network service is already running");
            return 0;
        }
        Err(e) => {
            println!("net: service mutex: {}", e.as_str());
            return 1;
        }
    };
    let shm = match Shared::create(NAME, SIZE) {
        Ok(s) => s,
        Err(tweak_rt::Error::State) => {
            println!("net: the network service is already running");
            return 0;
        }
        Err(e) => {
            println!("net: service: {}", e.as_str());
            return 1;
        }
    };
    let base = shm.ptr();
    unsafe { BASE = base as usize };
    a32(base, MAGIC).store(MAGIC_VALUE, Ordering::Release);
    tweak_rt::io::set_stdout_hook(Some(ring_write));
    let beat = |b: *mut u8| a64(b, BEAT).store(time::ticks(), Ordering::Release);
    beat(base);

    let mut net: Option<crate::Net> = None;
    let mut remote: Option<crate::remote::Remote> = None;
    let mut token_try = 0u64;
    let mut sshd: Option<crate::sshd::Sshd> = None;
    // Other programs' TCP connections (tweak_rt::sock): the section exists
    // as long as the service, so a client never waits on a missing name.
    let mut sockd = crate::sockd::Sockd::new();
    let mut sshd_try = 0u64;
    unsafe {
        BG_SSHD = core::ptr::addr_of_mut!(sshd);
        BG_SOCKD = core::ptr::addr_of_mut!(sockd);
    }
    loop {
        beat(base);
        if a32(base, QUIT).load(Ordering::Acquire) != 0 {
            println!("net: network service stopped");
            return 0;
        }
        // Bring the network up (again, after a lost link).
        if net.is_none() {
            a32(base, STATE).store(STARTING, Ordering::Release);
            let st = crate::load_conf().ok().flatten();
            match crate::Net::up(st.as_ref()) {
                Ok(n) => {
                    net = Some(n);
                    a32(base, STATE).store(READY, Ordering::Release);
                    println!("net: connected; the connection stays up (net down stops it)");
                    tweak_rt::log!("net: service connected");
                    if remote.is_none() {
                        remote = crate::remote::Remote::new();
                    }
                }
                Err(e) if retry => {
                    println!("net: {}; trying again in 30 s", e);
                    tweak_rt::log!("net: service: {}; trying again in 30 s", e);
                    a32(base, STATE).store(FAILED, Ordering::Release);
                    let end = time::ticks() + RETRY_TICKS;
                    while time::ticks() < end {
                        beat(base);
                        if a32(base, QUIT).load(Ordering::Acquire) != 0 {
                            break;
                        }
                        time::sleep_ticks(5);
                    }
                    continue;
                }
                Err(e) => {
                    println!("net: {}", e);
                    a32(base, STATE).store(FAILED, Ordering::Release);
                    // Long enough for a waiting client to read the error.
                    let end = time::ticks() + 1000;
                    while time::ticks() < end {
                        beat(base);
                        time::sleep_ticks(5);
                    }
                    return 1;
                }
            }
        }
        let n = net.as_mut().unwrap();
        n.poll();
        // A request?
        let req = a32(base, REQ_SEQ).load(Ordering::Acquire);
        if req != a32(base, RESP_SEQ).load(Ordering::Acquire) {
            let len = (a32(base, REQ_LEN).load(Ordering::Acquire) as usize).min(REQ_MAX);
            let raw = unsafe { core::slice::from_raw_parts(base.add(REQ), len) };
            let text = String::from_utf8_lossy(raw).into_owned();
            let args: Vec<&str> = text.split('\0').filter(|a| !a.is_empty()).collect();
            // 0.20.2: new remote-link settings, taken without restarting the
            // service (a restart drops every SSH session, the one that typed
            // `net remote` included). None when the link was turned off.
            if args.first().copied() == Some("remote-reload") {
                remote = crate::remote::Remote::new();
                if remote.is_none() {
                    println!("net: remote link: off");
                }
                a32(base, EXIT).store(0, Ordering::Release);
                a32(base, RESP_SEQ).store(req, Ordering::Release);
                continue;
            }
            let code = match handle(n, &args) {
                Ok(()) => 0,
                Err(e) => {
                    println!("net: {}", e);
                    1
                }
            };
            // A remote link set up by this request starts now.
            if remote.is_none() {
                remote = crate::remote::Remote::new();
            }
            a32(base, EXIT).store(code, Ordering::Release);
            a32(base, RESP_SEQ).store(req, Ordering::Release);
        }
        if let Some(r) = remote.as_mut() {
            r.tick(n);
        } else if time::ticks() >= token_try
            && let Ok(url) = fs::read_to_string(TOKEN_URL)
        {
            // First boot of an image set up for the remote link.
            token_try = time::ticks() + RETRY_TICKS;
            let url = url.trim();
            match token_from_url(n, url, None) {
                Ok(()) => {
                    let _ = fs::remove(TOKEN_URL);
                    remote = crate::remote::Remote::new();
                }
                Err(e) => println!(
                    "net: remote link: token from {}: {}; trying again in 30 s",
                    url, e
                ),
            }
        }
        if let Some(sd) = sockd.as_mut() {
            sd.tick(n);
        }
        // The SSH server, once authorized_keys exists (checked every 30 s).
        match sshd.as_mut() {
            Some(s) => s.tick(n),
            None if time::ticks() >= sshd_try => {
                sshd_try = time::ticks() + RETRY_TICKS;
                if fs::stat(crate::sshd::KEYS).is_ok() {
                    sshd = crate::sshd::Sshd::new(n);
                    if sshd.is_none() {
                        tweak_rt::log!(
                            "net: ssh: not started (no usable key in {})",
                            crate::sshd::KEYS
                        );
                    }
                }
            }
            None => {}
        }
        if !n.phy.nic.link().0 {
            println!("net: the link is down; reconnecting");
            sshd = None;
            if let Some(sd) = sockd.as_mut() {
                sd.network_lost();
            }
            net = None;
            continue;
        }
        time::sleep_ticks(1);
    }
}

/// One client request on the running connection.
fn handle(n: &mut crate::Net, args: &[&str]) -> Result<(), String> {
    let mut pos = Vec::new();
    let mut opts = crate::GetOptions {
        out: None,
        ca: None,
    };
    let saved_dns = n.dns_servers.clone();
    let mut i = 0;
    while i < args.len() {
        match (args[i], args.get(i + 1)) {
            ("-o", Some(v)) => {
                opts.out = Some(String::from(*v));
                i += 2;
            }
            ("--ca", Some(v)) => {
                opts.ca = Some(String::from(*v));
                i += 2;
            }
            ("--dns", Some(v)) => {
                n.dns_servers = crate::parse_dns(v)?;
                i += 2;
            }
            (a, _) => {
                pos.push(a);
                i += 1;
            }
        }
    }
    let r = match (pos.first().copied(), pos.get(1).copied()) {
        (None, _) | (Some("up"), _) => {
            status(n);
            Ok(())
        }
        (Some("dns"), Some(name)) => n.resolve(name).map(|_| ()),
        (Some("remote-token-url"), Some(url)) => token_from_url(n, url, pos.get(2).copied()),
        (Some("get"), Some(url)) => crate::get(n, url, &opts),
        (Some("ssh"), _) => {
            match unsafe { (*core::ptr::addr_of!(crate::sshd::FINGERPRINT)).as_ref() } {
                Some(fp) => println!("net: ssh: listening on port 22, host key {}", fp),
                None if fs::stat(crate::sshd::KEYS).is_ok() => {
                    println!("net: ssh: starting (within 30 s)")
                }
                None => println!(
                    "net: ssh: off; put your public key (ssh-ed25519 ...) in {} to turn it on",
                    crate::sshd::KEYS
                ),
            }
            Ok(())
        }
        _ => Err(
            "usage: net | net up | net down | net dns NAME | net get URL [-o FILE] [--ca FILE]"
                .into(),
        ),
    };
    n.dns_servers = saved_dns;
    r
}

/// `net remote --token-url URL`: the token from a file (on the user's own
/// web space), so nobody types 93 characters into a VNC console. The file
/// should be deleted once this has run.
fn token_from_url(n: &mut crate::Net, url: &str, repo: Option<&str>) -> Result<(), String> {
    const TMP: &str = "/TweakOS/Config/remote.token.tmp";
    let opts = crate::GetOptions {
        out: Some(String::from(TMP)),
        ca: None,
    };
    let got = crate::get(n, url, &opts);
    let text = fs::read_to_string(TMP).unwrap_or_default();
    let _ = fs::remove(TMP);
    got?;
    let token = text.trim();
    if !(token.starts_with("github_pat_") || token.starts_with("ghp_"))
        || token.contains(char::is_whitespace)
    {
        return Err(
            "that file does not hold a GitHub token (it should be just the token, github_pat_...)"
                .into(),
        );
    }
    let mut args = alloc::vec!["--token", token];
    if let Some(r) = repo {
        args.push("--repo");
        args.push(r);
    }
    crate::remote::setup(&args)?;
    println!("net: token saved; you can delete the file now");
    Ok(())
}

fn status(n: &mut crate::Net) {
    let addr = n
        .iface
        .ipv4_addr()
        .map(|a| format!("{}", a))
        .unwrap_or_else(|| "none".into());
    println!(
        "net: up on the {}: address {} gateway {} dns {}",
        n.phy.nic.name(),
        addr,
        n.gateway
            .map(|g| format!("{}", g))
            .unwrap_or_else(|| "none".into()),
        n.dns_servers
            .iter()
            .map(|d| format!("{}", d))
            .collect::<Vec<_>>()
            .join(" ")
    );
}

// ------------------------------------------------------------- client

fn net_path() -> String {
    format!("{}:/TweakOS/System/net", fs::root_volume())
}

/// Opens the running service, or starts one and waits for its section.
fn connect(started: &mut bool) -> Result<Shared, String> {
    if let Ok(s) = Shared::open(NAME, SIZE) {
        return Ok(s);
    }
    let path = net_path();
    let root = format!("TWEAKOS_ROOT={}", fs::root_volume());
    tweak_rt::process::Command::new(&path)
        .arg("service")
        .env(&root)
        .spawn()
        .map_err(|e| {
            format!(
                "could not start the network service ({}): {}",
                path,
                e.as_str()
            )
        })?;
    *started = true;
    let end = time::ticks() + 300;
    loop {
        if let Ok(s) = Shared::open(NAME, SIZE) {
            return Ok(s);
        }
        if time::ticks() >= end {
            return Err("the network service did not start".into());
        }
        time::sleep_ticks(2);
    }
}

/// Prints what the ring holds.
fn drain(base: *mut u8) {
    let head = a32(base, HEAD).load(Ordering::Acquire);
    let mut tail = a32(base, TAIL).load(Ordering::Acquire);
    if head == tail {
        return;
    }
    let mut out = Vec::new();
    while tail != head {
        out.push(unsafe { *base.add(RING + tail as usize % RING_LEN) });
        tail = tail.wrapping_add(1);
    }
    a32(base, TAIL).store(tail, Ordering::Release);
    print!("{}", String::from_utf8_lossy(&out));
}

/// Waits for the service while printing its output; Err if it stopped
/// answering (its heartbeat froze for `limit` ticks).
fn alive(base: *mut u8, last: &mut (u64, u64), limit: u64) -> Result<(), String> {
    let b = a64(base, BEAT).load(Ordering::Acquire);
    let now = time::ticks();
    if b != last.0 {
        *last = (b, now);
    } else if now - last.1 > limit {
        return Err("the network service stopped answering".into());
    }
    Ok(())
}

/// Runs `args` (after `net`) on the service. The exit code.
pub fn request(args: &[&str]) -> i32 {
    match request_inner(args) {
        Ok(code) => code,
        Err(e) => {
            println!("net: {}", e);
            1
        }
    }
}

fn request_inner(args: &[&str]) -> Result<i32, String> {
    let mut started = false;
    let shm = connect(&mut started)?;
    let base = shm.ptr();
    let mutex = Mutex::open(MUTEX).map_err(|e| format!("the network service: {}", e.as_str()))?;
    if !mutex
        .lock(Some(12000))
        .map_err(|e| format!("the network service: {}", e.as_str()))?
    {
        return Err("the network service is busy".into());
    }
    let r = (|| {
        // A new client reads only its own output, unless it just started the
        // service (then it shows the connection coming up).
        if !started {
            let head = a32(base, HEAD).load(Ordering::Acquire);
            a32(base, TAIL).store(head, Ordering::Release);
        }
        let mut last = (u64::MAX, time::ticks());
        loop {
            drain(base);
            match a32(base, STATE).load(Ordering::Acquire) {
                READY => break,
                FAILED => {
                    time::sleep_ticks(10);
                    drain(base);
                    return Ok(1);
                }
                _ => {}
            }
            // Bringing the network up (a Wi-Fi join) does not poll the stack.
            alive(base, &mut last, 9000)?;
            time::sleep_ticks(2);
        }
        // The request: arguments separated by NUL.
        let mut req = Vec::new();
        for a in args {
            req.extend_from_slice(a.as_bytes());
            req.push(0);
        }
        if req.len() > REQ_MAX {
            return Err("command too long".into());
        }
        unsafe { core::ptr::copy_nonoverlapping(req.as_ptr(), base.add(REQ), req.len()) };
        a32(base, REQ_LEN).store(req.len() as u32, Ordering::Release);
        let seq = a32(base, REQ_SEQ).load(Ordering::Acquire).wrapping_add(1);
        a32(base, REQ_SEQ).store(seq, Ordering::Release);
        loop {
            drain(base);
            if a32(base, RESP_SEQ).load(Ordering::Acquire) == seq {
                drain(base);
                return Ok(a32(base, EXIT).load(Ordering::Acquire) as i32);
            }
            alive(base, &mut last, 500)?;
            time::sleep_ticks(1);
        }
    })();
    mutex.unlock();
    r
}

/// Stops the running service (if any) and waits for it to go.
pub fn stop(verbose: bool) -> bool {
    let Ok(shm) = Shared::open(NAME, SIZE) else {
        if verbose {
            println!("net: the network service is not running");
        }
        return false;
    };
    a32(shm.ptr(), QUIT).store(1, Ordering::Release);
    drop(shm);
    let end = time::ticks() + 500;
    while time::ticks() < end {
        if Shared::open(NAME, SIZE).is_err() {
            if verbose {
                println!("net: network service stopped");
            }
            return true;
        }
        time::sleep_ticks(5);
    }
    if verbose {
        println!("net: the network service did not stop within 5 s");
    }
    true
}
