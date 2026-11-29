//! TCP for any TweakOS program, through the network service.
//!
//! The network service (`net service`) owns the network chip and the
//! TCP/IP stack, so other programs reach the network through it: a named
//! section, `net.sockets`, holds socket slots. A program claims a free slot,
//! writes a request (connect to a host and port, or just resolve a name)
//! and moves bytes through two rings; the service runs the connection.
//! TweakBrowser and TweakWin's Winsock use this.
//!
//! The layout is fixed (docs/SOCKETS.md in TweakKernel) so C code can
//! speak it too. Each program using sockets keeps a named mutex,
//! `net.sockowner.<pid>`, open; when it exits or crashes the name goes and
//! the service frees its slots.

// The layout helpers take pointers into the mapped section (its base, or a
// slot inside it), which stays mapped for the program's life.
#![allow(clippy::not_unsafe_ptr_arg_deref)]

use alloc::format;
use alloc::string::String;
use core::sync::atomic::{AtomicU32, Ordering};

use crate::shm::{Mutex, Shared};
use crate::time;

pub const NAME: &str = "net.sockets";
pub const MAGIC: u32 = u32::from_le_bytes(*b"TWSK");
pub const VERSION: u32 = 1;
pub const SLOTS: usize = 24;
pub const HDR: usize = 4096;
pub const SLOT_HDR: usize = 512;
pub const RX: usize = 64 * 1024;
pub const TX: usize = 32 * 1024;
pub const SLOT_SIZE: usize = SLOT_HDR + RX + TX;
pub const SIZE: usize = HDR + SLOTS * SLOT_SIZE;

// Section header.
pub const H_MAGIC: usize = 0;
pub const H_VERSION: usize = 4;
pub const H_SLOTS: usize = 8;
pub const H_SLOT_SIZE: usize = 12;
/// Bumped by the service on every pass (it is alive).
pub const H_BEAT: usize = 16;

// Slot header.
pub const S_STATE: usize = 0;
pub const S_OP: usize = 4;
pub const S_ERR: usize = 8;
pub const S_PORT: usize = 12;
/// The resolved IPv4 address, in network order (a.b.c.d = bytes 0..4).
pub const S_ADDR: usize = 16;
pub const S_FLAGS: usize = 20;
pub const S_RX_HEAD: usize = 24; // service writes
pub const S_RX_TAIL: usize = 28; // client reads
pub const S_TX_HEAD: usize = 32; // client writes
pub const S_TX_TAIL: usize = 36; // service reads
pub const S_OWNER: usize = 40;
pub const S_HOST_LEN: usize = 44;
pub const S_HOST: usize = 64; // 256 bytes
pub const S_MSG: usize = 320; // 128 bytes, NUL-padded
pub const HOST_MAX: usize = 255;
pub const MSG_MAX: usize = 127;

// States.
pub const FREE: u32 = 0;
pub const CLAIMED: u32 = 1; // the client is writing a request
pub const REQUEST: u32 = 2; // ready for the service
pub const BUSY: u32 = 3; // resolving / connecting
pub const OPEN: u32 = 4; // connected: the rings move bytes
pub const DONE: u32 = 5; // a resolve finished (S_ADDR)
pub const FAILED: u32 = 6; // S_MSG says why
pub const CLOSING: u32 = 7; // the client let go; the service frees it

// Ops.
pub const OP_CONNECT: u32 = 1;
pub const OP_RESOLVE: u32 = 2;

// Flags.
pub const F_RX_EOF: u32 = 1; // the peer finished sending
pub const F_TX_SHUT: u32 = 2; // the client finished sending

/// A u32 field of the section.
pub fn field(base: *mut u8, off: usize) -> &'static AtomicU32 {
    unsafe { &*(base.add(off) as *const AtomicU32) }
}

pub fn slot_base(base: *mut u8, i: usize) -> *mut u8 {
    unsafe { base.add(HDR + i * SLOT_SIZE) }
}

pub fn rx_data(slot: *mut u8) -> *mut u8 {
    unsafe { slot.add(SLOT_HDR) }
}

pub fn tx_data(slot: *mut u8) -> *mut u8 {
    unsafe { slot.add(SLOT_HDR + RX) }
}

/// The slot's error message.
pub fn message(slot: *mut u8) -> String {
    let b = unsafe { core::slice::from_raw_parts(slot.add(S_MSG), MSG_MAX) };
    let n = b.iter().position(|&c| c == 0).unwrap_or(MSG_MAX);
    String::from_utf8_lossy(&b[..n]).into_owned()
}

pub fn set_message(slot: *mut u8, msg: &str) {
    let b = msg.as_bytes();
    let n = b.len().min(MSG_MAX);
    unsafe {
        core::ptr::copy_nonoverlapping(b.as_ptr(), slot.add(S_MSG), n);
        core::ptr::write_bytes(slot.add(S_MSG + n), 0, MSG_MAX + 1 - n);
    }
}

// ------------------------------------------------------------ client

struct Client {
    base: *mut u8,
    _shm: Shared,
    _life: Mutex,
}

static mut CLIENT: Option<Client> = None;

/// The mapped section (starting the network service if it isn't running).
fn section() -> Result<*mut u8, String> {
    if let Some(c) = unsafe { (*core::ptr::addr_of!(CLIENT)).as_ref() } {
        return Ok(c.base);
    }
    let pid = crate::process::id();
    let life = Mutex::create(&format!("net.sockowner.{}", pid))
        .map_err(|e| format!("sockets: {}", e.as_str()))?;
    let mut started = false;
    let end = time::ticks() + 30 * time::HZ;
    let shm = loop {
        match Shared::open(NAME, SIZE) {
            Ok(s) => break s,
            Err(_) if time::ticks() < end => {
                if !started {
                    started = true;
                    let root = crate::fs::root_volume();
                    let net = format!("{}:/TweakOS/System/net", root);
                    let env = format!("TWEAKOS_ROOT={}", root);
                    let _ = crate::process::Command::new(&net)
                        .arg("service")
                        .env(&env)
                        .spawn();
                }
                time::sleep_ticks(5);
            }
            Err(_) => return Err("the network service did not start".into()),
        }
    };
    let base = shm.ptr();
    if field(base, H_MAGIC).load(Ordering::Acquire) != MAGIC
        || field(base, H_VERSION).load(Ordering::Acquire) != VERSION
    {
        return Err("the network service speaks another socket version".into());
    }
    unsafe {
        CLIENT = Some(Client {
            base,
            _shm: shm,
            _life: life,
        })
    };
    Ok(base)
}

/// Claims a slot and submits a request; returns the slot index.
fn submit(op: u32, host: &str, port: u16) -> Result<usize, String> {
    if host.is_empty() || host.len() > HOST_MAX {
        return Err("bad host name".into());
    }
    let base = section()?;
    let pid = crate::process::id() as u32;
    for i in 0..SLOTS {
        let s = slot_base(base, i);
        if field(s, S_STATE)
            .compare_exchange(FREE, CLAIMED, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            continue;
        }
        for off in [
            S_ERR, S_FLAGS, S_RX_HEAD, S_RX_TAIL, S_TX_HEAD, S_TX_TAIL, S_ADDR,
        ] {
            field(s, off).store(0, Ordering::Relaxed);
        }
        field(s, S_OP).store(op, Ordering::Relaxed);
        field(s, S_PORT).store(port as u32, Ordering::Relaxed);
        field(s, S_OWNER).store(pid, Ordering::Relaxed);
        field(s, S_HOST_LEN).store(host.len() as u32, Ordering::Relaxed);
        unsafe { core::ptr::copy_nonoverlapping(host.as_ptr(), s.add(S_HOST), host.len()) };
        set_message(s, "");
        field(s, S_STATE).store(REQUEST, Ordering::Release);
        return Ok(i);
    }
    Err("no free socket (all 24 in use)".into())
}

/// Waits while the slot is REQUEST or BUSY; the state it ends in.
fn settle(s: *mut u8, ticks: u64) -> u32 {
    let end = time::ticks() + ticks;
    loop {
        let st = field(s, S_STATE).load(Ordering::Acquire);
        if (st != REQUEST && st != BUSY) || time::ticks() >= end {
            return st;
        }
        time::sleep_ticks(1);
    }
}

/// An IPv4 address for `host` (a name or a dotted address).
pub fn resolve(host: &str) -> Result<[u8; 4], String> {
    let i = submit(OP_RESOLVE, host, 0)?;
    let s = slot_base(section()?, i);
    let st = settle(s, 20 * time::HZ);
    let r = match st {
        DONE => Ok(field(s, S_ADDR).load(Ordering::Acquire).to_le_bytes()),
        FAILED => Err(message(s)),
        _ => Err(format!("{}: no answer", host)),
    };
    field(s, S_STATE).store(CLOSING, Ordering::Release);
    r
}

/// A TCP connection.
pub struct TcpStream {
    slot: *mut u8,
}

impl TcpStream {
    /// Connects to `host` (a name or a dotted address) and `port`.
    pub fn connect(host: &str, port: u16) -> Result<TcpStream, String> {
        let i = submit(OP_CONNECT, host, port)?;
        let s = slot_base(section()?, i);
        let t = TcpStream { slot: s };
        match settle(s, 30 * time::HZ) {
            OPEN => Ok(t),
            FAILED => Err(message(s)),
            _ => Err(format!("{}:{}: no answer", host, port)),
        }
    }

    /// The peer's IPv4 address.
    pub fn peer(&self) -> [u8; 4] {
        field(self.slot, S_ADDR)
            .load(Ordering::Acquire)
            .to_le_bytes()
    }

    /// Bytes waiting to be read.
    pub fn available(&self) -> usize {
        let head = field(self.slot, S_RX_HEAD).load(Ordering::Acquire);
        let tail = field(self.slot, S_RX_TAIL).load(Ordering::Acquire);
        head.wrapping_sub(tail) as usize
    }

    /// Reads what is there without waiting: Ok(None) when nothing is,
    /// Ok(Some(0)) at the end of the stream.
    pub fn try_read(&mut self, buf: &mut [u8]) -> Result<Option<usize>, String> {
        let s = self.slot;
        let head = field(s, S_RX_HEAD).load(Ordering::Acquire);
        let tail = field(s, S_RX_TAIL).load(Ordering::Acquire);
        let have = head.wrapping_sub(tail) as usize;
        if have > 0 {
            let n = have.min(buf.len());
            let data = rx_data(s);
            for (k, b) in buf[..n].iter_mut().enumerate() {
                *b = unsafe { *data.add((tail as usize + k) % RX) };
            }
            field(s, S_RX_TAIL).store(tail.wrapping_add(n as u32), Ordering::Release);
            return Ok(Some(n));
        }
        if field(s, S_FLAGS).load(Ordering::Acquire) & F_RX_EOF != 0 {
            return Ok(Some(0));
        }
        if field(s, S_STATE).load(Ordering::Acquire) == FAILED {
            return Err(message(s));
        }
        Ok(None)
    }

    /// Reads some bytes, waiting for them; 0 at the end of the stream.
    pub fn read(&mut self, buf: &mut [u8]) -> Result<usize, String> {
        loop {
            if let Some(n) = self.try_read(buf)? {
                return Ok(n);
            }
            time::sleep_ticks(1);
        }
    }

    /// Queues what fits without waiting; how much.
    pub fn try_write(&mut self, data: &[u8]) -> Result<usize, String> {
        let s = self.slot;
        if field(s, S_STATE).load(Ordering::Acquire) == FAILED {
            return Err(message(s));
        }
        let head = field(s, S_TX_HEAD).load(Ordering::Acquire);
        let tail = field(s, S_TX_TAIL).load(Ordering::Acquire);
        let free = TX - head.wrapping_sub(tail) as usize;
        let n = free.min(data.len());
        let ring = tx_data(s);
        for (k, &b) in data[..n].iter().enumerate() {
            unsafe { *ring.add((head as usize + k) % TX) = b };
        }
        field(s, S_TX_HEAD).store(head.wrapping_add(n as u32), Ordering::Release);
        Ok(n)
    }

    /// Writes all of `data`, waiting for room.
    pub fn write_all(&mut self, mut data: &[u8]) -> Result<(), String> {
        while !data.is_empty() {
            let n = self.try_write(data)?;
            data = &data[n..];
            if !data.is_empty() {
                time::sleep_ticks(1);
            }
        }
        Ok(())
    }

    /// No more writing (the peer sees the end of the stream).
    pub fn shutdown_write(&mut self) {
        field(self.slot, S_FLAGS).fetch_or(F_TX_SHUT, Ordering::AcqRel);
    }
}

impl Drop for TcpStream {
    fn drop(&mut self) {
        field(self.slot, S_STATE).store(CLOSING, Ordering::Release);
    }
}
