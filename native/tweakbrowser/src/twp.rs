//! The TweakOS window protocol (TWP 1), the program's side: one window in
//! TweakDesktop. The layout and the rules are TweakDesktop's
//! include/tweakdesktop/twp.h; TweakWin's tk/native/display_tweakdesktop.c
//! is the other client.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicU32, Ordering};
use tweak_rt::shm::{Event as NamedEvent, Mutex, Shared};

const REGISTRY: &str = "tweakdesktop.windows";
const WAKE: &str = "tweakdesktop.wake";
const MAGIC: u32 = 0x3150_5754; // "TWP1"
const VERSION: u32 = 1;
const SLOTS: usize = 16;
const EVENTS: u32 = 128;
const NAME: usize = 48;
pub const TITLE: usize = 96;
const STRIPE_MAX: usize = 4 << 20;
const MAX_STRIPES: usize = 8;
const SLOT_SIZE: usize = 2304;
const HEADER: usize = 64;
const REGISTRY_BYTES: usize = (HEADER + SLOTS * SLOT_SIZE + 4095) & !4095;

const FREE: u32 = 0;
const CLAIMED: u32 = 1;
const READY: u32 = 2;
const CLOSED: u32 = 4;
const GONE: u32 = 5;

pub const EV_KEY: u16 = 1;
pub const EV_CHAR: u16 = 2;
pub const EV_MOTION: u16 = 3;
pub const EV_BUTTON: u16 = 4;
pub const EV_WHEEL: u16 = 5;
pub const EV_FOCUS: u16 = 6;
pub const EV_CLOSE: u16 = 7;
pub const EV_RESIZE: u16 = 8;

// TwpSlot field offsets.
const S_STATE: usize = 0;
const S_OWNER: usize = 4;
const S_WIDTH: usize = 8;
const S_HEIGHT: usize = 12;
const S_BUFFER: usize = 16;
const S_STRIPES: usize = 20;
const S_ROWS: usize = 24;
const S_SEQ: usize = 28;
const S_FRAME: usize = 32;
const S_VISIBLE: usize = 36;
const S_HEAD: usize = 40;
const S_TAIL: usize = 44;
const S_TITLE: usize = 64;
const S_LIFE: usize = 160;
const S_PIXELS: usize = 208;
const S_EVENTS: usize = 256;

#[derive(Clone, Copy)]
pub struct Event {
    pub ty: u16,
    pub mods: u16,
    pub a: i32,
    pub b: i32,
    pub c: i32,
}

struct Buffer {
    width: u32,
    height: u32,
    rows: u32,
    stripes: Vec<Shared>,
}

pub struct Window {
    reg: Shared,
    slot: *mut u8,
    wake: Option<NamedEvent>,
    _life: Mutex,
    pid: u64,
    buffers: u32,
    buf: Buffer,
}

fn field(base: *mut u8, off: usize) -> &'static AtomicU32 {
    unsafe { &*(base.add(off) as *const AtomicU32) }
}

fn put_str(base: *mut u8, off: usize, cap: usize, s: &str) {
    let mut n = s.len().min(cap - 1);
    while !s.is_char_boundary(n) {
        n -= 1;
    }
    unsafe {
        core::ptr::copy_nonoverlapping(s.as_ptr(), base.add(off), n);
        core::ptr::write_bytes(base.add(off + n), 0, cap - n);
    }
}

impl Window {
    /// Opens a window of about `width` x `height` (made to fit the screen).
    pub fn open(title: &str, width: u32, height: u32) -> Result<Window, String> {
        let reg =
            Shared::open(REGISTRY, REGISTRY_BYTES).map_err(|_| String::from("no TweakDesktop"))?;
        let base = reg.ptr();
        if field(base, 0).load(Ordering::Acquire) != MAGIC
            || field(base, 4).load(Ordering::Relaxed) != VERSION
            || field(base, 8).load(Ordering::Relaxed) as usize != SLOTS
            || field(base, 12).load(Ordering::Relaxed) as usize != SLOT_SIZE
        {
            return Err("TweakDesktop speaks another window protocol".into());
        }
        let (sw, sh) = (
            field(base, 16).load(Ordering::Relaxed),
            field(base, 20).load(Ordering::Relaxed),
        );
        let width = if sw > 200 { width.min(sw - 80) } else { width };
        let height = if sh > 200 {
            height.min(sh - 120)
        } else {
            height
        };
        let pid = tweak_rt::process::id();
        let life_name = format!("twp.{}.life", pid);
        let life = Mutex::create(&life_name).map_err(|e| format!("life mutex: {}", e.as_str()))?;
        let mut w = Window {
            reg,
            slot: core::ptr::null_mut(),
            wake: NamedEvent::open(WAKE).ok(),
            _life: life,
            pid,
            buffers: 0,
            buf: Buffer {
                width: 0,
                height: 0,
                rows: 0,
                stripes: Vec::new(),
            },
        };
        let (buf, name) = w.make_buffer(width, height)?;
        let mut slot = None;
        for i in 0..SLOTS {
            let s = unsafe { w.reg.ptr().add(HEADER + i * SLOT_SIZE) };
            if field(s, S_STATE)
                .compare_exchange(FREE, CLAIMED, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
            {
                slot = Some(s);
                break;
            }
        }
        let s = slot.ok_or("TweakDesktop has no free window slot")?;
        w.slot = s;
        field(s, S_OWNER).store(pid as u32, Ordering::Relaxed);
        field(s, S_WIDTH).store(buf.width, Ordering::Relaxed);
        field(s, S_HEIGHT).store(buf.height, Ordering::Relaxed);
        field(s, S_STRIPES).store(buf.stripes.len() as u32, Ordering::Relaxed);
        field(s, S_ROWS).store(buf.rows, Ordering::Relaxed);
        field(s, S_SEQ).store(0, Ordering::Relaxed);
        field(s, S_FRAME).store(0, Ordering::Relaxed);
        field(s, S_HEAD).store(0, Ordering::Relaxed);
        field(s, S_TAIL).store(0, Ordering::Relaxed);
        put_str(s, S_TITLE, TITLE, title);
        put_str(s, S_LIFE, NAME, &life_name);
        put_str(s, S_PIXELS, NAME, &name);
        field(s, S_BUFFER).store(1, Ordering::Release);
        w.buf = buf;
        field(s, S_VISIBLE).store(1, Ordering::Relaxed);
        let _ =
            field(s, S_STATE).compare_exchange(CLAIMED, READY, Ordering::AcqRel, Ordering::Acquire);
        w.wake();
        Ok(w)
    }

    fn wake(&self) {
        if let Some(e) = &self.wake {
            e.set();
        }
    }

    /// New named pixel sections for `width` x `height`, and their base name.
    fn make_buffer(&mut self, width: u32, height: u32) -> Result<(Buffer, String), String> {
        let row = width as usize * 4;
        if width == 0 || height == 0 || width > 8192 || height > 8192 {
            return Err(format!("bad window size {}x{}", width, height));
        }
        let rows = ((STRIPE_MAX / row) as u32).min(height);
        let stripes = height.div_ceil(rows) as usize;
        if stripes > MAX_STRIPES {
            return Err(format!("window too big ({}x{})", width, height));
        }
        let bytes = (rows as usize * row + 4095) & !4095;
        self.buffers += 1;
        let name = format!("twp.{}.{}", self.pid, self.buffers);
        let mut v = Vec::new();
        for i in 0..stripes {
            let s = Shared::create(&format!("{}.{}", name, i), bytes)
                .map_err(|e| format!("pixel section: {}", e.as_str()))?;
            v.push(s);
        }
        Ok((
            Buffer {
                width,
                height,
                rows,
                stripes: v,
            },
            name,
        ))
    }

    pub fn size(&self) -> (u32, u32) {
        (self.buf.width, self.buf.height)
    }

    pub fn set_title(&mut self, title: &str) {
        put_str(self.slot, S_TITLE, TITLE, title);
        self.wake();
    }

    /// Whether the desktop closed the window.
    pub fn closed(&self) -> bool {
        field(self.slot, S_STATE).load(Ordering::Acquire) == CLOSED
    }

    /// Hands a `width` x `height` frame to the desktop; `fill(y, row)` writes
    /// row y as 0x00RRGGBB words.
    pub fn present(&mut self, width: u32, height: u32, mut fill: impl FnMut(usize, &mut [u32])) {
        let s = self.slot;
        if (width, height) != (self.buf.width, self.buf.height) {
            let Ok((buf, name)) = self.make_buffer(width, height) else {
                return;
            };
            field(s, S_WIDTH).store(width, Ordering::Relaxed);
            field(s, S_HEIGHT).store(height, Ordering::Relaxed);
            field(s, S_STRIPES).store(buf.stripes.len() as u32, Ordering::Relaxed);
            field(s, S_ROWS).store(buf.rows, Ordering::Relaxed);
            put_str(s, S_PIXELS, NAME, &name);
            field(s, S_BUFFER).fetch_add(1, Ordering::Release);
            self.buf = buf; // the old sections go when their views do
        }
        field(s, S_SEQ).fetch_add(1, Ordering::AcqRel); // odd: writing
        let rows = self.buf.rows as usize;
        for y in 0..height as usize {
            let view = self.buf.stripes[y / rows].ptr() as *mut u32;
            let row = unsafe {
                core::slice::from_raw_parts_mut(
                    view.add((y % rows) * width as usize),
                    width as usize,
                )
            };
            fill(y, row);
        }
        field(s, S_SEQ).fetch_add(1, Ordering::AcqRel); // even: done
        field(s, S_FRAME).fetch_add(1, Ordering::Release);
        self.wake();
    }

    /// The events waiting in the window's ring.
    pub fn events(&mut self) -> Vec<Event> {
        let s = self.slot;
        let head = field(s, S_HEAD).load(Ordering::Acquire);
        let mut tail = field(s, S_TAIL).load(Ordering::Relaxed);
        if head.wrapping_sub(tail) > EVENTS {
            tail = head.wrapping_sub(EVENTS);
        }
        let mut out = Vec::new();
        while tail != head {
            let e = unsafe { s.add(S_EVENTS + (tail % EVENTS) as usize * 16) };
            let rd16 = |o: usize| unsafe { core::ptr::read_unaligned(e.add(o) as *const u16) };
            let rd32 = |o: usize| unsafe { core::ptr::read_unaligned(e.add(o) as *const i32) };
            out.push(Event {
                ty: rd16(0),
                mods: rd16(2),
                a: rd32(4),
                b: rd32(8),
                c: rd32(12),
            });
            tail = tail.wrapping_add(1);
        }
        field(s, S_TAIL).store(tail, Ordering::Release);
        out
    }
}

impl Drop for Window {
    fn drop(&mut self) {
        if !self.slot.is_null() {
            field(self.slot, S_STATE).store(GONE, Ordering::Release);
            self.wake();
        }
    }
}
