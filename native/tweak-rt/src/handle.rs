//! Owned kernel handles: closed exactly once, on drop.

use crate::sys;

#[derive(Debug)]
pub struct Handle(i64);

impl Handle {
    /// # Safety
    /// `raw` must be a live handle this process owns and nobody else closes.
    pub unsafe fn from_raw(raw: i64) -> Handle {
        Handle(raw)
    }

    pub fn raw(&self) -> i64 {
        self.0
    }

    /// Gives up ownership without closing.
    pub fn into_raw(self) -> i64 {
        let r = self.0;
        core::mem::forget(self);
        r
    }
}

impl Drop for Handle {
    fn drop(&mut self) {
        unsafe {
            sys::call(sys::CLOSE, self.0 as u64, 0, 0);
        }
    }
}

/// Waits until `h` is signaled, or `ticks` pass (`None` = forever).
/// Returns `true` when signaled.
pub fn wait(h: i64, ticks: Option<u64>) -> crate::Result<bool> {
    let r = crate::error::check(unsafe {
        sys::call(
            sys::WAIT_ONE,
            h as u64,
            ticks.unwrap_or(sys::WAIT_INFINITE),
            0,
        )
    })?;
    Ok(r != sys::WAIT_TIMEOUT)
}

/// Waits for any of up to eight handles; returns the index that fired, or
/// `None` on timeout.
pub fn wait_any(hs: &[i64], ticks: Option<u64>) -> crate::Result<Option<usize>> {
    let r = crate::error::check(unsafe {
        sys::call6(
            sys::WAIT_MULTIPLE,
            hs.as_ptr() as u64,
            hs.len() as u64,
            ticks.unwrap_or(sys::WAIT_INFINITE),
            0,
            0,
            0,
        )
    })?;
    Ok(if r == sys::WAIT_TIMEOUT {
        None
    } else {
        Some((r & 0x7F) as usize)
    })
}
