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
use mtfw::conn as cn;
use mtfw::scan as sc;
use mtfw::wlan::{self, ScanList};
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
    /// Dropping the rest of a frame that took several buffers.
    cont: bool,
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
    /// From the NIC capability's PHY element.
    pub antenna_mask: u8,
    pub has_5g: bool,
    /// Frames and events seen outside a command's reply, for the report.
    pub stray: usize,
    scan_seq: u8,
    /// TX0 frame slots, the next one, and the last TX-free status per slot.
    txb: Option<(Dma, *mut u8)>,
    tx_next: usize,
    tx_status: [Option<u8>; TX_SLOTS],
    /// The last received frame's cipher mode and whether it had errors.
    rx_sec: (u8, bool),
    /// After the 4-way handshake: its keys, for the group key handshakes
    /// that follow (the AP changes the group key every so often).
    sup: Option<mtfw::wpa::Supplicant>,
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

    /// The next received buffer on ring `k` (0 RX0, 1 RX4, 2 RX2),
    /// reposting its slot. Frames over several buffers are dropped.
    fn rx_ring(&mut self, k: usize) -> Option<Vec<u8>> {
        loop {
            let slot = match k {
                0 => &mut self.rx0,
                1 => &mut self.rx4,
                _ => &mut self.rx2,
            };
            let mut r = core::mem::replace(slot, dummy());
            let t = r.tail;
            let ctrl = self.d32(&r, t, 1);
            let mut got = None;
            let empty = ctrl & desc::DMA_DONE == 0;
            if !empty {
                fence(Ordering::SeqCst);
                let len = desc::len0(ctrl).min(RX_BUF);
                let va = self.rx_bufs[k].1;
                let data = unsafe { core::slice::from_raw_parts(va.add(t * RX_BUF), len) };
                let last = ctrl & desc::LAST_SEC0 != 0;
                if r.cont {
                    r.cont = !last;
                } else if !last {
                    r.cont = true;
                } else if ctrl & desc::RX_DROP == 0 {
                    got = Some(data.to_vec());
                }
                r.tail = (t + 1) % r.n;
                self.rx_post(&mut r, k);
                fence(Ordering::SeqCst);
                self.wr(r.reg + 8, r.head as u32);
            }
            match k {
                0 => self.rx0 = r,
                1 => self.rx4 = r,
                _ => self.rx2 = r,
            }
            if got.is_some() || empty {
                return got;
            }
        }
    }

    /// The next buffer on the event rings (RX0, RX4).
    fn rx_take(&mut self) -> Option<Vec<u8>> {
        self.rx_ring(0).or_else(|| self.rx_ring(1))
    }

    /// Sends an MCU command on TX17; with `wait`, returns the reply
    /// (36-byte header first).
    fn mcu(&mut self, cid: u8, kind: Kind, payload: &[u8], wait: bool) -> Result<Vec<u8>, String> {
        let seq = self.seq.take();
        let m = mtfw::command(cid, kind, seq, payload);
        let label = match kind {
            Kind::Ext(e) => format!("EXT 0x{:02x}", e),
            _ => format!("0x{:02x}", cid),
        };
        self.send(&m, seq, &label, wait)
    }

    /// A UNI command; checks the reply's status.
    fn uni(&mut self, cid: u16, payload: &[u8]) -> Result<(), String> {
        let seq = self.seq.take();
        let m = mtfw::uni_command(cid, seq, payload);
        let r = self.send(&m, seq, &format!("UNI 0x{:02x}", cid), true)?;
        if r.len() < 0x2C || r[0x24] as u16 != cid & 0xFF {
            return Err(format!(
                "UNI 0x{:02x}: unexpected reply ({} bytes)",
                cid,
                r.len()
            ));
        }
        let status = u32::from_le_bytes([r[0x28], r[0x29], r[0x2A], r[0x2B]]);
        if status != 0 {
            return Err(format!("UNI 0x{:02x} failed: status 0x{:x}", cid, status));
        }
        Ok(())
    }

    fn send(&mut self, m: &[u8], seq: u8, label: &str, wait: bool) -> Result<Vec<u8>, String> {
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
                    self.stray += 1;
                    if e.is_mcu_event() && e.eid == sc::EVENT_COREDUMP {
                        return Err("the firmware crashed (coredump event)".into());
                    }
                    continue;
                }
                if e.seq == seq {
                    return Ok(b);
                }
                other += 1;
            }
            if time::ticks() >= end {
                return Err(format!(
                    "no reply to MCU command {} (seq {}; {} other buffers; MISC 0x{:08x}, TX17 CPU {} DMA {})",
                    label,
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
        if let Some((_, phy)) = cap.elements.iter().find(|(t, d)| *t == 8 && d.len() >= 11) {
            let nss = phy[4].clamp(1, 4);
            self.antenna_mask = ((1u16 << nss) - 1) as u8;
            self.has_5g = phy[10] & 2 != 0;
        }
        Ok(())
    }
}

impl Chip {
    /// The MAC's own registers (mt7921_mac_init), band 0 and band 1.
    fn mac_init(&mut self) -> Result<(), String> {
        let rmw = |c: &Chip, a: u32, clear: u32, set: u32| {
            let o = c.creg(a);
            c.wr(o, (c.rd(o) & !clear) | set);
        };
        rmw(self, 0x820C_D004, 0xFFF8, 1536 << 3); // MDP_DCR1: max RX length
        rmw(self, 0x820C_D000, 0, 1 << 15);
        rmw(self, 0x820C_D000, 0, 1 << 19); // RX header translation (data)
        for idx in 0..20 {
            self.wtbl_clear(idx)?;
        }
        for band in [0u32, 0x10000] {
            rmw(self, 0x820E_40F4 + band, 0x3F, 0x3F);
            rmw(self, 0x820E_40F4 + band, 0, (1 << 18) | (1 << 17));
            rmw(self, 0x820E_53C4 + band, 0, 1 << 30);
            rmw(self, 0x820E_5380 + band, 0, 1 << 30);
            rmw(self, 0x820E_D004 + band, 0, 1 << 8);
            rmw(self, 0x820E_D004 + band, 0, 1 << 9);
            rmw(self, 0x820E_7000 + band, 0xFFF8, 1536 << 3);
            rmw(self, 0x820E_7000 + band, 1 << 23, 0); // no group 5 in RXDs
            rmw(self, 0x820E_9008 + band, 0xC300_0000, 0x0300_0000);
        }
        Ok(())
    }

    fn wtbl_clear(&mut self, idx: u32) -> Result<(), String> {
        let o = self.creg(0x820D_4230);
        self.wr(o, (self.rd(o) & !0x3FF) | idx | (1 << 12));
        if !wait_ms(20, || self.rd(o) & (1 << 31) == 0) {
            return Err(format!("WTBL clear {} did not finish", idx));
        }
        Ok(())
    }

    /// Everything between "firmware running" and "ready to scan", as
    /// Linux's mt7921 init, start and add_interface do it.
    pub fn radio_up(&mut self) -> Result<(), String> {
        self.mcu(
            0,
            Kind::Ext(cmd::EXT_EFUSE_BUFFER_MODE),
            &sc::EFUSE_MODE,
            true,
        )?;
        self.mac_init()?;
        self.mcu(
            0,
            Kind::Ext(cmd::EXT_PROTECT_CTRL),
            &sc::rts_threshold(),
            true,
        )?;
        // Polled driver: no deep sleep, ever.
        self.mcu(
            cmd::CHIP_CONFIG,
            Kind::CeSet,
            &sc::chip_config("KeepFullPwr 1"),
            false,
        )?;
        self.mcu(0, Kind::Ext(cmd::EXT_MAC_INIT_CTRL), &sc::MAC_ENABLE, true)?;
        self.mcu(
            cmd::SET_CHAN_DOMAIN,
            Kind::CeSet,
            &sc::chan_domain(self.has_5g),
            false,
        )?;
        self.mcu(
            0,
            Kind::Ext(cmd::EXT_SET_RX_PATH),
            &sc::rx_path(self.antenna_mask),
            true,
        )?;
        let mut bands = alloc::vec![false];
        if self.has_5g {
            bands.push(true);
        }
        let last_band = *bands.last().unwrap_or(&false);
        for five in bands {
            for m in sc::txpower_messages(five, 40, five == last_band) {
                self.mcu(cmd::SET_RATE_TX_POWER, Kind::CeSet, &m, false)?;
                // Linux reads a register after each one: pacing for the PSE.
                self.mcu(
                    cmd::REG_READ,
                    Kind::CeQuery,
                    &sc::reg_read(0x820C_8000),
                    true,
                )?;
            }
        }
        self.wtbl_clear(sc::STA_WCID as u32)?;
        self.uni(cmd::UNI_DEV_INFO_UPDATE, &sc::dev_info(self.mac))?;
        self.uni(cmd::UNI_BSS_INFO_UPDATE, &sc::bss_info_basic())?;
        self.mcu(cmd::SET_RX_FILTER, Kind::CeSet, &sc::rx_filter(), false)?;
        println!(
            "wifi: radio on ({} antennas, {}), interface {} ready",
            self.antenna_mask.count_ones(),
            if self.has_5g {
                "2.4 and 5 GHz"
            } else {
                "2.4 GHz"
            },
            mac_text(&self.mac)
        );
        Ok(())
    }

    /// A firmware scan of every world channel; the networks heard.
    pub fn scan(&mut self, active: bool) -> Result<ScanList, String> {
        self.scan_seq = (self.scan_seq % 0x7F) + 1;
        let seq = self.scan_seq;
        let req = sc::hw_scan(seq, active, self.has_5g);
        self.mcu(cmd::START_HW_SCAN, Kind::CeSet, &req, false)?;
        println!(
            "wifi: scanning ({}, {} channels)...",
            if active { "active" } else { "passive" },
            if self.has_5g { 38 } else { 13 }
        );
        let mut list = ScanList::default();
        let (mut frames, mut beacons, mut events) = (0usize, 0usize, 0usize);
        let mut done: Option<sc::ScanDone> = None;
        let mut drain_until = 0u64;
        let end = time::ticks() + 2500; // 25 s
        loop {
            let mut any = false;
            for k in [2usize, 0, 1] {
                while let Some(b) = self.rx_ring(k) {
                    any = true;
                    if sc::is_frame(&b) {
                        frames += 1;
                        if let Some(f) = sc::rx_frame(&b)
                            && !f.translated
                            && let Some(bss) = wlan::parse_beacon(f.frame)
                        {
                            beacons += 1;
                            list.add(bss, f.rssi.unwrap_or(-100));
                        }
                        continue;
                    }
                    let Some(e) = Event::parse(&b) else { continue };
                    if !e.is_mcu_event() {
                        continue;
                    }
                    events += 1;
                    if e.eid == sc::EVENT_COREDUMP {
                        return Err("the firmware crashed during the scan (coredump event)".into());
                    }
                    if e.eid == sc::EVENT_SCAN_DONE && done.is_none() {
                        done = Some(
                            sc::scan_done(b.get(mtfw::RXD_LEN..).unwrap_or(&[])).unwrap_or(
                                sc::ScanDone {
                                    seq,
                                    beacons: 0,
                                    beacons_2g: 0,
                                    beacons_5g: 0,
                                    channels: 0,
                                },
                            ),
                        );
                        drain_until = time::ticks() + 30;
                    }
                }
            }
            let now = time::ticks();
            if done.is_some() && now >= drain_until {
                break;
            }
            if now >= end {
                let _ = self.mcu(cmd::CANCEL_HW_SCAN, Kind::CeSet, &[seq, 0, 0, 0], false);
                println!(
                    "wifi: (no scan-done event after 25 s; {} frames, {} events, RX2 CPU {} DMA {})",
                    frames,
                    events,
                    self.rx2.head,
                    self.rd(self.rx2.reg + 0xC)
                );
                break;
            }
            if !any {
                time::sleep_ticks(1);
            }
        }
        if let Some(d) = &done {
            println!(
                "wifi: scan done: the firmware heard {} beacons ({} at 2.4 GHz, {} at 5 GHz); {} frames received, {} beacons parsed",
                d.beacons, d.beacons_2g, d.beacons_5g, frames, beacons
            );
        }
        Ok(list)
    }
}

/// `net wifi scan [--active]`: stage 2.
pub fn scan(active: bool) -> Result<(), String> {
    let mut c = open()?;
    c.radio_up()?;
    let list = c.scan(active)?;
    let nets = list.sorted();
    if nets.is_empty() {
        println!("wifi: no networks heard");
        return Ok(());
    }
    println!("wifi: {} networks:", nets.len());
    println!("wifi:   signal   ch  security    name");
    for (b, rssi) in nets {
        let ch = match b.channel {
            Some(c) => format!("{}", c),
            None => "?".into(),
        };
        println!(
            "wifi:   {:>4} dBm {:>3}  {:<10}  {}",
            rssi,
            ch,
            b.security.name(),
            b.ssid_text()
        );
    }
    Ok(())
}

/// TX0 slots for frames: the 64-byte TXWI, then the frame, in one page.
const TX_SLOTS: usize = 256;
const TX_SLOT: usize = 4096;

/// What a receive ring delivered.
enum Rx {
    /// An 802.11 frame (raw, not translated).
    Frame(Vec<u8>),
    /// TX-free: (token, status) per frame.
    TxFree(Vec<(u16, u8)>),
    /// An MCU event (36-byte header first).
    Event(Vec<u8>, Event),
}

impl Chip {
    /// The next thing received on any ring (RX2 first).
    fn rx_next(&mut self) -> Option<Rx> {
        for k in [2usize, 0, 1] {
            while let Some(b) = self.rx_ring(k) {
                if sc::is_frame(&b) {
                    if let Some(f) = sc::rx_frame(&b)
                        && !f.translated
                    {
                        // RXD1: cipher (20:16); cipher mismatch, ICV and MIC errors (26:23).
                        let rxd1 = u32::from_le_bytes([b[4], b[5], b[6], b[7]]);
                        self.rx_sec = (((rxd1 >> 16) & 0x1F) as u8, rxd1 & (0xF << 23) != 0);
                        return Some(Rx::Frame(f.frame.to_vec()));
                    }
                    continue;
                }
                let free = cn::tx_free(&b);
                if !free.is_empty() {
                    return Some(Rx::TxFree(free));
                }
                if let Some(e) = Event::parse(&b)
                    && e.is_mcu_event()
                {
                    return Some(Rx::Event(b, e));
                }
            }
        }
        None
    }

    /// Sends a frame on TX0: a host-built 802.11 management frame
    /// (`mgmt` = its subtype) or an 802.3 data frame. Returns its token.
    fn tx_frame(
        &mut self,
        frame: &[u8],
        mgmt: Option<u8>,
        channel: u8,
        protect: bool,
    ) -> Result<u16, String> {
        if self.txb.is_none() {
            self.txb = Some(dma(TX_SLOTS * TX_SLOT, false)?);
        }
        if frame.len() > TX_SLOT - cn::TXWI_LEN {
            return Err("frame too long".into());
        }
        let slot = self.tx_next % TX_SLOTS;
        self.tx_next += 1;
        let token = slot as u16;
        let (txb, va) = self
            .txb
            .as_ref()
            .map(|(d, v)| (d.phys(slot * TX_SLOT), *v))
            .unwrap();
        let frame_phys = (txb + cn::TXWI_LEN as u64) as u32;
        let txwi = match mgmt {
            Some(sub) => cn::txwi_mgmt(frame.len(), cn::WCID_AP, sub, channel, token, frame_phys),
            None => cn::txwi_data(frame.len(), cn::WCID_AP, protect, token, frame_phys),
        };
        unsafe {
            let p = va.add(slot * TX_SLOT);
            core::ptr::copy_nonoverlapping(txwi.as_ptr(), p, cn::TXWI_LEN);
            core::ptr::copy_nonoverlapping(frame.as_ptr(), p.add(cn::TXWI_LEN), frame.len());
        }
        let mut r = core::mem::replace(&mut self.tx0, dummy());
        let res = self.tx_room(&r, "TX0");
        if res.is_ok() {
            self.tx_post(&mut r, txb, cn::TXWI_LEN);
        }
        self.tx0 = r;
        res.map(|_| token)
    }

    /// A UNI command without waiting for its reply.
    fn uni_nowait(&mut self, cid: u16, payload: &[u8]) -> Result<(), String> {
        let seq = self.seq.take();
        let m = mtfw::uni_command(cid, seq, payload);
        self.send(&m, seq, &format!("UNI 0x{:02x}", cid), false)
            .map(|_| ())
    }

    /// Waits up to `ms` for something `f` accepts (Some), handling the rest
    /// (TX-free statuses are kept in `self.tx_status`).
    fn wait_for<T>(
        &mut self,
        ms: u64,
        mut f: impl FnMut(&mut Chip, &Rx) -> Option<T>,
    ) -> Option<T> {
        let end = time::ticks() + ms.div_ceil(10);
        loop {
            while let Some(item) = self.rx_next() {
                if let Rx::TxFree(list) = &item {
                    for &(token, status) in list {
                        if (token as usize) < TX_SLOTS {
                            self.tx_status[token as usize] = Some(status);
                        }
                    }
                }
                if let Rx::Event(_, e) = &item
                    && e.eid == sc::EVENT_COREDUMP
                {
                    println!("wifi: the firmware crashed (coredump event)");
                    return None;
                }
                if let Some(v) = f(self, &item) {
                    return Some(v);
                }
            }
            if time::ticks() >= end {
                return None;
            }
            time::sleep_ticks(1);
        }
    }

    /// Sends a management frame and waits for the AP's answer of `want`.
    fn exchange(
        &mut self,
        frame: &[u8],
        subtype: u8,
        want: u8,
        bssid: [u8; 6],
        channel: u8,
        tries: usize,
    ) -> Result<Vec<u8>, String> {
        let own = self.mac;
        for attempt in 0..tries {
            let token = self.tx_frame(frame, Some(subtype), channel, false)?;
            self.tx_status[token as usize] = None;
            let got = self.wait_for(700, |_, item| match item {
                Rx::Frame(f) => match cn::mgmt_from(f, &own, &bssid) {
                    Some((st, body)) if st == want => Some(body.to_vec()),
                    Some((st, body)) if st == cn::SUBTYPE_DEAUTH || st == cn::SUBTYPE_DISASSOC => {
                        let reason = u16::from_le_bytes([
                            body.first().copied().unwrap_or(0),
                            body.get(1).copied().unwrap_or(0),
                        ]);
                        println!(
                            "wifi: the AP sent {} (reason {})",
                            if st == cn::SUBTYPE_DEAUTH {
                                "deauth"
                            } else {
                                "disassoc"
                            },
                            reason
                        );
                        None
                    }
                    _ => None,
                },
                _ => None,
            });
            if let Some(b) = got {
                return Ok(b);
            }
            let st = self.tx_status[token as usize];
            println!(
                "wifi: (no answer, try {}; TX status {})",
                attempt + 1,
                match st {
                    Some(0) => "acked".into(),
                    Some(s) => format!("{} (not acked)", s),
                    None => "none reported".into(),
                }
            );
        }
        Err("the AP did not answer".into())
    }

    /// Joins `bss` with WPA2-PSK `pmk`: auth, association, 4-way handshake,
    /// keys. On return the link is up (W4 sends data over it).
    pub fn join(&mut self, bss: &wlan::Bss, rssi: i8, pmk: [u8; 32]) -> Result<u16, String> {
        let channel = bss.channel.ok_or("the AP did not say its channel")?;
        let bssid = bss.bssid;
        let (basic_rates, supp_rates) = cn::rate_bitmaps(channel, &bss.rates);
        let mut ap = cn::ApSta {
            mac: bssid,
            channel,
            aid: 0,
            basic_rates,
            supp_rates,
            rssi,
        };
        // The AP's table entry, then the radio on its channel.
        self.wtbl_clear(cn::WCID_AP as u32)?;
        self.uni(cn::UNI_STA_REC_UPDATE, &cn::sta_rec_ap(&ap, cn::STATE_NONE))?;
        let token = 1u8;
        self.uni_nowait(cn::UNI_ROC, &cn::roc_acquire(token, channel, 4000))?;
        let grant = self.wait_for(1500, |_, item| match item {
            Rx::Event(b, e) if e.eid == cn::EVENT_ROC && e.option & 0x02 != 0 => cn::roc_grant(b),
            _ => None,
        });
        match grant {
            Some((t, status, ms)) => println!(
                "wifi: on channel {} (grant token {} status {}, {} ms)",
                channel, t, status, ms
            ),
            None => return Err("the firmware did not grant the AP's channel (ROC)".into()),
        }
        let result = self.join_on_channel(&mut ap, bss, pmk);
        let _ = self.uni_nowait(cn::UNI_ROC, &cn::roc_abort(token));
        result
    }

    fn join_on_channel(
        &mut self,
        ap: &mut cn::ApSta,
        bss: &wlan::Bss,
        pmk: [u8; 32],
    ) -> Result<u16, String> {
        let (channel, bssid, own) = (ap.channel, ap.mac, self.mac);
        // Open System authentication.
        let body = self.exchange(
            &cn::auth_frame(&bssid, &own),
            cn::SUBTYPE_AUTH,
            cn::SUBTYPE_AUTH,
            bssid,
            channel,
            3,
        )?;
        match cn::auth_status(&body) {
            Some(0) => println!("wifi: authenticated"),
            Some(s) => {
                return Err(format!(
                    "authentication refused: status {} {}",
                    s,
                    cn::status_text(s)
                ));
            }
            None => return Err("odd authentication reply".into()),
        }
        // Association: legacy rates and WPA2-PSK CCMP.
        let rsn = mtfw::wpa::rsn_ie_psk_ccmp();
        let req = cn::assoc_req(&bssid, &own, &bss.ssid, &bss.rates, &rsn);
        let body = self.exchange(
            &req,
            cn::SUBTYPE_ASSOC_REQ,
            cn::SUBTYPE_ASSOC_RESP,
            bssid,
            channel,
            3,
        )?;
        let (status, aid) = cn::assoc_resp(&body).ok_or("odd association reply")?;
        if status != 0 {
            return Err(format!(
                "association refused: status {} {}",
                status,
                cn::status_text(status)
            ));
        }
        println!("wifi: associated (AID {})", aid);
        ap.aid = aid;
        // The firmware's view of the association.
        self.uni(
            mtfw::cmd::UNI_BSS_INFO_UPDATE,
            &cn::bss_info_assoc(&bssid, channel, bss.beacon_interval, bss.dtim, false),
        )?;
        self.uni(
            mtfw::cmd::UNI_BSS_INFO_UPDATE,
            &cn::bss_info_rlm(channel, self.antenna_mask),
        )?;
        self.wtbl_clear(cn::WCID_AP as u32)?;
        self.uni(cn::UNI_STA_REC_UPDATE, &cn::sta_rec_ap(ap, cn::STATE_ASSOC))?;
        self.uni(cn::UNI_STA_REC_UPDATE, &cn::sta_rec_own(&bssid))?;
        self.uni(mtfw::cmd::UNI_BSS_INFO_UPDATE, &cn::bss_info_ps_awake())?;
        // The 4-way handshake.
        let mut snonce = [0u8; 32];
        getrandom::getrandom(&mut snonce).map_err(|_| "no random numbers (RDRAND)")?;
        let mut sup = mtfw::wpa::Supplicant::new(pmk, bssid, own, snonce);
        let end = time::ticks() + 1000; // 10 s
        loop {
            if time::ticks() >= end {
                return Err("no WPA handshake from the AP (EAPOL) within 10 s".into());
            }
            let eapol = self.wait_for(500, |_, item| match item {
                Rx::Frame(f) => match cn::data_payload(f, &bssid) {
                    Some((0x888E, p, _)) => Some(p.to_vec()),
                    _ => None,
                },
                _ => None,
            });
            let Some(e) = eapol else { continue };
            match sup.handle(&e).map_err(String::from)? {
                mtfw::wpa::Step::Ignore => {}
                mtfw::wpa::Step::Send(m2) => {
                    let f = cn::ethernet(&bssid, &own, 0x888E, &m2);
                    self.tx_frame(&f, None, channel, false)?;
                    println!("wifi: WPA handshake: message 2 sent");
                }
                mtfw::wpa::Step::Done { msg4, tk, gtk } => {
                    let f = cn::ethernet(&bssid, &own, 0x888E, &msg4);
                    let t = self.tx_frame(&f, None, channel, false)? as usize;
                    self.tx_status[t] = None;
                    // Install the keys only once message 4 is out.
                    let _ = self.wait_for(300, |c, _| c.tx_status[t].map(|_| ()));
                    self.uni(
                        cn::UNI_STA_REC_UPDATE,
                        &cn::sta_rec_key(cn::WCID_AP, 0, 0, &tk),
                    )?;
                    let gtk_note = match gtk {
                        Some((idx, key)) if key.len() == 16 => {
                            let mut k = [0u8; 16];
                            k.copy_from_slice(&key);
                            self.uni(
                                cn::UNI_STA_REC_UPDATE,
                                &cn::sta_rec_key(cn::WCID_OWN, cn::MUAR_OWN, idx, &k),
                            )?;
                            format!("group key {}", idx)
                        }
                        Some((_, key)) => {
                            format!("(group key of {} bytes not installed)", key.len())
                        }
                        None => "(no group key sent)".into(),
                    };
                    println!(
                        "wifi: WPA handshake done: pairwise key and {} installed",
                        gtk_note
                    );
                    self.sup = Some(sup);
                    return Ok(ap.aid);
                }
            }
        }
    }
}

/// `net wifi connect NAME --password PASSWORD`: saves the network (its
/// key, not the password); the network service then joins it.
pub fn connect(ssid: &str, password: &str) -> Result<(), String> {
    if password.len() < 8 || password.len() > 63 {
        return Err("a WPA2 password is 8 to 63 characters".into());
    }
    if !present() {
        return Err("no MediaTek MT7922 Wi-Fi chip".into());
    }
    let pmk = mtfw::wpa::psk(password.as_bytes(), ssid.as_bytes());
    save_network(ssid, &pmk)?;
    println!(
        "wifi: saved {}; the network service connects to it now and at every boot",
        ssid
    );
    Ok(())
}

/// The saved Wi-Fi network: its name and pre-shared key (the PMK, not the
/// password), in /TweakOS/Config/wifi.conf.
pub const WIFI_CONF: &str = "/TweakOS/Config/wifi.conf";

fn save_network(ssid: &str, pmk: &[u8; 32]) -> Result<(), String> {
    let hex: String = pmk.iter().map(|b| format!("{:02x}", b)).collect();
    let text = format!("ssid={}\npsk={}\n", ssid, hex);
    fs::File::create(WIFI_CONF)
        .and_then(|mut f| f.write_at(text.as_bytes(), 0))
        .map_err(|e| format!("{}: {}", WIFI_CONF, e.as_str()))
}

fn saved_network() -> Option<(String, [u8; 32])> {
    let text = fs::read_to_string(WIFI_CONF).ok()?;
    let mut ssid = None;
    let mut pmk = None;
    for line in text.lines() {
        if let Some(v) = line.strip_prefix("ssid=") {
            ssid = Some(String::from(v));
        } else if let Some(v) = line.strip_prefix("psk=") {
            let v = v.trim();
            if v.len() == 64 {
                let mut k = [0u8; 32];
                for (i, b) in k.iter_mut().enumerate() {
                    *b = u8::from_str_radix(&v[2 * i..2 * i + 2], 16).ok()?;
                }
                pmk = Some(k);
            }
        }
    }
    Some((ssid?, pmk?))
}

/// `net wifi forget`.
pub fn forget() -> Result<(), String> {
    match fs::remove(WIFI_CONF) {
        Ok(()) | Err(tweak_rt::Error::NoEnt) => {
            println!("wifi: no saved network now");
            Ok(())
        }
        Err(e) => Err(format!("{}: {}", WIFI_CONF, e.as_str())),
    }
}

/// Scans for `ssid` and joins it with `pmk`.
fn join_named(c: &mut Chip, ssid: &str, pmk: [u8; 32]) -> Result<(wlan::Bss, u16), String> {
    // A passive scan can miss a beacon: up to two more tries, active.
    let mut list = c.scan(false)?;
    for attempt in 0..2 {
        if list.entries.iter().any(|(b, _)| b.ssid == ssid.as_bytes()) {
            break;
        }
        println!(
            "wifi: {} not heard yet; scanning again ({})",
            ssid,
            attempt + 2
        );
        list = c.scan(true)?;
    }
    let found: Vec<_> = list
        .sorted()
        .into_iter()
        .filter(|(b, _)| b.ssid == ssid.as_bytes())
        .collect();
    let Some((bss, rssi)) = found.first().map(|(b, r)| (b.clone(), *r)) else {
        return Err(format!(
            "no network named \"{}\" was heard ({} networks heard)",
            ssid,
            list.entries.len()
        ));
    };
    println!(
        "wifi: {} at {} dBm on channel {} ({}), {} access point(s) with this name",
        ssid,
        rssi,
        bss.channel.unwrap_or(0),
        bss.security.name(),
        found.len()
    );
    match bss.security {
        wlan::Security::Wpa2Psk | wlan::Security::Wpa2Wpa3 => {}
        s => {
            return Err(format!(
                "{} uses {}; TweakOS connects to WPA2 networks for now",
                ssid,
                s.name()
            ));
        }
    }
    let aid = c.join(&bss, rssi, pmk)?;
    println!(
        "wifi: connected to {} ({}), AID {}",
        ssid,
        mac_text(&bss.bssid),
        aid
    );
    Ok((bss, aid))
}

/// Wi-Fi as a network chip for `net`: Ethernet frames out (the chip adds
/// the 802.11 header and encrypts), decrypted data frames in.
pub struct WifiNic {
    chip: Chip,
    bssid: [u8; 6],
    channel: u8,
    rxq: alloc::collections::VecDeque<Vec<u8>>,
    up: bool,
}

impl WifiNic {
    /// Moves what the rings hold into the receive queue.
    fn pump(&mut self) {
        let own = self.chip.mac;
        while let Some(item) = self.chip.rx_next() {
            match item {
                Rx::Frame(f) => {
                    if let Some((st, _)) = cn::mgmt_from(&f, &own, &self.bssid)
                        && (st == cn::SUBTYPE_DEAUTH || st == cn::SUBTYPE_DISASSOC)
                    {
                        println!("wifi: the access point disconnected us");
                        self.up = false;
                        continue;
                    }
                    let (sec_mode, bad) = self.chip.rx_sec;
                    if let Some((et, payload, sa)) = cn::data_payload(&f, &self.bssid) {
                        // Only frames the chip decrypted (EAPOL rekeys aside).
                        if (sec_mode == 0 && et != 0x888E) || bad {
                            continue;
                        }
                        if et == 0x888E {
                            let p = payload.to_vec();
                            self.group_rekey(&p);
                            continue;
                        }
                        let mut da = [0u8; 6];
                        da.copy_from_slice(&f[4..10]);
                        if self.rxq.len() < 256 {
                            self.rxq.push_back(cn::ethernet(&da, &sa, et, payload));
                        }
                    }
                }
                Rx::TxFree(list) => {
                    for (token, status) in list {
                        if (token as usize) < TX_SLOTS {
                            self.chip.tx_status[token as usize] = Some(status);
                        }
                    }
                }
                Rx::Event(_, e) => {
                    if e.eid == sc::EVENT_COREDUMP {
                        println!("wifi: the firmware crashed");
                        self.up = false;
                    }
                }
            }
        }
    }
}

impl WifiNic {
    /// The AP's group key handshake: answer it and install the new group
    /// key. Without this, broadcasts (ARP requests: another device looking
    /// for this one) can't be decrypted once the AP changes its key, and
    /// nothing on the network can connect to this machine.
    fn group_rekey(&mut self, eapol: &[u8]) {
        let Some(sup) = self.chip.sup.as_mut() else {
            return;
        };
        match sup.handle_group(eapol) {
            Ok(Some((m2, (idx, key)))) => {
                let own = self.chip.mac;
                let f = cn::ethernet(&self.bssid, &own, 0x888E, &m2);
                if let Err(e) = self.chip.tx_frame(&f, None, self.channel, true) {
                    println!("wifi: group key reply not sent: {}", e);
                }
                if key.len() == 16 {
                    let mut k = [0u8; 16];
                    k.copy_from_slice(&key);
                    match self.chip.uni(
                        cn::UNI_STA_REC_UPDATE,
                        &cn::sta_rec_key(cn::WCID_OWN, cn::MUAR_OWN, idx, &k),
                    ) {
                        Ok(_) => println!("wifi: new group key {} installed", idx),
                        Err(e) => println!("wifi: new group key not installed: {}", e),
                    }
                } else {
                    println!("wifi: group key of {} bytes not installed", key.len());
                }
            }
            Ok(None) => {}
            Err(e) => println!("wifi: group key message refused: {}", e),
        }
    }
}

impl crate::nic::Nic for WifiNic {
    fn name(&self) -> &'static str {
        NAME
    }
    fn mac(&self) -> [u8; 6] {
        self.chip.mac
    }
    fn link(&mut self) -> (bool, u32) {
        self.pump();
        (self.up, 0)
    }
    fn send(&mut self, frame: &[u8]) -> bool {
        if !self.up || frame.len() < 14 {
            return false;
        }
        self.chip.tx_frame(frame, None, self.channel, true).is_ok()
    }
    fn recv(&mut self, buf: &mut [u8]) -> Option<usize> {
        if self.rxq.is_empty() {
            self.pump();
        }
        let f = self.rxq.pop_front()?;
        let n = f.len().min(buf.len());
        buf[..n].copy_from_slice(&f[..n]);
        Some(n)
    }
}

/// For `net` with no cable: the saved Wi-Fi network, joined.
pub fn open_saved() -> Result<WifiNic, String> {
    let (ssid, pmk) = saved_network().ok_or("no network cable chip, and no saved Wi-Fi network (net wifi connect NAME --password PASSWORD)")?;
    let mut chip = open()?;
    chip.radio_up()?;
    let (bss, _) = join_named(&mut chip, &ssid, pmk)?;
    Ok(WifiNic {
        chip,
        bssid: bss.bssid,
        channel: bss.channel.unwrap_or(0),
        rxq: alloc::collections::VecDeque::new(),
        up: true,
    })
}

fn dummy() -> Ring {
    Ring {
        reg: 0,
        n: 1,
        at: 0,
        head: 0,
        tail: 0,
        cont: false,
    }
}

/// WifiNic's name.
pub const NAME: &str = "MediaTek MT7922 Wi-Fi";

/// Whether a Wi-Fi network has been saved.
pub fn has_saved() -> bool {
    saved_network().is_some()
}

/// Whether there is an MT7922.
pub fn present() -> bool {
    pci::list()
        .map(|d| {
            d.iter()
                .any(|(_, d)| d.vendor == 0x14C3 && matches!(d.device, 0x0616 | 0x7922))
        })
        .unwrap_or(false)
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
            cont: false,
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
        antenna_mask: 0x3,
        has_5g: true,
        stray: 0,
        scan_seq: 0,
        txb: None,
        tx_next: 0,
        tx_status: [None; TX_SLOTS],
        rx_sec: (0, false),
        sup: None,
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
