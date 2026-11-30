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

/// Moves the wall clock by `delta` seconds (`CLOCK_ADJUST`, 0.20.0; at
/// most a day either way). Returns the new wall clock in seconds.
pub fn adjust(delta: i64) -> crate::Result<u64> {
    let r = unsafe { sys::call(sys::CLOCK_ADJUST, delta as u64, 0, 0) };
    crate::error::check(r).map(|v| v as u64)
}

/// 0.20.2: the next boot's kernel (an x86-64 ELF file's bytes), written to
/// the BIOS boot partition's spare slot; the running kernel stays until
/// [`reboot`].
pub fn kernel_update(image: &[u8]) -> crate::Result<()> {
    let r = unsafe { sys::call(sys::KERNEL_UPDATE, image.as_ptr() as u64, image.len() as u64, 0) };
    crate::error::check(r).map(|_| ())
}

/// 0.20.2: flushes the disks and restarts the machine.
pub fn reboot() -> ! {
    unsafe { sys::call(sys::REBOOT, 0, 0, 0) };
    loop {}
}

/// The clock setting, from `/TweakOS/Config/clock` (default when absent).
pub fn clock_config() -> crate::tz::ClockConfig {
    crate::fs::read_to_string(crate::tz::CONFIG)
        .map(|t| crate::tz::ClockConfig::parse(&t))
        .unwrap_or_default()
}

/// A calendar time: (year, month 1-12, day 1-31, hour, minute, second).
pub type Civil = (u64, u32, u32, u32, u32, u32);

/// Local calendar time now in the configured zone, and the zone's name
/// ("UTC" when none is set or it is unknown).
pub fn local_now() -> Option<(Civil, alloc::string::String)> {
    let secs = (wall_ns()? / 1_000_000_000) as i64;
    let c = clock_config();
    let zone = c
        .zone
        .as_deref()
        .and_then(crate::tz::canonical)
        .unwrap_or("UTC");
    let off = crate::tz::offset(zone, secs).unwrap_or(0);
    Some((utc((secs + off).max(0) as u64), zone.into()))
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
