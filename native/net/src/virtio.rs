//! virtio-net (modern VirtIO 1.0 PCI transport), polled: the network card
//! of KVM virtual machines and VPSes (Contabo's included).
//!
//! Registers are found through the PCI vendor capabilities (read with
//! PCI_CONFIG_READ, TweakKernel 0.20.0). Queue 0 receives, queue 1 sends;
//! each has its own 2 KiB buffer per descriptor. Features: VERSION_1, MAC
//! and STATUS only, so every frame has the 12-byte header with nothing in
//! it, no checksum offload and no merged buffers.

use alloc::format;
use alloc::string::String;
use core::sync::atomic::{Ordering, fence};
use tweak_rt::pci::{self, Dma, Mmio};

use crate::nic::Nic;

const F_MAC: u64 = 1 << 5;
const F_STATUS: u64 = 1 << 16;
const F_VERSION_1: u64 = 1 << 32;
const HDR: usize = 12;
const BUF: usize = 2048;
const QMAX: u16 = 64;

// Common configuration registers.
const C_DFSEL: usize = 0x00;
const C_DF: usize = 0x04;
const C_GFSEL: usize = 0x08;
const C_GF: usize = 0x0C;
const C_STATUS: usize = 0x14;
const C_QSEL: usize = 0x16;
const C_QSIZE: usize = 0x18;
const C_QMSIX: usize = 0x1A;
const C_QENABLE: usize = 0x1C;
const C_QNOTIFY: usize = 0x1E;
const C_QDESC: usize = 0x20;
const C_QDRIVER: usize = 0x28;
const C_QDEVICE: usize = 0x30;

#[derive(Clone, Copy)]
struct Region {
    bar: usize,
    off: usize,
}

struct Queue {
    ring: Dma,
    bufs: Dma,
    size: u16,
    used_off: usize,
    avail_idx: u16,
    last_used: u16,
    notify: usize, // offset in the notify BAR's window
    inflight: u16,
    next: u16,
}

impl Queue {
    fn put16(&mut self, off: usize, v: u16) {
        unsafe { core::ptr::write_volatile(self.ring.bytes().as_mut_ptr().add(off) as *mut u16, v) }
    }
    fn get16(&mut self, off: usize) -> u16 {
        unsafe { core::ptr::read_volatile(self.ring.bytes().as_ptr().add(off) as *const u16) }
    }
    fn get32(&mut self, off: usize) -> u32 {
        unsafe { core::ptr::read_volatile(self.ring.bytes().as_ptr().add(off) as *const u32) }
    }
    fn set_desc(&mut self, i: u16, addr: u64, len: u32, device_writes: bool) {
        let o = i as usize * 16;
        let b = self.ring.bytes();
        b[o..o + 8].copy_from_slice(&addr.to_le_bytes());
        b[o + 8..o + 12].copy_from_slice(&len.to_le_bytes());
        b[o + 12..o + 14].copy_from_slice(&(if device_writes { 2u16 } else { 0 }).to_le_bytes());
        b[o + 14..o + 16].copy_from_slice(&0u16.to_le_bytes());
    }
    /// Offers descriptor `i` to the device.
    fn offer(&mut self, i: u16) {
        let avail = self.size as usize * 16;
        let slot = avail + 4 + 2 * (self.avail_idx % self.size) as usize;
        self.put16(slot, i);
        fence(Ordering::SeqCst);
        self.avail_idx = self.avail_idx.wrapping_add(1);
        let idx = self.avail_idx;
        self.put16(avail + 2, idx);
        fence(Ordering::SeqCst);
    }
    /// The next completion: (descriptor, bytes written).
    fn take(&mut self) -> Option<(u16, u32)> {
        let used_idx = self.get16(self.used_off + 2);
        if used_idx == self.last_used {
            return None;
        }
        fence(Ordering::SeqCst);
        let e = self.used_off + 4 + 8 * (self.last_used % self.size) as usize;
        let (id, len) = (self.get32(e), self.get32(e + 4));
        self.last_used = self.last_used.wrapping_add(1);
        Some((id as u16, len))
    }
}

pub struct VirtioNet {
    bars: [Option<Mmio>; 6],
    notify: Region,
    device: Region,
    status_feature: bool,
    rx: Queue,
    tx: Queue,
    mac: [u8; 6],
}

/// Per VirtIO structure type (1 common, 2 notify, 3 ISR, 4 device): its
/// (BAR, offset, length).
type Caps = [Option<(usize, usize, usize)>; 5];

fn caps(dev: u32) -> Result<(Caps, u32), String> {
    let rd = |off: u32| {
        pci::config_read(dev, off).map_err(|e| {
            format!(
                "virtio-net: config read: {:?} (needs TweakKernel 0.20.0)",
                e
            )
        })
    };
    if (rd(0x04)? >> 16) & 0x10 == 0 {
        return Err(
            "virtio-net: no PCI capability list (a legacy-only device; not supported yet)".into(),
        );
    }
    let mut found: Caps = [None; 5];
    let mut mult = 0;
    let mut p = rd(0x34)? & 0xFC;
    let mut guard = 0;
    while p != 0 && guard < 48 {
        let h = rd(p)?;
        if h & 0xFF == 0x09 {
            let t = (h >> 24) as usize;
            let bar = (rd(p + 4)? & 0xFF) as usize;
            let off = rd(p + 8)? as usize;
            let len = rd(p + 12)? as usize;
            if (1..=4).contains(&t) && bar < 6 && found[t].is_none() {
                found[t] = Some((bar, off, len));
                if t == 2 {
                    mult = rd(p + 16)?;
                }
            }
        }
        p = (h >> 8) & 0xFC;
        guard += 1;
    }
    Ok((found, mult))
}

impl VirtioNet {
    pub fn new(dev: u32, _d: &pci::Device) -> Result<VirtioNet, String> {
        let (found, mult) = caps(dev)?;
        let (Some(c), Some(n), Some(dv)) = (found[1], found[2], found[4]) else {
            return Err("virtio-net: missing common, notify or device registers".into());
        };
        // Map each BAR once, as far as its last structure.
        let mut bars: [Option<Mmio>; 6] = [None, None, None, None, None, None];
        for &(bar, _, _) in found.iter().flatten() {
            if bars[bar].is_some() {
                continue;
            }
            let end = found
                .iter()
                .flatten()
                .filter(|r| r.0 == bar)
                .map(|r| r.1 + r.2)
                .max()
                .unwrap_or(0);
            let size = ((end + 0xFFF) & !0xFFF) as u64;
            bars[bar] = Some(
                Mmio::map(dev, bar as u32, 0, size)
                    .map_err(|e| format!("virtio-net: map BAR{}: {:?}", bar, e))?,
            );
        }
        let common = Region { bar: c.0, off: c.1 };
        let cm = |o: usize| (common.bar, common.off + o);
        let w8 = |bars: &[Option<Mmio>; 6], (b, o): (usize, usize), v: u8| {
            bars[b].as_ref().unwrap().write8(o, v)
        };
        let r8 =
            |bars: &[Option<Mmio>; 6], (b, o): (usize, usize)| bars[b].as_ref().unwrap().read8(o);
        let w16 = |bars: &[Option<Mmio>; 6], (b, o): (usize, usize), v: u16| {
            bars[b].as_ref().unwrap().write16(o, v)
        };
        let r16 =
            |bars: &[Option<Mmio>; 6], (b, o): (usize, usize)| bars[b].as_ref().unwrap().read16(o);
        let w32 = |bars: &[Option<Mmio>; 6], (b, o): (usize, usize), v: u32| {
            bars[b].as_ref().unwrap().write32(o, v)
        };
        let r32 =
            |bars: &[Option<Mmio>; 6], (b, o): (usize, usize)| bars[b].as_ref().unwrap().read32(o);

        // Reset, acknowledge, negotiate.
        w8(&bars, cm(C_STATUS), 0);
        for _ in 0..1_000_000 {
            if r8(&bars, cm(C_STATUS)) == 0 {
                break;
            }
        }
        w8(&bars, cm(C_STATUS), 1);
        w8(&bars, cm(C_STATUS), 1 | 2);
        w32(&bars, cm(C_DFSEL), 0);
        let mut have = r32(&bars, cm(C_DF)) as u64;
        w32(&bars, cm(C_DFSEL), 1);
        have |= (r32(&bars, cm(C_DF)) as u64) << 32;
        let want = have & (F_VERSION_1 | F_MAC | F_STATUS);
        if want & F_VERSION_1 == 0 {
            return Err("virtio-net: the device does not offer VirtIO 1.0".into());
        }
        w32(&bars, cm(C_GFSEL), 0);
        w32(&bars, cm(C_GF), want as u32);
        w32(&bars, cm(C_GFSEL), 1);
        w32(&bars, cm(C_GF), (want >> 32) as u32);
        w8(&bars, cm(C_STATUS), 1 | 2 | 8);
        if r8(&bars, cm(C_STATUS)) & 8 == 0 {
            return Err("virtio-net: the device refused our features".into());
        }

        let queue = |index: u16, bars: &[Option<Mmio>; 6]| -> Result<Queue, String> {
            w16(bars, cm(C_QSEL), index);
            let max = r16(bars, cm(C_QSIZE));
            if max == 0 {
                return Err(format!("virtio-net: no queue {}", index));
            }
            let size = max.min(QMAX);
            w16(bars, cm(C_QSIZE), size);
            let qn = size as usize;
            let used_off = (16 * qn + 6 + 2 * qn + 4095) & !4095;
            let ring =
                Dma::contiguous(used_off + 6 + 8 * qn).map_err(|e| format!("DMA: {:?}", e))?;
            let bufs = Dma::contiguous(qn * BUF).map_err(|e| format!("DMA: {:?}", e))?;
            let base = ring.phys(0);
            w16(bars, cm(C_QMSIX), 0xFFFF);
            for (reg, v) in [
                (C_QDESC, base),
                (C_QDRIVER, base + 16 * qn as u64),
                (C_QDEVICE, base + used_off as u64),
            ] {
                w32(bars, cm(reg), v as u32);
                w32(bars, cm(reg + 4), (v >> 32) as u32);
            }
            let qoff = r16(bars, cm(C_QNOTIFY)) as usize;
            w16(bars, cm(C_QENABLE), 1);
            let mut q = Queue {
                ring,
                bufs,
                size,
                used_off,
                avail_idx: 0,
                last_used: 0,
                notify: 0,
                inflight: 0,
                next: 0,
            };
            q.notify = qoff;
            q.put16(16 * qn, 1); // VRING_AVAIL_F_NO_INTERRUPT
            Ok(q)
        };
        let mut rx = queue(0, &bars)?;
        let mut tx = queue(1, &bars)?;
        rx.notify = n.1 + rx.notify * mult as usize;
        tx.notify = n.1 + tx.notify * mult as usize;

        let device = Region {
            bar: dv.0,
            off: dv.1,
        };
        let mut mac = [0u8; 6];
        if want & F_MAC != 0 {
            for (i, m) in mac.iter_mut().enumerate() {
                *m = r8(&bars, (device.bar, device.off + i));
            }
        } else {
            mac = [0x52, 0x54, 0x00, 0x7E, 0xA4, 0x01]; // locally administered fallback
        }
        w8(&bars, cm(C_STATUS), 1 | 2 | 8 | 4); // DRIVER_OK

        // Every receive buffer goes to the device.
        for i in 0..rx.size {
            let a = rx.bufs.phys(i as usize * BUF);
            rx.set_desc(i, a, BUF as u32, true);
            rx.offer(i);
        }
        let notify = Region { bar: n.0, off: 0 };
        let me = VirtioNet {
            bars,
            notify,
            device,
            status_feature: want & F_STATUS != 0,
            rx,
            tx,
            mac,
        };
        me.kick(0);
        Ok(me)
    }

    fn kick(&self, which: u16) {
        let q = if which == 0 { &self.rx } else { &self.tx };
        self.bars[self.notify.bar]
            .as_ref()
            .unwrap()
            .write16(q.notify, which);
    }
}

impl Nic for VirtioNet {
    fn name(&self) -> &'static str {
        "VirtIO net"
    }

    fn mac(&self) -> [u8; 6] {
        self.mac
    }

    fn link(&mut self) -> (bool, u32) {
        if !self.status_feature {
            return (true, 0);
        }
        let s = self.bars[self.device.bar]
            .as_ref()
            .unwrap()
            .read16(self.device.off + 6);
        (s & 1 != 0, 0)
    }

    fn send(&mut self, frame: &[u8]) -> bool {
        if frame.len() + HDR > BUF {
            return false;
        }
        while self.tx.take().is_some() {
            self.tx.inflight -= 1;
        }
        if self.tx.inflight == self.tx.size {
            return false;
        }
        let i = self.tx.next % self.tx.size;
        let at = i as usize * BUF;
        {
            let b = self.tx.bufs.bytes();
            b[at..at + HDR].fill(0);
            b[at + HDR..at + HDR + frame.len()].copy_from_slice(frame);
        }
        let a = self.tx.bufs.phys(at);
        self.tx.set_desc(i, a, (HDR + frame.len()) as u32, false);
        self.tx.offer(i);
        self.tx.inflight += 1;
        self.tx.next = self.tx.next.wrapping_add(1);
        self.kick(1);
        true
    }

    fn recv(&mut self, buf: &mut [u8]) -> Option<usize> {
        let (id, len) = self.rx.take()?;
        let id = id % self.rx.size;
        let at = id as usize * BUF;
        let len = (len as usize).min(BUF);
        let n = if len > HDR && len - HDR <= buf.len() {
            buf[..len - HDR].copy_from_slice(&self.rx.bufs.bytes()[at + HDR..at + len]);
            len - HDR
        } else {
            0 // runt or too big: dropped
        };
        self.rx.offer(id);
        self.kick(0);
        Some(n)
    }
}
