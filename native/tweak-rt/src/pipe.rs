//! Pipes: non-blocking kernel calls plus waits on the pipe end.

use crate::error::{Error, check};
use crate::handle::{Handle, wait};
use crate::{Result, sys};

pub struct Reader(pub Handle);
pub struct Writer(pub Handle);

/// A new pipe: (read end, write end).
pub fn pipe() -> Result<(Reader, Writer)> {
    let mut ids = [0i64; 2];
    check(unsafe { sys::call(sys::PIPE_CREATE, ids.as_mut_ptr() as u64, 0, 0) })?;
    unsafe {
        Ok((
            Reader(Handle::from_raw(ids[0])),
            Writer(Handle::from_raw(ids[1])),
        ))
    }
}

/// Reads what is available, waiting until something is. `Ok(0)` is EOF.
pub fn read_raw(h: i64, buf: &mut [u8]) -> Result<usize> {
    loop {
        let r = unsafe {
            sys::call(
                sys::PIPE_READ,
                h as u64,
                buf.as_mut_ptr() as u64,
                buf.len() as u64,
            )
        };
        match check(r) {
            Ok(n) => return Ok(n as usize),
            Err(Error::Again) => {
                wait(h, None)?;
            }
            Err(e) => return Err(e),
        }
    }
}

/// Reads what is available right now; `Ok(None)` when the pipe is empty.
pub fn try_read_raw(h: i64, buf: &mut [u8]) -> Result<Option<usize>> {
    let r = unsafe {
        sys::call(
            sys::PIPE_READ,
            h as u64,
            buf.as_mut_ptr() as u64,
            buf.len() as u64,
        )
    };
    match check(r) {
        Ok(n) => Ok(Some(n as usize)),
        Err(Error::Again) => Ok(None),
        Err(e) => Err(e),
    }
}

pub fn write_all_raw(h: i64, mut bytes: &[u8]) -> Result<()> {
    while !bytes.is_empty() {
        let r = unsafe {
            sys::call(
                sys::PIPE_WRITE,
                h as u64,
                bytes.as_ptr() as u64,
                bytes.len() as u64,
            )
        };
        match check(r) {
            Ok(n) => bytes = &bytes[n as usize..],
            Err(Error::Again) => {
                wait(h, None)?;
            }
            Err(e) => return Err(e),
        }
    }
    Ok(())
}

impl Reader {
    pub fn read(&self, buf: &mut [u8]) -> Result<usize> {
        read_raw(self.0.raw(), buf)
    }
}

impl Writer {
    pub fn write_all(&self, bytes: &[u8]) -> Result<()> {
        write_all_raw(self.0.raw(), bytes)
    }
}
