//! PCI devices a driver program can own (TweakKernel 0.18.0): the display
//! controllers that are not showing the screen. A claimed device's memory
//! BARs can be mapped uncached; when the program exits, the kernel puts the
//! device's command register back as the firmware left it.

use crate::error::{Error, Result, check};
use crate::sys;

pub const CLAIMABLE: u8 = 1;
pub const CLAIMED: u8 = 2;
pub const MINE: u8 = 4;
pub const CMD_MEMORY: u32 = 0x2;
pub const CMD_MASTER: u32 = 0x4;

/// `TweakPciDevice`, 128 bytes.
#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct Device {
    pub size: u32,
    pub version: u32,
    pub bus: u8,
    pub dev: u8,
    pub func: u8,
    pub flags: u8,
    pub vendor: u16,
    pub device: u16,
    pub class_code: u8,
    pub subclass: u8,
    pub prog_if: u8,
    pub revision: u8,
    pub subsystem_vendor: u16,
    pub subsystem_device: u16,
    pub command: u16,
    pub reserved0: u16,
    pub reserved1: u32,
    pub bar_base: [u64; 6],
    pub bar_size: [u64; 6],
}

const _: () = assert!(core::mem::size_of::<Device>() == 128);

/// The device at `index`, or `None` past the last one.
pub fn info(index: u32) -> Result<Option<Device>> {
    let mut d = Device::default();
    let r = unsafe {
        sys::call(
            sys::PCI_INFO,
            index as u64,
            &mut d as *mut Device as u64,
            core::mem::size_of::<Device>() as u64,
        )
    };
    match r {
        0 => Ok(Some(d)),
        r if Error::from_raw(r) == Error::NoEnt => Ok(None),
        r => Err(Error::from_raw(r)),
    }
}

/// Every recorded device, with its index.
pub fn list() -> Result<alloc::vec::Vec<(u32, Device)>> {
    let mut out = alloc::vec::Vec::new();
    let mut i = 0;
    while let Some(d) = info(i)? {
        out.push((i, d));
        i += 1;
    }
    Ok(out)
}

pub fn claim(index: u32) -> Result<()> {
    check(unsafe { sys::call(sys::PCI_CLAIM, index as u64, 0, 0) }).map(|_| ())
}

/// Sets the memory-decoding and bus-master bits; returns the command register.
pub fn command(index: u32, bits: u32) -> Result<u32> {
    check(unsafe { sys::call(sys::PCI_COMMAND, index as u64, bits as u64, 0) }).map(|v| v as u32)
}

/// A dword of an owned device's configuration space (offset dword-aligned,
/// below 256). TweakKernel 0.20.0.
pub fn config_read(index: u32, offset: u32) -> Result<u32> {
    check(unsafe { sys::call(sys::PCI_CONFIG_READ, index as u64, offset as u64, 0) })
        .map(|v| v as u32)
}

/// A mapped window of a memory BAR (uncached).
pub struct Mmio {
    base: *mut u8,
    size: usize,
}

impl Mmio {
    pub fn map(index: u32, bar: u32, offset: u64, size: u64) -> Result<Mmio> {
        let at = check(unsafe {
            sys::call6(
                sys::PCI_MAP_BAR,
                index as u64,
                bar as u64,
                offset,
                size,
                0,
                0,
            )
        })?;
        Ok(Mmio {
            base: at as *mut u8,
            size: size as usize,
        })
    }

    pub fn size(&self) -> usize {
        self.size
    }

    /// The 32-bit register at `off` (from the start of this window).
    pub fn read32(&self, off: usize) -> u32 {
        assert!(off.is_multiple_of(4) && off + 4 <= self.size);
        unsafe { core::ptr::read_volatile(self.base.add(off) as *const u32) }
    }

    pub fn write32(&self, off: usize, v: u32) {
        assert!(off.is_multiple_of(4) && off + 4 <= self.size);
        unsafe { core::ptr::write_volatile(self.base.add(off) as *mut u32, v) }
    }

    pub fn read16(&self, off: usize) -> u16 {
        assert!(off.is_multiple_of(2) && off + 2 <= self.size);
        unsafe { core::ptr::read_volatile(self.base.add(off) as *const u16) }
    }

    pub fn write16(&self, off: usize, v: u16) {
        assert!(off.is_multiple_of(2) && off + 2 <= self.size);
        unsafe { core::ptr::write_volatile(self.base.add(off) as *mut u16, v) }
    }

    pub fn read8(&self, off: usize) -> u8 {
        assert!(off < self.size);
        unsafe { core::ptr::read_volatile(self.base.add(off)) }
    }

    pub fn write8(&self, off: usize, v: u8) {
        assert!(off < self.size);
        unsafe { core::ptr::write_volatile(self.base.add(off), v) }
    }
}

/// DMA memory for a device the program owns (TweakKernel 0.18.1): zeroed
/// RAM below 4 GiB, mapped read-write, with its physical page addresses.
/// Made of physically contiguous chunks of up to 2 MiB, or one chunk with
/// [`Dma::contiguous`]. Freed when the program exits, after its devices
/// have stopped mastering the bus.
pub struct Dma {
    va: *mut u8,
    size: usize,
    phys: alloc::vec::Vec<u64>,
}

impl Dma {
    fn alloc(size: usize, flags: u64) -> Result<Dma> {
        let size = (size + 0xFFF) & !0xFFF;
        let va = check(unsafe { sys::call(sys::DMA_ALLOC, size as u64, flags, 0) })?;
        let pages = size / 4096;
        let mut phys = alloc::vec![0u64; pages];
        check(unsafe {
            sys::call(
                sys::DMA_PHYS,
                va as u64,
                phys.as_mut_ptr() as u64,
                pages as u64,
            )
        })?;
        Ok(Dma {
            va: va as *mut u8,
            size,
            phys,
        })
    }

    /// Pages in chunks of up to 2 MiB.
    pub fn new(size: usize) -> Result<Dma> {
        Dma::alloc(size, 0)
    }

    /// One physically contiguous run.
    pub fn contiguous(size: usize) -> Result<Dma> {
        Dma::alloc(size, 1)
    }

    pub fn len(&self) -> usize {
        self.size
    }

    pub fn is_empty(&self) -> bool {
        self.size == 0
    }

    /// The physical address of byte `off`.
    pub fn phys(&self, off: usize) -> u64 {
        self.phys[off / 4096] + (off % 4096) as u64
    }

    pub fn pages(&self) -> &[u64] {
        &self.phys
    }

    pub fn bytes(&mut self) -> &mut [u8] {
        unsafe { core::slice::from_raw_parts_mut(self.va, self.size) }
    }
}
