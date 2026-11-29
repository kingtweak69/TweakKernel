//! nc: a TCP connection from the command line, through the network
//! service's sockets (tweak_rt::sock).
//!
//!   nc HOST PORT [TEXT]   connect, send TEXT (\r \n \t escapes), print what
//!                         comes back until the other side closes
//!   nc -r HOST            look a name up

#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec::Vec;
use tweak_rt::sock::{TcpStream, resolve};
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
    let (Some(host), Some(port)) = (
        args.first(),
        args.get(1).and_then(|p| p.parse::<u16>().ok()),
    ) else {
        println!("usage: nc HOST PORT [TEXT] | nc -r HOST");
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
