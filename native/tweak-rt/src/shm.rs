//! Named shared memory and named mutexes (NS_CREATE/NS_OPEN, classes
//! section 6 and mutex 7), for programs that talk without a parent/child
//! pipe: a service creates them by name, clients open them. A name
//! disappears with the last handle to its object.

use crate::{error, sys};

const NS_CREATE: u64 = 60;
const NS_OPEN: u64 = 61;
const SECTION_MAP: u64 = 43;
const SECTION_UNMAP: u64 = 44;
const MUTEX_RELEASE: u64 = 51;
const CLASS_SECTION: u64 = 6;
const CLASS_MUTEX: u64 = 7;
const RIGHT_READ: u64 = 1;
const RIGHT_WRITE: u64 = 2;
const RIGHT_WAIT: u64 = 16;
const RIGHT_QUERY: u64 = 256;
const PROT_RW: u64 = 3;

/// A mapped named section.
pub struct Shared {
    handle: crate::handle::Handle,
    base: *mut u8,
    size: usize,
}

impl Shared {
    /// Creates `name` (`size` bytes, at most 4 MiB, zeroed) and maps it.
    pub fn create(name: &str, size: usize) -> crate::Result<Shared> {
        let h = error::check(unsafe {
            sys::call6(
                NS_CREATE,
                name.as_ptr() as u64,
                name.len() as u64,
                CLASS_SECTION,
                0,
                size as u64,
                0,
            )
        })?;
        Shared::map(h, size)
    }

    /// Opens an existing `name` and maps `size` bytes of it.
    pub fn open(name: &str, size: usize) -> crate::Result<Shared> {
        let h = error::check(unsafe {
            sys::call6(
                NS_OPEN,
                name.as_ptr() as u64,
                name.len() as u64,
                CLASS_SECTION,
                RIGHT_READ | RIGHT_WRITE | RIGHT_QUERY,
                0,
                0,
            )
        })?;
        Shared::map(h, size)
    }

    fn map(h: i64, size: usize) -> crate::Result<Shared> {
        let handle = unsafe { crate::handle::Handle::from_raw(h) };
        let base = error::check(unsafe {
            sys::call6(SECTION_MAP, h as u64, 0, PROT_RW, 0, size as u64, 0)
        })?;
        Ok(Shared {
            handle,
            base: base as *mut u8,
            size,
        })
    }

    pub fn ptr(&self) -> *mut u8 {
        self.base
    }

    pub fn len(&self) -> usize {
        self.size
    }

    pub fn is_empty(&self) -> bool {
        self.size == 0
    }

    pub fn handle(&self) -> i64 {
        self.handle.raw()
    }
}

impl Drop for Shared {
    /// Unmaps the view (the mapping holds a reference to the section, so a
    /// name only disappears once every view and handle is gone).
    fn drop(&mut self) {
        unsafe {
            sys::call(SECTION_UNMAP, self.base as u64, 0, 0);
        }
    }
}

/// A named mutex: one owner at a time; a dead owner abandons it.
pub struct Mutex {
    handle: crate::handle::Handle,
}

impl Mutex {
    pub fn create(name: &str) -> crate::Result<Mutex> {
        let h = error::check(unsafe {
            sys::call6(
                NS_CREATE,
                name.as_ptr() as u64,
                name.len() as u64,
                CLASS_MUTEX,
                0,
                0,
                0,
            )
        })?;
        Ok(Mutex {
            handle: unsafe { crate::handle::Handle::from_raw(h) },
        })
    }

    pub fn open(name: &str) -> crate::Result<Mutex> {
        let h = error::check(unsafe {
            sys::call6(
                NS_OPEN,
                name.as_ptr() as u64,
                name.len() as u64,
                CLASS_MUTEX,
                RIGHT_WAIT | RIGHT_QUERY,
                0,
                0,
            )
        })?;
        Ok(Mutex {
            handle: unsafe { crate::handle::Handle::from_raw(h) },
        })
    }

    /// Takes it, waiting up to `ticks` (None = forever); false on timeout.
    /// An abandoned mutex counts as taken.
    pub fn lock(&self, ticks: Option<u64>) -> crate::Result<bool> {
        crate::handle::wait(self.handle.raw(), ticks)
    }

    pub fn unlock(&self) {
        unsafe {
            sys::call(MUTEX_RELEASE, self.handle.raw() as u64, 0, 0);
        }
    }
}

const CLASS_EVENT: u64 = 4;
const RIGHT_SIGNAL: u64 = 64;
const EVENT_SET: u64 = 27;

/// A named event another program created, opened to signal it (TweakDesktop's
/// window protocol wakes the desktop this way).
pub struct Event {
    handle: crate::handle::Handle,
}

impl Event {
    pub fn open(name: &str) -> crate::Result<Event> {
        let h = error::check(unsafe {
            sys::call6(
                NS_OPEN,
                name.as_ptr() as u64,
                name.len() as u64,
                CLASS_EVENT,
                RIGHT_SIGNAL,
                0,
                0,
            )
        })?;
        Ok(Event {
            handle: unsafe { crate::handle::Handle::from_raw(h) },
        })
    }

    /// Signals it.
    pub fn set(&self) {
        unsafe {
            sys::call(EVENT_SET, self.handle.raw() as u64, 0, 0);
        }
    }
}
