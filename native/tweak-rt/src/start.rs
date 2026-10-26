//! Process entry: the kernel starts the first thread at `_start` with the
//! read-only startup block in rdi (System V's first argument).

use core::ffi::CStr;

use crate::sys::Startup;

static mut STARTUP: *const Startup = core::ptr::null();

/// # Safety
/// Called once, by the entry point, with the kernel's startup pointer.
pub unsafe fn init(s: *const Startup) {
    unsafe {
        STARTUP = s;
    }
}

fn startup() -> Option<&'static Startup> {
    unsafe {
        let p = STARTUP;
        if p.is_null() { None } else { Some(&*p) }
    }
}

fn nth(table: *const *const u8, count: u32, i: usize) -> Option<&'static str> {
    if i >= count as usize {
        return None;
    }
    unsafe {
        let p = *table.add(i);
        CStr::from_ptr(p as *const core::ffi::c_char).to_str().ok()
    }
}

/// The process arguments (`argv[0]` is the program name).
pub fn args() -> impl Iterator<Item = &'static str> {
    let (t, n) = startup()
        .map(|s| (s.argv, s.argc))
        .unwrap_or((core::ptr::null(), 0));
    (0..n as usize).filter_map(move |i| nth(t, n, i))
}

/// The environment as `KEY=VALUE` strings.
pub fn env() -> impl Iterator<Item = &'static str> {
    let (t, n) = startup()
        .map(|s| (s.envp, s.envc))
        .unwrap_or((core::ptr::null(), 0));
    (0..n as usize).filter_map(move |i| nth(t, n, i))
}

pub fn var(key: &str) -> Option<&'static str> {
    env().find_map(|kv| {
        let (k, v) = kv.split_once('=')?;
        if k == key { Some(v) } else { None }
    })
}

/// The handle the parent passed in slot `i` (0 = stdin, 1 = stdout,
/// 2 = stderr by convention), or 0.
pub fn inherited(i: usize) -> i64 {
    startup()
        .map(|s| {
            if i < s.nhandles as usize {
                s.handles[i]
            } else {
                0
            }
        })
        .unwrap_or(0)
}

pub fn pid() -> u64 {
    startup().map(|s| s.pid).unwrap_or(0)
}

/// Declares the program's `main(&[&str]) -> i32` and the process entry.
#[macro_export]
macro_rules! entry {
    ($main:path) => {
        /// # Safety
        /// Only the kernel calls this, once, with its startup block.
        #[unsafe(no_mangle)]
        pub unsafe extern "C" fn _start(startup: *const $crate::sys::Startup) -> ! {
            unsafe { $crate::start::init(startup) };
            let code: i32 = $main();
            $crate::process::exit(code)
        }
    };
}
