//! Network chips, polled (no interrupts): frames in and out through
//! descriptor rings in DMA memory.

use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use tweak_rt::pci::{self, Dma, Mmio};
use tweak_rt::time;

pub trait Nic {
    fn name(&self) -> &'static str;
    fn mac(&self) -> [u8; 6];
    /// (link up, speed in Mbit/s or 0)
    fn link(&mut self) -> (bool, u32);
    fn send(&mut self, frame: &[u8]) -> bool;
    fn recv(&mut self, buf: &mut [u8]) -> Option<usize>;
}

const RING: usize = 32;
const BUF: usize = 2048;

pub(crate) fn wait_ms<F: FnMut() -> bool>(ms: u64, mut done: F) -> bool {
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

/// Rings and buffers: RING descriptors of 16 bytes each for RX and TX, and a
/// 2 KiB buffer per descriptor.
struct Rings {
    desc: Dma, // RX descriptors, then TX descriptors
    bufs: Dma, // RX buffers, then TX buffers
}

impl Rings {
    fn new() -> Result<Rings, String> {
        let desc = Dma::contiguous(2 * RING * 16).map_err(|e| format!("DMA: {:?}", e))?;
        let bufs = Dma::contiguous(2 * RING * BUF).map_err(|e| format!("DMA: {:?}", e))?;
        Ok(Rings { desc, bufs })
    }
    fn rx_desc(&self) -> u64 {
        self.desc.phys(0)
    }
    fn tx_desc(&self) -> u64 {
        self.desc.phys(RING * 16)
    }
    fn rx_buf(&self, i: usize) -> u64 {
        self.bufs.phys(i * BUF)
    }
    fn tx_buf(&self, i: usize) -> u64 {
        self.bufs.phys((RING + i) * BUF)
    }
    fn d(&mut self, off: usize) -> &mut [u8] {
        &mut self.desc.bytes()[off..off + 16]
    }
}

fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}
fn put64(b: &mut [u8], at: usize, v: u64) {
    b[at..at + 8].copy_from_slice(&v.to_le_bytes());
}
fn get32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}

// ------------------------------------------------------------ Intel e1000

/// Intel 82540EM (QEMU's e1000), legacy descriptors.
pub struct E1000 {
    r: Mmio,
    rings: Rings,
    rx: usize,
    tx: usize,
    mac: [u8; 6],
}

impl E1000 {
    pub fn new(dev: u32, d: &pci::Device) -> Result<E1000, String> {
        let bar = (0..6)
            .find(|&b| d.bar_size[b] >= 0x20000)
            .ok_or("e1000: no register BAR")?;
        let r =
            Mmio::map(dev, bar as u32, 0, 0x20000).map_err(|e| format!("e1000: map: {:?}", e))?;
        r.write32(0xD8, 0xFFFF_FFFF); // IMC: no interrupts
        r.write32(0x0, r.read32(0x0) | (1 << 26)); // CTRL.RST
        wait_ms(100, || r.read32(0x0) & (1 << 26) == 0);
        r.write32(0xD8, 0xFFFF_FFFF);
        r.write32(0x0, r.read32(0x0) | (1 << 6) | (1 << 5)); // SLU, ASDE
        let (lo, hi) = (r.read32(0x5400), r.read32(0x5404));
        let mac = [
            lo as u8,
            (lo >> 8) as u8,
            (lo >> 16) as u8,
            (lo >> 24) as u8,
            hi as u8,
            (hi >> 8) as u8,
        ];
        r.write32(0x5404, hi | (1 << 31)); // RAH.AV
        for i in 0..128 {
            r.write32(0x5200 + i * 4, 0); // MTA
        }
        let mut rings = Rings::new()?;
        for i in 0..RING {
            let a = rings.rx_buf(i);
            put64(rings.d(i * 16), 0, a);
        }
        let (rxd, txd) = (rings.rx_desc(), rings.tx_desc());
        r.write32(0x2800, rxd as u32);
        r.write32(0x2804, (rxd >> 32) as u32);
        r.write32(0x2808, (RING * 16) as u32);
        r.write32(0x2810, 0);
        r.write32(0x2818, (RING - 1) as u32);
        r.write32(0x100, (1 << 1) | (1 << 15) | (1 << 26)); // RCTL: EN, BAM, SECRC, 2 KiB
        r.write32(0x3800, txd as u32);
        r.write32(0x3804, (txd >> 32) as u32);
        r.write32(0x3808, (RING * 16) as u32);
        r.write32(0x3810, 0);
        r.write32(0x3818, 0);
        r.write32(0x400, (1 << 1) | (1 << 3) | (0x10 << 4) | (0x40 << 12)); // TCTL
        r.write32(0x410, 0x0060_200A); // TIPG
        Ok(E1000 {
            r,
            rings,
            rx: 0,
            tx: 0,
            mac,
        })
    }
}

impl Nic for E1000 {
    fn name(&self) -> &'static str {
        "Intel e1000"
    }
    fn mac(&self) -> [u8; 6] {
        self.mac
    }
    fn link(&mut self) -> (bool, u32) {
        let s = self.r.read32(0x8);
        let speed = match (s >> 6) & 3 {
            0 => 10,
            1 => 100,
            _ => 1000,
        };
        (s & 2 != 0, speed)
    }
    fn send(&mut self, frame: &[u8]) -> bool {
        let i = self.tx;
        let base = RING * 16 + i * 16;
        let used = get32(self.rings.desc.bytes(), base + 8) != 0;
        let done = self.rings.desc.bytes()[base + 12] & 1 != 0; // DD
        if frame.len() > BUF || (used && !done) {
            return false; // still in flight
        }
        let off = (RING + i) * BUF;
        self.rings.bufs.bytes()[off..off + frame.len()].copy_from_slice(frame);
        let a = self.rings.tx_buf(i);
        let desc = self.rings.d(RING * 16 + i * 16);
        put64(desc, 0, a);
        put32(desc, 8, frame.len() as u32 | ((1 | 2 | 8) << 24)); // length; cmd EOP|IFCS|RS
        put32(desc, 12, 0);
        self.tx = (i + 1) % RING;
        self.r.write32(0x3818, self.tx as u32);
        true
    }
    fn recv(&mut self, buf: &mut [u8]) -> Option<usize> {
        let i = self.rx;
        let st = self.rings.desc.bytes()[i * 16 + 12];
        if st & 1 == 0 {
            return None;
        }
        let len = u16::from_le_bytes([
            self.rings.desc.bytes()[i * 16 + 8],
            self.rings.desc.bytes()[i * 16 + 9],
        ]) as usize;
        let n = len.min(buf.len());
        let off = i * BUF;
        buf[..n].copy_from_slice(&self.rings.bufs.bytes()[off..off + n]);
        let desc = self.rings.d(i * 16);
        put32(desc, 8, 0);
        put32(desc, 12, 0);
        self.rx = (i + 1) % RING;
        self.r.write32(0x2818, i as u32);
        Some(n)
    }
}

// --------------------------------------------------- Realtek RTL8111/8168

/// Realtek RTL8111/8168 gigabit Ethernet (C+ mode descriptors).
pub struct Rtl8168 {
    r: Mmio,
    rings: Rings,
    rx: usize,
    tx: usize,
    mac: [u8; 6],
    pub txconfig: u32,
}

const OWN: u32 = 1 << 31;
const EOR: u32 = 1 << 30;
const FS: u32 = 1 << 29;
const LS: u32 = 1 << 28;

impl Rtl8168 {
    fn rd8(r: &Mmio, off: usize) -> u8 {
        (r.read32(off & !3) >> ((off & 3) * 8)) as u8
    }
    fn wr8(r: &Mmio, off: usize, v: u8) {
        let w = r.read32(off & !3);
        let sh = (off & 3) * 8;
        r.write32(off & !3, (w & !(0xFF << sh)) | ((v as u32) << sh));
    }
    fn wr16(r: &Mmio, off: usize, v: u16) {
        let w = r.read32(off & !3);
        let sh = (off & 3) * 8;
        r.write32(off & !3, (w & !(0xFFFF << sh)) | ((v as u32) << sh));
    }

    fn phy_write(r: &Mmio, reg: u32, v: u16) {
        r.write32(0x60, (1 << 31) | ((reg & 0x1F) << 16) | v as u32);
        wait_ms(20, || r.read32(0x60) & (1 << 31) == 0);
    }

    pub fn new(dev: u32, d: &pci::Device) -> Result<Rtl8168, String> {
        // BAR0 is I/O; the registers are the first memory BAR (BAR2).
        let bar = (0..6)
            .find(|&b| d.bar_size[b] >= 0x100)
            .ok_or("rtl8168: no register BAR")?;
        let r =
            Mmio::map(dev, bar as u32, 0, 0x1000).map_err(|e| format!("rtl8168: map: {:?}", e))?;
        r.write32(0x3C, 0); // IMR: no interrupts (also ISR bits stay for polling)
        Self::wr8(&r, 0x37, 0x10); // CR.RST
        if !wait_ms(200, || Self::rd8(&r, 0x37) & 0x10 == 0) {
            return Err("rtl8168: reset did not finish".into());
        }
        let (lo, hi) = (r.read32(0x00), r.read32(0x04));
        let mac = [
            lo as u8,
            (lo >> 8) as u8,
            (lo >> 16) as u8,
            (lo >> 24) as u8,
            hi as u8,
            (hi >> 8) as u8,
        ];
        let txconfig = r.read32(0x40);
        Self::wr8(&r, 0x50, 0xC0); // 9346CR: config writes allowed
        let mut rings = Rings::new()?;
        for i in 0..RING {
            let a = rings.rx_buf(i);
            let d = rings.d(i * 16);
            put32(d, 0, OWN | if i == RING - 1 { EOR } else { 0 } | BUF as u32);
            put32(d, 4, 0);
            put64(d, 8, a);
        }
        for i in 0..RING {
            let d = rings.d(RING * 16 + i * 16);
            put32(d, 0, if i == RING - 1 { EOR } else { 0 });
        }
        Self::wr16(&r, 0xDA, 1536); // RxMaxSize
        let (rxd, txd) = (rings.rx_desc(), rings.tx_desc());
        r.write32(0x20, txd as u32); // TNPDS
        r.write32(0x24, (txd >> 32) as u32);
        r.write32(0xE4, rxd as u32); // RDSAR
        r.write32(0xE8, (rxd >> 32) as u32);
        Self::wr8(&r, 0x37, 0x0C); // CR: RE | TE (before the configs, as Linux's r8169)
        r.write32(
            0x40,
            (txconfig & 0xFC00_0000 & !0x0300_0000) | (3 << 24) | (7 << 8),
        ); // TxConfig: IFG, DMA burst
        r.write32(0x44, (7 << 13) | (7 << 8) | (1 << 3) | (1 << 2) | (1 << 1)); // RxConfig: no threshold, burst, AB AM APM
        r.write32(0x08, 0xFFFF_FFFF); // MAR0..7: all multicast
        r.write32(0x0C, 0xFFFF_FFFF);
        Self::wr8(&r, 0x50, 0x00);
        let mut n = Rtl8168 {
            r,
            rings,
            rx: 0,
            tx: 0,
            mac,
            txconfig,
        };
        if !wait_ms(3000, || n.link().0) {
            // Restart auto-negotiation (BMCR: AN enable + restart).
            Self::phy_write(&n.r, 0, 0x1200);
        }
        Ok(n)
    }
}

impl Nic for Rtl8168 {
    fn name(&self) -> &'static str {
        "Realtek RTL8111/8168"
    }
    fn mac(&self) -> [u8; 6] {
        self.mac
    }
    fn link(&mut self) -> (bool, u32) {
        let s = Self::rd8(&self.r, 0x6C); // PHYstatus
        let speed = if s & 0x10 != 0 {
            1000
        } else if s & 0x08 != 0 {
            100
        } else if s & 0x04 != 0 {
            10
        } else {
            0
        };
        (s & 0x02 != 0, speed)
    }
    fn send(&mut self, frame: &[u8]) -> bool {
        let i = self.tx;
        let off = RING * 16 + i * 16;
        if frame.len() > BUF || get32(self.rings.desc.bytes(), off) & OWN != 0 {
            return false;
        }
        let boff = (RING + i) * BUF;
        let len = frame.len().max(60); // pad short frames
        self.rings.bufs.bytes()[boff..boff + frame.len()].copy_from_slice(frame);
        for b in &mut self.rings.bufs.bytes()[boff + frame.len()..boff + len] {
            *b = 0;
        }
        let a = self.rings.tx_buf(i);
        let d = self.rings.d(off);
        put64(d, 8, a);
        put32(d, 4, 0);
        put32(
            d,
            0,
            OWN | FS | LS | if i == RING - 1 { EOR } else { 0 } | len as u32,
        );
        self.tx = (i + 1) % RING;
        Self::wr8(&self.r, 0x38, 0x40); // TPPoll: normal priority queue
        true
    }
    fn recv(&mut self, buf: &mut [u8]) -> Option<usize> {
        let i = self.rx;
        let opts = get32(self.rings.desc.bytes(), i * 16);
        if opts & OWN != 0 {
            return None;
        }
        let len = ((opts & 0x3FFF) as usize).saturating_sub(4); // without the CRC
        let n = len.min(buf.len());
        let off = i * BUF;
        buf[..n].copy_from_slice(&self.rings.bufs.bytes()[off..off + n]);
        let d = self.rings.d(i * 16);
        put32(d, 0, OWN | if i == RING - 1 { EOR } else { 0 } | BUF as u32);
        self.rx = (i + 1) % RING;
        if opts & (FS | LS) != (FS | LS) || opts & (1 << 21) != 0 {
            return Some(0); // split or errored frame: dropped
        }
        Some(n)
    }
}

/// The first network chip there is a driver for, claimed and started.
pub fn open() -> Result<Box<dyn Nic>, String> {
    match open_wired() {
        Ok(n) => Ok(n),
        // No cable chip: the saved Wi-Fi network, on a laptop with an MT7922.
        Err(wired) if crate::mt7922::present() => {
            tweak_rt::println!("net: {}; trying Wi-Fi", wired);
            Ok(Box::new(crate::mt7922::open_saved()?))
        }
        Err(e) => Err(e),
    }
}

fn open_wired() -> Result<Box<dyn Nic>, String> {
    let devs = pci::list().map_err(|e| format!("no device list: {:?}", e))?;
    let (idx, d) = devs
        .iter()
        .find(|(_, d)| {
            d.class_code == 2
                && matches!(
                    (d.vendor, d.device),
                    (0x8086, 0x100E) | (0x10EC, 0x8168) | (0x1AF4, 0x1000) | (0x1AF4, 0x1041)
                )
        })
        .ok_or_else(|| {
            let seen: alloc::vec::Vec<String> = devs
                .iter()
                .filter(|(_, d)| d.class_code == 2)
                .map(|(_, d)| format!("{:04x}:{:04x}", d.vendor, d.device))
                .collect();
            format!(
                "no supported network chip (have: {})",
                if seen.is_empty() {
                    "none".into()
                } else {
                    seen.join(" ")
                }
            )
        })?;
    pci::claim(*idx).map_err(|e| format!("claim: {:?}", e))?;
    pci::command(*idx, pci::CMD_MEMORY | pci::CMD_MASTER)
        .map_err(|e| format!("command: {:?}", e))?;
    if d.vendor == 0x1AF4 {
        Ok(Box::new(crate::virtio::VirtioNet::new(*idx, d)?))
    } else if d.vendor == 0x8086 {
        Ok(Box::new(E1000::new(*idx, d)?))
    } else {
        let n = Rtl8168::new(*idx, d)?;
        tweak_rt::println!(
            "net: rtl8168 TxConfig 0x{:08x} (chip version bits 0x{:03x})",
            n.txconfig,
            (n.txconfig >> 20) & 0xFCF
        );
        Ok(Box::new(n))
    }
}
