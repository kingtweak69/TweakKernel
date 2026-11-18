//! Standard streams. stdout/stderr are the pipes the parent passed in
//! slots 1 and 2; without one, output goes to the kernel debug log (serial).

use core::fmt;

use crate::{pipe, start, sys};

pub fn debug(bytes: &[u8]) {
    for chunk in bytes.chunks(256) {
        unsafe {
            sys::call(sys::DEBUG, chunk.as_ptr() as u64, chunk.len() as u64, 0);
        }
    }
}

/// Writes all of `bytes` to the stream in slot `slot`, waiting while the
/// pipe is full. Falls back to the debug log when the slot is empty.
pub fn write_slot(slot: usize, bytes: &[u8]) {
    let h = start::inherited(slot);
    if h == 0 || pipe::write_all_raw(h, bytes).is_err() {
        debug(bytes);
    }
}

pub struct Stdout;
pub struct Stderr;

/// Where stdout goes instead of slot 1, when set: a service sends its
/// output to the client it is serving (single-threaded programs only).
static mut STDOUT_HOOK: Option<fn(&[u8])> = None;

/// Sends stdout to `hook` (None: back to slot 1).
pub fn set_stdout_hook(hook: Option<fn(&[u8])>) {
    unsafe { STDOUT_HOOK = hook };
}

impl fmt::Write for Stdout {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        match unsafe { STDOUT_HOOK } {
            Some(h) => h(s.as_bytes()),
            None => write_slot(1, s.as_bytes()),
        }
        Ok(())
    }
}

impl fmt::Write for Stderr {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        write_slot(2, s.as_bytes());
        Ok(())
    }
}

/// Debug-log writer (always serial), for system components.
pub struct Log;

impl fmt::Write for Log {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        debug(s.as_bytes());
        Ok(())
    }
}

#[macro_export]
macro_rules! print {
    ($($a:tt)*) => {{ let _ = core::fmt::Write::write_fmt(&mut $crate::io::Stdout, format_args!($($a)*)); }};
}

#[macro_export]
macro_rules! println {
    () => { $crate::print!("\n") };
    ($($a:tt)*) => {{ $crate::print!($($a)*); $crate::print!("\n"); }};
}

#[macro_export]
macro_rules! eprintln {
    ($($a:tt)*) => {{ let _ = core::fmt::Write::write_fmt(&mut $crate::io::Stderr, format_args!($($a)*)); $crate::io::write_slot(2, b"\n"); }};
}

/// Kernel log line (serial), independent of stdout.
#[macro_export]
macro_rules! log {
    ($($a:tt)*) => {{ let _ = core::fmt::Write::write_fmt(&mut $crate::io::Log, format_args!($($a)*)); $crate::io::debug(b"\n"); }};
}
