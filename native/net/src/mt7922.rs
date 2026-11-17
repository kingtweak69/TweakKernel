//! MediaTek MT7922 Wi-Fi (PCI 14c3:0616), polled. Stage 1 (`net wifi`):
//! power the chip up, set up its DMA rings, load MediaTek's ROM patch and
//! RAM firmware, and ask the firmware for the MAC address.
//!
//! The sequence is Linux mt76's mt7921e probe path for an MT7922
//! (BSD-3-Clause-Clear; notice in native/mtfw/LICENSE-mt76); the byte
//! layouts are in the mtfw crate.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::sync::atomic::{Ordering, fence};
use mtfw::{Event, Kind, Reg, Seq, addr, cmd, desc, sem, wfdma};
use tweak_rt::pci::{self, Dma, Mmio};
use tweak_rt::{fs, println, time};

use crate::nic::wait_ms;

const FW_DIR: &str = "/TweakOS/Firmware/mediatek";
const PATCH: &str = "WIFI_MT7922_patch_mcu_1_1_hdr.bin";
const RAM: &str = "WIFI_RAM_CODE_MT7922_1.bin";

const RX_BUF: usize = 2048;
const MSG_SLOT: usize = 2048;
const FW_CHUNK: usize = 4096;

/// Linux's ring sizes for the MT7922.
const TX0_N: usize = 2048;
const TX16_N: usize = 128; // firmware download
const TX17_N: usize = 256; // MCU commands
const RX0_N: usize = 8; // MCU events
const RX4_N: usize = 512; // MCU events after download (or TX done)
const RX2_N: usize = 1536; // frames

struct Ring {
    /// BAR0 offset of its registers (base, size, CPU index, DMA index).
    reg: u32,
    n: usize,
    /// Byte offset of its descriptors in `Chip::desc`.
    at: usize,
    head: usize,
    tail: usize,
}

pub struct Chip {
    bar: Mmio,
    desc: Dma,
    desc_va: *mut u8,
    tx0: Ring,
    tx16: Ring,
    tx17: Ring,
    rx0: Ring,
    rx4: Ring,
    rx2: Ring,
    /// TX16 slots (firmware chunks), TX17 slots (commands).
    fw_bufs: Dma,
    fw_va: *mut u8,
    msg_bufs: Dma,
    msg_va: *mut u8,
    /// RX buffers: RX0's, RX4's, RX2's.
    rx_bufs: [(Dma, *mut u8); 3],
    seq: Seq,
    pub chip_id: u32,
    pub rev: u32,
    pub mac: [u8; 6],
    pub version: String,
}

fn dma(size: usize, contiguous: bool) -> Result<(Dma, *mut u8), String> {
    let mut d = if contiguous {
        Dma::contiguous(size)
    } else {
        Dma::new(size)
    }
    .map_err(|e| format!("DMA memory: {:?}", e))?;
    if d.pages().iter().any(|&p| p >= 1 << 32) {
        return Err("DMA memory above 4 GiB (the chip addresses 32 bits)".into());
    }
    let va = d.bytes().as_mut_ptr();
    Ok((d, va))
}

fn mac_text(m: &[u8; 6]) -> String {
    format!(
        "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        m[0], m[1], m[2], m[3], m[4], m[5]
    )
}

impl Chip {
    fn rd(&self, off: u32) -> u32 {
        self.bar.read32(off as usize)
    }
    fn wr(&self, off: u32, v: u32) {
        self.bar.write32(off as usize, v)
    }
    fn set(&self, off: u32, m: u32) {
        self.wr(off, self.rd(off) | m)
    }
    fn clr(&self, off: u32, m: u32) {
        self.wr(off, self.rd(off) & !m)
    }
    /// The BAR0 offset for a chip address, moving the L1 window if needed.
    fn at(&self, r: Reg) -> u32 {
        match r {
            Reg::Direct(o) => o,
            Reg::L1 { base, off } => {
                let v = self.rd(mtfw::REMAP_L1);
                self.wr(mtfw::REMAP_L1, (v & 0xFFFF_0000) | base as u32);
                let _ = self.rd(mtfw::REMAP_L1);
                off
            }
        }
    }
    fn creg(&self, a: u32) -> u32 {
        self.at(mtfw::reg(a).expect("a mapped chip address"))
    }
    fn crd(&self, a: u32) -> u32 {
        let o = self.creg(a);
        self.rd(o)
    }
    fn cwr(&self, a: u32, v: u32) {
        let o = self.creg(a);
        self.wr(o, v)
    }
    fn poll(&self, a: u32, mask: u32, val: u32, ms: u64) -> bool {
        wait_ms(ms, || self.crd(a) & mask == val)
    }

    fn d32(&self, ring: &Ring, i: usize, word: usize) -> u32 {
        unsafe {
            core::ptr::read_volatile(self.desc_va.add(ring.at + i * 16 + word * 4) as *const u32)
        }
    }
    fn set_d32(&self, ring: &Ring, i: usize, word: usize, v: u32) {
        unsafe {
            core::ptr::write_volatile(self.desc_va.add(ring.at + i * 16 + word * 4) as *mut u32, v)
        }
    }

    /// The chip's power and the WF subsystem, from any state.
    fn power_up(&mut self) -> Result<(), String> {
        let lpctl = self.creg(addr::CONN_ON_LPCTL);
        let mut ok = false;
        for _ in 0..10 {
            self.wr(lpctl, 0x1); // firmware own
            if wait_ms(50, || self.rd(lpctl) & 0x4 == 0x4) {
                ok = true;
                break;
            }
        }
        if !ok {
            return Err(format!(
                "firmware own failed (LPCTL 0x{:08x})",
                self.rd(lpctl)
            ));
        }
        ok = false;
        for _ in 0..10 {
            self.wr(lpctl, 0x2); // driver own
            if wait_ms(50, || self.rd(lpctl) & 0x4 == 0) {
                ok = true;
                break;
            }
        }
        if !ok {
            return Err(format!(
                "driver own failed (LPCTL 0x{:08x})",
                self.rd(lpctl)
            ));
        }
        let id = self.at(mtfw::l1(addr::HW_CHIPID));
        self.chip_id = self.rd(id) & 0xFFFF;
        let rv = self.at(mtfw::l1(addr::HW_REV));
        self.rev = self.rd(rv) & 0xFF;
        println!(
            "wifi: chip 0x{:04x} revision 0x{:02x}",
            self.chip_id, self.rev
        );
        if self.chip_id != 0x7922 {
            return Err(format!("chip 0x{:04x} is not an MT7922", self.chip_id));
        }
        // WF subsystem reset.
        let r = self.creg(addr::WFSYS_RST);
        self.clr(r, 0x1);
        time::sleep_ticks(5);
        let r = self.creg(addr::WFSYS_RST);
        self.set(r, 0x1);
        if !self.poll(addr::WFSYS_RST, 0x10, 0x10, 500) {
            return Err("the WF subsystem reset did not finish".into());
        }
        self.wr(wfdma::HOST_INT_ENA, 0);
        self.wr(wfdma::PCIE_MAC_INT_ENABLE, 0xFF);
        Ok(())
    }

    fn ring_reset(&self, r: &mut Ring) {
        for i in 0..r.n {
            self.set_d32(r, i, 0, 0);
            self.set_d32(r, i, 2, 0);
            self.set_d32(r, i, 3, 0);
            self.set_d32(r, i, 1, desc::DMA_DONE);
        }
        fence(Ordering::SeqCst);
        self.wr(r.reg + 8, 0);
        self.wr(r.reg + 0xC, 0);
        self.wr(r.reg + 4, r.n as u32);
        self.wr(r.reg, self.desc.phys(r.at) as u32);
        let h = self.rd(r.reg + 0xC) as usize;
        r.head = if h >= r.n { 0 } else { h };
        r.tail = r.head;
    }

    fn rx_post(&self, r: &mut Ring, buf: usize) {
        let (d, _) = &self.rx_bufs[buf];
        let i = r.head;
        self.set_d32(r, i, 0, d.phys(i * RX_BUF) as u32);
        self.set_d32(r, i, 2, 0);
        self.set_d32(r, i, 1, desc::rx_ctrl(RX_BUF));
        self.set_d32(r, i, 3, 0);
        r.head = (r.head + 1) % r.n;
    }

    /// mt7921_dma_init + mt792x_dma_enable.
    fn dma_init(&mut self) -> Result<(), String> {
        // Disable, wait for idle, bypass the scheduler, reset the logic.
        self.clr(wfdma::GLO_CFG, wfdma::GLO_CFG_DISABLE_BITS);
        if !wait_ms(100, || {
            self.rd(wfdma::GLO_CFG) & (wfdma::GLO_TX_DMA_BUSY | wfdma::GLO_RX_DMA_BUSY) == 0
        }) {
            return Err(format!(
                "WFDMA stayed busy (GLO_CFG 0x{:08x})",
                self.rd(wfdma::GLO_CFG)
            ));
        }
        self.clr(wfdma::GLO_CFG_EXT0, 0x40);
        let sw = self.creg(addr::DMASHDL_SW_CONTROL);
        self.set(sw, 0x1000_0000);
        self.clr(wfdma::RST, 0x30);
        self.set(wfdma::RST, 0x30);

        let mut rings = [
            core::mem::replace(&mut self.tx0, dummy()),
            core::mem::replace(&mut self.tx17, dummy()),
            core::mem::replace(&mut self.tx16, dummy()),
            core::mem::replace(&mut self.rx0, dummy()),
            core::mem::replace(&mut self.rx4, dummy()),
            core::mem::replace(&mut self.rx2, dummy()),
        ];
        for (k, r) in rings.iter_mut().enumerate() {
            self.ring_reset(r);
            if k == 0 {
                self.wr(wfdma::tx_ext_ctrl(0), 0x4);
            }
        }
        let [tx0, tx17, tx16, mut rx0, mut rx4, mut rx2] = rings;
        // RX buffers: every slot but one, in Linux's order (RX2, RX0, RX4).
        for (r, b) in [(&mut rx2, 2usize), (&mut rx0, 0), (&mut rx4, 1)] {
            for _ in 0..r.n - 1 {
                self.rx_post(r, b);
            }
            fence(Ordering::SeqCst);
            self.wr(r.reg + 8, r.head as u32);
        }
        (self.tx0, self.tx17, self.tx16, self.rx0, self.rx4, self.rx2) =
            (tx0, tx17, tx16, rx0, rx4, rx2);

        for (reg, v) in wfdma::PREFETCH {
            self.wr(reg, v);
        }
        self.wr(wfdma::RST_DTX_PTR, 0xFFFF_FFFF);
        self.wr(wfdma::PRI_DLY_INT_CFG0, 0);
        self.set(wfdma::GLO_CFG, wfdma::GLO_CFG_ENABLE_BITS);
        self.set(wfdma::GLO_CFG, wfdma::GLO_TX_DMA_EN | wfdma::GLO_RX_DMA_EN);
        let dummy_cr = self.creg(addr::WFDMA_DUMMY_CR);
        self.set(dummy_cr, 0x2);
        self.set(wfdma::MCU2HOST_SW_INT_ENA, 0x1);
        Ok(())
    }

    /// Waits until `r` has room for one more descriptor.
    fn tx_room(&self, r: &Ring, what: &str) -> Result<(), String> {
        let ok = wait_ms(1000, || {
            let dma = self.rd(r.reg + 0xC) as usize % r.n;
            (r.head + r.n - dma) % r.n < r.n - 2
        });
        if ok {
            Ok(())
        } else {
            Err(format!(
                "{} ring full (CPU {} DMA {})",
                what,
                r.head,
                self.rd(r.reg + 0xC)
            ))
        }
    }

    fn tx_post(&self, r: &mut Ring, phys: u64, len: usize) {
        let i = r.head;
        self.set_d32(r, i, 0, phys as u32);
        self.set_d32(r, i, 2, 0);
        self.set_d32(r, i, 3, 0);
        self.set_d32(r, i, 1, desc::tx_ctrl(len));
        fence(Ordering::SeqCst);
        r.head = (r.head + 1) % r.n;
        self.wr(r.reg + 8, r.head as u32);
    }

    /// Waits for the chip to take everything posted on `r`.
    fn tx_drain(&self, r: &Ring, what: &str) -> Result<(), String> {
        if wait_ms(1000, || self.rd(r.reg + 0xC) as usize == r.head) {
            Ok(())
        } else {
            Err(format!(
                "{} ring did not drain (CPU {} DMA {})",
                what,
                r.head,
                self.rd(r.reg + 0xC)
            ))
        }
    }

    /// The next received buffer on RX0 or RX4, reposting its slot.
    fn rx_take(&mut self) -> Option<Vec<u8>> {
        for k in 0..2 {
            let mut r =
                core::mem::replace(if k == 0 { &mut self.rx0 } else { &mut self.rx4 }, dummy());
            let mut got = None;
            let t = r.tail;
            let ctrl = self.d32(&r, t, 1);
            if ctrl & desc::DMA_DONE != 0 {
                fence(Ordering::SeqCst);
                let len = desc::len0(ctrl).min(RX_BUF);
                let va = self.rx_bufs[k].1;
                let data = unsafe { core::slice::from_raw_parts(va.add(t * RX_BUF), len) };
                if ctrl & desc::RX_DROP == 0 {
                    got = Some(data.to_vec());
                }
                r.tail = (t + 1) % r.n;
                self.rx_post(&mut r, k);
                fence(Ordering::SeqCst);
                self.wr(r.reg + 8, r.head as u32);
            }
            if k == 0 {
                self.rx0 = r;
            } else {
                self.rx4 = r;
            }
            if got.is_some() {
                return got;
            }
        }
        None
    }

    /// Sends an MCU command on TX17; with `wait`, returns the reply
    /// (36-byte header first).
    fn mcu(&mut self, cid: u8, kind: Kind, payload: &[u8], wait: bool) -> Result<Vec<u8>, String> {
        let seq = self.seq.take();
        let m = mtfw::command(cid, kind, seq, payload);
        if m.len() > MSG_SLOT {
            return Err("MCU command too long".into());
        }
        let mut r = core::mem::replace(&mut self.tx17, dummy());
        let res = self.tx_room(&r, "MCU");
        if res.is_ok() {
            let slot = r.head * MSG_SLOT;
            unsafe { core::ptr::copy_nonoverlapping(m.as_ptr(), self.msg_va.add(slot), m.len()) };
            let phys = self.msg_bufs.phys(slot);
            self.tx_post(&mut r, phys, m.len());
        }
        self.tx17 = r;
        res?;
        if !wait {
            return Ok(Vec::new());
        }
        let end = time::ticks() + 300; // 3 s
        let mut other = 0;
        loop {
            while let Some(b) = self.rx_take() {
                let Some(e) = Event::parse(&b) else { continue };
                if !e.is_mcu_event() || e.unsolicited() {
                    other += 1;
                    continue;
                }
                if e.seq == seq {
                    return Ok(b);
                }
                other += 1;
            }
            if time::ticks() >= end {
                return Err(format!(
                    "no reply to MCU command 0x{:02x} (seq {}; {} other buffers; MISC 0x{:08x}, TX17 CPU {} DMA {})",
                    cid,
                    seq,
                    other,
                    self.crd(addr::CONN_ON_MISC),
                    self.tx17.head,
                    self.rd(self.tx17.reg + 0xC)
                ));
            }
            time::sleep_ticks(1);
        }
    }

    /// Sends firmware bytes on TX16 in 4 KiB chunks (FW_SCATTER: no header).
    fn scatter(&mut self, data: &[u8]) -> Result<(), String> {
        let mut r = core::mem::replace(&mut self.tx16, dummy());
        let mut res = Ok(());
        for chunk in data.chunks(FW_CHUNK) {
            if let Err(e) = self.tx_room(&r, "firmware") {
                res = Err(e);
                break;
            }
            let _ = self.seq.take();
            let slot = r.head * FW_CHUNK;
            unsafe {
                core::ptr::copy_nonoverlapping(chunk.as_ptr(), self.fw_va.add(slot), chunk.len())
            };
            let phys = self.fw_bufs.phys(slot);
            self.tx_post(&mut r, phys, chunk.len());
        }
        if res.is_ok() {
            res = self.tx_drain(&r, "firmware");
        }
        self.tx16 = r;
        res
    }

    fn load_patch(&mut self, f: &[u8]) -> Result<(), String> {
        let p = mtfw::Patch::parse(f).map_err(|e| format!("{}: {:?}", PATCH, e))?;
        let r = self.mcu(
            cmd::PATCH_SEM_CONTROL,
            Kind::Legacy,
            &sem::GET.to_le_bytes(),
            true,
        )?;
        match r[0x20] {
            sem::IS_DL => {
                println!("wifi: ROM patch already loaded");
                return Ok(());
            }
            sem::NOT_DL_SEM_SUCCESS => {}
            s => return Err(format!("patch semaphore refused (status {})", s)),
        }
        let mut res = Ok(());
        for s in &p.sections {
            let pl = mtfw::download_payload(s.addr, s.len, s.mode());
            if let Err(e) = self.mcu(s.start_cmd(), Kind::Legacy, &pl, true) {
                res = Err(e);
                break;
            }
            if let Err(e) = self.scatter(&f[s.offset..s.offset + s.len as usize]) {
                res = Err(e);
                break;
            }
        }
        if res.is_ok() {
            res = self
                .mcu(cmd::PATCH_FINISH_REQ, Kind::Legacy, &[0, 0, 0, 0], true)
                .map(|_| ());
        }
        let rel = self.mcu(
            cmd::PATCH_SEM_CONTROL,
            Kind::Legacy,
            &sem::RELEASE.to_le_bytes(),
            true,
        );
        res?;
        let rel = rel?;
        if rel[0x20] != sem::REL_SEM_SUCCESS {
            return Err(format!("patch semaphore release: status {}", rel[0x20]));
        }
        println!(
            "wifi: ROM patch loaded ({} {}, {} bytes)",
            p.platform,
            p.build_date,
            p.sections.iter().map(|s| s.len as usize).sum::<usize>()
        );
        Ok(())
    }

    fn load_ram(&mut self, f: &[u8]) -> Result<(), String> {
        let ram = mtfw::Ram::parse(f).map_err(|e| format!("{}: {:?}", RAM, e))?;
        let mut sent = 0usize;
        for r in ram.regions.iter().filter(|r| r.download()) {
            let pl = mtfw::download_payload(r.addr, r.len, r.mode());
            self.mcu(cmd::TARGET_ADDRESS_LEN_REQ, Kind::Legacy, &pl, true)?;
            self.scatter(&f[r.offset..r.offset + r.len as usize])?;
            sent += r.len as usize;
        }
        self.mcu(cmd::FW_START_REQ, Kind::Legacy, &ram.start_payload(), true)?;
        self.version = format!("{} {}", ram.fw_ver, ram.build_date);
        println!(
            "wifi: firmware loaded ({} {}, {} regions, {} bytes)",
            ram.fw_ver,
            ram.build_date,
            ram.regions.iter().filter(|r| r.download()).count(),
            sent
        );
        if let Some(b) = &ram.build {
            println!("wifi:   {}", b);
        }
        Ok(())
    }

    /// mt7921e_mcu_init + mt792x_load_firmware + the NIC capability.
    fn firmware(&mut self) -> Result<(), String> {
        let patch = fs::File::open(&format!("{}/{}", FW_DIR, PATCH))
            .and_then(|f| f.read_all())
            .map_err(|e| {
                format!(
                    "{}/{}: {} (run scripts/fetch-mediatek-firmware.sh when building the stick)",
                    FW_DIR,
                    PATCH,
                    e.as_str()
                )
            })?;
        let ram = fs::File::open(&format!("{}/{}", FW_DIR, RAM))
            .and_then(|f| f.read_all())
            .map_err(|e| format!("{}/{}: {}", FW_DIR, RAM, e.as_str()))?;

        self.cwr(addr::SWDEF_MODE, 0);
        let lpcr = self.creg(addr::TOP_LPCR_HOST_BAND0);
        self.wr(lpcr, 0x2);
        if !self.poll(addr::TOP_LPCR_HOST_BAND0, 0x1, 0, 500) {
            return Err("driver own (TOP_LPCR) timed out".into());
        }
        self.set(wfdma::PCIE_MAC_PM, 1 << 8); // L0s off
        self.mcu(cmd::NIC_POWER_CTRL, Kind::Legacy, &[1, 0, 0, 0], false)?;
        if !self.poll(addr::CONN_ON_MISC, 0x7, 0x1, 1000) {
            println!(
                "wifi: (the MCU is not ready for download: MISC 0x{:08x}; trying anyway)",
                self.crd(addr::CONN_ON_MISC)
            );
        }
        self.load_patch(&patch)?;
        self.load_ram(&ram)?;
        if !self.poll(addr::CONN_ON_MISC, 0x3, 0x3, 1500) {
            return Err(format!(
                "the firmware did not start (MISC 0x{:08x})",
                self.crd(addr::CONN_ON_MISC)
            ));
        }
        println!(
            "wifi: firmware running (MISC 0x{:08x})",
            self.crd(addr::CONN_ON_MISC)
        );

        let r = self.mcu(cmd::GET_NIC_CAPAB, Kind::CeQuery, &[], true)?;
        let cap = mtfw::nic_cap(r.get(mtfw::RXD_LEN..).unwrap_or(&[]));
        let types: Vec<String> = cap
            .elements
            .iter()
            .map(|(t, d)| format!("{}:{}", t, d.len()))
            .collect();
        println!("wifi: capability elements (type:bytes) {}", types.join(" "));
        for (t, d) in &cap.elements {
            if *t == 5 || *t == 6 {
                let hex: Vec<String> = d.iter().take(24).map(|b| format!("{:02x}", b)).collect();
                println!(
                    "wifi:   {} {}: {}",
                    if *t == 5 { "hw" } else { "sw" },
                    t,
                    hex.join("")
                );
            }
        }
        self.mac = cap.mac.ok_or("the firmware gave no MAC address")?;
        Ok(())
    }
}

fn dummy() -> Ring {
    Ring {
        reg: 0,
        n: 1,
        at: 0,
        head: 0,
        tail: 0,
    }
}

/// Finds, claims and starts the MT7922: firmware running, MAC address read.
pub fn open() -> Result<Chip, String> {
    let devs = pci::list().map_err(|e| format!("no device list: {:?}", e))?;
    let (idx, d) = devs
        .iter()
        .find(|(_, d)| d.vendor == 0x14C3 && matches!(d.device, 0x0616 | 0x7922))
        .ok_or("no MediaTek MT7922 Wi-Fi chip")?;
    println!(
        "wifi: MediaTek {:04x}:{:04x} at {}:{}.{}, BAR0 0x{:x} ({} KiB)",
        d.vendor,
        d.device,
        d.bus,
        d.dev,
        d.func,
        d.bar_base[0],
        d.bar_size[0] >> 10
    );
    if d.bar_size[0] < 0x100000 {
        return Err("BAR0 is smaller than 1 MiB".into());
    }
    pci::claim(*idx).map_err(|e| format!("claim: {:?}", e))?;
    pci::command(*idx, pci::CMD_MEMORY | pci::CMD_MASTER)
        .map_err(|e| format!("command: {:?}", e))?;
    let bar = Mmio::map(*idx, 0, 0, 0x100000).map_err(|e| format!("map BAR0: {:?}", e))?;

    // Every ring's descriptors in one block.
    let sizes = [TX0_N, TX16_N, TX17_N, RX0_N, RX4_N, RX2_N];
    let total: usize = sizes.iter().sum::<usize>() * 16;
    let (desc, desc_va) = dma(total, true)?;
    let mut at = 0;
    let mut ring = |reg: u32, n: usize| {
        let r = Ring {
            reg,
            n,
            at,
            head: 0,
            tail: 0,
        };
        at += n * 16;
        r
    };
    let tx0 = ring(wfdma::tx_ring(0), TX0_N);
    let tx16 = ring(wfdma::tx_ring(16), TX16_N);
    let tx17 = ring(wfdma::tx_ring(17), TX17_N);
    let rx0 = ring(wfdma::RX0, RX0_N);
    let rx4 = ring(wfdma::RX4, RX4_N);
    let rx2 = ring(wfdma::RX2, RX2_N);
    let (fw_bufs, fw_va) = dma(TX16_N * FW_CHUNK, false)?;
    let (msg_bufs, msg_va) = dma(TX17_N * MSG_SLOT, false)?;
    let rx_bufs = [
        dma(RX0_N * RX_BUF, false)?,
        dma(RX4_N * RX_BUF, false)?,
        dma(RX2_N * RX_BUF, false)?,
    ];
    let mut c = Chip {
        bar,
        desc,
        desc_va,
        tx0,
        tx16,
        tx17,
        rx0,
        rx4,
        rx2,
        fw_bufs,
        fw_va,
        msg_bufs,
        msg_va,
        rx_bufs,
        seq: Seq::default(),
        chip_id: 0,
        rev: 0,
        mac: [0; 6],
        version: String::new(),
    };
    c.power_up()?;
    c.dma_init()?;
    println!(
        "wifi: DMA rings ready (GLO_CFG 0x{:08x})",
        c.rd(wfdma::GLO_CFG)
    );
    c.firmware()?;
    println!("wifi: MAC {}", mac_text(&c.mac));
    Ok(c)
}

/// `net wifi`: stage 1.
pub fn status() -> Result<(), String> {
    let c = open()?;
    println!(
        "wifi: MT7922 is up: firmware {}, MAC {} (scanning and connecting come next)",
        c.version,
        mac_text(&c.mac)
    );
    Ok(())
}
