//! Host test harness for tweak-rt's pure modules (tweak-rt itself only
//! builds for TweakOS): `make test-rt-host`.
extern crate alloc;
#[path = "../src/tz.rs"]
mod tz;
