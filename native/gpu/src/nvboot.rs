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
//! the FSP's reply and for the GSP's registers to unlock.
//!
//! Stage 2b: before the boot, the two RPCs nouveau queues go on the command
//! queue (GSP_SET_SYSTEM_INFO and SET_REGISTRY, r570_gsp_set_system_info
//! and r535_gsp_rpc_set_registry). After the unlock the GSP's doorbell
//! rings and the status queue is read until GSP-RM reports GSP_INIT_DONE,
//! running the register commands it asks for (RUN_CPU_SEQUENCER) and
//! printing its error logs and replies on the way (r535_gsp_rpc_poll).

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use nvfw::boot as nb;
use nvfw::rpc;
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
/// The GSP falcon's register 0xc00: GSP-RM's command queue doorbell
/// (r535_gsp_cmdq_push).
const GSP_DOORBELL: u64 = 0x110C00;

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

pub fn boot(idx: u32, dev: &pci::Device, vram_mib: u32) -> Result<(), String> {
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

    // ---- stage 2b: the RPCs GSP-RM reads first ----
    let info = rpc::SystemInfo {
        bar0: dev.bar_base[0],
        bar1: dev.bar_base[1],
        bar2: dev.bar_base[3],
        bus: dev.bus,
        dev: dev.dev,
        func: dev.func,
        vendor: dev.vendor,
        device: dev.device,
        subsystem_vendor: dev.subsystem_vendor,
        subsystem_device: dev.subsystem_device,
        revision: dev.revision,
    };
    rpc::cmdq_push(
        shm.bytes(),
        0,
        rpc::FN_GSP_SET_SYSTEM_INFO,
        &rpc::system_info(&info),
    )
    .map_err(|e| format!("command queue: {:?}", e))?;
    rpc::cmdq_push(
        shm.bytes(),
        1,
        rpc::FN_SET_REGISTRY,
        &rpc::registry(&rpc::REGISTRY),
    )
    .map_err(|e| format!("command queue: {:?}", e))?;
    println!(
        "gpu:   queued SET_SYSTEM_INFO (BAR0 0x{:x} BAR1 0x{:x} BAR2 0x{:x}) and SET_REGISTRY ({} keys)",
        info.bar0,
        info.bar1,
        info.bar2,
        rpc::REGISTRY.len()
    );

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

    // ---- stage 2b: GSP-RM's messages until GSP_INIT_DONE ----
    r.wr(GSP_DOORBELL, 0);
    let mut g = Gsp {
        r: &mut r,
        shm: &mut shm,
        seq: 2,
        counts: Vec::new(),
        seen: 0,
        shown: 0,
    };
    let init = g.wait_for(rpc::EV_GSP_INIT_DONE, 3000);
    let mut summary = String::new();
    for (f, n) in &g.counts {
        summary.push_str(&format!(" {}x{}", gsp_event(*f), n));
    }
    println!("gpu:   {} message(s) from GSP-RM:{}", g.seen, summary);
    let mut line = String::from("gpu:   logs");
    for (name, b) in logs.iter_mut() {
        let pp = u64::from_le_bytes(b.bytes()[..8].try_into().unwrap());
        line.push_str(&format!(" {} {}", name, pp));
    }
    println!("{}, mailbox0 0x{:08x}", line, g.r.rd(GSP_MAILBOX0));
    match init {
        Ok(m) => {
            println!(
                "gpu: GSP-RM finished initialising (GSP_INIT_DONE, result 0x{:x}): stage 2b done",
                m.result
            );
            if let Err(e) = stage3(&mut g) {
                println!("gpu: stopped: {}", e);
            }
        }
        Err(e) => println!("gpu: stage 2b stopped: {}", e),
    }
    println!("gpu: power the laptop off (not restart) before using the NVIDIA GPU again");
    // Keep the DMA memory alive until the report is printed; the kernel
    // stops bus mastering and frees it when gpu exits.
    drop((
        fmc_img, bl, fw, sig, lvl0, lvl1, lvl2, libos, shm, rmargs, meta, params,
    ));
    Ok(())
}

/// The driver's VRAM through the BAR0 window (1 MiB at a time, moved only
/// when an access falls outside it).
struct Vram {
    window: Option<u64>,
}

impl Vram {
    fn at(&mut self, r: &mut Regs, addr: u64) -> u64 {
        let base = addr & !(rpc::BAR0_WINDOW_SIZE - 1);
        if self.window != Some(base) {
            r.wr(rpc::BAR0_WINDOW, (base >> 16) as u32);
            self.window = Some(base);
        }
        rpc::BAR0_WINDOW_DATA + (addr - base)
    }
    fn wr32(&mut self, r: &mut Regs, addr: u64, v: u32) {
        let a = self.at(r, addr);
        r.wr(a, v);
    }
    fn rd32(&mut self, r: &mut Regs, addr: u64) -> u32 {
        let a = self.at(r, addr);
        r.rd(a)
    }
    fn wr64(&mut self, r: &mut Regs, addr: u64, v: u64) {
        self.wr32(r, addr, v as u32);
        self.wr32(r, addr + 4, (v >> 32) as u32);
    }
    fn rd64(&mut self, r: &mut Regs, addr: u64) -> u64 {
        self.rd32(r, addr) as u64 | ((self.rd32(r, addr + 4) as u64) << 32)
    }
    fn zero(&mut self, r: &mut Regs, addr: u64, bytes: u64) {
        for off in (0..bytes).step_by(4) {
            self.wr32(r, addr + off, 0);
        }
    }
}

/// A bump allocator over the driver's VRAM: page-aligned, never freed (one
/// `gpu` run).
struct VramAlloc {
    next: u64,
    end: u64,
}

impl VramAlloc {
    fn alloc(&mut self, bytes: u64, align: u64) -> Option<u64> {
        let at = self.next.div_ceil(align) * align;
        if at.checked_add(bytes)? > self.end {
            return None;
        }
        self.next = at + bytes;
        Some(at)
    }
}

/// Writes a page-table mapping into VRAM: zeroes the new tables, applies
/// the entries, then reads every entry back.
fn apply_mapping(r: &mut Regs, vram: &mut Vram, m: &nvfw::mmu::Mapping) -> Result<(), String> {
    for t in &m.0 {
        vram.zero(r, t.0, nvfw::mmu::PAGE);
    }
    for &(a, v) in &m.1 {
        vram.wr64(r, a, v);
    }
    for &(a, v) in &m.1 {
        let back = vram.rd64(r, a);
        if back != v {
            return Err(format!(
                "page table entry at 0x{:x} reads 0x{:x}, not 0x{:x}",
                a, back, v
            ));
        }
    }
    Ok(())
}

/// Talking to GSP-RM: the command queue out, the status queue in.
struct Gsp<'a> {
    r: &'a mut Regs,
    shm: &'a mut Dma,
    seq: u32,
    counts: Vec<(u32, u32)>,
    seen: u32,
    shown: u32,
}

impl Gsp<'_> {
    /// Sends one RPC and rings the doorbell.
    fn send(&mut self, function: u32, payload: &[u8]) -> Result<(), String> {
        let end = time::ticks() + 200;
        loop {
            match rpc::cmdq_push(self.shm.bytes(), self.seq, function, payload) {
                Ok(_) => break,
                Err(rpc::QueueError::Full) if time::ticks() < end => time::sleep_ticks(1),
                Err(e) => return Err(format!("command queue: {:?}", e)),
            }
        }
        self.seq += 1;
        self.r.wr(GSP_DOORBELL, 0);
        Ok(())
    }

    /// Reads messages until one with `function` arrives (`ticks` at most),
    /// handling the events GSP-RM sends meanwhile.
    fn wait_for(&mut self, function: u32, ticks: u64) -> Result<rpc::Msg, String> {
        let end = time::ticks() + ticks;
        loop {
            let msg = match rpc::msgq_pop(self.shm.bytes()) {
                None => {
                    if time::ticks() >= end {
                        return Err(format!(
                            "no {} from GSP-RM within {} s",
                            gsp_event(function),
                            ticks / 100
                        ));
                    }
                    time::sleep_ticks(1);
                    continue;
                }
                Some(Err(e)) => return Err(format!("the status queue is corrupt ({:?})", e)),
                Some(Ok(m)) => m,
            };
            self.seen += 1;
            match self.counts.iter_mut().find(|(f, _)| *f == msg.function) {
                Some((_, n)) => *n += 1,
                None => self.counts.push((msg.function, 1)),
            }
            if msg.function == function {
                return Ok(msg);
            }
            self.event(&msg)?;
        }
    }

    /// One RPC and its reply.
    fn call(&mut self, function: u32, payload: &[u8]) -> Result<rpc::Msg, String> {
        self.send(function, payload)?;
        let m = self.wait_for(function, 500)?;
        if m.result != 0 {
            return Err(format!(
                "GSP-RM answered {} with 0x{:x}",
                gsp_event(function),
                m.result
            ));
        }
        Ok(m)
    }

    /// An RM control on an object; returns its parameters as GSP-RM left them.
    fn control(
        &mut self,
        h_client: u32,
        h_object: u32,
        cmd: u32,
        params: &[u8],
    ) -> Result<Vec<u8>, String> {
        let m = self.call(
            rpc::FN_GSP_RM_CONTROL,
            &rpc::rm_control(h_client, h_object, cmd, params),
        )?;
        let (status, out) =
            rpc::rm_control_reply(&m.payload).map_err(|e| format!("control reply: {:?}", e))?;
        if status != 0 {
            return Err(format!(
                "control 0x{:08x} failed: RM status 0x{:x}",
                cmd, status
            ));
        }
        Ok(out)
    }

    /// Allocates an RM object.
    fn alloc(
        &mut self,
        h_client: u32,
        h_parent: u32,
        h_object: u32,
        class: u32,
        params: &[u8],
    ) -> Result<(), String> {
        let m = self.call(
            rpc::FN_GSP_RM_ALLOC,
            &rpc::rm_alloc(h_client, h_parent, h_object, class, params),
        )?;
        match rpc::rm_alloc_status(&m.payload) {
            Ok(0) => Ok(()),
            Ok(st) => Err(format!(
                "allocating class 0x{:x} failed: RM status 0x{:x}",
                class, st
            )),
            Err(e) => Err(format!("alloc reply: {:?}", e)),
        }
    }

    /// The events GSP-RM sends on its own (the r535_gsp_msg_ntfy handlers).
    fn event(&mut self, msg: &rpc::Msg) -> Result<(), String> {
        let n = self.seen;
        match msg.function {
            rpc::EV_RUN_CPU_SEQUENCER => match rpc::sequencer(&msg.payload) {
                Ok(ops) => {
                    println!(
                        "gpu:   msg {}: RUN_CPU_SEQUENCER, {} command(s)",
                        n,
                        ops.len()
                    );
                    run_sequencer(self.r, &ops)?;
                }
                Err(e) => println!("gpu:   msg {}: RUN_CPU_SEQUENCER unreadable ({:?})", n, e),
            },
            rpc::EV_OS_ERROR_LOG => {
                // exceptType, runlistId, chid, then errString[0x100].
                let text = rpc::c_string(msg.payload.get(12..).unwrap_or(&[]));
                println!("gpu:   msg {}: OS_ERROR_LOG \"{}\"", n, text);
            }
            _ => {
                if self.shown < 20 {
                    self.shown += 1;
                    let text = if msg.function == rpc::EV_LIBOS_PRINT {
                        format!(
                            " \"{}\"",
                            rpc::c_string(&msg.payload[..msg.payload.len().min(120)])
                        )
                    } else {
                        String::new()
                    };
                    println!(
                        "gpu:   msg {}: {} (0x{:x}) {} bytes result 0x{:x}{}",
                        n,
                        gsp_event(msg.function),
                        msg.function,
                        msg.payload.len(),
                        msg.result,
                        text
                    );
                }
            }
        }
        Ok(())
    }
}

/// Stage 3: what the GPU is (GET_GSP_STATIC_INFO, as r570_gsp_get_static_info),
/// its GPCs and TPCs (controls on GSP-RM's internal subdevice, as
/// r570_gr_gpc_mask / r570_gr_tpc_mask), then our own RM client, device and
/// subdevice (r535_gsp_client_ctor, r535_gsp_device_ctor), freed again.
fn stage3(g: &mut Gsp) -> Result<(), String> {
    let m = g.call(rpc::FN_GET_GSP_STATIC_INFO, &[0u8; rpc::STATIC_INFO_SIZE])?;
    let si = rpc::static_info(&m.payload)
        .map_err(|e| format!("static info: {:?} ({} bytes)", e, m.payload.len()))?;
    println!(
        "gpu: stage 3: {} ({}){}",
        si.name,
        si.short_name,
        if si.mobile { ", mobile" } else { "" }
    );
    println!(
        "gpu:   VRAM {} MiB, {}-bit bus, RAM type {}, L2 {} KiB",
        si.fb_length >> 20,
        si.fb_bus_width,
        si.fb_ram_type,
        si.l2_cache_size >> 10
    );
    // 0.20.0 on the GB207: bus width read 0, RAM type 128, L2 0, so the
    // firmware's layout of these fields differs from nouveau's header.
    // The raw bytes (fb_length to the name) settle it.
    let mut raw = String::from("gpu:   raw 1224..1260:");
    for c in m.payload[1224..1260].chunks(4) {
        raw.push_str(&format!(
            " {:08x}",
            u32::from_le_bytes(c.try_into().unwrap())
        ));
    }
    println!("{}", raw);
    for (i, reg) in si.regions.iter().enumerate() {
        println!(
            "gpu:   VRAM region {}: 0x{:x}-0x{:x} reserved 0x{:x} perf {}{}{}{}",
            i,
            reg.base,
            reg.limit,
            reg.reserved,
            reg.performance,
            if reg.compressed { " compressible" } else { "" },
            if reg.iso { " iso" } else { "" },
            if reg.protected { " protected" } else { "" }
        );
    }
    println!(
        "gpu:   BAR1 PDE 0x{:x}, BAR2 PDE 0x{:x}; GSP-RM's internal client 0x{:08x} device 0x{:08x} subdevice 0x{:08x}",
        si.bar1_pde,
        si.bar2_pde,
        si.h_internal_client,
        si.h_internal_device,
        si.h_internal_subdevice
    );

    // GPCs and TPCs, through GSP-RM's own subdevice.
    let (hc, hs) = (si.h_internal_client, si.h_internal_subdevice);
    let p = g.control(hc, hs, rpc::CTRL_GPU_GET_FERMI_GPC_INFO, &[0u8; 4])?;
    let gpc_mask = u32::from_le_bytes(p[..4].try_into().unwrap_or([0; 4]));
    let mut tpcs = 0;
    for gpc in 0..32u32 {
        if gpc_mask & (1 << gpc) != 0 {
            let mut params = [0u8; 8];
            params[..4].copy_from_slice(&gpc.to_le_bytes());
            let p = g.control(hc, hs, rpc::CTRL_GPU_GET_FERMI_TPC_INFO, &params)?;
            tpcs += u32::from_le_bytes(p[4..8].try_into().unwrap_or([0; 4])).count_ones();
        }
    }
    println!(
        "gpu:   {} GPC(s) (mask 0x{:x}), {} TPC(s), so {} SMs",
        gpc_mask.count_ones(),
        gpc_mask,
        tpcs,
        tpcs * 2
    );

    // Our own driver session: an RM client, a device and a subdevice.
    let client = rpc::CLIENT_HANDLE_BASE + 1;
    let (device, subdevice) = (0xDE1D_0000u32, 0x5D1D_0000u32);
    g.alloc(
        client,
        client,
        client,
        rpc::NV01_ROOT,
        &rpc::root_params(client, "tweakos-gpu"),
    )?;
    g.alloc(
        client,
        client,
        device,
        rpc::NV01_DEVICE_0,
        &rpc::device_params(client),
    )?;
    g.alloc(client, device, subdevice, rpc::NV20_SUBDEVICE_0, &[0u8; 4])?;
    let p = g.control(
        client,
        subdevice,
        rpc::CTRL_GPU_GET_FERMI_GPC_INFO,
        &[0u8; 4],
    )?;
    let ours = u32::from_le_bytes(p[..4].try_into().unwrap_or([0; 4]));
    println!(
        "gpu:   our RM client 0x{:08x}, device and subdevice allocated; it sees GPC mask 0x{:x}",
        client, ours
    );
    let m = g.call(rpc::FN_FREE, &rpc::rm_free(client, client))?;
    let st = m
        .payload
        .get(12..16)
        .map(|b| u32::from_le_bytes(b.try_into().unwrap()))
        .unwrap_or(0);
    println!("gpu:   client freed (status 0x{:x})", st);
    println!("gpu: stage 3 done: the GPU described itself and took a driver session");
    stage4(g, &si)
}

/// Stage 4: VRAM from the CPU. Through the BAR0 window, 64 KiB patterns go
/// to two places in the driver's own VRAM (the regions nouveau keeps for
/// itself, never the firmware's), then both are read back: the second
/// write moves the window away, so the first read also shows the data
/// stayed put in VRAM.
fn stage4(g: &mut Gsp, si: &rpc::StaticInfo) -> Result<(), String> {
    const BYTES: u64 = 64 << 10;
    let regions = rpc::driver_regions(si);
    for (base, size) in &regions {
        println!(
            "gpu: stage 4: driver VRAM 0x{:x}-0x{:x} ({} MiB)",
            base,
            base + size - 1,
            size >> 20
        );
    }
    let spots = rpc::test_spots(&regions, BYTES);
    if spots.is_empty() {
        return Err("no VRAM region is the driver's".into());
    }
    let saved = g.r.rd(rpc::BAR0_WINDOW);
    let set_window = |r: &mut Regs, addr: u64| -> Result<(), String> {
        r.wr(rpc::BAR0_WINDOW, (addr >> 16) as u32);
        let back = r.rd(rpc::BAR0_WINDOW);
        if back != (addr >> 16) as u32 {
            return Err(format!(
                "the BAR0 window register reads 0x{:x}, not 0x{:x}",
                back,
                addr >> 16
            ));
        }
        Ok(())
    };
    for &spot in &spots {
        set_window(g.r, spot)?;
        for off in (0..BYTES).step_by(4) {
            g.r.wr(rpc::BAR0_WINDOW_DATA + off, rpc::pattern(spot + off));
        }
    }
    let mut result = Ok(());
    for &spot in &spots {
        set_window(g.r, spot)?;
        let mut bad = 0u32;
        let mut first = None;
        for off in (0..BYTES).step_by(4) {
            let v = g.r.rd(rpc::BAR0_WINDOW_DATA + off);
            if v != rpc::pattern(spot + off) {
                bad += 1;
                first.get_or_insert((off, v));
            }
        }
        match first {
            None => println!(
                "gpu:   VRAM 0x{:x}: {} KiB written and read back intact",
                spot,
                BYTES >> 10
            ),
            Some((off, v)) => {
                println!(
                    "gpu:   VRAM 0x{:x}: {} of {} words wrong, first at +0x{:x}: 0x{:08x} (wanted 0x{:08x})",
                    spot,
                    bad,
                    BYTES / 4,
                    off,
                    v,
                    rpc::pattern(spot + off)
                );
                result = Err(String::from("VRAM did not hold the pattern"));
            }
        }
    }
    g.r.wr(rpc::BAR0_WINDOW, saved);
    result?;
    println!("gpu: stage 4 done: TweakOS wrote the GPU's memory and read it back");
    stage5(g, &regions)
}

/// Stage 5: the GPU runs our work. A GPU address space whose page tables we
/// build in VRAM (registered with RM as externally owned), a GPFIFO channel
/// on a copy engine, and one job: copy 64 KiB of VRAM to another place and
/// release a semaphore in system memory. The CPU waits for the semaphore,
/// then checks the copy through the BAR0 window (nouveau's GSP path; see
/// nvfw::chan and docs/NVIDIA.md).
fn stage5(g: &mut Gsp, regions: &[(u64, u64)]) -> Result<(), String> {
    use nvfw::chan;
    use nvfw::mmu::{Aperture, Vmm};
    const BYTES: u64 = 64 << 10;
    const CHID: u32 = 1;
    const PAYLOAD: u32 = 0x7EA4_0001;
    let &(base, size) = regions.first().ok_or("no driver VRAM")?;
    // Driver VRAM from 512 MiB in, clear of stage 4's test spots.
    let mut va = VramAlloc {
        next: base + (512 << 20),
        end: base + size - (2 << 20),
    };
    let mut vram = Vram { window: None };
    let mut take = |bytes: u64, what: &str| {
        va.alloc(bytes, 4096)
            .ok_or(format!("out of VRAM for {}", what))
    };
    let root = take(4096, "the page directory")?;
    let inst = take(chan::INST_SIZE, "the instance block")?;
    let userd = take(4096, "USERD")?;
    let src = take(BYTES, "the source")?;
    let dst = take(BYTES, "the destination")?;
    let mut tables: Vec<u64> = Vec::new();
    for _ in 0..16 {
        tables.push(take(4096, "page tables")?);
    }
    // System memory: GPFIFO ring (8 KiB, 1024 entries), push buffer, semaphore.
    let mut sys = Dma::contiguous(16 << 10).map_err(|e| format!("DMA: {:?}", e))?;
    let (ring_off, push_off, sem_off) = (0usize, 0x2000usize, 0x3000usize);

    // The GPU virtual layout.
    const VA_SYS: u64 = 0x2_0000_0000;
    const VA_SRC: u64 = 0x3_0000_0000;
    const VA_DST: u64 = 0x3_0010_0000;
    vram.zero(g.r, root, 4096);
    let mut vmm = Vmm::new(root);
    let mut next_table = tables.into_iter();
    let mut alloc = || next_table.next();
    let mut maps = Vec::new();
    for page in 0..4u64 {
        maps.push(
            vmm.map(
                VA_SYS + page * 4096,
                sys.phys(page as usize * 4096),
                1,
                Aperture::System,
                &mut alloc,
            )
            .map_err(|e| format!("map: {:?}", e))?,
        );
    }
    maps.push(
        vmm.map(VA_SRC, src, BYTES / 4096, Aperture::Vram, &mut alloc)
            .map_err(|e| format!("map: {:?}", e))?,
    );
    maps.push(
        vmm.map(VA_DST, dst, BYTES / 4096, Aperture::Vram, &mut alloc)
            .map_err(|e| format!("map: {:?}", e))?,
    );
    for m in &maps {
        apply_mapping(g.r, &mut vram, m)?;
    }
    println!(
        "gpu: stage 5: page tables built (root 0x{:x}, {} tables), sysmem at VA 0x{:x}, VRAM 0x{:x} -> VA 0x{:x}, 0x{:x} -> VA 0x{:x}",
        root,
        maps.iter().map(|m| m.0.len()).sum::<usize>() + 1,
        VA_SYS,
        src,
        VA_SRC,
        dst,
        VA_DST
    );

    // The test data: a pattern in the source, zeroes in the destination.
    for off in (0..BYTES).step_by(4) {
        vram.wr32(g.r, src + off, rpc::pattern(src + off) ^ 0x5A5A_0000);
        vram.wr32(g.r, dst + off, 0);
    }
    vram.zero(g.r, inst, chan::INST_SIZE);
    vram.zero(g.r, userd, 4096);

    // RM: a client, device and subdevice of our own for the channel.
    let client = rpc::CLIENT_HANDLE_BASE + 2;
    let (device, subdevice) = (0xDE1D_0001u32, 0x5D1D_0001u32);
    let (h_vas, h_chan, h_ce) = (0x90F1_0000u32, 0xF1F0_0000 | CHID, 0xCAB5_0001u32);
    g.alloc(
        client,
        client,
        client,
        rpc::NV01_ROOT,
        &rpc::root_params(client, "tweakos-ce"),
    )?;
    let result = (|| -> Result<(), String> {
        g.alloc(
            client,
            client,
            device,
            rpc::NV01_DEVICE_0,
            &rpc::device_params(client),
        )?;
        g.alloc(client, device, subdevice, rpc::NV20_SUBDEVICE_0, &[0u8; 4])?;
        g.alloc(
            client,
            device,
            h_vas,
            chan::FERMI_VASPACE_A,
            &chan::vaspace_params(),
        )?;
        g.control(
            client,
            device,
            chan::CTRL_DMA_SET_PAGE_DIRECTORY,
            &chan::set_page_directory_params(root, h_vas),
        )?;
        println!(
            "gpu:   VA space 0x{:x} is ours (page directory 0x{:x} registered)",
            h_vas, root
        );
        // TLB: forget anything cached for this page directory.
        g.r.wr(chan::MMU_INVALIDATE_PDB, (root >> 8) as u32);
        g.r.wr(chan::MMU_INVALIDATE_UPPER_PDB, 0);
        g.r.wr(chan::MMU_INVALIDATE, chan::MMU_INVALIDATE_ALL_VA);
        // 0.20.0 on the GB207: this register never cleared its trigger bit
        // (with GSP-RM the CPU may not own it). Ask RM instead, and since a
        // fresh address space has nothing cached, carry on either way.
        if !wait(200, || g.r.rd(chan::MMU_INVALIDATE) & 0x8000_0000 == 0) {
            println!(
                "gpu:   TLB invalidate register reads 0x{:08x} (PDB 0x{:08x}); asking RM",
                g.r.rd(chan::MMU_INVALIDATE),
                g.r.rd(chan::MMU_INVALIDATE_PDB)
            );
            let mut p = [0u8; 8];
            p[..4].copy_from_slice(&h_vas.to_le_bytes());
            p[4..].copy_from_slice(&1u32.to_le_bytes()); // ALL
            match g.control(client, device, chan::CTRL_DMA_INVALIDATE_TLB, &p) {
                Ok(_) => println!("gpu:   RM invalidated the TLB"),
                Err(e) => println!(
                    "gpu:   RM TLB invalidate failed ({}); going on, nothing is cached yet",
                    e
                ),
            }
        }

        // Which copy engine, which runlist; the method buffer size.
        let t = g.control(
            client,
            subdevice,
            chan::CTRL_FIFO_GET_DEVICE_INFO_TABLE,
            &[0u8; chan::DEVICE_INFO_TABLE_SIZE],
        )?;
        let engines = chan::device_info(&t);
        let grce = g.r.rd(chan::GRCE_MASK) & 0x3FF;
        let mut list = String::new();
        for e in &engines {
            list.push_str(&format!(" {:x}@{}", e.rm_type, e.runlist));
        }
        println!(
            "gpu:   engines (RM type@runlist):{}; GRCE mask 0x{:x}",
            list, grce
        );
        let (engine_type, runlist, lce) =
            chan::pick_copy_engine(&engines, grce).ok_or("no copy engine")?;
        let mb = g.control(
            client,
            subdevice,
            chan::CTRL_CE_GET_FAULT_METHOD_BUFFER_SIZE,
            &[0u8; 4],
        )?;
        let mb_size = u32::from_le_bytes(mb[..4].try_into().unwrap_or([0; 4])) as usize;
        if mb_size == 0 {
            return Err("RM reports a zero method buffer size".into());
        }
        let mthdbuf = Dma::contiguous(mb_size).map_err(|e| format!("DMA: {:?}", e))?;
        println!(
            "gpu:   copy engine {} (NV2080 type 0x{:x}) on runlist {}; method buffer {} bytes",
            lce, engine_type, runlist, mb_size
        );

        // The channel, bound and scheduled; the copy engine object in it.
        let m = chan::ChannelMemory {
            gpfifo_va: VA_SYS + ring_off as u64,
            gpfifo_entries: 1024,
            instance: inst,
            userd,
            method_buffer: mthdbuf.phys(0),
            method_buffer_size: mb_size as u64,
        };
        g.alloc(
            client,
            device,
            h_chan,
            chan::BLACKWELL_CHANNEL_GPFIFO_B,
            &chan::channel_params(CHID, true, h_vas, engine_type, &m),
        )?;
        g.control(
            client,
            h_chan,
            chan::CTRL_CHANNEL_BIND,
            &engine_type.to_le_bytes(),
        )?;
        g.control(client, h_chan, chan::CTRL_CHANNEL_GPFIFO_SCHEDULE, &[1, 0])?;
        g.alloc(
            client,
            h_chan,
            h_ce,
            chan::BLACKWELL_DMA_COPY_B,
            &chan::copy_engine_params(engine_type),
        )?;
        println!(
            "gpu:   channel {} allocated, bound, scheduled; copy engine object 0x{:x}",
            CHID,
            chan::BLACKWELL_DMA_COPY_B
        );

        // The job: push buffer, one GPFIFO entry, GP_PUT, doorbell.
        let push = chan::copy_push(
            VA_SRC,
            VA_DST,
            BYTES as u32,
            VA_SYS + sem_off as u64,
            PAYLOAD,
        );
        {
            let b = sys.bytes();
            b[sem_off..sem_off + 4].copy_from_slice(&0u32.to_le_bytes());
            for (i, w) in push.iter().enumerate() {
                b[push_off + i * 4..push_off + i * 4 + 4].copy_from_slice(&w.to_le_bytes());
            }
            let (e0, e1) = chan::gp_entry(VA_SYS + push_off as u64, push.len() as u32);
            b[ring_off..ring_off + 4].copy_from_slice(&e0.to_le_bytes());
            b[ring_off + 4..ring_off + 8].copy_from_slice(&e1.to_le_bytes());
        }
        core::sync::atomic::fence(core::sync::atomic::Ordering::SeqCst);
        vram.wr32(g.r, userd + chan::USERD_GP_PUT, 1);
        let _ = vram.rd32(g.r, userd); // flush the write to VRAM
        let token = chan::doorbell_token(runlist, CHID);
        g.r.wr(chan::DOORBELL, token);
        println!(
            "gpu:   submitted: {} dwords, GP_PUT 1, doorbell 0x{:08x}",
            push.len(),
            token
        );

        let sem = |sys: &mut Dma| {
            u32::from_le_bytes(sys.bytes()[sem_off..sem_off + 4].try_into().unwrap())
        };
        let done = wait(2000, || sem(&mut sys) == PAYLOAD);
        let gp_get = vram.rd32(g.r, userd + chan::USERD_GP_GET);
        println!(
            "gpu:   semaphore 0x{:08x} (want 0x{:08x}), USERD GP_GET {}",
            sem(&mut sys),
            PAYLOAD,
            gp_get
        );
        // Whatever GSP-RM said meanwhile (a fault shows up here).
        while let Some(Ok(msg)) = rpc::msgq_pop(g.shm.bytes()) {
            g.seen += 1;
            g.event(&msg)?;
        }
        if !done {
            return Err("the copy engine did not release the semaphore within 2 s".into());
        }
        let mut bad = 0u32;
        let mut first = None;
        for off in (0..BYTES).step_by(4) {
            let want = rpc::pattern(src + off) ^ 0x5A5A_0000;
            let v = vram.rd32(g.r, dst + off);
            if v != want {
                bad += 1;
                first.get_or_insert((off, v, want));
            }
        }
        if let Some((off, v, want)) = first {
            return Err(format!(
                "the copy is wrong: {} of {} words, first at +0x{:x}: 0x{:08x} (wanted 0x{:08x})",
                bad,
                BYTES / 4,
                off,
                v,
                want
            ));
        }
        println!(
            "gpu:   the GPU copied {} KiB of VRAM and every word matches",
            BYTES >> 10
        );
        drop(mthdbuf);
        Ok(())
    })();
    // Freeing the client tears down the channel, copy engine and VA space.
    let freed = g.call(rpc::FN_FREE, &rpc::rm_free(client, client)).is_ok();
    g.r.wr(rpc::BAR0_WINDOW, 0);
    result?;
    println!(
        "gpu: stage 5 done: the GPU ran TweakOS's work (copy engine, channel {}){}",
        CHID,
        if freed { "" } else { " (client not freed)" }
    );
    drop(sys);
    Ok(())
}

/// Runs GSP-RM's CPU sequencer commands (r535_gsp_msg_run_cpu_sequencer):
/// register writes, read-modify-writes, polls, delays and reads. The
/// falcon core commands are for older boot flows (Turing to Ada); they are
/// reported, not run.
fn run_sequencer(r: &mut Regs, ops: &[rpc::SeqOp]) -> Result<(), String> {
    let mut saved = [0u32; 8];
    for op in ops {
        match *op {
            rpc::SeqOp::Write { addr, val } => r.wr(addr as u64, val),
            rpc::SeqOp::Modify { addr, mask, val } => {
                let v = r.rd(addr as u64);
                r.wr(addr as u64, (v & !mask) | val);
            }
            rpc::SeqOp::Poll {
                addr,
                mask,
                val,
                timeout_us,
            } => {
                let ms = (timeout_us as u64).div_ceil(1000).max(10);
                if !wait(ms, || r.rd(addr as u64) & mask == val) {
                    println!(
                        "gpu:     sequencer poll 0x{:06x} & 0x{:x} == 0x{:x} timed out (reads 0x{:08x})",
                        addr,
                        mask,
                        val,
                        r.rd(addr as u64)
                    );
                }
            }
            rpc::SeqOp::DelayUs(us) => {
                if us >= 10_000 {
                    time::sleep_ticks((us as u64).div_ceil(10_000));
                } else {
                    for _ in 0..us {
                        let _ = r.rd(GSP_MAILBOX0); // about a microsecond each
                    }
                }
            }
            rpc::SeqOp::Store { addr, slot } => {
                if let Some(s) = saved.get_mut(slot as usize) {
                    *s = r.rd(addr as u64);
                }
            }
            other => {
                return Err(format!(
                    "GSP-RM asked for a falcon core command ({:?}), which this boot flow does not expect",
                    other
                ));
            }
        }
    }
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
        10 => "FREE",
        65 => "GET_GSP_STATIC_INFO",
        76 => "GSP_RM_CONTROL",
        103 => "GSP_RM_ALLOC",
        72 => "GSP_SET_SYSTEM_INFO",
        73 => "SET_REGISTRY",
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
        Ok(cmd) => println!("gpu: stage 2: bus mastering on (command {:04x})", cmd),
        Err(e) => {
            println!("gpu: cannot enable bus mastering: {:?}", e);
            return 1;
        }
    }
    let dev = match pci::info(idx) {
        Ok(Some(d)) => d,
        _ => {
            println!("gpu: no PCI record for device {}", idx);
            return 1;
        }
    };
    match boot(idx, &dev, vram_mib) {
        Ok(()) => 0,
        Err(e) => {
            println!("gpu: stage 2 stopped: {}", e);
            1
        }
    }
}
