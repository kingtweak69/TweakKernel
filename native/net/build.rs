//! ring (the cryptography under rustls) builds its x86-64 assembly only
//! for operating systems it knows, but its C code calls that assembly on
//! every x86-64 target. TweakOS programs are ELF with the System V ABI,
//! like Linux, so the assembly ring ships pregenerated for Linux works as
//! is: this compiles it. ring's sources are found next to it in Cargo's
//! registry (the version from Cargo.lock), or at $RING_SRC.

use std::path::PathBuf;

const ASM: &[&str] = &[
    "pregenerated/aes-gcm-avx2-x86_64-elf.S",
    "pregenerated/aesni-gcm-x86_64-elf.S",
    "pregenerated/aesni-x86_64-elf.S",
    "pregenerated/chacha-x86_64-elf.S",
    "pregenerated/chacha20_poly1305_x86_64-elf.S",
    "pregenerated/ghash-x86_64-elf.S",
    "pregenerated/p256-x86_64-asm-elf.S",
    "pregenerated/sha256-x86_64-elf.S",
    "pregenerated/sha512-x86_64-elf.S",
    "pregenerated/vpaes-x86_64-elf.S",
    "pregenerated/x86_64-mont-elf.S",
    "pregenerated/x86_64-mont5-elf.S",
    "third_party/fiat/asm/fiat_curve25519_adx_mul.S",
    "third_party/fiat/asm/fiat_curve25519_adx_square.S",
];

fn ring_version() -> String {
    let lock = std::fs::read_to_string("../Cargo.lock").expect("native/Cargo.lock");
    let mut lines = lock.lines();
    while let Some(l) = lines.next() {
        if l == "name = \"ring\"" {
            let v = lines.next().unwrap();
            return v
                .trim_start_matches("version = \"")
                .trim_end_matches('"')
                .to_string();
        }
    }
    panic!("ring is not in Cargo.lock");
}

fn ring_src() -> PathBuf {
    println!("cargo:rerun-if-env-changed=RING_SRC");
    if let Ok(p) = std::env::var("RING_SRC") {
        return p.into();
    }
    let version = ring_version();
    let home = std::env::var("CARGO_HOME")
        .map(PathBuf::from)
        .unwrap_or_else(|_| PathBuf::from(std::env::var("HOME").unwrap()).join(".cargo"));
    for reg in std::fs::read_dir(home.join("registry/src")).expect("Cargo's registry") {
        let dir = reg.unwrap().path().join(format!("ring-{}", version));
        if dir.join("pregenerated").is_dir() {
            return dir;
        }
    }
    panic!("ring-{} sources not found; set RING_SRC", version);
}

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-changed=../Cargo.lock");
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("none") {
        return; // ring builds its own assembly everywhere else
    }
    let src = ring_src();
    let mut b = cc::Build::new();
    b.include(src.join("include"))
        .include(src.join("pregenerated"));
    for f in ASM {
        b.file(src.join(f));
    }
    b.compile("ring_asm_tweakos");
}
