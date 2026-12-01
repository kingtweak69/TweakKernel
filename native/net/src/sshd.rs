//! The SSH server: `ssh` from any machine into TweakShell.
//!
//! Runs inside the network service (it owns the network), on port 22, as
//! soon as /TweakOS/Config/ssh/authorized_keys exists. SSH-2 with one
//! modern suite, the one OpenSSH prefers:
//!
//! - key exchange curve25519-sha256 (RFC 8731), with OpenSSH's strict key
//!   exchange (the Terrapin fix) when the client offers it;
//! - host key ssh-ed25519, made on first start and kept in
//!   /TweakOS/Config/ssh/host_ed25519.pk8;
//! - cipher chacha20-poly1305@openssh.com (ring's implementation);
//! - login by public key only (ssh-ed25519 keys listed one per line in
//!   authorized_keys, as OpenSSH writes them). No passwords: a server on
//!   a public address gets password-guessing bots within minutes.
//!
//! A session runs `tsh --stdio`, which echoes and edits lines itself; the
//! server only turns its `\n` into `\r\n` for the client's terminal. `ssh
//! host command` runs the command and returns its exit status.

use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

use ring::aead::chacha20_poly1305_openssh::{KEY_LEN, OpeningKey, SealingKey, TAG_LEN};
use ring::agreement::{self, EphemeralPrivateKey, X25519};
use ring::digest::{Context, SHA256, digest};
use ring::rand::SystemRandom;
use ring::signature::{ED25519, Ed25519KeyPair, KeyPair, UnparsedPublicKey};
use smoltcp::iface::SocketHandle;
use smoltcp::socket::tcp;
use tweak_rt::pipe;
use tweak_rt::process::{Child, Command};
use tweak_rt::{fs, log, println, time};

pub const KEYS: &str = "/TweakOS/Config/ssh/authorized_keys";
const DIR: &str = "/TweakOS/Config/ssh";
const HOST: &str = "/TweakOS/Config/ssh/host_ed25519.pk8";
const PORT: u16 = 22;
/// 0.20.2: a public VPS's port 22 is scanned all day. Room for bots and
/// you: when full, the oldest connection that has not logged in goes.
const MAX_CONNS: usize = 16;
/// Connections from one address that have not logged in yet.
const MAX_UNAUTHED_PER_ADDR: usize = 2;
/// How often authorized_keys is read again while logins are pending.
const KEYS_RELOAD_TICKS: u64 = 5 * time::HZ;
const LISTENERS: usize = 2;
/// Seconds a connection has to log in.
const LOGIN_TICKS: u64 = 15 * time::HZ;
const MAX_PACKET: usize = 35000;
const OUR_WINDOW: u32 = 1 << 20;
const OUR_MAX_PACKET: u32 = 32768;
const VERSION: &[u8] = b"SSH-2.0-TweakOS_1.0";

// Message numbers (RFC 4250).
const DISCONNECT: u8 = 1;
const IGNORE: u8 = 2;
const UNIMPLEMENTED: u8 = 3;
const DEBUG: u8 = 4;
const SERVICE_REQUEST: u8 = 5;
const SERVICE_ACCEPT: u8 = 6;
const EXT_INFO: u8 = 7;
const KEXINIT: u8 = 20;
const NEWKEYS: u8 = 21;
const KEX_ECDH_INIT: u8 = 30;
const KEX_ECDH_REPLY: u8 = 31;
const USERAUTH_REQUEST: u8 = 50;
const USERAUTH_FAILURE: u8 = 51;
const USERAUTH_SUCCESS: u8 = 52;
const USERAUTH_PK_OK: u8 = 60;
const GLOBAL_REQUEST: u8 = 80;
const REQUEST_FAILURE: u8 = 82;
const CHANNEL_OPEN: u8 = 90;
const CHANNEL_OPEN_CONFIRMATION: u8 = 91;
const CHANNEL_OPEN_FAILURE: u8 = 92;
const CHANNEL_WINDOW_ADJUST: u8 = 93;
const CHANNEL_DATA: u8 = 94;
const CHANNEL_EOF: u8 = 96;
const CHANNEL_CLOSE: u8 = 97;
const CHANNEL_REQUEST: u8 = 98;
const CHANNEL_SUCCESS: u8 = 99;
const CHANNEL_FAILURE: u8 = 100;

const KEX_ALGS: &[&str] = &["curve25519-sha256", "curve25519-sha256@libssh.org"];
const CIPHER: &str = "chacha20-poly1305@openssh.com";
const STRICT_S: &str = "kex-strict-s-v00@openssh.com";
const STRICT_C: &str = "kex-strict-c-v00@openssh.com";

/// The host key's fingerprint as `ssh` shows it (SHA256:...), once known.
pub static mut FINGERPRINT: Option<String> = None;

// ------------------------------------------------------------ encoding

fn put_u32(v: &mut Vec<u8>, x: u32) {
    v.extend_from_slice(&x.to_be_bytes());
}
fn put_str(v: &mut Vec<u8>, s: &[u8]) {
    put_u32(v, s.len() as u32);
    v.extend_from_slice(s);
}
/// An mpint from unsigned big-endian bytes.
fn put_mpint(v: &mut Vec<u8>, b: &[u8]) {
    let b = &b[b.iter().take_while(|&&x| x == 0).count()..];
    if b.first().is_some_and(|&x| x & 0x80 != 0) {
        put_u32(v, b.len() as u32 + 1);
        v.push(0);
    } else {
        put_u32(v, b.len() as u32);
    }
    v.extend_from_slice(b);
}

struct Rd<'a>(&'a [u8]);
impl<'a> Rd<'a> {
    fn u8(&mut self) -> Option<u8> {
        let (&b, rest) = self.0.split_first()?;
        self.0 = rest;
        Some(b)
    }
    fn u32(&mut self) -> Option<u32> {
        if self.0.len() < 4 {
            return None;
        }
        let v = u32::from_be_bytes([self.0[0], self.0[1], self.0[2], self.0[3]]);
        self.0 = &self.0[4..];
        Some(v)
    }
    fn bytes(&mut self, n: usize) -> Option<&'a [u8]> {
        if self.0.len() < n {
            return None;
        }
        let (a, b) = self.0.split_at(n);
        self.0 = b;
        Some(a)
    }
    fn str(&mut self) -> Option<&'a [u8]> {
        let n = self.u32()? as usize;
        self.bytes(n)
    }
    fn bool(&mut self) -> Option<bool> {
        Some(self.u8()? != 0)
    }
}

fn names(list: &[u8]) -> Vec<&[u8]> {
    list.split(|&b| b == b',')
        .filter(|n| !n.is_empty())
        .collect()
}

fn b64_decode(s: &str) -> Option<Vec<u8>> {
    let mut out = Vec::with_capacity(s.len() * 3 / 4);
    let (mut acc, mut bits) = (0u32, 0u32);
    for c in s.bytes() {
        let v = match c {
            b'A'..=b'Z' => c - b'A',
            b'a'..=b'z' => c - b'a' + 26,
            b'0'..=b'9' => c - b'0' + 52,
            b'+' => 62,
            b'/' => 63,
            b'=' => break,
            _ => return None,
        } as u32;
        acc = acc << 6 | v;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push((acc >> bits) as u8);
        }
    }
    Some(out)
}

fn b64(data: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut s = String::new();
    for c in data.chunks(3) {
        let n = (c[0] as u32) << 16
            | (*c.get(1).unwrap_or(&0) as u32) << 8
            | *c.get(2).unwrap_or(&0) as u32;
        s.push(T[(n >> 18) as usize & 63] as char);
        s.push(T[(n >> 12) as usize & 63] as char);
        if c.len() > 1 {
            s.push(T[(n >> 6) as usize & 63] as char);
        }
        if c.len() > 2 {
            s.push(T[n as usize & 63] as char);
        }
    }
    s
}

fn ed25519_blob(public: &[u8]) -> Vec<u8> {
    let mut b = Vec::new();
    put_str(&mut b, b"ssh-ed25519");
    put_str(&mut b, public);
    b
}

/// The ssh-ed25519 key blobs in an authorized_keys file.
fn load_keys() -> Vec<Vec<u8>> {
    let text = fs::read_to_string(KEYS).unwrap_or_default();
    let mut keys = Vec::new();
    for line in text.lines() {
        let mut w = line.split_whitespace();
        if w.next() != Some("ssh-ed25519") {
            continue;
        }
        if let Some(blob) = w.next().and_then(b64_decode) {
            let mut r = Rd(&blob);
            if r.str() == Some(b"ssh-ed25519") && r.str().is_some_and(|k| k.len() == 32) {
                keys.push(blob);
            }
        }
    }
    keys
}

// ------------------------------------------------------------ server

pub struct Sshd {
    host: Ed25519KeyPair,
    host_blob: Vec<u8>,
    listen: Vec<SocketHandle>,
    conns: Vec<Conn>,
    keys: Vec<Vec<u8>>,
    keys_at: u64,
}

fn listener(net: &mut crate::Net) -> Option<SocketHandle> {
    let mut s = tcp::Socket::new(
        tcp::SocketBuffer::new(vec![0; 64 * 1024]),
        tcp::SocketBuffer::new(vec![0; 128 * 1024]),
    );
    s.listen(PORT).ok()?;
    Some(net.sockets.add(s))
}

impl Sshd {
    /// Starts listening when authorized_keys exists (None otherwise).
    pub fn new(net: &mut crate::Net) -> Option<Sshd> {
        if load_keys().is_empty() {
            return None;
        }
        let rng = SystemRandom::new();
        let pk8 = match fs::File::open(HOST).and_then(|f| f.read_all()) {
            Ok(b) => b,
            Err(_) => {
                let doc = Ed25519KeyPair::generate_pkcs8(&rng).ok()?;
                let _ = fs::create_dir(DIR);
                let mut f = fs::File::create(HOST).ok()?;
                f.write_at(doc.as_ref(), 0).ok()?;
                doc.as_ref().to_vec()
            }
        };
        let host = match Ed25519KeyPair::from_pkcs8(&pk8) {
            Ok(k) => k,
            Err(_) => {
                println!("net: ssh: {} is not an Ed25519 key", HOST);
                log!("net: ssh: {} is not an Ed25519 key", HOST);
                return None;
            }
        };
        let host_blob = ed25519_blob(host.public_key().as_ref());
        let fp = format!("SHA256:{}", b64(digest(&SHA256, &host_blob).as_ref()));
        let mut listen = Vec::new();
        for _ in 0..LISTENERS {
            listen.push(listener(net)?);
        }
        println!("net: ssh: listening on port {}, host key {}", PORT, fp);
        log!("net: ssh: listening on port {}, host key {}", PORT, fp);
        unsafe { FINGERPRINT = Some(fp) };
        Some(Sshd {
            host,
            host_blob,
            listen,
            conns: Vec::new(),
            keys: Vec::new(),
            keys_at: 0,
        })
    }

    /// Called from the service loop.
    pub fn tick(&mut self, net: &mut crate::Net) {
        // Accepted connections leave the listening state: take them over
        // and listen again.
        for i in 0..self.listen.len() {
            let h = self.listen[i];
            let st = net.sockets.get::<tcp::Socket>(h).state();
            if st == tcp::State::Listen {
                continue;
            }
            let peer = net
                .sockets
                .get::<tcp::Socket>(h)
                .remote_endpoint()
                .map(|ep| ep.addr);
            let waiting_from_peer = self
                .conns
                .iter()
                .filter(|c| !c.authed && c.peer.is_some() && c.peer == peer)
                .count();
            if self.conns.len() >= MAX_CONNS {
                // Full: the oldest connection still logging in makes room.
                if let Some(old) = self.conns.iter().position(|c| !c.authed) {
                    let c = self.conns.remove(old);
                    c.finish(net);
                }
            }
            if st == tcp::State::Closed {
                net.sockets.remove(h);
            } else if self.conns.len() >= MAX_CONNS || waiting_from_peer >= MAX_UNAUTHED_PER_ADDR {
                net.sockets.get_mut::<tcp::Socket>(h).abort();
                net.poll();
                net.sockets.remove(h);
            } else {
                if let Some(ep) = net.sockets.get::<tcp::Socket>(h).remote_endpoint() {
                    log!("net: ssh: connection from {}", ep);
                }
                let mut c = Conn::new(h);
                c.peer = peer;
                self.conns.push(c);
            }
            match listener(net) {
                Some(n) => self.listen[i] = n,
                None => return,
            }
        }
        // authorized_keys while logins are pending, read again at most
        // every few seconds (bots keep logins pending all day).
        if self.conns.iter().any(|c| !c.authed) && time::ticks() >= self.keys_at {
            self.keys = load_keys();
            self.keys_at = time::ticks() + KEYS_RELOAD_TICKS;
        }
        let keys = &self.keys;
        let mut i = 0;
        while i < self.conns.len() {
            let c = &mut self.conns[i];
            if let Err(e) = c.pump(net, &self.host, &self.host_blob, keys) {
                c.fail(net, &e);
            }
            if c.done {
                let c = self.conns.remove(i);
                c.finish(net);
            } else {
                i += 1;
            }
        }
    }
}

// ------------------------------------------------------------ connection

struct Shell {
    child: Child,
    out: pipe::Reader,
    input: Option<pipe::Writer>,
    eof: bool,
}

struct Channel {
    peer: u32,
    remote_window: u64,
    remote_max: u32,
    local_window: u32,
    shell: Option<Shell>,
    pty: bool,
    /// The client terminal's size (pty-req), 0 when not given.
    cols: u32,
    rows: u32,
    closed_sent: bool,
    /// Shell output not yet sent (the client's window was full).
    pending: Vec<u8>,
}

struct Conn {
    h: SocketHandle,
    inbuf: Vec<u8>,
    outbuf: Vec<u8>,
    version_done: bool,
    v_c: Vec<u8>,
    i_c: Vec<u8>,
    i_s: Vec<u8>,
    kex_sent: bool,
    session_id: Option<Vec<u8>>,
    seq_in: u32,
    seq_out: u32,
    open: Option<OpeningKey>,
    seal: Option<SealingKey>,
    next_open: Option<OpeningKey>,
    strict: bool,
    first_kex_done: bool,
    authed: bool,
    fails: u32,
    chan: Option<Channel>,
    deadline: u64,
    done: bool,
    rng: SystemRandom,
    /// The client's address (one address may hold few pending logins).
    peer: Option<smoltcp::wire::IpAddress>,
}

impl Conn {
    fn new(h: SocketHandle) -> Conn {
        let mut c = Conn {
            h,
            inbuf: Vec::new(),
            outbuf: Vec::new(),
            version_done: false,
            v_c: Vec::new(),
            i_c: Vec::new(),
            i_s: Vec::new(),
            kex_sent: false,
            session_id: None,
            seq_in: 0,
            seq_out: 0,
            open: None,
            seal: None,
            next_open: None,
            strict: false,
            first_kex_done: false,
            authed: false,
            fails: 0,
            chan: None,
            deadline: time::ticks() + LOGIN_TICKS,
            done: false,
            rng: SystemRandom::new(),
            peer: None,
        };
        c.outbuf.extend_from_slice(VERSION);
        c.outbuf.extend_from_slice(b"\r\n");
        c.send_kexinit();
        c
    }

    fn fail(&mut self, net: &mut crate::Net, why: &str) {
        println!("net: ssh: {}", why);
        log!("net: ssh: {}", why);
        if self.version_done {
            let mut p = vec![DISCONNECT];
            put_u32(&mut p, 2); // protocol error
            put_str(&mut p, why.as_bytes());
            put_str(&mut p, b"");
            self.send(&p);
            self.flush(net);
        }
        self.done = true;
    }

    fn finish(mut self, net: &mut crate::Net) {
        if let Some(sh) = self.chan.as_mut().and_then(|c| c.shell.as_mut())
            && sh.child.status().ok().flatten().is_none()
        {
            let _ = sh.child.kill(1);
        }
        self.flush(net);
        net.sockets.get_mut::<tcp::Socket>(self.h).close();
        for _ in 0..10 {
            net.poll();
        }
        net.sockets.remove(self.h);
    }

    fn flush(&mut self, net: &mut crate::Net) {
        let s = net.sockets.get_mut::<tcp::Socket>(self.h);
        if !self.outbuf.is_empty()
            && s.can_send()
            && let Ok(n) = s.send_slice(&self.outbuf)
        {
            self.outbuf.drain(..n);
        }
    }

    /// Frames and (once keys are on) encrypts one packet.
    fn send(&mut self, payload: &[u8]) {
        let aligned = if self.seal.is_some() {
            1 + payload.len()
        } else {
            5 + payload.len()
        };
        let mut pad = 8 - aligned % 8;
        if pad < 4 {
            pad += 8;
        }
        let len = 1 + payload.len() + pad;
        let mut pkt = Vec::with_capacity(4 + len + TAG_LEN);
        put_u32(&mut pkt, len as u32);
        pkt.push(pad as u8);
        pkt.extend_from_slice(payload);
        let mut p = [0u8; 16];
        let _ = getrandom::getrandom(&mut p[..pad]);
        pkt.extend_from_slice(&p[..pad]);
        if let Some(k) = &self.seal {
            let mut tag = [0u8; TAG_LEN];
            k.seal_in_place(self.seq_out, &mut pkt, &mut tag);
            pkt.extend_from_slice(&tag);
        }
        self.seq_out = self.seq_out.wrapping_add(1);
        self.outbuf.extend_from_slice(&pkt);
    }

    /// The next whole packet's payload, if it has arrived.
    fn next_packet(&mut self) -> Result<Option<Vec<u8>>, String> {
        if self.inbuf.len() < 4 {
            return Ok(None);
        }
        let head = [self.inbuf[0], self.inbuf[1], self.inbuf[2], self.inbuf[3]];
        let len = match &self.open {
            Some(k) => u32::from_be_bytes(k.decrypt_packet_length(self.seq_in, head)),
            None => u32::from_be_bytes(head),
        } as usize;
        if !(5..=MAX_PACKET).contains(&len) {
            return Err(format!("bad packet length {}", len));
        }
        let tag = if self.open.is_some() { TAG_LEN } else { 0 };
        if self.inbuf.len() < 4 + len + tag {
            return Ok(None);
        }
        let mut pkt: Vec<u8> = self.inbuf.drain(..4 + len + tag).collect();
        let plain: Vec<u8> = match &self.open {
            Some(k) => {
                let mut t = [0u8; TAG_LEN];
                t.copy_from_slice(&pkt[4 + len..]);
                let body = &mut pkt[..4 + len];
                k.open_in_place(self.seq_in, body, &t)
                    .map_err(|_| String::from("a packet failed authentication"))?
                    .to_vec()
            }
            None => pkt[4..].to_vec(),
        };
        self.seq_in = self.seq_in.wrapping_add(1);
        let pad = plain[0] as usize;
        if pad < 4 || pad + 1 > plain.len() {
            return Err("bad padding".into());
        }
        Ok(Some(plain[1..plain.len() - pad].to_vec()))
    }

    fn send_kexinit(&mut self) {
        let mut p = vec![KEXINIT];
        let mut cookie = [0u8; 16];
        let _ = getrandom::getrandom(&mut cookie);
        p.extend_from_slice(&cookie);
        let kex = format!("{},{}", KEX_ALGS.join(","), STRICT_S);
        put_str(&mut p, kex.as_bytes());
        put_str(&mut p, b"ssh-ed25519");
        put_str(&mut p, CIPHER.as_bytes());
        put_str(&mut p, CIPHER.as_bytes());
        put_str(&mut p, b"hmac-sha2-256");
        put_str(&mut p, b"hmac-sha2-256");
        put_str(&mut p, b"none");
        put_str(&mut p, b"none");
        put_str(&mut p, b"");
        put_str(&mut p, b"");
        p.push(0);
        put_u32(&mut p, 0);
        self.i_s = p.clone();
        self.send(&p);
        self.kex_sent = true;
    }

    fn pump(
        &mut self,
        net: &mut crate::Net,
        host: &Ed25519KeyPair,
        host_blob: &[u8],
        keys: &[Vec<u8>],
    ) -> Result<(), String> {
        {
            let s = net.sockets.get_mut::<tcp::Socket>(self.h);
            if s.can_recv() {
                let mut buf = [0u8; 8192];
                while let Ok(n) = s.recv_slice(&mut buf) {
                    if n == 0 {
                        break;
                    }
                    self.inbuf.extend_from_slice(&buf[..n]);
                }
            }
            // (A just-accepted connection is still in SYN-RECEIVED, where
            // nothing can be received yet: wait for the handshake.)
            if s.state() == tcp::State::SynReceived {
                return Ok(());
            }
            if !s.is_open() || (!s.may_recv() && self.inbuf.is_empty()) {
                self.done = true;
                return Ok(());
            }
        }
        if !self.authed && time::ticks() > self.deadline {
            return Err("login took too long".into());
        }
        if !self.version_done {
            let Some(end) = self
                .inbuf
                .windows(2)
                .position(|w| w == b"\r\n")
                .or_else(|| self.inbuf.iter().position(|&b| b == b'\n'))
            else {
                if self.inbuf.len() > 4096 {
                    return Err("no SSH version line".into());
                }
                return Ok(());
            };
            let line: Vec<u8> = self.inbuf.drain(..end).collect();
            let skip = if self.inbuf.first() == Some(&b'\r') {
                2
            } else {
                1
            };
            self.inbuf.drain(..skip.min(self.inbuf.len()));
            if line.starts_with(b"SSH-2.0-") {
                self.v_c = line;
                self.version_done = true;
            }
            // Other lines before the version are allowed (and ignored).
            return Ok(());
        }
        while let Some(p) = self.next_packet()? {
            self.handle(&p, host, host_blob, keys)?;
            if self.done {
                return Ok(());
            }
        }
        self.shell_output()?;
        self.flush(net);
        Ok(())
    }

    fn handle(
        &mut self,
        p: &[u8],
        host: &Ed25519KeyPair,
        host_blob: &[u8],
        keys: &[Vec<u8>],
    ) -> Result<(), String> {
        let Some(&t) = p.first() else {
            return Err("empty packet".into());
        };
        // Strict key exchange: only key exchange messages until it is done.
        if self.strict && !self.first_kex_done && !matches!(t, KEXINIT | KEX_ECDH_INIT | NEWKEYS) {
            return Err(format!("message {} during the key exchange", t));
        }
        let mut r = Rd(&p[1..]);
        let bad = || String::from("malformed message");
        match t {
            DISCONNECT => self.done = true,
            IGNORE | DEBUG | UNIMPLEMENTED | EXT_INFO => {}
            KEXINIT => {
                r.bytes(16).ok_or_else(bad)?;
                let kex = names(r.str().ok_or_else(bad)?);
                let hostkey = names(r.str().ok_or_else(bad)?);
                let c2s = names(r.str().ok_or_else(bad)?);
                let s2c = names(r.str().ok_or_else(bad)?);
                if !kex
                    .iter()
                    .any(|k| KEX_ALGS.iter().any(|a| a.as_bytes() == *k))
                {
                    return Err("the client has no curve25519 key exchange".into());
                }
                if !hostkey.contains(&b"ssh-ed25519".as_slice()) {
                    return Err("the client does not accept ssh-ed25519 host keys".into());
                }
                if !c2s.contains(&CIPHER.as_bytes()) || !s2c.contains(&CIPHER.as_bytes()) {
                    return Err("the client does not offer chacha20-poly1305@openssh.com".into());
                }
                if !self.first_kex_done {
                    self.strict = kex.contains(&STRICT_C.as_bytes());
                    if self.strict && self.seq_in != 1 {
                        return Err("strict key exchange: KEXINIT was not the first message".into());
                    }
                }
                self.i_c = p.to_vec();
                if !self.kex_sent {
                    self.send_kexinit();
                }
            }
            KEX_ECDH_INIT => {
                if self.i_c.is_empty() {
                    return Err("ECDH_INIT before KEXINIT".into());
                }
                let q_c = r.str().ok_or_else(bad)?;
                if q_c.len() != 32 {
                    return Err("bad curve25519 public key".into());
                }
                let priv_key = EphemeralPrivateKey::generate(&X25519, &self.rng)
                    .map_err(|_| String::from("key exchange: no random numbers"))?;
                let q_s = priv_key
                    .compute_public_key()
                    .map_err(|_| String::from("key exchange"))?;
                let q_s = q_s.as_ref().to_vec();
                let shared = agreement::agree_ephemeral(
                    priv_key,
                    &agreement::UnparsedPublicKey::new(&X25519, q_c),
                    |k| k.to_vec(),
                )
                .map_err(|_| String::from("key exchange: bad client key"))?;
                let mut k = Vec::new();
                put_mpint(&mut k, &shared);
                let mut hdata = Vec::new();
                put_str(&mut hdata, &self.v_c);
                put_str(&mut hdata, VERSION);
                put_str(&mut hdata, &self.i_c);
                put_str(&mut hdata, &self.i_s);
                put_str(&mut hdata, host_blob);
                put_str(&mut hdata, q_c);
                put_str(&mut hdata, &q_s);
                hdata.extend_from_slice(&k);
                let h = digest(&SHA256, &hdata).as_ref().to_vec();
                let sid = self.session_id.get_or_insert_with(|| h.clone()).clone();
                let sig = host.sign(&h);
                let mut sig_blob = Vec::new();
                put_str(&mut sig_blob, b"ssh-ed25519");
                put_str(&mut sig_blob, sig.as_ref());
                let mut reply = vec![KEX_ECDH_REPLY];
                put_str(&mut reply, host_blob);
                put_str(&mut reply, &q_s);
                put_str(&mut reply, &sig_blob);
                self.send(&reply);
                self.send(&[NEWKEYS]);
                if self.strict {
                    self.seq_out = 0;
                }
                let derive = |letter: u8| -> [u8; KEY_LEN] {
                    let mut c = Context::new(&SHA256);
                    c.update(&k);
                    c.update(&h);
                    c.update(&[letter]);
                    c.update(&sid);
                    let k1 = c.finish();
                    let mut c = Context::new(&SHA256);
                    c.update(&k);
                    c.update(&h);
                    c.update(k1.as_ref());
                    let k2 = c.finish();
                    let mut out = [0u8; KEY_LEN];
                    out[..32].copy_from_slice(k1.as_ref());
                    out[32..].copy_from_slice(k2.as_ref());
                    out
                };
                self.seal = Some(SealingKey::new(&derive(b'D')));
                self.next_open = Some(OpeningKey::new(&derive(b'C')));
            }
            NEWKEYS => {
                let Some(k) = self.next_open.take() else {
                    return Err("NEWKEYS before the key exchange".into());
                };
                self.open = Some(k);
                if self.strict {
                    self.seq_in = 0;
                }
                self.first_kex_done = true;
                self.kex_sent = false;
                self.i_c.clear();
            }
            SERVICE_REQUEST => {
                let name = r.str().ok_or_else(bad)?;
                if name != b"ssh-userauth" || self.session_id.is_none() {
                    return Err("unknown service".into());
                }
                let mut a = vec![SERVICE_ACCEPT];
                put_str(&mut a, name);
                self.send(&a);
            }
            USERAUTH_REQUEST => {
                let user = r.str().ok_or_else(bad)?;
                let service = r.str().ok_or_else(bad)?;
                let method = r.str().ok_or_else(bad)?;
                if self.authed {
                    return Ok(());
                }
                if method == b"publickey" {
                    let has_sig = r.bool().ok_or_else(bad)?;
                    let alg = r.str().ok_or_else(bad)?;
                    let blob = r.str().ok_or_else(bad)?;
                    let known = alg == b"ssh-ed25519" && keys.iter().any(|k| k.as_slice() == blob);
                    if known && !has_sig {
                        let mut ok = vec![USERAUTH_PK_OK];
                        put_str(&mut ok, alg);
                        put_str(&mut ok, blob);
                        self.send(&ok);
                        return Ok(());
                    }
                    if known {
                        let sig_blob = r.str().ok_or_else(bad)?;
                        let mut sr = Rd(sig_blob);
                        let ok_alg = sr.str() == Some(b"ssh-ed25519");
                        let sig = sr.str().unwrap_or(&[]);
                        let mut kr = Rd(blob);
                        kr.str();
                        let public = kr.str().unwrap_or(&[]);
                        let mut data = Vec::new();
                        put_str(&mut data, self.session_id.as_deref().unwrap_or(&[]));
                        data.push(USERAUTH_REQUEST);
                        put_str(&mut data, user);
                        put_str(&mut data, service);
                        put_str(&mut data, b"publickey");
                        data.push(1);
                        put_str(&mut data, alg);
                        put_str(&mut data, blob);
                        if ok_alg
                            && UnparsedPublicKey::new(&ED25519, public)
                                .verify(&data, sig)
                                .is_ok()
                        {
                            self.authed = true;
                            println!("net: ssh: {} logged in", String::from_utf8_lossy(user));
                            log!("net: ssh: {} logged in", String::from_utf8_lossy(user));
                            self.send(&[USERAUTH_SUCCESS]);
                            return Ok(());
                        }
                    }
                }
                if method != b"none" {
                    self.fails += 1;
                    if self.fails > 6 {
                        return Err("too many failed logins".into());
                    }
                }
                let mut f = vec![USERAUTH_FAILURE];
                put_str(&mut f, b"publickey");
                f.push(0);
                self.send(&f);
            }
            _ if !self.authed => return Err(format!("message {} before login", t)),
            GLOBAL_REQUEST => {
                r.str().ok_or_else(bad)?;
                if r.bool().ok_or_else(bad)? {
                    self.send(&[REQUEST_FAILURE]);
                }
            }
            CHANNEL_OPEN => {
                let kind = r.str().ok_or_else(bad)?;
                let peer = r.u32().ok_or_else(bad)?;
                let window = r.u32().ok_or_else(bad)?;
                let max = r.u32().ok_or_else(bad)?;
                if kind != b"session" || self.chan.is_some() {
                    let mut f = vec![CHANNEL_OPEN_FAILURE];
                    put_u32(&mut f, peer);
                    put_u32(&mut f, 3); // unknown channel type
                    put_str(&mut f, b"one session per connection");
                    put_str(&mut f, b"");
                    self.send(&f);
                    return Ok(());
                }
                self.chan = Some(Channel {
                    peer,
                    remote_window: window as u64,
                    remote_max: max.clamp(1, OUR_MAX_PACKET),
                    local_window: OUR_WINDOW,
                    shell: None,
                    pty: false,
                    cols: 0,
                    rows: 0,
                    closed_sent: false,
                    pending: Vec::new(),
                });
                let mut c = vec![CHANNEL_OPEN_CONFIRMATION];
                put_u32(&mut c, peer);
                put_u32(&mut c, 0);
                put_u32(&mut c, OUR_WINDOW);
                put_u32(&mut c, OUR_MAX_PACKET);
                self.send(&c);
            }
            CHANNEL_REQUEST => {
                r.u32().ok_or_else(bad)?;
                let kind = r.str().ok_or_else(bad)?;
                let want = r.bool().ok_or_else(bad)?;
                let Some(ch) = self.chan.as_mut() else {
                    return Ok(());
                };
                let peer = ch.peer;
                let ok = match kind {
                    b"pty-req" => {
                        // TERM, then the size in characters (RFC 4254 6.2).
                        let _term = r.str();
                        let cols = r.u32().unwrap_or(0);
                        let rows = r.u32().unwrap_or(0);
                        if (10..1000).contains(&cols) && (5..1000).contains(&rows) {
                            ch.cols = cols;
                            ch.rows = rows;
                        }
                        ch.pty = true;
                        true
                    }
                    b"shell" | b"exec" if ch.shell.is_none() => {
                        let script = if kind == b"exec" {
                            let cmd = r.str().ok_or_else(bad)?;
                            Some(format!("{}\n", String::from_utf8_lossy(cmd)))
                        } else {
                            None
                        };
                        match spawn(script.as_deref(), ch.cols, ch.rows) {
                            Ok(sh) => {
                                ch.shell = Some(sh);
                                true
                            }
                            Err(e) => {
                                println!("net: ssh: {}", e);
                                log!("net: ssh: {}", e);
                                false
                            }
                        }
                    }
                    _ => false,
                };
                if want {
                    let mut m = vec![if ok { CHANNEL_SUCCESS } else { CHANNEL_FAILURE }];
                    put_u32(&mut m, peer);
                    self.send(&m);
                }
            }
            CHANNEL_DATA => {
                r.u32().ok_or_else(bad)?;
                let data = r.str().ok_or_else(bad)?;
                let mut adjust = None;
                if let Some(ch) = self.chan.as_mut() {
                    ch.local_window = ch.local_window.saturating_sub(data.len() as u32);
                    if let Some(w) = ch.shell.as_ref().and_then(|s| s.input.as_ref()) {
                        let _ = w.write_all(data);
                    }
                    if ch.local_window < OUR_WINDOW / 2 {
                        adjust = Some((ch.peer, OUR_WINDOW - ch.local_window));
                        ch.local_window = OUR_WINDOW;
                    }
                }
                if let Some((peer, add)) = adjust {
                    let mut m = vec![CHANNEL_WINDOW_ADJUST];
                    put_u32(&mut m, peer);
                    put_u32(&mut m, add);
                    self.send(&m);
                }
            }
            CHANNEL_WINDOW_ADJUST => {
                r.u32().ok_or_else(bad)?;
                let add = r.u32().ok_or_else(bad)?;
                if let Some(ch) = self.chan.as_mut() {
                    ch.remote_window += add as u64;
                }
            }
            CHANNEL_EOF => {
                if let Some(sh) = self.chan.as_mut().and_then(|c| c.shell.as_mut()) {
                    sh.input = None;
                }
            }
            CHANNEL_CLOSE => {
                if let Some(ch) = self.chan.take() {
                    if !ch.closed_sent {
                        let mut m = vec![CHANNEL_CLOSE];
                        put_u32(&mut m, ch.peer);
                        self.send(&m);
                    }
                    if let Some(sh) = ch.shell
                        && sh.child.status().ok().flatten().is_none()
                    {
                        let _ = sh.child.kill(1);
                    }
                }
            }
            CHANNEL_SUCCESS | CHANNEL_FAILURE => {}
            _ => {
                let mut m = vec![UNIMPLEMENTED];
                put_u32(&mut m, self.seq_in.wrapping_sub(1));
                self.send(&m);
            }
        }
        Ok(())
    }

    /// The shell's output to the client, within its window; its exit ends
    /// the channel.
    fn shell_output(&mut self) -> Result<(), String> {
        if self.outbuf.len() > 256 * 1024 {
            return Ok(()); // the client is slow: wait
        }
        let Some(ch) = self.chan.as_mut() else {
            return Ok(());
        };
        let Some(sh) = ch.shell.as_mut() else {
            return Ok(());
        };
        // Read what the shell wrote (keeping at most 64 KiB waiting).
        let mut buf = [0u8; 8192];
        while !sh.eof && ch.pending.len() < 64 * 1024 {
            match pipe::try_read_raw(sh.out.0.raw(), &mut buf) {
                Ok(Some(0)) | Err(_) => sh.eof = true,
                Ok(Some(n)) => {
                    for &b in &buf[..n] {
                        if b == b'\n' && ch.pty {
                            ch.pending.push(b'\r');
                        }
                        ch.pending.push(b);
                    }
                }
                Ok(None) => break,
            }
        }
        // Send it as far as the client's window allows.
        let mut msgs: Vec<Vec<u8>> = Vec::new();
        while !ch.pending.is_empty() && ch.remote_window > 0 {
            let n = ch
                .pending
                .len()
                .min(ch.remote_max as usize)
                .min(ch.remote_window as usize);
            let mut m = vec![CHANNEL_DATA];
            put_u32(&mut m, ch.peer);
            put_str(&mut m, &ch.pending[..n]);
            msgs.push(m);
            ch.pending.drain(..n);
            ch.remote_window -= n as u64;
        }
        // The shell is gone and everything it wrote has been sent.
        let mut end = None;
        if sh.eof
            && ch.pending.is_empty()
            && !ch.closed_sent
            && let Some(st) = sh.child.status().ok().flatten()
        {
            end = Some((ch.peer, st.code as u32));
            ch.closed_sent = true;
        }
        for m in msgs {
            self.send(&m);
        }
        if let Some((peer, code)) = end {
            let mut m = vec![CHANNEL_REQUEST];
            put_u32(&mut m, peer);
            put_str(&mut m, b"exit-status");
            m.push(0);
            put_u32(&mut m, code);
            self.send(&m);
            let mut m = vec![CHANNEL_EOF];
            put_u32(&mut m, peer);
            self.send(&m);
            let mut m = vec![CHANNEL_CLOSE];
            put_u32(&mut m, peer);
            self.send(&m);
        }
        Ok(())
    }
}

/// `tsh --stdio`: interactive, or running `script` and exiting.
fn spawn(script: Option<&str>, cols: u32, rows: u32) -> Result<Shell, String> {
    let (in_rd, in_wr) = pipe::pipe().map_err(|e| format!("pipe: {}", e.as_str()))?;
    let (out_rd, out_wr) = pipe::pipe().map_err(|e| format!("pipe: {}", e.as_str()))?;
    let root = fs::root_volume();
    let path = format!("{}:/TweakOS/System/tsh", root);
    let root_env = format!("TWEAKOS_ROOT={}", root);
    // The terminal's size, for programs that draw full-screen (Claude Code
    // through TweakWin's console).
    let cols_env = format!("TWEAKWIN_COLUMNS={}", cols);
    let rows_env = format!("TWEAKWIN_LINES={}", rows);
    let mut cmd = Command::new(&path);
    cmd.arg("--stdio").env("TWEAKOS=native").env(&root_env);
    if cols != 0 && rows != 0 {
        cmd.env(&cols_env).env(&rows_env);
    }
    let child = cmd
        .handle(0, in_rd.0.raw())
        .handle(1, out_wr.0.raw())
        .handle(2, out_wr.0.raw())
        .spawn()
        .map_err(|e| format!("{}: {}", path, e.as_str()))?;
    drop(in_rd);
    drop(out_wr);
    let input = match script {
        Some(s) => {
            let _ = in_wr.write_all(s.as_bytes());
            None // closed: tsh exits after the command
        }
        None => Some(in_wr),
    };
    Ok(Shell {
        child,
        out: out_rd,
        input,
        eof: false,
    })
}
