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

/// Wall-clock time in nanoseconds since the Unix epoch (M15, `CLOCK_WALL`):
/// the RTC reading taken at boot plus elapsed ticks. `None` when the kernel
/// could not read a clock at boot.
pub fn wall_ns() -> Option<u64> {
    let r = unsafe { sys::call(sys::CLOCK_WALL, 0, 0, 0) };
    if r > 0 { Some(r as u64) } else { None }
}

/// A UTC calendar time: (year, month 1-12, day 1-31, hour, minute, second).
pub fn utc(secs: u64) -> (u64, u32, u32, u32, u32, u32) {
    let days = secs / 86400;
    let rem = secs % 86400;
    // Civil date from days since 1970-01-01 (H. Hinnant's algorithm).
    let z = days as i64 + 719468;
    let era = z.div_euclid(146097);
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
    let y = (yoe + era * 400 + if m <= 2 { 1 } else { 0 }) as u64;
    (
        y,
        m,
        d,
        (rem / 3600) as u32,
        (rem / 60 % 60) as u32,
        (rem % 60) as u32,
    )
}

/// The newest bytes of the kernel log (`KLOG_READ`, TweakKernel 0.17.0):
/// boot messages and programs' log lines, oldest first. `None` on an older
/// kernel.
pub fn kernel_log(buf: &mut [u8]) -> Option<usize> {
    let r = unsafe { sys::call(sys::KLOG_READ, buf.as_mut_ptr() as u64, buf.len() as u64, 0) };
    if r >= 0 { Some(r as usize) } else { None }
}
