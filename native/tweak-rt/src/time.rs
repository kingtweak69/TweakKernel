//! Time: the kernel tick (100 Hz today).

use crate::sys;

pub const HZ: u64 = 100;

pub fn ticks() -> u64 {
    unsafe { sys::call(sys::TICKS, 0, 0, 0) as u64 }
}

pub fn sleep_ticks(mut n: u64) {
    while n > 0 {
        let step = core::cmp::min(n, 1000);
        unsafe {
            sys::call(sys::SLEEP, step, 0, 0);
        }
        n -= step;
    }
}
