//! GPU page tables in Hopper/Blackwell's format (MMU version 3), for an
//! address space the driver owns ("externally owned" in RM's words; nouveau
//! nvkm/subdev/mmu/vmmgh100.c and include/nvhw/ref/gh100/dev_mmu.h, MIT).
//!
//! 4 KiB pages only. A 57-bit virtual address splits into
//!
//! | level | VA bits | entries | entry size |
//! |---|---|---|---|
//! | PD4 (the root) | 56 | 2 | 8 |
//! | PD3 | 55:47 | 512 | 8 |
//! | PD2 | 46:38 | 512 | 8 |
//! | PD1 | 37:29 | 512 | 8 |
//! | PD0 | 28:21 | 256 | 16 (dual: big-page half, then small-page half) |
//! | PT | 20:12 | 512 | 8 |
//!
//! Every table is one 4 KiB page of VRAM. The builder is pure: it hands out
//! the table pages it needs (from the caller's allocator) and returns the
//! 64-bit writes to make in VRAM, so the host tests can walk the result.

use alloc::collections::BTreeMap;
use alloc::vec::Vec;

pub const PAGE: u64 = 4096;

/// Where a page lives.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Aperture {
    Vram,
    /// System memory, coherent with the CPU.
    System,
}

// PDE (NV_MMU_VER3_PDE): aperture 2:1, PCF 5:3, address 51:12 (in place).
const PDE_APER_VIDEO: u64 = 1 << 1;
const PDE_PCF_VALID_CACHED_ATS_NOT_ALLOWED: u64 = 2 << 3;
// PTE (NV_MMU_VER3_PTE): valid 0, aperture 2:1 (0 VRAM, 2 coherent
// system), PCF 7:3, kind 11:8 (0: pitch), address 51:12 (VRAM: 39:12).
const PTE_VALID: u64 = 1;
const PTE_APER_VIDEO: u64 = 0 << 1;
const PTE_APER_SYS_COHERENT: u64 = 2 << 1;
/// REGULAR_RW_ATOMIC_CACHED_ACD (VRAM) and ..._UNCACHED_ACD (system
/// memory), as gh100_vmm_valid picks for a non-privileged read-write map.
const PTE_PCF_RW_CACHED: u64 = 0x10 << 3;
const PTE_PCF_RW_UNCACHED: u64 = 0x11 << 3;

/// A directory entry pointing at a table in VRAM (gh100_vmm_pde).
pub fn pde(table: u64) -> u64 {
    table | PDE_APER_VIDEO | PDE_PCF_VALID_CACHED_ATS_NOT_ALLOWED
}

/// A page table entry (gh100_vmm_valid + gh100_vmm_pgt_pte).
pub fn pte(phys: u64, aperture: Aperture) -> u64 {
    match aperture {
        Aperture::Vram => phys | PTE_VALID | PTE_APER_VIDEO | PTE_PCF_RW_CACHED,
        Aperture::System => phys | PTE_VALID | PTE_APER_SYS_COHERENT | PTE_PCF_RW_UNCACHED,
    }
}

/// The index of `va` at each level, root first: PD4, PD3, PD2, PD1, PD0, PT.
pub fn indices(va: u64) -> [u64; 6] {
    [
        (va >> 56) & 0x1,
        (va >> 47) & 0x1FF,
        (va >> 38) & 0x1FF,
        (va >> 29) & 0x1FF,
        (va >> 21) & 0xFF,
        (va >> 12) & 0x1FF,
    ]
}

/// The tables built so far, and how to grow them.
pub struct Vmm {
    pub root: u64,
    /// (level, the VA bits above it) -> the table's VRAM address.
    tables: BTreeMap<(u8, u64), u64>,
}

/// What a map call produced: the new tables (zero them first), then the
/// 64-bit writes (VRAM address, value) to make, in order.
pub type Mapping = (Vec<NewTable>, Vec<(u64, u64)>);

/// One table that was just created: zero it before applying writes.
#[derive(Debug, PartialEq)]
pub struct NewTable(pub u64);

#[derive(Debug, PartialEq)]
pub enum MapError {
    /// Not 4 KiB aligned, or beyond 57 bits.
    BadAddress,
    /// The allocator ran out.
    NoTable,
}

impl Vmm {
    /// A new address space whose root (PD4) is `root`: zero that page.
    pub fn new(root: u64) -> Vmm {
        let mut tables = BTreeMap::new();
        tables.insert((0, 0), root);
        Vmm { root, tables }
    }

    /// Maps `pages` 4 KiB pages from `va` to `phys`. `alloc` gives a fresh
    /// 4 KiB VRAM page for each new table. Returns the new tables (to zero
    /// first) and the 64-bit writes (VRAM address, value), in order.
    pub fn map(
        &mut self,
        va: u64,
        phys: u64,
        pages: u64,
        aperture: Aperture,
        alloc: &mut dyn FnMut() -> Option<u64>,
    ) -> Result<Mapping, MapError> {
        if !va.is_multiple_of(PAGE)
            || !phys.is_multiple_of(PAGE)
            || va.checked_add(pages * PAGE).is_none_or(|e| e > 1 << 57)
        {
            return Err(MapError::BadAddress);
        }
        let mut new = Vec::new();
        let mut writes = Vec::new();
        for p in 0..pages {
            let v = va + p * PAGE;
            let idx = indices(v);
            // Walk PD4..PD0, creating tables; PD0 holds dual entries.
            let mut table = self.root;
            for level in 1..6u8 {
                // The VA bits that select this level's table.
                let shift = [57, 56, 47, 38, 29, 21][level as usize];
                let key = (level, v >> shift);
                let parent = table;
                let parent_index = idx[level as usize - 1];
                table = match self.tables.get(&key) {
                    Some(&t) => t,
                    None => {
                        let t = alloc().ok_or(MapError::NoTable)?;
                        self.tables.insert(key, t);
                        new.push(NewTable(t));
                        if level == 5 {
                            // PD0's dual entry: big half invalid, small half
                            // pointing at the page table (gh100_vmm_pd0_pde).
                            writes.push((parent + parent_index * 16, 0));
                            writes.push((parent + parent_index * 16 + 8, pde(t)));
                        } else {
                            writes.push((parent + parent_index * 8, pde(t)));
                        }
                        t
                    }
                };
            }
            writes.push((table + idx[5] * 8, pte(phys + p * PAGE, aperture)));
        }
        Ok((new, writes))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    /// Applies writes to a pretend VRAM and walks it like the GPU would.
    fn walk(mem: &BTreeMap<u64, u64>, root: u64, va: u64) -> Option<u64> {
        let idx = indices(va);
        let mut table = root;
        for (level, &i) in idx.iter().enumerate().take(5) {
            let e = if level == 4 {
                *mem.get(&(table + i * 16 + 8))?
            } else {
                *mem.get(&(table + i * 8))?
            };
            if (e >> 1) & 3 != 1 {
                return None; // not a VRAM table
            }
            table = e & 0x000F_FFFF_FFFF_F000;
        }
        let p = *mem.get(&(table + idx[5] * 8))?;
        (p & 1 == 1).then_some(p)
    }

    #[test]
    fn entries_match_nouveau() {
        assert_eq!(pde(0x1234_5000), 0x1234_5000 | 0x2 | 0x10);
        assert_eq!(pte(0x2000_0000, Aperture::Vram), 0x2000_0000 | 0x1 | 0x80);
        assert_eq!(
            pte(0x8_0000_0000, Aperture::System),
            0x8_0000_0000 | 0x1 | 0x4 | 0x88
        );
        assert_eq!(indices(0x1_0000_0000), [0, 0, 0, 8, 0, 0]);
        assert_eq!(
            indices((1 << 56) | (3 << 47) | (5 << 38) | (7 << 29) | (9 << 21) | (11 << 12)),
            [1, 3, 5, 7, 9, 11]
        );
    }

    #[test]
    fn maps_and_walks() {
        let mut next = 0x100_0000u64;
        let mut alloc = || {
            next += PAGE;
            Some(next)
        };
        let mut vmm = Vmm::new(0x100_0000);
        let mut mem = BTreeMap::new();
        // 3 pages straddling a page-table boundary (PT index 511 -> 0).
        let va = 0x1_0000_0000 + 511 * PAGE;
        let (new, writes) = vmm
            .map(va, 0x4000_0000, 3, Aperture::Vram, &mut alloc)
            .unwrap();
        // PD3, PD2, PD1, PD0, PT, and a second PT for the third page.
        assert_eq!(new.len(), 6);
        for (a, v) in &writes {
            mem.insert(*a, *v);
        }
        for p in 0..3 {
            let e = walk(&mem, vmm.root, va + p * PAGE).unwrap();
            assert_eq!(e & !0xFFF, 0x4000_0000 + p * PAGE);
            assert_eq!(e & 0xFFF, 0x81);
        }
        assert_eq!(walk(&mem, vmm.root, va + 3 * PAGE), None);
        // A second map in the same 2 MiB only adds PTEs.
        let (new2, writes2) = vmm
            .map(0x1_0000_0000, 0x9000, 1, Aperture::System, &mut alloc)
            .unwrap();
        assert!(new2.is_empty());
        assert_eq!(writes2.len(), 1);
        mem.insert(writes2[0].0, writes2[0].1);
        assert_eq!(
            walk(&mem, vmm.root, 0x1_0000_0000).unwrap(),
            pte(0x9000, Aperture::System)
        );
        // PD0's big half stays invalid.
        let pd0 = new.iter().map(|t| t.0).nth(3).unwrap();
        assert_eq!(mem.get(&(pd0 + indices(va)[4] * 16)), Some(&0));
        assert_eq!(
            vmm.map(0x1001, 0, 1, Aperture::Vram, &mut alloc),
            Err(MapError::BadAddress)
        );
        let mut none = || None;
        assert_eq!(
            vmm.map(1 << 40, 0, 1, Aperture::Vram, &mut none),
            Err(MapError::NoTable)
        );
        let _ = vec![0u8];
    }
}
