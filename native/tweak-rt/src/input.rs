//! The keyboard (HID usage events from the kernel, and a US layout) and the
//! mouse (relative motion and buttons). USB and PS/2 keyboards feed the same
//! queue; so do all USB mice.

use crate::Result;
use crate::error::check;
use crate::handle::{Handle, wait};
use crate::sys::{self, KeyEvent, PointerEvent};

pub const MOD_SHIFT: u8 = 1;
pub const MOD_CTRL: u8 = 2;
pub const MOD_ALT: u8 = 4;
pub const MOD_CAPS: u8 = 16;

pub struct Keyboard {
    h: Handle,
}

impl Keyboard {
    pub fn open() -> Result<Keyboard> {
        let h = check(unsafe { sys::call(sys::INPUT_OPEN, sys::INPUT_KEYBOARD, 0, 0) })?;
        Ok(Keyboard {
            h: unsafe { Handle::from_raw(h) },
        })
    }

    pub fn handle(&self) -> i64 {
        self.h.raw()
    }

    /// Events available now (possibly none).
    pub fn poll(&self, out: &mut [KeyEvent]) -> Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        let n = check(unsafe {
            sys::call(
                sys::INPUT_READ,
                self.h.raw() as u64,
                out.as_mut_ptr() as u64,
                out.len() as u64,
            )
        })?;
        Ok(n as usize)
    }

    /// Waits for at least one event.
    pub fn read(&self, out: &mut [KeyEvent]) -> Result<usize> {
        loop {
            let n = self.poll(out)?;
            if n > 0 {
                return Ok(n);
            }
            wait(self.h.raw(), None)?;
        }
    }
}

/// What the kernel's input drivers have seen (`INPUT_INFO`): for finding out
/// why a keyboard does nothing on a real machine.
#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct InputInfo {
    pub size: u32,
    pub version: u32,
    pub ps2_present: u32,
    pub ps2_irqs: u32,
    pub ps2_bytes: u32,
    pub usb_keyboards: u32,
    pub usb_mice: u32,
    pub keys: u32,
}

pub fn info() -> Option<InputInfo> {
    let mut i = InputInfo::default();
    let r = unsafe {
        sys::call(
            sys::INPUT_INFO,
            &mut i as *mut InputInfo as u64,
            core::mem::size_of::<InputInfo>() as u64,
            0,
        )
    };
    if r == 0 { Some(i) } else { None }
}

/// The mouse: pointer events from every mouse attached.
pub struct Mouse {
    h: Handle,
}

impl Mouse {
    pub fn open() -> Result<Mouse> {
        let h = check(unsafe { sys::call(sys::INPUT_OPEN, sys::INPUT_POINTER, 0, 0) })?;
        Ok(Mouse {
            h: unsafe { Handle::from_raw(h) },
        })
    }

    pub fn handle(&self) -> i64 {
        self.h.raw()
    }

    /// Events available now (possibly none). Motion with unchanged buttons
    /// arrives merged.
    pub fn poll(&self, out: &mut [PointerEvent]) -> Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        let n = check(unsafe {
            sys::call(
                sys::INPUT_READ,
                self.h.raw() as u64,
                out.as_mut_ptr() as u64,
                out.len() as u64,
            )
        })?;
        Ok(n as usize)
    }
}

/// What a key press means for text entry.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Key {
    Char(char),
    Enter,
    Backspace,
    Tab,
    Escape,
    Up,
    Down,
    Left,
    Right,
    Delete,
    Home,
    End,
    Other(u16),
}

const LOWER: &[u8; 0x39] = b"\0\0\0\0abcdefghijklmnopqrstuvwxyz1234567890\0\0\0\0 -=[]\\\0;'`,./";
const UPPER: &[u8; 0x39] = b"\0\0\0\0ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\0\0\0\0 _+{}|\0:\"~<>?";

/// US layout. Returns `None` for releases and pure modifier keys.
pub fn translate(e: &KeyEvent) -> Option<Key> {
    if e.pressed == 0 || (0xE0..=0xE7).contains(&e.usage) {
        return None;
    }
    let u = e.usage as usize;
    Some(match e.usage {
        0x28 | 0x58 => Key::Enter,
        0x2A => Key::Backspace,
        0x2B => Key::Tab,
        0x29 => Key::Escape,
        0x52 => Key::Up,
        0x51 => Key::Down,
        0x50 => Key::Left,
        0x4F => Key::Right,
        0x4C => Key::Delete,
        0x4A => Key::Home,
        0x4D => Key::End,
        _ if u < LOWER.len() && LOWER[u] != 0 => {
            let shift = e.mods & MOD_SHIFT != 0;
            let letter = LOWER[u].is_ascii_lowercase();
            let caps = e.mods & MOD_CAPS != 0 && letter;
            let c = if shift != caps { UPPER[u] } else { LOWER[u] };
            if e.mods & MOD_CTRL != 0 && letter {
                Key::Char((LOWER[u] - b'a' + 1) as char)
            } else {
                Key::Char(c as char)
            }
        }
        other => Key::Other(other),
    })
}
