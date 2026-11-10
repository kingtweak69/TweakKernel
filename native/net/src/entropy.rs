//! Randomness for TLS (ring through getrandom): the CPU's hardware random
//! number generator. RDSEED gives fresh entropy; RDRAND (a DRBG reseeded
//! from it) is the fallback. Both are user-mode instructions on every
//! x86-64 CPU TweakKernel targets that has them (CPUID checked).

use core::arch::x86_64::{__cpuid, __cpuid_count, _rdrand64_step, _rdseed64_step};

fn has_rdseed() -> bool {
    __cpuid_count(7, 0).ebx & (1 << 18) != 0
}

fn has_rdrand() -> bool {
    __cpuid(1).ecx & (1 << 30) != 0
}

#[target_feature(enable = "rdseed")]
unsafe fn seed64() -> Option<u64> {
    let mut v = 0u64;
    for _ in 0..100 {
        if _rdseed64_step(&mut v) == 1 {
            return Some(v);
        }
        core::hint::spin_loop();
    }
    None
}

#[target_feature(enable = "rdrand")]
unsafe fn rand64() -> Option<u64> {
    let mut v = 0u64;
    for _ in 0..100 {
        if _rdrand64_step(&mut v) == 1 {
            return Some(v);
        }
    }
    None
}

fn fill(buf: &mut [u8]) -> Result<(), getrandom::Error> {
    let (seed, rand) = (has_rdseed(), has_rdrand());
    if !seed && !rand {
        return Err(getrandom::Error::UNSUPPORTED);
    }
    for chunk in buf.chunks_mut(8) {
        let v = unsafe {
            (if seed { seed64() } else { None })
                .or_else(|| if rand { rand64() } else { None })
        };
        let v = v.ok_or(getrandom::Error::FAILED_RDRAND)?;
        chunk.copy_from_slice(&v.to_le_bytes()[..chunk.len()]);
    }
    Ok(())
}

getrandom::register_custom_getrandom!(fill);

/// For the startup check: does this machine have a hardware RNG?
pub fn available() -> bool {
    has_rdseed() || has_rdrand()
}
