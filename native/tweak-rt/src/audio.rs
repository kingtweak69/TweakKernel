//! Sound for any TweakOS program, through the audio service.
//!
//! `audio service` owns the sound chip and mixes what programs play. The
//! named section `audio.mixer` holds stream slots; a program claims one and
//! moves frames through its ring: stereo f32 at 48 kHz, both ways. The
//! layout is fixed (docs/AUDIO.md in TweakKernel) so C code can speak it
//! too (TweakWin does). Each program using sound keeps a named mutex,
//! `audio.owner.<pid>`, open; when it is gone the service frees its slots.

#![allow(clippy::not_unsafe_ptr_arg_deref)]

use alloc::format;
use alloc::string::String;
use core::sync::atomic::{AtomicU32, Ordering};

use crate::shm::{Mutex, Shared};
use crate::time;

pub const NAME: &str = "audio.mixer";
pub const MAGIC: u32 = u32::from_le_bytes(*b"TWAU");
pub const VERSION: u32 = 1;
pub const RATE: u32 = 48000;
pub const SLOTS: usize = 24;
pub const HDR: usize = 4096;
pub const SLOT_HDR: usize = 512;
/// Frames in a stream's ring (a power of two): a third of a second.
pub const RING: usize = 16384;
pub const FRAME: usize = 8;
pub const SLOT_SIZE: usize = SLOT_HDR + RING * FRAME;
pub const SIZE: usize = HDR + SLOTS * SLOT_SIZE;

// Section header.
pub const H_MAGIC: usize = 0;
pub const H_VERSION: usize = 4;
pub const H_SLOTS: usize = 8;
pub const H_SLOT_SIZE: usize = 12;
/// Bumped by the service on every pass.
pub const H_BEAT: usize = 16;
/// 1 while there is a sound output / input device.
pub const H_OUT: usize = 20;
pub const H_IN: usize = 24;
/// Master volume 0..=100, and mute; any program may set them.
pub const H_VOLUME: usize = 28;
pub const H_MUTE: usize = 32;
/// Frames between the mixer and the speaker / the microphone and a program.
pub const H_OUT_DELAY: usize = 36;
pub const H_IN_DELAY: usize = 40;
/// 1 while headphones are plugged in.
pub const H_JACK: usize = 44;
/// Set to end the service.
pub const H_QUIT: usize = 48;
/// How often the service was held up so long that the speaker ran dry, and
/// the longest time between two passes, in frames.
pub const H_DRY: usize = 52;
pub const H_LONGEST: usize = 56;
/// Device names, UTF-8, NUL-padded, 64 bytes each.
pub const H_OUT_NAME: usize = 64;
pub const H_IN_NAME: usize = 128;
pub const NAME_MAX: usize = 63;

// Slot header.
pub const S_STATE: usize = 0;
pub const S_KIND: usize = 4;
pub const S_OWNER: usize = 8;
/// This stream's volume, 16.16 (65536 = unchanged; at most 4x).
pub const S_VOLUME: usize = 12;
/// 1: the stream moves; 0: paused.
pub const S_RUN: usize = 16;
/// Frames written and read, wrapping at 2^32. A player writes the head, a
/// recorder the tail; the service the other one.
pub const S_HEAD: usize = 20;
pub const S_TAIL: usize = 24;
/// Frames of silence the mixer put in because a running player was late, or
/// recorded frames lost because the reader was.
pub const S_LATE: usize = 28;
/// The loudest sample of the last pass, 0..=65536.
pub const S_PEAK: usize = 32;

pub const FREE: u32 = 0;
pub const CLAIMED: u32 = 1;
pub const OPEN: u32 = 2;
pub const CLOSING: u32 = 3;

pub const PLAY: u32 = 1;
pub const RECORD: u32 = 2;

pub fn field(base: *mut u8, off: usize) -> &'static AtomicU32 {
    unsafe { &*(base.add(off) as *const AtomicU32) }
}

pub fn slot_base(base: *mut u8, i: usize) -> *mut u8 {
    unsafe { base.add(HDR + i * SLOT_SIZE) }
}

/// Frame `at` of a slot's ring: two f32 samples' bits, left then right.
pub fn frame(slot: *mut u8, at: u32) -> *mut [u32; 2] {
    unsafe { slot.add(SLOT_HDR + (at as usize % RING) * FRAME) as *mut [u32; 2] }
}

pub fn owner_name(pid: u32) -> String {
    format!("audio.owner.{}", pid)
}

pub fn name_at(base: *mut u8, off: usize) -> String {
    let b = unsafe { core::slice::from_raw_parts(base.add(off), NAME_MAX) };
    let n = b.iter().position(|&c| c == 0).unwrap_or(NAME_MAX);
    String::from_utf8_lossy(&b[..n]).into_owned()
}

/// f32 bits to Q23 fixed point (1.0 = 1 << 23), limited to +-8.0; NaN is 0.
/// In integers: these programs are built without floating-point registers,
/// and the mixer does this for every sample.
pub fn to_q23(bits: u32) -> i32 {
    let e = (bits >> 23 & 0xFF) as i32;
    let m = (bits & 0x7F_FFFF | 0x80_0000) as i32; // 1.x in Q23
    let v = match e - 127 {
        128 if bits & 0x7F_FFFF != 0 => 0, // NaN
        3.. => 8 << 23,
        k @ 0..=2 => m << k,
        k @ -24..=-1 => m >> -k,
        _ => 0,
    };
    if bits >> 31 != 0 { -v } else { v }
}

/// Q23 to f32 bits (exact for |v| <= 1.0).
pub fn from_q23(v: i32) -> u32 {
    if v == 0 {
        return 0;
    }
    let sign = if v < 0 { 1 << 31 } else { 0 };
    let a = v.unsigned_abs();
    let top = 31 - a.leading_zeros() as i32; // position of the leading 1
    let m = if top <= 23 {
        a << (23 - top)
    } else {
        a >> (top - 23)
    };
    sign | ((top - 23 + 127) as u32) << 23 | (m & 0x7F_FFFF)
}

// ------------------------------------------------------------ client

/// The mapped section and this program's sign of life.
pub struct Client {
    shm: Shared,
    _life: Mutex,
}

impl Client {
    /// Opens the audio service, starting it if it is not running.
    pub fn open() -> Result<Client, String> {
        let pid = crate::process::id() as u32;
        let life = Mutex::create(&owner_name(pid)).map_err(|e| format!("audio: {}", e.as_str()))?;
        let mut started = false;
        let end = time::ticks() + 10 * time::HZ;
        loop {
            if let Ok(shm) = Shared::open(NAME, SIZE) {
                let b = shm.ptr();
                if field(b, H_MAGIC).load(Ordering::Acquire) == MAGIC {
                    if field(b, H_VERSION).load(Ordering::Acquire) != VERSION {
                        return Err("the audio service speaks another version".into());
                    }
                    return Ok(Client { shm, _life: life });
                }
            }
            if time::ticks() >= end {
                return Err("the audio service did not start".into());
            }
            if !started {
                started = true;
                let root = crate::fs::root_volume();
                let _ = crate::process::Command::new(&format!("{}:/TweakOS/System/audio", root))
                    .arg("service")
                    .env(&format!("TWEAKOS_ROOT={}", root))
                    .spawn();
            }
            time::sleep_ticks(5);
        }
    }

    pub fn base(&self) -> *mut u8 {
        self.shm.ptr()
    }

    pub fn get(&self, off: usize) -> u32 {
        field(self.base(), off).load(Ordering::Acquire)
    }

    pub fn set(&self, off: usize, v: u32) {
        field(self.base(), off).store(v, Ordering::Release)
    }

    /// Claims a stream slot of `kind` (PLAY or RECORD); it starts paused.
    pub fn stream(&self, kind: u32) -> Result<Stream, String> {
        for i in 0..SLOTS {
            let s = slot_base(self.base(), i);
            if field(s, S_STATE)
                .compare_exchange(FREE, CLAIMED, Ordering::AcqRel, Ordering::Acquire)
                .is_err()
            {
                continue;
            }
            for off in [S_RUN, S_HEAD, S_TAIL, S_LATE, S_PEAK] {
                field(s, off).store(0, Ordering::Relaxed);
            }
            field(s, S_KIND).store(kind, Ordering::Relaxed);
            field(s, S_VOLUME).store(65536, Ordering::Relaxed);
            field(s, S_OWNER).store(crate::process::id() as u32, Ordering::Relaxed);
            field(s, S_STATE).store(OPEN, Ordering::Release);
            return Ok(Stream { slot: s });
        }
        Err(format!("no free sound stream (all {} in use)", SLOTS))
    }
}

/// One playing or recording stream.
pub struct Stream {
    slot: *mut u8,
}

impl Stream {
    pub fn get(&self, off: usize) -> u32 {
        field(self.slot, off).load(Ordering::Acquire)
    }

    pub fn run(&self, on: bool) {
        field(self.slot, S_RUN).store(on as u32, Ordering::Release);
    }

    /// Frames in the ring.
    pub fn queued(&self) -> usize {
        self.get(S_HEAD).wrapping_sub(self.get(S_TAIL)) as usize
    }

    /// Queues Q23 frames for playing; how many fit.
    pub fn write(&self, frames: &[[i32; 2]]) -> usize {
        let head = self.get(S_HEAD);
        let n = frames.len().min(RING - self.queued().min(RING));
        for (k, f) in frames[..n].iter().enumerate() {
            let v = [from_q23(f[0]), from_q23(f[1])];
            unsafe { frame(self.slot, head.wrapping_add(k as u32)).write_volatile(v) };
        }
        field(self.slot, S_HEAD).store(head.wrapping_add(n as u32), Ordering::Release);
        n
    }

    /// Takes recorded frames; how many there were.
    pub fn read(&self, out: &mut [[i32; 2]]) -> usize {
        let tail = self.get(S_TAIL);
        let n = out.len().min(self.queued());
        for (k, o) in out[..n].iter_mut().enumerate() {
            let v = unsafe { frame(self.slot, tail.wrapping_add(k as u32)).read_volatile() };
            *o = [to_q23(v[0]), to_q23(v[1])];
        }
        field(self.slot, S_TAIL).store(tail.wrapping_add(n as u32), Ordering::Release);
        n
    }
}

impl Drop for Stream {
    fn drop(&mut self) {
        field(self.slot, S_STATE).store(CLOSING, Ordering::Release);
    }
}
