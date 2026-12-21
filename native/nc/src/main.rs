//! nc: a TCP connection (or UDP datagram) from the command line, through the network
//! service's sockets (tweak_rt::sock).
//!
//!   nc HOST PORT [TEXT]   connect, send TEXT (\r \n \t escapes), print what
//!                         comes back until the other side closes
//!   nc -r HOST            look a name up
//!   nc -u HOST PORT TEXT  send TEXT as one UDP datagram, print the answer
//!   nc -ut                UDP between two sockets on this machine

#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec::Vec;
use tweak_rt::sock::{DGRAM_MAX, TcpStream, UdpSocket, resolve};
use tweak_rt::time;
use tweak_rt::{print, println};

fn unescape(s: &str) -> Vec<u8> {
    let mut out = Vec::new();
    let mut it = s.bytes();
    while let Some(b) = it.next() {
        if b != b'\\' {
            out.push(b);
            continue;
        }
        match it.next() {
            Some(b'r') => out.push(b'\r'),
            Some(b'n') => out.push(b'\n'),
            Some(b't') => out.push(b'\t'),
            Some(c) => out.push(c),
            None => out.push(b'\\'),
        }
    }
    out
}

/// Waits up to 3 s for a datagram.
fn answer(
    u: &mut UdpSocket,
    buf: &mut [u8; DGRAM_MAX],
) -> Result<(usize, [u8; 4], u16), alloc::string::String> {
    let end = time::ticks() + 3 * time::HZ;
    while time::ticks() < end {
        if let Some(r) = u.try_recv(buf)? {
            return Ok(r);
        }
        time::sleep_ticks(1);
    }
    Err("no answer in 3 s".into())
}

fn udp(host: &str, port: u16, text: &str) -> Result<(), alloc::string::String> {
    let a = resolve(host)?;
    let mut u = UdpSocket::bind(0)?;
    u.send_to(&unescape(text), a, port)?;
    let mut buf = [0u8; DGRAM_MAX];
    let (n, f, p) = answer(&mut u, &mut buf)?;
    println!(
        "nc: {} bytes from {}.{}.{}.{}:{}: {}",
        n,
        f[0],
        f[1],
        f[2],
        f[3],
        p,
        alloc::string::String::from_utf8_lossy(&buf[..n])
    );
    Ok(())
}

/// Two sockets here: every size arrives whole, in order, from the right
/// port, and a taken port is refused.
fn udp_self() -> Result<(), alloc::string::String> {
    let mut a = UdpSocket::bind(0)?;
    let mut b = UdpSocket::bind(0)?;
    if UdpSocket::bind(b.port()).is_ok() {
        return Err("a port in use was given out twice".into());
    }
    let mut buf = [0u8; DGRAM_MAX];
    let mut total = 0;
    for k in 0..200usize {
        let len = (k * 37) % (DGRAM_MAX + 1);
        let data: Vec<u8> = (0..len).map(|i| (i * 7 + k) as u8).collect();
        if !a.send_to(&data, [127, 0, 0, 1], b.port())? {
            return Err("the send ring is full".into());
        }
        let (n, from, port) = answer(&mut b, &mut buf)?;
        if n != len || buf[..n] != data[..] || port != a.port() || from != [127, 0, 0, 1] {
            return Err(alloc::format!("datagram {} arrived wrong", k));
        }
        total += n;
    }
    println!("nc: udp: 200 datagrams, {} bytes, all correct", total);
    Ok(())
}

fn main() -> i32 {
    let args: Vec<&str> = tweak_rt::start::args().skip(1).collect();
    if args.first() == Some(&"-r") && args.len() == 2 {
        return match resolve(args[1]) {
            Ok(a) => {
                println!("nc: {} is {}.{}.{}.{}", args[1], a[0], a[1], a[2], a[3]);
                0
            }
            Err(e) => {
                println!("nc: {}", e);
                1
            }
        };
    }
    let r = match args[..] {
        ["-ut"] => Some(udp_self()),
        ["-u", host, port, text] => port.parse().ok().map(|p| udp(host, p, text)),
        _ => None,
    };
    if let Some(r) = r {
        return match r {
            Ok(()) => 0,
            Err(e) => {
                println!("nc: {}", e);
                1
            }
        };
    }
    let (Some(host), Some(port)) = (
        args.first(),
        args.get(1).and_then(|p| p.parse::<u16>().ok()),
    ) else {
        println!("usage: nc HOST PORT [TEXT] | nc -r HOST | nc -u HOST PORT TEXT | nc -ut");
        return 2;
    };
    let mut s = match TcpStream::connect(host, port) {
        Ok(s) => s,
        Err(e) => {
            println!("nc: {}", e);
            return 1;
        }
    };
    let a = s.peer();
    println!(
        "nc: connected to {}.{}.{}.{}:{}",
        a[0], a[1], a[2], a[3], port
    );
    if let Some(text) = args.get(2) {
        if let Err(e) = s.write_all(&unescape(text)) {
            println!("nc: {}", e);
            return 1;
        }
    }
    let mut buf = [0u8; 4096];
    let mut total = 0usize;
    loop {
        match s.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => {
                total += n;
                print!("{}", alloc::string::String::from_utf8_lossy(&buf[..n]));
            }
            Err(e) => {
                println!("nc: {}", e);
                return 1;
            }
        }
    }
    println!("\nnc: {} bytes received", total);
    0
}

tweak_rt::entry!(main);
