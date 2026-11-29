//! Opt-in, single-session SSH interoperability probe. Not a production daemon.
//! The net service owns the NIC; no second driver or Linux ABI is involved.
use alloc::{format, string::String, vec};
use core::{future::Future, pin::pin, task::{Context, Poll, Waker}};
use embedded_io_async::{ErrorType, Read, Write};
use rand::{rngs::StdRng, SeedableRng};
use smoltcp::socket::tcp;
use tweak_rt::{fs, println, time};
use zssh::{AuthMethod, Behavior, PublicKey, Request, SecretKey, Transport};
use zssh::ed25519_dalek::{SigningKey, VerifyingKey};
use crate::{Net, Stream, Tcp};

const AUTH: &str = "/TweakOS/Config/ssh-authorized.hex";
const HOST: &str = "/TweakOS/Config/ssh-host.hex";

fn key_file(path: &str) -> Result<[u8; 32], String> {
    let raw = fs::read_to_string(path).map_err(|e| format!("{}: {}", path, e.as_str()))?;
    let t = raw.trim().as_bytes();
    if t.len() != 64 { return Err(format!("{} must contain exactly 64 hex digits", path)); }
    fn nibble(b: u8) -> Option<u8> {
        match b { b'0'..=b'9' => Some(b-b'0'), b'a'..=b'f' => Some(b-b'a'+10),
                  b'A'..=b'F' => Some(b-b'A'+10), _ => None }
    }
    let mut out = [0; 32];
    for (i, p) in t.chunks_exact(2).enumerate() {
        let a = nibble(p[0]).ok_or_else(|| String::from("invalid key hex"))?;
        let b = nibble(p[1]).ok_or_else(|| String::from("invalid key hex"))?;
        out[i] = (a << 4) | b;
    }
    Ok(out)
}

#[derive(Debug)]
struct IoError;
impl embedded_io_async::Error for IoError {
    fn kind(&self) -> embedded_io_async::ErrorKind { embedded_io_async::ErrorKind::Other }
}
struct Wire<'a> { tcp: Tcp<'a>, deadline: u64 }
impl ErrorType for Wire<'_> { type Error = IoError; }
impl Read for Wire<'_> {
    async fn read(&mut self, buf: &mut [u8]) -> Result<usize, IoError> {
        if buf.is_empty() { return Ok(0); }
        loop {
            if time::ticks() >= self.deadline { return Err(IoError); }
            self.tcp.net.poll();
            let s = self.tcp.net.sockets.get_mut::<tcp::Socket>(self.tcp.h);
            if s.can_recv() { return s.recv_slice(buf).map_err(|_| IoError); }
            if !s.may_recv() { return Ok(0); }
            time::sleep_ticks(1);
        }
    }
}
impl Write for Wire<'_> {
    async fn write(&mut self, buf: &[u8]) -> Result<usize, IoError> {
        if buf.is_empty() { return Ok(0); }
        loop {
            if time::ticks() >= self.deadline { return Err(IoError); }
            self.tcp.net.poll();
            let s = self.tcp.net.sockets.get_mut::<tcp::Socket>(self.tcp.h);
            if !s.may_send() { return Err(IoError); }
            if s.can_send() { return s.send_slice(buf).map_err(|_| IoError); }
            time::sleep_ticks(1);
        }
    }
    async fn flush(&mut self) -> Result<(), IoError> { self.tcp.net.poll(); Ok(()) }
}

struct Server<'a> { wire: Wire<'a>, rng: StdRng, host: SecretKey, allowed: PublicKey }
impl<'a> Behavior for Server<'a> {
    type Stream = Wire<'a>;
    fn stream(&mut self) -> &mut Self::Stream { &mut self.wire }
    type Random = StdRng;
    fn random(&mut self) -> &mut Self::Random { &mut self.rng }
    fn host_secret_key(&self) -> &SecretKey { &self.host }
    fn server_id(&self) -> &'static str { "SSH-2.0-TweakSSH_0.1-probe" }
    type User = ();
    fn allow_user(&mut self, name: &str, auth: &AuthMethod) -> Option<()> {
        match auth {
            AuthMethod::PublicKey(key) if name == "tweak" && *key == self.allowed => Some(()),
            _ => None,
        }
    }
    type Command = bool;
    fn parse_command(&mut self, command: &str) -> bool { command == "version" }
}

fn block_on<F: Future>(f: F) -> F::Output {
    let mut f = pin!(f);
    let mut cx = Context::from_waker(Waker::noop());
    loop {
        match f.as_mut().poll(&mut cx) {
            Poll::Ready(v) => return v,
            Poll::Pending => time::sleep_ticks(1),
        }
    }
}

pub fn probe(net: &mut Net) -> Result<(), String> {
    let allowed = VerifyingKey::from_bytes(&key_file(AUTH)?)
        .map_err(|_| String::from("invalid authorized Ed25519 key"))?;
    let host = SigningKey::from_bytes(&key_file(HOST)?);
    let mut seed = [0u8; 32];
    getrandom::getrandom(&mut seed).map_err(|_| String::from("secure randomness unavailable"))?;
    let rng = StdRng::from_seed(seed);
    let sock = tcp::Socket::new(tcp::SocketBuffer::new(vec![0; 65536]),
                               tcp::SocketBuffer::new(vec![0; 65536]));
    let h = net.sockets.add(sock);
    if net.sockets.get_mut::<tcp::Socket>(h).listen(2222).is_err() {
        net.sockets.remove(h);
        return Err("SSH probe could not listen on port 2222".into());
    }
    println!("TweakSSH: opt-in probe listening on TCP 2222 for 30 seconds");
    let deadline = time::ticks() + 30 * time::HZ;
    loop {
        net.poll();
        if net.sockets.get::<tcp::Socket>(h).state() == tcp::State::Established { break; }
        if time::ticks() >= deadline {
            net.sockets.remove(h);
            return Err("SSH probe timed out waiting for a connection".into());
        }
        time::sleep_ticks(1);
    }
    let server = Server {
        wire: Wire { tcp: Tcp { net, h }, deadline: time::ticks() + 20 * time::HZ },
        rng,
        host: SecretKey::Ed25519 { secret_key: host },
        allowed: PublicKey::Ed25519 { public_key: allowed },
    };
    let mut packet = vec![0u8; 65536];
    let mut transport = Transport::new(&mut packet, server);
    block_on(async {
        let mut ch = transport.accept().await.map_err(|_| String::from("SSH handshake/auth/channel failed"))?;
        match ch.request() {
            Request::Exec(true) => {
                ch.write_all_stdout(b"TweakSSH 0.1 native probe\n").await.map_err(|_| String::from("SSH write failed"))?;
                ch.exit(0).await.map_err(|_| String::from("SSH exit failed"))?;
            }
            _ => {
                ch.write_all_stderr(b"Only the version command is enabled in this probe.\n").await.map_err(|_| String::from("SSH write failed"))?;
                ch.exit(64).await.map_err(|_| String::from("SSH exit failed"))?;
            }
        }
        Ok(())
    })
}
