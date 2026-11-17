//! Stage 5: a GPFIFO channel and the copy engine on GB20x under GSP-RM
//! 570.144, as nouveau sets them up (nvkm/subdev/gsp/rm/r535/vmm.c,
//! r535/fifo.c, r570/fifo.c, r535/ce.c, engine/fifo/gb202.c; MIT), with
//! layouts from NVIDIA's open-gpu-kernel-modules 570.144 headers (checked
//! with gcc). Pure: parameter blocks, the engine choice, the doorbell
//! token, ring entries and the push buffer.

use alloc::vec;
use alloc::vec::Vec;

fn wr32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}
fn wr64(b: &mut [u8], at: usize, v: u64) {
    b[at..at + 8].copy_from_slice(&v.to_le_bytes());
}
fn rd32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}

// Classes.
pub const FERMI_VASPACE_A: u32 = 0x90F1;
pub const BLACKWELL_CHANNEL_GPFIFO_B: u32 = 0xCA6F;
pub const BLACKWELL_DMA_COPY_B: u32 = 0xCAB5;

// Controls.
pub const CTRL_DMA_SET_PAGE_DIRECTORY: u32 = 0x0080_1813; // on the device
/// NV0080_CTRL_CMD_DMA_INVALIDATE_TLB: {hVASpace, flags (bit 0: ALL)}.
pub const CTRL_DMA_INVALIDATE_TLB: u32 = 0x0080_180C; // on the device
pub const CTRL_FIFO_GET_DEVICE_INFO_TABLE: u32 = 0x2080_1112; // on a subdevice
pub const CTRL_CE_GET_FAULT_METHOD_BUFFER_SIZE: u32 = 0x2080_2A08; // on a subdevice
pub const CTRL_CHANNEL_BIND: u32 = 0xA06F_0104; // on the channel
pub const CTRL_CHANNEL_GPFIFO_SCHEDULE: u32 = 0xA06F_0103; // on the channel

// BAR0 registers.
/// NV_CE_GRCE_MASK: copy engines that serve graphics (bits 9:0).
pub const GRCE_MASK: u64 = 0x0010_40D8;
/// The doorbell: the virtual-function window 0xb80000 + 0x30090.
pub const DOORBELL: u64 = 0x00BB_0090;
/// TLB invalidation (tu102_vmm_flush): PDB, upper PDB, trigger.
pub const MMU_INVALIDATE_PDB: u64 = 0x00B8_30A0;
pub const MMU_INVALIDATE_UPPER_PDB: u64 = 0x00B8_30A4;
pub const MMU_INVALIDATE: u64 = 0x00B8_30B0;
/// TRIGGER | ALL_VA.
pub const MMU_INVALIDATE_ALL_VA: u32 = 0x8000_0001;

/// USERD (Volta+): GP_GET at 0x88, GP_PUT at 0x8c; 512 bytes.
pub const USERD_SIZE: u64 = 0x200;
pub const USERD_GP_GET: u64 = 0x88;
pub const USERD_GP_PUT: u64 = 0x8C;
pub const INST_SIZE: u64 = 0x1000;

/// NV_VASPACE_ALLOCATION_PARAMETERS (48 bytes): index GPU_NEW (0), flags
/// IS_EXTERNALLY_OWNED (bit 3), the rest RM's defaults.
pub fn vaspace_params() -> [u8; 48] {
    let mut b = [0u8; 48];
    wr32(&mut b, 4, 0x8);
    b
}

/// NV0080_CTRL_DMA_SET_PAGE_DIRECTORY_PARAMS (32 bytes): the root (PD4,
/// 2 entries) in VRAM, flags 0 (aperture VIDMEM), the VA space handle.
pub fn set_page_directory_params(root: u64, h_vaspace: u32) -> [u8; 32] {
    let mut b = [0u8; 32];
    wr64(&mut b, 0, root);
    wr32(&mut b, 8, 2);
    wr32(&mut b, 16, h_vaspace);
    b
}

/// One engine from FIFO_GET_DEVICE_INFO_TABLE.
#[derive(Debug, PartialEq, Clone, Copy)]
pub struct Engine {
    pub rm_type: u32,
    pub runlist: u32,
}

pub const DEVICE_INFO_TABLE_SIZE: usize = 3212;

/// Parses the device info table: numEntries at 4, then 100-byte entries
/// from 12 whose engineData[2] is the RM engine type and engineData[3]
/// the runlist.
pub fn device_info(b: &[u8]) -> Vec<Engine> {
    if b.len() < DEVICE_INFO_TABLE_SIZE {
        return Vec::new();
    }
    let n = (rd32(b, 4) as usize).min(32);
    (0..n)
        .map(|i| {
            let e = 12 + 100 * i;
            Engine {
                rm_type: rd32(b, e + 8),
                runlist: rd32(b, e + 12),
            }
        })
        .collect()
}

pub const RM_ENGINE_TYPE_GR0: u32 = 1;

/// The copy engine index n for RM_ENGINE_TYPE_COPYn (0x09 + n, n < 20).
pub fn copy_index(rm_type: u32) -> Option<u32> {
    (0x09..0x09 + 20).contains(&rm_type).then(|| rm_type - 0x09)
}

/// NV2080_ENGINE_TYPE_COPYn: 0x09 + n up to 9, then 0x34 + (n - 10).
pub fn nv2080_copy(n: u32) -> u32 {
    if n <= 9 { 0x09 + n } else { 0x34 + (n - 10) }
}

/// The copy engine to use, as nouveau's DRM picks its CE channel: on the
/// lowest runlist that has a copy engine but no graphics, skipping copy
/// engines the GRCE mask gives to graphics; else any copy engine.
/// (NV2080 engine type, runlist, copy engine index).
pub fn pick_copy_engine(engines: &[Engine], grce_mask: u32) -> Option<(u32, u32, u32)> {
    let gr_runlists: Vec<u32> = engines
        .iter()
        .filter(|e| e.rm_type == RM_ENGINE_TYPE_GR0)
        .map(|e| e.runlist)
        .collect();
    let mut best: Option<(u32, u32, u32)> = None;
    for e in engines {
        let Some(n) = copy_index(e.rm_type) else {
            continue;
        };
        if gr_runlists.contains(&e.runlist) || (n < 10 && grce_mask & (1 << n) != 0) {
            continue;
        }
        if best.is_none_or(|b| e.runlist < b.1) {
            best = Some((nv2080_copy(n), e.runlist, n));
        }
    }
    best.or_else(|| {
        engines
            .iter()
            .find_map(|e| copy_index(e.rm_type).map(|n| (nv2080_copy(n), e.runlist, n)))
    })
}

/// NVOS04 flags for chid on a privileged or user channel (r570_chan_alloc):
/// USERD_INDEX_PAGE_FIXED, the chid split into page and index, runqueue 0.
pub fn channel_flags(chid: u32, privileged: bool) -> u32 {
    0x0020_0000 | ((privileged as u32) << 5) | ((chid & 7) << 8) | ((chid >> 3) << 12)
}

/// NV_KERNELCHANNEL_ALLOC_INTERNALFLAGS: privilege ADMIN/USER, no error
/// notifiers.
pub fn channel_internal_flags(privileged: bool) -> u32 {
    0x14 | privileged as u32
}

/// The memory a channel is built from.
#[derive(Debug, Clone, Copy)]
pub struct ChannelMemory {
    pub gpfifo_va: u64,
    pub gpfifo_entries: u32,
    pub instance: u64,
    pub userd: u64,
    pub method_buffer: u64,
    pub method_buffer_size: u64,
}

pub const CHANNEL_PARAMS_SIZE: usize = 368;

/// NV_CHANNEL_ALLOC_PARAMS (r570, 368 bytes; r570_chan_alloc). VRAM
/// descriptors: address space 2 (FBMEM), cache attribute 1; the method
/// buffer: 1 (SYSMEM), 0.
pub fn channel_params(
    chid: u32,
    privileged: bool,
    h_vaspace: u32,
    engine_type: u32,
    m: &ChannelMemory,
) -> [u8; CHANNEL_PARAMS_SIZE] {
    let mut b = [0u8; CHANNEL_PARAMS_SIZE];
    wr64(&mut b, 0x08, m.gpfifo_va);
    wr32(&mut b, 0x10, m.gpfifo_entries);
    wr32(&mut b, 0x14, channel_flags(chid, privileged));
    wr32(&mut b, 0x1C, h_vaspace);
    wr32(&mut b, 0x80, engine_type);
    let desc = |b: &mut [u8], at: usize, base: u64, size: u64, space: u32, cache: u32| {
        wr64(b, at, base);
        wr64(b, at + 8, size);
        wr32(b, at + 16, space);
        wr32(b, at + 20, cache);
    };
    desc(&mut b, 0x90, m.instance, INST_SIZE, 2, 1);
    desc(&mut b, 0xA8, m.userd, USERD_SIZE, 2, 1);
    desc(&mut b, 0xC0, m.instance, 0x200, 2, 1);
    desc(&mut b, 0xD8, m.method_buffer, m.method_buffer_size, 1, 0);
    wr32(&mut b, 0xF4, channel_internal_flags(privileged));
    b
}

/// NVC0B5_ALLOCATION_PARAMETERS: version 1, the NV2080 engine type.
pub fn copy_engine_params(engine_type: u32) -> [u8; 8] {
    let mut b = [0u8; 8];
    wr32(&mut b, 0, 1);
    wr32(&mut b, 4, engine_type);
    b
}

/// The doorbell value (gb202_chan_doorbell_handle): enable, runlist, chid.
pub fn doorbell_token(runlist: u32, chid: u32) -> u32 {
    (1 << 30) | ((runlist & 0x7F) << 16) | (chid & 0xFFF)
}

/// A GPFIFO entry for `dwords` of push buffer at `va` (below 2^40,
/// 4-byte aligned): (entry0, entry1).
pub fn gp_entry(va: u64, dwords: u32) -> (u32, u32) {
    (va as u32 & !3, ((va >> 32) as u32 & 0xFF) | (dwords << 10))
}

/// An incrementing-method header (SEC_OP 1).
pub fn inc(subchannel: u32, method: u32, count: u32) -> u32 {
    0x2000_0000 | (count << 16) | (subchannel << 13) | (method >> 2)
}

/// The copy engine's subchannel (nouveau's PUSH906F_SUBC_NVA0B5).
pub const CE_SUBCHANNEL: u32 = 4;

/// The push buffer for one linear copy of `bytes` from `src` to `dst`
/// (GPU virtual addresses), then a semaphore release of `payload` at
/// `sem`, as NVIDIA's UVM does it: SET_OBJECT, the copy (LAUNCH_DMA 0x186:
/// non-pipelined, flush, pitch to pitch, virtual), then a second launch
/// that only releases the semaphore (0x0C).
pub fn copy_push(src: u64, dst: u64, bytes: u32, sem: u64, payload: u32) -> Vec<u32> {
    let s = CE_SUBCHANNEL;
    vec![
        inc(s, 0x000, 1),
        BLACKWELL_DMA_COPY_B,
        inc(s, 0x400, 4),
        (src >> 32) as u32 & 0x1FF_FFFF,
        src as u32,
        (dst >> 32) as u32 & 0x1FF_FFFF,
        dst as u32,
        inc(s, 0x418, 2),
        bytes,
        1,
        inc(s, 0x300, 1),
        0x186,
        inc(s, 0x240, 3),
        (sem >> 32) as u32 & 0x1FF_FFFF,
        sem as u32,
        payload,
        inc(s, 0x300, 1),
        0x0C,
    ]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parameter_blocks() {
        assert_eq!(rd32(&vaspace_params(), 4), 8);
        let p = set_page_directory_params(0x1000_0000, 0x90F1_0000);
        assert_eq!(
            (
                u64::from_le_bytes(p[0..8].try_into().unwrap()),
                rd32(&p, 8),
                rd32(&p, 12),
                rd32(&p, 16)
            ),
            (0x1000_0000, 2, 0, 0x90F1_0000)
        );
        // The spec's worked values.
        assert_eq!(channel_flags(1, true), 0x0020_0120);
        assert_eq!(channel_flags(1, false), 0x0020_0100);
        assert_eq!(channel_flags(9, true), 0x0020_1120);
        assert_eq!(
            (channel_internal_flags(true), channel_internal_flags(false)),
            (0x15, 0x14)
        );
        let m = ChannelMemory {
            gpfifo_va: 0x2_0000_0000,
            gpfifo_entries: 1024,
            instance: 0x2000_0000,
            userd: 0x2000_1000,
            method_buffer: 0x8000_0000,
            method_buffer_size: 0x6000,
        };
        let c = channel_params(1, true, 0x90F1_0000, 0x09, &m);
        assert_eq!(
            u64::from_le_bytes(c[8..16].try_into().unwrap()),
            0x2_0000_0000
        );
        assert_eq!(
            (
                rd32(&c, 0x10),
                rd32(&c, 0x14),
                rd32(&c, 0x1C),
                rd32(&c, 0x80)
            ),
            (1024, 0x0020_0120, 0x90F1_0000, 9)
        );
        assert_eq!(
            (
                u64::from_le_bytes(c[0x90..0x98].try_into().unwrap()),
                rd32(&c, 0xA0),
                rd32(&c, 0xA4)
            ),
            (0x2000_0000, 2, 1)
        );
        assert_eq!(
            (
                u64::from_le_bytes(c[0xA8..0xB0].try_into().unwrap()),
                u64::from_le_bytes(c[0xB0..0xB8].try_into().unwrap())
            ),
            (0x2000_1000, 0x200)
        );
        assert_eq!(
            (
                u64::from_le_bytes(c[0xC8..0xD0].try_into().unwrap()),
                rd32(&c, 0xE8),
                rd32(&c, 0xEC)
            ),
            (0x200, 1, 0)
        );
        assert_eq!(
            (
                u64::from_le_bytes(c[0xE0..0xE8].try_into().unwrap()),
                rd32(&c, 0xF4)
            ),
            (0x6000, 0x15)
        );
        assert_eq!(copy_engine_params(0x0B), [1, 0, 0, 0, 0x0B, 0, 0, 0]);
    }

    #[test]
    fn engine_choice() {
        let mut t = vec![0u8; DEVICE_INFO_TABLE_SIZE];
        let mut add = |i: usize, rm_type: u32, runlist: u32| {
            wr32(&mut t, 12 + 100 * i + 8, rm_type);
            wr32(&mut t, 12 + 100 * i + 12, runlist);
        };
        add(0, RM_ENGINE_TYPE_GR0, 0);
        add(1, 0x09, 0); // COPY0, on the graphics runlist
        add(2, 0x0A, 3); // COPY1, a GRCE by mask
        add(3, 0x0B, 2); // COPY2
        add(4, 0x0C, 1); // COPY3: the lowest free runlist
        wr32(&mut t, 4, 5);
        let e = device_info(&t);
        assert_eq!(e.len(), 5);
        assert_eq!(pick_copy_engine(&e, 0b10), Some((0x0C, 1, 3)));
        // Only graphics copy engines: fall back to the first.
        assert_eq!(pick_copy_engine(&e[..2], 0), Some((0x09, 0, 0)));
        assert_eq!(nv2080_copy(12), 0x36);
        assert_eq!(copy_index(0x1C), Some(19));
        assert_eq!(copy_index(0x1D), None);
    }

    #[test]
    fn submission() {
        assert_eq!(doorbell_token(3, 1), 0x4003_0001);
        assert_eq!(
            gp_entry(0x2_0000_4000, 18),
            (0x0000_4000, 0x02 | (18 << 10))
        );
        let p = copy_push(0x3_0000_0000, 0x3_0010_0000, 65536, 0x2_0000_6000, 0xC0FFEE);
        // The spec's encodings.
        assert_eq!(&p[..3], &[0x2001_8000, 0xCAB5, 0x2004_8100]);
        assert_eq!(
            (p[7], p[10], p[12], p[16]),
            (0x2002_8106, 0x2001_80C0, 0x2003_8090, 0x2001_80C0)
        );
        assert_eq!(
            (p[3], p[4], p[5], p[6], p[8], p[9]),
            (3, 0, 3, 0x0010_0000, 65536, 1)
        );
        assert_eq!(
            (p[11], p[13], p[14], p[15], p[17]),
            (0x186, 2, 0x6000, 0xC0FFEE, 0x0C)
        );
        assert_eq!(p.len(), 18);
    }
}
