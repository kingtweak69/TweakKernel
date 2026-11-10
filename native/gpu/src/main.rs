//! gpu: TweakOS's GPU driver tool (TweakKernel 0.18.0 device access).
//!
//!   gpu [list]                   the display controllers the kernel recorded
//!   gpu peek <dev> <bar> <off>   one 32-bit register (claims the device)
//!   gpu nvidia                   stage 1 of NVIDIA bring-up: a read-only report
//!   gpu nvidia boot              stage 2a: boot GSP-FMC through the FSP (nvboot.rs)
//!
//! Stage 1 changes nothing on the GPU except turning its memory decoding on
//! while it runs (the kernel turns it back off when gpu exits). It reads
//! the chip id, the VRAM size, whether the FSP (the GPU's own security
//! processor) finished its secure boot, the state of the GSP (the RISC-V
//! core GSP-RM will run on) and the FSP's message queues, and checks the
//! firmware files the boot will need. Register addresses: Linux's nouveau
//! (MIT) headers for GH100/GB202.

#![no_std]
#![no_main]

extern crate alloc;

mod nvboot;

use alloc::vec::Vec;
use tweak_rt::pci::{self, Mmio};
use tweak_rt::{fs, println};

fn parse_num(s: &str) -> Option<u64> {
    if let Some(h) = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        u64::from_str_radix(h, 16).ok()
    } else {
        s.parse().ok()
    }
}

fn list() -> i32 {
    let devs = match pci::list() {
        Ok(d) => d,
        Err(e) => {
            println!(
                "gpu: no device list from the kernel ({:?}; TweakKernel 0.18.0 or later)",
                e
            );
            return 1;
        }
    };
    if devs.is_empty() {
        println!("gpu: no display controllers");
    }
    for (i, d) in &devs {
        let state = if d.flags & pci::MINE != 0 {
            "mine"
        } else if d.flags & pci::CLAIMED != 0 {
            "claimed"
        } else if d.flags & pci::CLAIMABLE != 0 {
            "free"
        } else {
            "the screen"
        };
        println!(
            "gpu: {} {:x}:{:x}.{} {:04x}:{:04x} class {:02x}{:02x} rev {:02x} command {:04x} ({})",
            i,
            d.bus,
            d.dev,
            d.func,
            d.vendor,
            d.device,
            d.class_code,
            d.subclass,
            d.revision,
            d.command,
            state
        );
        for b in 0..6 {
            if d.bar_size[b] != 0 {
                println!(
                    "gpu:   bar{} 0x{:x} {} KiB",
                    b,
                    d.bar_base[b],
                    d.bar_size[b] >> 10
                );
            }
        }
    }
    0
}

/// Claims device `idx` and turns its memory decoding on.
fn open(idx: u32) -> Result<(), tweak_rt::Error> {
    pci::claim(idx)?;
    let cmd = pci::command(idx, pci::CMD_MEMORY)?;
    println!(
        "gpu: device {} claimed, memory decoding on (command {:04x})",
        idx, cmd
    );
    Ok(())
}

fn peek(args: &[&str]) -> i32 {
    let (Some(dev), Some(bar), Some(off)) = (
        args.first().and_then(|a| parse_num(a)),
        args.get(1).and_then(|a| parse_num(a)),
        args.get(2).and_then(|a| parse_num(a)),
    ) else {
        println!("usage: gpu peek <device> <bar> <offset>");
        return 2;
    };
    if let Err(e) = open(dev as u32) {
        println!("gpu: cannot claim device {}: {:?}", dev, e);
        return 1;
    }
    let page = off & !0xFFF;
    match Mmio::map(dev as u32, bar as u32, page, 0x1000) {
        Ok(m) => {
            println!(
                "gpu: bar{} +0x{:x} = 0x{:08x}",
                bar,
                off,
                m.read32((off - page) as usize & !3)
            );
            0
        }
        Err(e) => {
            println!("gpu: cannot map bar{} at 0x{:x}: {:?}", bar, page, e);
            1
        }
    }
}

/// DMA memory for device `dev`: one contiguous run and one in chunks,
/// written and read back, their physical pages checked.
fn dmatest(args: &[&str]) -> i32 {
    let Some(dev) = args.first().and_then(|a| parse_num(a)) else {
        println!("usage: gpu dmatest <device>");
        return 2;
    };
    if let Err(e) = open(dev as u32) {
        println!("gpu: cannot claim device {}: {:?}", dev, e);
        return 1;
    }
    let (mut c, mut n) = match (
        pci::Dma::contiguous(64 << 10),
        pci::Dma::new((3 << 20) + 4096),
    ) {
        (Ok(c), Ok(n)) => (c, n),
        (a, b) => {
            println!("gpu: DMA allocation failed: {:?} {:?}", a.err(), b.err());
            return 1;
        }
    };
    let contiguous = c.pages().windows(2).all(|w| w[1] == w[0] + 4096);
    let chunked = n.pages()[..512].windows(2).all(|w| w[1] == w[0] + 4096);
    let below4g = c
        .pages()
        .iter()
        .chain(n.pages())
        .all(|&p| p < 1 << 32 && p != 0);
    let zero = c.bytes().iter().all(|&b| b == 0) && n.bytes().iter().all(|&b| b == 0);
    for (i, b) in n.bytes().iter_mut().enumerate() {
        *b = i as u8;
    }
    let kept = n.bytes().iter().enumerate().all(|(i, &b)| b == i as u8);
    println!(
        "gpu: dma {} pages at 0x{:x} contiguous {}, {} pages chunked {}, below 4 GiB {}, zeroed {}, kept {}",
        c.pages().len(),
        c.phys(0),
        contiguous,
        n.pages().len(),
        chunked,
        below4g,
        zero,
        kept
    );
    if contiguous && chunked && below4g && zero && kept {
        println!("gpu: dma ok");
        0
    } else {
        1
    }
}

/// One register of BAR 0 (each read maps its page; there are few).
struct Bar0 {
    dev: u32,
    pages: Vec<(u64, Mmio)>,
}

impl Bar0 {
    fn rd(&mut self, addr: u64) -> Option<u32> {
        let page = addr & !0xFFF;
        if !self.pages.iter().any(|(p, _)| *p == page) {
            let m = Mmio::map(self.dev, 0, page, 0x1000).ok()?;
            self.pages.push((page, m));
        }
        let (_, m) = self.pages.iter().find(|(p, _)| *p == page)?;
        Some(m.read32((addr - page) as usize))
    }
}

const FW_DIR: &str = "/TweakOS/Firmware/nvidia";

fn check_firmware() {
    println!("gpu: firmware in {}", FW_DIR);
    let fmc_path = alloc::format!("{}/gb202/gsp/fmc-570.144.bin", FW_DIR);
    match fs::File::open(&fmc_path).and_then(|f| f.read_all()) {
        Ok(bytes) => match nvfw::Fmc::parse(&bytes) {
            Ok(fmc) => println!(
                "gpu:   fmc-570.144.bin: valid, image {} bytes, hash {} key {} signature {} ({})",
                fmc.image.len(),
                fmc.hash.len(),
                fmc.public_key.len(),
                fmc.signature.len(),
                if fmc.check_gb20x().is_ok() {
                    "GB20x sizes"
                } else {
                    "NOT GB20x sizes"
                }
            ),
            Err(e) => println!("gpu:   fmc-570.144.bin: INVALID ({:?})", e),
        },
        Err(e) => println!("gpu:   fmc-570.144.bin: missing ({:?})", e),
    }
    let bl = alloc::format!("{}/gb202/gsp/bootloader-570.144.bin", FW_DIR);
    match fs::stat(&bl) {
        Ok(st) => println!("gpu:   bootloader-570.144.bin: {} bytes", st.bytes),
        Err(e) => println!("gpu:   bootloader-570.144.bin: missing ({:?})", e),
    }
    let rm = alloc::format!("{}/ga102/gsp/gsp-570.144.bin", FW_DIR);
    match fs::File::open(&rm) {
        Ok(f) => {
            let size = f.size();
            let mut read =
                |off: u64, buf: &mut [u8]| matches!(f.read_at(buf, off), Ok(n) if n == buf.len());
            match nvfw::Elf64Sections::new(&mut read, size) {
                Ok(s) => {
                    let img = s.find(&mut read, ".fwimage").ok().flatten();
                    let sig = s.find(&mut read, ".fwsignature_gb20x").ok().flatten();
                    println!(
                        "gpu:   gsp-570.144.bin: {} MiB, {} sections, .fwimage {}, GB20x signature {}",
                        size >> 20,
                        s.count,
                        img.map(|x| alloc::format!("{} MiB", x.size >> 20))
                            .unwrap_or("MISSING".into()),
                        sig.map(|x| alloc::format!("{} bytes", x.size))
                            .unwrap_or("MISSING".into())
                    );
                }
                Err(e) => println!("gpu:   gsp-570.144.bin: not an ELF64 ({:?})", e),
            }
        }
        Err(e) => println!("gpu:   gsp-570.144.bin: missing ({:?})", e),
    }
}

fn nvidia(boot: bool) -> i32 {
    let devs = pci::list().unwrap_or_default();
    let Some((idx, d)) = devs.iter().find(|(_, d)| d.vendor == 0x10DE) else {
        println!("gpu: no NVIDIA GPU");
        check_firmware();
        return 1;
    };
    println!(
        "gpu: NVIDIA {:04x}:{:04x} at {:x}:{:x}.{} rev {:02x}, BAR0 {} MiB, BAR1 {} MiB",
        d.vendor,
        d.device,
        d.bus,
        d.dev,
        d.func,
        d.revision,
        d.bar_size[0] >> 20,
        d.bar_size[1] >> 20
    );
    if d.flags & pci::CLAIMABLE == 0 {
        println!("gpu: it shows the screen here; stage 1 leaves it alone");
        return 1;
    }
    if let Err(e) = open(*idx) {
        println!("gpu: cannot claim it: {:?}", e);
        return 1;
    }
    let mut r = Bar0 {
        dev: *idx,
        pages: Vec::new(),
    };
    let show = |name: &str, v: Option<u32>| match v {
        Some(v) => println!("gpu:   {:<34} 0x{:08x}", name, v),
        None => println!("gpu:   {:<34} (cannot map)", name),
    };
    let boot0 = r.rd(0x0);
    let boot42 = r.rd(0xA00);
    show("PMC_BOOT_0", boot0);
    show("PMC_BOOT_42", boot42);
    if boot0 == Some(0xFFFF_FFFF) {
        println!("gpu: registers read all ones: the GPU is not answering (powered off?)");
        return 1;
    }
    if let Some(b) = boot42 {
        let chip = (b >> 20) & 0x1FF;
        let family = match chip >> 4 {
            0x16 => "Turing",
            0x17 => "Ampere",
            0x19 => "Ada",
            0x18 => "Hopper",
            0x1A | 0x1B => "Blackwell",
            _ => "unknown",
        };
        println!(
            "gpu:   chip 0x{:03x} ({}{})",
            chip,
            family,
            if chip == 0x1B7 { ", GB207" } else { "" }
        );
    }
    let vram = r.rd(0x1183A4);
    show("VRAM size (MiB) 0x1183a4", vram);
    let fsp = r.rd(0xAD00BC);
    show("FSP boot status 0xad00bc", fsp);
    match fsp {
        Some(0xFF) => println!("gpu:   FSP secure boot: complete"),
        Some(0) => println!("gpu:   FSP secure boot: FAILED or not finished"),
        _ => println!("gpu:   FSP secure boot: unexpected value"),
    }
    for q in 0..2u64 {
        show(
            &alloc::format!("FSP queue {} head/tail", q),
            r.rd(0x8F2C00 + q * 8),
        );
        show("", r.rd(0x8F2C04 + q * 8));
        show(
            &alloc::format!("FSP msgq {} head/tail", q),
            r.rd(0x8F2C80 + q * 8),
        );
        show("", r.rd(0x8F2C84 + q * 8));
    }
    let mb0 = r.rd(0x110040);
    show("GSP falcon mailbox0", mb0);
    show("GSP falcon mailbox1", r.rd(0x110044));
    let hw2 = r.rd(0x1100F4);
    show("GSP falcon HWCFG2", hw2);
    // 0xbadf41xx: the GPU refused the read. The GSP's registers stay locked
    // to the CPU until the FSP has booted GSP-FMC (nouveau checks mailbox0
    // for exactly this before the boot is done).
    let locked = |v: Option<u32>| matches!(v, Some(x) if x & 0xFFFF_FF00 == 0xBADF_4100);
    if locked(mb0) || locked(hw2) {
        println!("gpu:   GSP registers: locked (0xbadf41xx): normal before the FSP boots GSP-FMC");
    } else if let Some(h) = hw2 {
        println!(
            "gpu:   GSP RISC-V BR lockdown: {}",
            if h & (1 << 13) != 0 {
                "locked"
            } else {
                "released"
            }
        );
    }
    let cpuctl = r.rd(0x111388);
    show("GSP RISC-V CPUCTL", cpuctl);
    if let Some(c) = cpuctl.filter(|&c| !locked(Some(c))) {
        println!(
            "gpu:   GSP RISC-V: {}",
            if c & (1 << 4) != 0 {
                "halted (not started yet)"
            } else {
                "running"
            }
        );
    }
    check_firmware();
    if boot {
        let vram = vram.filter(|&v| v > 0 && v < 1 << 20).unwrap_or(0);
        if vram == 0 {
            println!("gpu: no VRAM size; not booting");
            return 1;
        }
        return nvboot::run(*idx, vram);
    }
    println!("gpu: stage 1 done; nothing was written to the GPU (decoding goes back off on exit)");
    0
}

fn main() -> i32 {
    let args: Vec<&str> = tweak_rt::start::args().collect();
    match args.get(1).copied() {
        None | Some("list") => list(),
        Some("peek") => peek(&args[2..]),
        Some("dmatest") => dmatest(&args[2..]),
        Some("nvidia") => nvidia(args.get(2) == Some(&"boot")),
        Some(_) => {
            println!("usage: gpu [list | peek <dev> <bar> <off> | dmatest <dev> | nvidia [boot]]");
            2
        }
    }
}

tweak_rt::entry!(main);
