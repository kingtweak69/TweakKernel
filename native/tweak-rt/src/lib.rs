//! TweakOS Native runtime for TweakKernel.
//!
//! The no_std foundation native TweakOS programs build on: the process
//! entry (`entry!`), a heap (`alloc` works), raw syscalls, and safe wrappers
//! for files, processes, pipes, the keyboard and the framebuffer. It targets
//! TweakKernel's own ABI; it is not a POSIX layer.

#![no_std]

extern crate alloc;

pub mod audio;
pub mod display;
pub mod error;
pub mod fs;
pub mod handle;
pub mod heap;
pub mod input;
pub mod io;
pub mod pci;
pub mod pipe;
pub mod process;
pub mod shm;
pub mod sock;
pub mod start;
pub mod sys;
pub mod time;
pub mod tz;

pub use error::{Error, Result};

#[global_allocator]
static HEAP: heap::Heap = heap::Heap::new();

#[panic_handler]
fn panic(info: &core::panic::PanicInfo) -> ! {
    let _ = core::fmt::Write::write_fmt(&mut io::Log, format_args!("panic: {}\n", info));
    process::exit(101)
}
