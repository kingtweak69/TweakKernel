//! `audio service`: mixes every program's streams into the sound chip and
//! hands out what the microphone hears.

use alloc::format;
use alloc::vec;
use alloc::vec::Vec;
use core::sync::atomic::Ordering;
use tweak_rt::audio::*;
use tweak_rt::shm::{Mutex, Shared};
use tweak_rt::{fs, log, println, time};

use crate::hda::{self, DMA_FRAMES, Hda};

/// How far ahead of the speaker the mixer writes: 30 ms, three of the
/// 10 ms ticks it wakes on, and more (to 200 ms) on a machine that lately
/// kept it from running for longer: the longest gap and 10 ms.
const OUT_DELAY: usize = 1440;
const OUT_DELAY_MAX: usize = 9600;
/// The longest gap is remembered for one to two of these.
const GAP_TICKS: u64 = 20 * time::HZ;
/// Recorded frames younger than this may still be on their way to memory.
const IN_DELAY: usize = 96;
const LIFE_CHECK_TICKS: u64 = time::HZ;
const JACK_TICKS: u64 = time::HZ / 2;
pub const CODEC: &str = "audio.codec";
pub const CODEC_SIZE: usize = 64 * 1024;

fn conf_path() -> alloc::string::String {
    format!("{}:/TweakOS/Config/audio", fs::root_volume())
}

fn save((volume, mute): (u32, u32)) {
    let text = format!("volume {} mute {}\n", volume, mute);
    if let Ok(mut f) = fs::File::create(&conf_path()) {
        let _ = f.write_at(text.as_bytes(), 0);
    }
}

fn put_name(base: *mut u8, off: usize, name: &str) {
    let n = name.len().min(NAME_MAX);
    unsafe {
        core::ptr::write_bytes(base.add(off), 0, NAME_MAX + 1);
        core::ptr::copy_nonoverlapping(name.as_ptr(), base.add(off), n);
    }
}

/// A ring position's step since `last`; a small step back is a stale read.
fn step(now: usize, last: usize) -> usize {
    let d = (now + DMA_FRAMES - last) % DMA_FRAMES;
    if d > DMA_FRAMES - 512 { 0 } else { d }
}

struct Service {
    base: *mut u8,
    dev: Option<Hda>,
    /// Frames the speaker has played and the mixer has written, in all.
    played: u64,
    written: u64,
    out_at: usize,
    in_at: usize,
    recorded: u64,
    taken: u64,
    mix: Vec<[i64; 2]>,
    /// The longest gaps between passes, in the current time and the last.
    gaps: [usize; 2],
    gap_end: u64,
}

impl Service {
    fn h(&self, off: usize) -> u32 {
        field(self.base, off).load(Ordering::Acquire)
    }

    fn slots(&self, kind: u32) -> impl Iterator<Item = *mut u8> + use<> {
        let base = self.base;
        (0..SLOTS)
            .map(move |i| slot_base(base, i))
            .filter(move |&s| {
                let g = |off| field(s, off).load(Ordering::Acquire);
                g(S_STATE) == OPEN && g(S_KIND) == kind && g(S_RUN) != 0
            })
    }

    /// Mixes the next `n` frames of every running player.
    fn mix(&mut self, n: usize) -> Vec<[i32; 2]> {
        self.mix.clear();
        self.mix.resize(n, [0, 0]);
        for s in self.slots(PLAY) {
            let (head, tail) = (field(s, S_HEAD), field(s, S_TAIL));
            let t = tail.load(Ordering::Acquire);
            let have = head.load(Ordering::Acquire).wrapping_sub(t) as usize;
            if have > RING {
                tail.store(head.load(Ordering::Acquire), Ordering::Release); // a broken client
                continue;
            }
            let m = have.min(n);
            let vol = field(s, S_VOLUME).load(Ordering::Relaxed).min(4 << 16) as i64;
            let mut peak = 0i64;
            for (k, o) in self.mix[..m].iter_mut().enumerate() {
                let v = unsafe { frame(s, t.wrapping_add(k as u32)).read_volatile() };
                for c in 0..2 {
                    let x = (to_q23(v[c]) as i64 * vol) >> 16;
                    peak = peak.max(x.abs());
                    o[c] += x;
                }
            }
            tail.store(t.wrapping_add(m as u32), Ordering::Release);
            field(s, S_PEAK).store((peak >> 7).min(1 << 16) as u32, Ordering::Relaxed);
            if m < n {
                field(s, S_LATE).fetch_add((n - m) as u32, Ordering::Relaxed);
            }
        }
        // The volume is squared: equal steps then sound about equal.
        let p = self.h(H_VOLUME).min(100) as i64;
        let gain = if self.h(H_MUTE) != 0 {
            0
        } else {
            p * p * 65536 / 10000
        };
        let clip = |x: i64| ((x * gain) >> 16).clamp(-(1 << 23), (1 << 23) - 1) as i32;
        self.mix.iter().map(|f| [clip(f[0]), clip(f[1])]).collect()
    }

    fn play(&mut self) {
        let Some(dev) = self.dev.as_mut() else {
            return;
        };
        let at = dev.out_position();
        let d = step(at, self.out_at);
        // What has been played becomes silence: if this program is held up,
        // the chip goes round to quiet, not to an old sound.
        dev.put(self.out_at, &vec![[0, 0]; d]);
        self.out_at = (self.out_at + d) % DMA_FRAMES;
        self.played += d as u64;
        field(self.base, H_LONGEST).fetch_max(d as u32, Ordering::Relaxed);
        let now = time::ticks();
        if now >= self.gap_end {
            self.gap_end = now + GAP_TICKS;
            self.gaps = [0, self.gaps[0]];
        }
        self.gaps[0] = self.gaps[0].max(d);
        let delay = (self.gaps[0].max(self.gaps[1]) + 480).clamp(OUT_DELAY, OUT_DELAY_MAX);
        field(self.base, H_OUT_DELAY).store(delay as u32, Ordering::Release);
        if self.written < self.played + 32 {
            if self.written != 0 {
                field(self.base, H_DRY).fetch_add(1, Ordering::Relaxed);
            }
            self.written = self.played + 32;
        }
        let n = (self.played + delay as u64).saturating_sub(self.written) as usize;
        if n > 0 {
            let f = self.mix(n);
            let to = (self.written % DMA_FRAMES as u64) as usize;
            self.dev.as_mut().unwrap().put(to, &f);
            self.written += n as u64;
        }
    }

    /// Without a sound chip, players still run at the right speed, unheard.
    fn play_nowhere(&mut self, start: u64) {
        let due = (time::ticks() - start) * RATE as u64 / time::HZ;
        let n = due.saturating_sub(self.played).min(RING as u64) as usize;
        self.mix(n);
        self.played = due;
    }

    fn record(&mut self) {
        let Some(at) = self.dev.as_mut().and_then(|d| d.in_position()) else {
            return;
        };
        let d = step(at, self.in_at);
        self.in_at = (self.in_at + d) % DMA_FRAMES;
        self.recorded += d as u64;
        let ready = self.recorded.saturating_sub(IN_DELAY as u64);
        let n = ready.saturating_sub(self.taken) as usize;
        if n == 0 {
            return;
        }
        let from = (self.taken % DMA_FRAMES as u64) as usize;
        self.taken = ready;
        let mut got = self.slots(RECORD).peekable();
        if got.peek().is_none() {
            return;
        }
        let mut f = vec![[0i32; 2]; n];
        self.dev.as_mut().unwrap().take(from, &mut f);
        for s in got {
            let (head, tail) = (field(s, S_HEAD), field(s, S_TAIL));
            let h = head.load(Ordering::Acquire);
            let used = h.wrapping_sub(tail.load(Ordering::Acquire)) as usize;
            let m = n.min(RING.saturating_sub(used));
            let mut peak = 0;
            for (k, v) in f[..m].iter().enumerate() {
                peak = peak.max(v[0].abs()).max(v[1].abs());
                let bits = [from_q23(v[0]), from_q23(v[1])];
                unsafe { frame(s, h.wrapping_add(k as u32)).write_volatile(bits) };
            }
            head.store(h.wrapping_add(m as u32), Ordering::Release);
            field(s, S_PEAK).store((peak >> 7) as u32, Ordering::Relaxed);
            if m < n {
                field(s, S_LATE).fetch_add((n - m) as u32, Ordering::Relaxed);
            }
        }
    }

    /// Frees the slots of closed streams and of programs that are gone.
    fn clean(&mut self, check_life: bool) {
        for i in 0..SLOTS {
            let s = slot_base(self.base, i);
            let state = field(s, S_STATE);
            let st = state.load(Ordering::Acquire);
            if st == FREE || st == CLAIMED {
                continue;
            }
            let owner = field(s, S_OWNER).load(Ordering::Acquire);
            if st == CLOSING || (check_life && Mutex::open(&owner_name(owner)).is_err()) {
                field(s, S_RUN).store(0, Ordering::Relaxed);
                state.store(FREE, Ordering::Release);
            }
        }
    }

    fn publish(&mut self) {
        let Some(d) = self.dev.as_ref() else {
            return;
        };
        let set = |off, v: u32| field(self.base, off).store(v, Ordering::Release);
        set(H_JACK, d.jack as u32);
        put_name(self.base, H_OUT_NAME, &d.out_name);
        put_name(self.base, H_IN_NAME, &d.in_name);
        set(H_IN, !d.in_name.is_empty() as u32);
        set(H_OUT, 1);
    }
}

pub fn run() -> i32 {
    let shm = match Shared::create(NAME, SIZE) {
        Ok(s) => s,
        Err(tweak_rt::Error::State) => {
            println!("audio: the audio service is already running");
            return 0;
        }
        Err(e) => {
            println!("audio: service: {}", e.as_str());
            return 1;
        }
    };
    let base = shm.ptr();
    let set = |off, v: u32| field(base, off).store(v, Ordering::Release);
    // The volume of last time.
    let conf = fs::read_to_string(&conf_path()).unwrap_or_default();
    let saved = |key: &str| {
        let mut w = conf.split_whitespace().skip_while(|&w| w != key).skip(1);
        w.next().and_then(|v| v.parse::<u32>().ok())
    };
    set(H_VOLUME, saved("volume").unwrap_or(70).min(100));
    set(H_MUTE, saved("mute").unwrap_or(0));
    set(H_SLOTS, SLOTS as u32);
    set(H_SLOT_SIZE, SLOT_SIZE as u32);
    set(H_VERSION, VERSION);
    let codec = Shared::create(CODEC, CODEC_SIZE).ok();
    let dev = match hda::open() {
        Ok(d) => {
            log!("audio: {}; {}", d.out_name, d.in_name);
            if let Some(c) = codec.as_ref() {
                let t = d.describe();
                let n = t.len().min(CODEC_SIZE - 1);
                unsafe { core::ptr::copy_nonoverlapping(t.as_ptr(), c.ptr(), n) };
            }
            Some(d)
        }
        Err(e) => {
            log!("audio: no sound: {}", e);
            put_name(base, H_OUT_NAME, &e);
            None
        }
    };
    set(H_OUT_DELAY, OUT_DELAY as u32);
    set(H_IN_DELAY, IN_DELAY as u32);
    let mut s = Service {
        base,
        dev,
        played: 0,
        written: 0,
        out_at: 0,
        in_at: 0,
        recorded: 0,
        taken: 0,
        mix: Vec::new(),
        gaps: [0; 2],
        gap_end: 0,
    };
    s.publish();
    set(H_MAGIC, MAGIC);
    tweak_rt::process::set_urgent(true);
    let start = time::ticks();
    let (mut life, mut jack) = (0, 0);
    let mut settings = (s.h(H_VOLUME), s.h(H_MUTE));
    let mut save_at = None;
    while s.h(H_QUIT) == 0 {
        field(base, H_BEAT).fetch_add(1, Ordering::Relaxed);
        if s.dev.is_some() {
            s.play();
            s.record();
        } else {
            s.play_nowhere(start);
        }
        let now = time::ticks();
        s.clean(now >= life);
        if now >= life {
            life = now + LIFE_CHECK_TICKS;
        }
        if now >= jack && s.dev.is_some() {
            jack = now + JACK_TICKS;
            s.dev.as_mut().unwrap().jacks();
            s.publish();
        }
        // A changed volume is saved once it has been still for a second and
        // nothing plays: a slow disk would hold up the sound.
        let v = (s.h(H_VOLUME), s.h(H_MUTE));
        if v != settings {
            settings = v;
            save_at = Some(now + time::HZ);
        }
        if save_at.is_some_and(|t| now >= t) && s.slots(PLAY).next().is_none() {
            save_at = None;
            save(v);
        }
        time::sleep_ticks(1);
    }
    if save_at.is_some() {
        save(settings);
    }
    log!("audio: service stopped");
    0
}
