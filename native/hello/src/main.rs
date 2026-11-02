//! hello: the smallest native TweakOS program. Prints its arguments and an
//! environment variable to stdout, then exits with the number of arguments.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec::Vec;
use tweak_rt::println;

fn main() -> i32 {
    let args: Vec<&str> = tweak_rt::start::args().collect();
    println!(
        "hello from native TweakOS (pid {})",
        tweak_rt::process::id()
    );
    for (i, a) in args.iter().enumerate() {
        println!("  argv[{}] = {}", i, a);
    }
    if let Some(v) = tweak_rt::start::var("TWEAKOS") {
        println!("  TWEAKOS = {}", v);
    }
    args.len() as i32
}

tweak_rt::entry!(main);
