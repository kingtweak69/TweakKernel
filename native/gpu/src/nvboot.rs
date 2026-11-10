//! `gpu nvidia boot`: stage 2a of NVIDIA bring-up on Blackwell (GB20x).
//!
//! Sets up everything GSP-RM boots from in system memory and asks the FSP
//! to boot GSP-FMC through its chain of trust, as Linux's nouveau does
//! (nvkm/subdev/gsp/gh100.c, fsp/gh100.c, rm/r535/gsp.c; MIT):
//!
//! - the FMC image (contiguous) and its boot parameters;
//! - the GSP-RM ELF's .fwimage in DMA pages, with radix3 page tables;
//! - its GB20x signature and the RISC-V bootloader;
//! - the WPR metadata (GspFwWprMeta): what FMC lays out in VRAM;
//! - libos arguments: three log buffers and the RM arguments, whose
//!   message queues share one buffer.
//!
//! Then it sends the COT message through the FSP's EMEM queue, waits for
//! the FSP's reply and for the GSP's registers to unlock, and watches what
//! GSP-RM does: its init log filling up, its status queue, its mailbox.
//! The RPCs nouveau queues before boot (system info, registry) are not sent
//! yet, so GSP-RM is not expected to finish initialising; this stage proves
//! the boot chain.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use nvfw::boot as nb;
use tweak_rt::pci::{self, Dma, Mmio};
use tweak_rt::{fs, println, time};

const FW: &str = "/TweakOS/Firmware/nvidia";
const FSP_EMEMC: u64 = 0x8F2AC0;
const FSP_EMEMD: u64 = 0x8F2AC4;
const FSP_QUEUE_HEAD: u64 = 0x8F2C00;
const FSP_QUEUE_TAIL: u64 = 0x8F2C04;
const FSP_MSGQ_HEAD: u64 = 0x8F2C80;
const FSP_MSGQ_TAIL: u64 = 0x8F2C84;
const FSP_BOOT_STATUS: u64 = 0xAD00BC;
const GSP_MAILBOX0: u64 = 0x110040;
const GSP_MAILBOX1: u64 = 0x110044;
const GSP_APP_VERSION: u64 = 0x110080;
const GSP_HWCFG2: u64 = 0x1100F4;
const GSP_RISCV_CPUCTL: u64 = 0x111388;

struct Regs {
    dev: u32,
    pages: Vec<(u64, Mmio)>,
}

impl Regs {
    fn win(&mut self, addr: u64) -> Result<&Mmio, String> {
        let page = addr & !0xFFF;
        if !self.pages.iter().any(|(p, _)| *p == page) {
            let m = Mmio::map(self.dev, 0, page, 0x1000)
                .map_err(|e| format!("map 0x{:x}: {:?}", page, e))?;
            self.pages.push((page, m));
        }
        Ok(&self.pages.iter().find(|(p, _)| *p == page).unwrap().1)
    }
    fn rd(&mut self, addr: u64) -> u32 {
        match self.win(addr) {
            Ok(m) => m.read32((addr & 0xFFF) as usize),
            Err(_) => 0xFFFF_FFFF,
        }
    }
    fn wr(&mut self, addr: u64, v: u32) {
        if let Ok(m) = self.win(addr) {
            m.write32((addr & 0xFFF) as usize, v);
        }
    }
}

fn dma(size: usize, contiguous: bool, what: &str) -> Result<Dma, String> {
    let r = if contiguous {
        Dma::contiguous(size)
    } else {
        Dma::new(size)
    };
    r.map_err(|e| format!("no DMA memory for {} ({} KiB): {:?}", what, size >> 10, e))
}

fn read_file(path: &str) -> Result<Vec<u8>, String> {
    fs::File::open(path)
        .and_then(|f| f.read_all())
        .map_err(|e| format!("{}: {:?}", path, e))
}

fn wait<F: FnMut() -> bool>(ms: u64, mut done: F) -> bool {
    let end = time::ticks() + ms.div_ceil(10);
    loop {
        if done() {
            return true;
        }
        if time::ticks() >= end {
            return false;
        }
        time::sleep_ticks(1);
    }
}

fn locked(v: u32) -> bool {
    v & 0xFFFF_FF00 == 0xBADF_4100
}

pub fn boot(idx: u32, vram_mib: u32) -> Result<(), String> {
    let mut r = Regs {
        dev: idx,
        pages: Vec::new(),
    };
    if r.rd(FSP_BOOT_STATUS) != 0xFF {
        return Err("the FSP has not finished its secure boot".into());
    }
    if !locked(r.rd(GSP_MAILBOX0)) {
        return Err(format!(
            "the GSP is not in its locked pre-boot state (mailbox0 0x{:08x}); power the laptop off and on first",
            r.rd(GSP_MAILBOX0)
        ));
    }

    // ---- the firmware ----
    let fmc_file = read_file(&format!("{}/gb202/gsp/fmc-570.144.bin", FW))?;
    let fmc = nvfw::Fmc::parse(&fmc_file).map_err(|e| format!("FMC image invalid: {:?}", e))?;
    fmc.check_gb20x()
        .map_err(|_| String::from("FMC image has the wrong chain-of-trust sizes"))?;
    let mut fmc_img = dma(fmc.image.len(), true, "the FMC image")?;
    fmc_img.bytes()[..fmc.image.len()].copy_from_slice(fmc.image);
    println!(
        "gpu:   FMC image: {} KiB at 0x{:x}",
        fmc.image.len() >> 10,
        fmc_img.phys(0)
    );

    let bl_file = read_file(&format!("{}/gb202/gsp/bootloader-570.144.bin", FW))?;
    let w = |b: &[u8], i: usize| u32::from_le_bytes(b[i..i + 4].try_into().unwrap());
    if bl_file.len() < 24 || w(&bl_file, 0) != 0x10DE {
        return Err("bootloader: not an NVIDIA firmware file".into());
    }
    let (hoff, doff, dsize) = (
        w(&bl_file, 12) as usize,
        w(&bl_file, 16) as usize,
        w(&bl_file, 20) as usize,
    );
    if hoff + 84 > bl_file.len() || doff + dsize > bl_file.len() {
        return Err("bootloader: truncated".into());
    }
    let app_version = w(&bl_file, hoff + 28);
    let (manifest_off, data_off, code_off) = (
        w(&bl_file, hoff + 32),
        w(&bl_file, hoff + 40),
        w(&bl_file, hoff + 48),
    );
    let mut bl = dma(dsize, true, "the bootloader")?;
    bl.bytes()[..dsize].copy_from_slice(&bl_file[doff..doff + dsize]);
    println!(
        "gpu:   bootloader: {} KiB, code +{} data +{} manifest +{}",
        dsize >> 10,
        code_off,
        data_off,
        manifest_off
    );

    let rm_path = format!("{}/ga102/gsp/gsp-570.144.bin", FW);
    let rm = fs::File::open(&rm_path).map_err(|e| format!("{}: {:?}", rm_path, e))?;
    let mut read =
        |off: u64, buf: &mut [u8]| matches!(rm.read_at(buf, off), Ok(n) if n == buf.len());
    let secs =
        nvfw::Elf64Sections::new(&mut read, rm.size()).map_err(|e| format!("GSP-RM: {:?}", e))?;
    let img = secs
        .find(&mut read, ".fwimage")
        .ok()
        .flatten()
        .ok_or("GSP-RM: no .fwimage")?;
    let sigsec = secs
        .find(&mut read, ".fwsignature_gb20x")
        .ok()
        .flatten()
        .ok_or("GSP-RM: no GB20x signature")?;
    let mut fw = dma(img.size as usize, false, "the GSP-RM image")?;
    {
        let bytes = fw.bytes();
        let mut done = 0usize;
        while done < img.size as usize {
            let n = (img.size as usize - done).min(1 << 20);
            if !read(img.offset + done as u64, &mut bytes[done..done + n]) {
                return Err("GSP-RM: read failed".into());
            }
            done += n;
        }
    }
    let mut sig = dma(((sigsec.size as usize) + 255) & !255, true, "the signature")?;
    {
        let n = sigsec.size as usize;
        if !read(sigsec.offset, &mut sig.bytes()[..n]) {
            return Err("GSP-RM: signature read failed".into());
        }
    }
    println!(
        "gpu:   GSP-RM image: {} MiB in {} pages; signature {} bytes",
        img.size >> 20,
        fw.pages().len(),
        sigsec.size
    );

    // ---- radix3 over the image ----
    let fw_pages: Vec<u64> = fw
        .pages()
        .iter()
        .copied()
        .take((img.size as usize).div_ceil(4096))
        .collect();
    let l2_count = (fw_pages.len() * 8).div_ceil(4096);
    let mut lvl0 = dma(4096, true, "radix3 level 0")?;
    let mut lvl1 = dma(4096, true, "radix3 level 1")?;
    let mut lvl2 = dma(l2_count * 4096, false, "radix3 level 2")?;
    let (l1, l2) = nb::radix3(&fw_pages, lvl2.pages()).ok_or("radix3: image too large")?;
    for (i, v) in l1.iter().enumerate() {
        lvl1.bytes()[i * 8..i * 8 + 8].copy_from_slice(&v.to_le_bytes());
    }
    for (i, v) in l2.iter().enumerate() {
        lvl2.bytes()[i * 8..i * 8 + 8].copy_from_slice(&v.to_le_bytes());
    }
    let l1_phys = lvl1.phys(0);
    lvl0.bytes()[..8].copy_from_slice(&l1_phys.to_le_bytes());

    // ---- libos arguments: logs, RM arguments, queues ----
    let mut libos = dma(4096, true, "libos arguments")?;
    let mut logs = Vec::new();
    for name in ["LOGINIT", "LOGINTR", "LOGRM"] {
        let mut b = dma(0x10000, true, name)?;
        let base = b.phys(0);
        nb::log_init(b.bytes(), base);
        logs.push((name, b));
    }
    let mut shm = dma(nb::SHM_SIZE, true, "the message queues")?;
    let shm_base = shm.phys(0);
    nb::shared_init(shm.bytes(), shm_base);
    let mut rmargs = dma(4096, true, "RM arguments")?;
    rmargs.bytes()[..72].copy_from_slice(&nb::rm_args(shm_base));
    for (i, (name, b)) in logs.iter().enumerate() {
        let a = nb::libos_arg(name, b.phys(0), 0x10000);
        libos.bytes()[i * 32..i * 32 + 32].copy_from_slice(&a);
    }
    let a = nb::libos_arg("RMARGS", rmargs.phys(0), 4096);
    libos.bytes()[96..128].copy_from_slice(&a);

    // ---- WPR metadata and FMC parameters ----
    let mut meta = dma(4096, true, "the WPR metadata")?;
    let m = nb::WprMeta {
        radix3_addr: lvl0.phys(0),
        radix3_size: img.size,
        bootloader_addr: bl.phys(0),
        bootloader_size: dsize as u64,
        bootloader_code_offset: code_off as u64,
        bootloader_data_offset: data_off as u64,
        bootloader_manifest_offset: manifest_off as u64,
        signature_addr: sig.phys(0),
        signature_size: sigsec.size,
        fb_bytes: (vram_mib as u64) << 20,
    };
    meta.bytes()[..256].copy_from_slice(&m.bytes());
    let mut params = dma(4096, true, "the FMC parameters")?;
    params.bytes()[..nb::FMC_PARAMS_SIZE]
        .copy_from_slice(&nb::fmc_params(meta.phys(0), libos.phys(0)));
    println!(
        "gpu:   heap {} MiB, reserved 0x{:x}, WPR meta 0x{:x}, FMC params 0x{:x}, queues 0x{:x}",
        nb::wpr_heap_size((vram_mib as u64) << 20) >> 20,
        nb::reserved_size(),
        meta.phys(0),
        params.phys(0),
        shm_base
    );

    // ---- the chain of trust ----
    let msg = nb::cot_message(
        fmc_img.phys(0),
        params.phys(0),
        fmc.hash,
        fmc.public_key,
        fmc.signature,
    );
    if !wait(1000, || r.rd(FSP_QUEUE_HEAD) == r.rd(FSP_QUEUE_TAIL)) {
        return Err("the FSP's command queue is busy".into());
    }
    r.wr(FSP_EMEMC, 1 << 24); // write, auto-increment, from offset 0
    for c in msg.chunks(4) {
        r.wr(FSP_EMEMD, u32::from_le_bytes(c.try_into().unwrap()));
    }
    r.wr(FSP_QUEUE_TAIL, (msg.len() - 4) as u32);
    r.wr(FSP_QUEUE_HEAD, 0);
    println!("gpu:   COT message sent to the FSP ({} bytes)", msg.len());
    if !wait(2000, || r.rd(FSP_MSGQ_HEAD) != r.rd(FSP_MSGQ_TAIL)) {
        return Err("the FSP did not reply within 2 s".into());
    }
    let size = (r.rd(FSP_MSGQ_TAIL).wrapping_sub(r.rd(FSP_MSGQ_HEAD)) as usize + 4).min(256);
    let mut reply = Vec::new();
    r.wr(FSP_EMEMC, 1 << 25); // read, auto-increment, from offset 0
    for _ in 0..size / 4 {
        reply.extend_from_slice(&r.rd(FSP_EMEMD).to_le_bytes());
    }
    r.wr(FSP_MSGQ_TAIL, 0);
    r.wr(FSP_MSGQ_HEAD, 0);
    match nb::fsp_reply(&reply) {
        nb::FspReply::Ok => println!("gpu:   FSP: chain of trust accepted"),
        other => return Err(format!("FSP refused the COT message: {:?}", other)),
    }

    // ---- GSP-FMC releases the GSP ----
    // As gh100_gsp_lockdown_released: 0xbadf41xx = still locked; while
    // FMC runs, mailbox0/1 may hold the parameters' address; any other
    // value is an error code; done when HWCFG2's lockdown bit clears. Then
    // mailbox0 must be 0.
    let args = params.phys(0);
    let mut mb0 = 0;
    let released = wait(4000, || {
        mb0 = r.rd(GSP_MAILBOX0);
        if locked(mb0) {
            return false;
        }
        if mb0 != 0 && (((r.rd(GSP_MAILBOX1) as u64) << 32) | mb0 as u64) != args {
            return true; // an error code
        }
        r.rd(GSP_HWCFG2) & (1 << 13) == 0
    });
    let mb1 = r.rd(GSP_MAILBOX1);
    println!("gpu:   GSP mailbox0 0x{:08x} mailbox1 0x{:08x}", mb0, mb1);
    if !released {
        return Err("GSP-FMC boot timed out (the GSP stayed locked)".into());
    }
    if mb0 != 0 {
        return Err(format!("GSP-FMC boot failed: mailbox0 0x{:08x}", mb0));
    }
    println!("gpu:   GSP-FMC booted: the GSP is unlocked");
    r.wr(GSP_APP_VERSION, app_version);
    let cpuctl = r.rd(GSP_RISCV_CPUCTL);
    println!(
        "gpu:   GSP RISC-V CPUCTL 0x{:08x} ({})",
        cpuctl,
        if cpuctl & (1 << 7) != 0 {
            "active"
        } else {
            "not active"
        }
    );

    // ---- what GSP-RM does: read its status queue ----
    // Status queue entries (msgSize 4 KiB from entryOff) are GSP_MSG_QUEUE_ELEMENTs:
    // checkSum +32, seqNum +36, elemCount +40, then the RPC header at +48
    // (length +56, function +60, rpc_result +64). Our read pointer for it is
    // the rx header in the command queue (+32); GSP-RM stops posting when the
    // queue is full, so it has to move.
    let statq = nb::SHM_PTE_BYTES + nb::QUEUE_SIZE;
    let cmdq_rx = nb::SHM_PTE_BYTES + 32;
    let rd = |b: &[u8], at: usize| u32::from_le_bytes(b[at..at + 4].try_into().unwrap());
    let mut rptr: u32 = 0;
    let mut seen = 0u32;
    let mut counts: Vec<(u32, u32)> = Vec::new();
    let mut init_done = false;
    let end = time::ticks() + 1500;
    let mut shown = 0;
    while time::ticks() < end {
        let q = shm.bytes();
        let count = rd(q, statq + 12).max(1);
        let entry0 = rd(q, statq + 28) as usize;
        let size = rd(q, statq + 8) as usize;
        let wptr = rd(q, statq + 16);
        if entry0 == 0 || size == 0 || wptr == rptr {
            time::sleep_ticks(1);
            continue;
        }
        let at = statq + entry0 + rptr as usize * size;
        let elems = rd(q, at + 40).max(1);
        let (len, func, result) = (rd(q, at + 56), rd(q, at + 60), rd(q, at + 64));
        seen += 1;
        match counts.iter_mut().find(|(f, _)| *f == func) {
            Some((_, n)) => *n += 1,
            None => counts.push((func, 1)),
        }
        if func == 0x1001 {
            init_done = true;
        }
        if shown < 12 || func == 0x1001 || func == 0x1006 {
            shown += 1;
            let text = if func == 0x100C || func == 0x1006 {
                let body = &q[at + 80..(at + 80 + (len as usize).min(160)).min(q.len())];
                let t: String = body
                    .iter()
                    .take_while(|&&c| c != 0)
                    .map(|&c| {
                        if (32..127).contains(&c) {
                            c as char
                        } else {
                            '.'
                        }
                    })
                    .collect();
                format!(" \"{}\"", t)
            } else {
                String::new()
            };
            println!(
                "gpu:   msg {}: {} (0x{:x}) len {} result 0x{:x} elems {}{}",
                seen,
                gsp_event(func),
                func,
                len,
                result,
                elems,
                text
            );
        }
        rptr = (rptr + elems) % count;
        let q = shm.bytes();
        q[cmdq_rx..cmdq_rx + 4].copy_from_slice(&rptr.to_le_bytes());
    }
    let mut summary = String::new();
    for (f, n) in &counts {
        summary.push_str(&format!(" {}x{}", gsp_event(*f), n));
    }
    println!("gpu:   {} message(s) from GSP-RM:{}", seen, summary);
    let mut line = String::from("gpu:   logs");
    for (name, b) in logs.iter_mut() {
        let pp = u64::from_le_bytes(b.bytes()[..8].try_into().unwrap());
        line.push_str(&format!(" {} {}", name, pp));
    }
    println!("{}, mailbox0 0x{:08x}", line, r.rd(GSP_MAILBOX0));
    if init_done {
        println!("gpu: GSP-RM finished initialising (GSP_INIT_DONE)");
    } else {
        println!(
            "gpu: GSP-RM is running but has not finished initialising (stage 2b sends it system info and the registry)"
        );
    }
    println!("gpu: power the laptop off (not restart) before using the NVIDIA GPU again");
    // Keep the DMA memory alive until the report is printed; the kernel
    // stops bus mastering and frees it when gpu exits.
    drop((
        fmc_img, bl, fw, sig, lvl0, lvl1, lvl2, libos, shm, rmargs, meta, params,
    ));
    Ok(())
}

/// The GSP-RM event names (r570 msgfn.h); RPC replies are numbers.
fn gsp_event(f: u32) -> String {
    let name = match f {
        0x1001 => "GSP_INIT_DONE",
        0x1002 => "RUN_CPU_SEQUENCER",
        0x1003 => "POST_EVENT",
        0x1004 => "RC_TRIGGERED",
        0x1005 => "MMU_FAULT_QUEUED",
        0x1006 => "OS_ERROR_LOG",
        0x100C => "LIBOS_PRINT",
        0x100F => "PERF_BRIDGELESS_INFO",
        0x101C => "GSP_LOCKDOWN_NOTICE",
        0x1020 => "POST_NOCAT_RECORD",
        _ => "",
    };
    if name.is_empty() {
        format!("rpc{}", f)
    } else {
        name.into()
    }
}

pub fn run(idx: u32, vram_mib: u32) -> i32 {
    match pci::command(idx, pci::CMD_MEMORY | pci::CMD_MASTER) {
        Ok(cmd) => println!("gpu: stage 2a: bus mastering on (command {:04x})", cmd),
        Err(e) => {
            println!("gpu: cannot enable bus mastering: {:?}", e);
            return 1;
        }
    }
    match boot(idx, vram_mib) {
        Ok(()) => 0,
        Err(e) => {
            println!("gpu: stage 2a stopped: {}", e);
            1
        }
    }
}
