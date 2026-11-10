//! The structures the GSP boot hands to NVIDIA's firmware on Blackwell
//! (GB20x, driver 570.144), as byte buffers. Layouts and values follow
//! Linux's nouveau (MIT): nvkm/subdev/gsp/{gh100.c, rm/r535/gsp.c},
//! rm/r570/nvrm/gsp.h, nvkm/subdev/fsp/gh100.c and rm/r570/rm.c
//! (r570_wpr_libos3_gb20x). Pure: the gpu tool fills in the physical
//! addresses and writes the bytes into DMA memory.

pub const PAGE: usize = 4096;

fn put16(b: &mut [u8], at: usize, v: u16) {
    b[at..at + 2].copy_from_slice(&v.to_le_bytes());
}
fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}
fn put64(b: &mut [u8], at: usize, v: u64) {
    b[at..at + 8].copy_from_slice(&v.to_le_bytes());
}

/// GB20x WPR sizes (r570_wpr_libos3_gb20x).
pub const HEAP_SIZE_NON_WPR: u64 = 0x220000;
pub const RSVD_SIZE_PMU: u64 = (0x0800000 + 0x1000000 + 0x0001000 + 0x1FFFF) & !0x1FFFF;
pub const OS_CARVEOUT_SIZE: u64 = 22 << 20; // LIBOS3 bare metal
pub const BASE_RM_SIZE: u64 = 14 << 20; // GH100 and later
pub const HEAP_SIZE_MIN: u64 = (88 + 12 + 70) << 20;
pub const FRTS_SIZE: u64 = 0x100000;
pub const VGA_WORKSPACE_SIZE: u64 = 128 * 1024;

fn align(v: u64, a: u64) -> u64 {
    v.div_ceil(a) * a
}

/// GSP-RM's heap in the WPR (tu102_gsp_wpr_heap_size).
pub fn wpr_heap_size(fb_bytes: u64) -> u64 {
    let gb = fb_bytes.div_ceil(1 << 30);
    let h = OS_CARVEOUT_SIZE
        + BASE_RM_SIZE
        + align((96 << 10) * gb, 1 << 20)
        + align((48 << 10) * 2048, 1 << 20);
    h.max(HEAP_SIZE_MIN)
}

/// The VRAM the FSP keeps below the WPR (gh100_gsp_init's rsvd_size); the
/// FRTS region starts at this offset from the end of VRAM.
pub fn reserved_size() -> u64 {
    align(HEAP_SIZE_NON_WPR + RSVD_SIZE_PMU, 0x200000)
}

pub struct WprMeta {
    pub radix3_addr: u64,
    pub radix3_size: u64,
    pub bootloader_addr: u64,
    pub bootloader_size: u64,
    pub bootloader_code_offset: u64,
    pub bootloader_data_offset: u64,
    pub bootloader_manifest_offset: u64,
    pub signature_addr: u64,
    pub signature_size: u64,
    pub fb_bytes: u64,
}

pub const WPR_META_MAGIC: u64 = 0xdc3a_ae21_371a_60b3;
pub const WPR_META_SIZE: usize = 256;

impl WprMeta {
    /// GspFwWprMeta (r570) as gh100_gsp_wpr_meta_init fills it: FMC works
    /// out the VRAM layout itself from the sizes.
    pub fn bytes(&self) -> [u8; WPR_META_SIZE] {
        let mut b = [0u8; WPR_META_SIZE];
        put64(&mut b, 0, WPR_META_MAGIC);
        put64(&mut b, 8, 1); // revision
        put64(&mut b, 16, self.radix3_addr);
        put64(&mut b, 24, self.radix3_size);
        put64(&mut b, 32, self.bootloader_addr);
        put64(&mut b, 40, self.bootloader_size);
        put64(&mut b, 48, self.bootloader_code_offset);
        put64(&mut b, 56, self.bootloader_data_offset);
        put64(&mut b, 64, self.bootloader_manifest_offset);
        put64(&mut b, 72, self.signature_addr);
        put64(&mut b, 80, self.signature_size);
        // 88 gspFwRsvdStart, 96 nonWprHeapOffset
        put64(&mut b, 104, HEAP_SIZE_NON_WPR); // nonWprHeapSize
        // 112 gspFwWprStart, 120 gspFwHeapOffset
        put64(&mut b, 128, wpr_heap_size(self.fb_bytes)); // gspFwHeapSize
        // 136 gspFwOffset, 144 bootBinOffset, 152 frtsOffset
        put64(&mut b, 160, FRTS_SIZE); // frtsSize
        // 168 gspFwWprEnd, 176 fbSize, 184 vgaWorkspaceOffset
        put64(&mut b, 192, VGA_WORKSPACE_SIZE); // vgaWorkspaceSize
        // 200 bootCount, 208..240 partition/crashcat union,
        // 240 gspFwHeapVfPartitionCount, 241 flags, 242 padding[2]
        put32(&mut b, 244, RSVD_SIZE_PMU as u32); // pmuReservedSize
        // 248 verified
        b
    }
}

pub const DMA_TARGET_COHERENT_SYSTEM: u32 = 1;
pub const DMA_TARGET_NONCOHERENT_SYSTEM: u32 = 2;
pub const FMC_PARAMS_SIZE: usize = 80;

/// GSP_FMC_BOOT_PARAMS (80 bytes; offsets as gcc lays out r570's struct): GSP-RM's descriptor (the WPR meta) and
/// boot arguments (the libos argument page), both in system memory.
pub fn fmc_params(wpr_meta_addr: u64, libos_addr: u64) -> [u8; FMC_PARAMS_SIZE] {
    let mut b = [0u8; FMC_PARAMS_SIZE];
    // 0 initParams.regkeys = 0
    put32(&mut b, 8, DMA_TARGET_COHERENT_SYSTEM); // bootGspRmParams.target
    put32(&mut b, 12, WPR_META_SIZE as u32); // gspRmDescSize
    put64(&mut b, 16, wpr_meta_addr); // gspRmDescOffset
    // 24 wprCarveoutOffset, 32 wprCarveoutSize: 0
    b[36] = 1; // bIsGspRmBoot (offset 28 in the 32-byte GSP_ACR_BOOT_GSP_RM_PARAMS)
    put32(&mut b, 40, DMA_TARGET_NONCOHERENT_SYSTEM); // gspRmParams.target
    put64(&mut b, 48, libos_addr); // gspRmParams.bootArgsOffset
    // 56.. gspSpdmParams: 0
    b
}

/// GB20x chain of trust: version 2, hash 48, key 97, signature 96 bytes.
pub const COT_VERSION: u16 = 2;
pub const COT_PAYLOAD_SIZE: usize = 860;
pub const COT_MESSAGE_SIZE: usize = 8 + COT_PAYLOAD_SIZE;
pub const NVDM_TYPE_COT: u32 = 0x14;
pub const NVDM_TYPE_FSP_RESPONSE: u32 = 0x15;
const MCTP_SOM_EOM: u32 = (1 << 31) | (1 << 30);
const NVDM_VENDOR_PCI_NV: u32 = 0x7e | (0x10de << 8);

/// The MCTP/NVDM COT message the FSP boots GSP-FMC from
/// (gh100_fsp_boot_gsp_fmc).
pub fn cot_message(
    fmc_image_addr: u64,
    fmc_params_addr: u64,
    hash: &[u8],
    key: &[u8],
    sig: &[u8],
) -> [u8; COT_MESSAGE_SIZE] {
    let mut b = [0u8; COT_MESSAGE_SIZE];
    put32(&mut b, 0, MCTP_SOM_EOM);
    put32(&mut b, 4, NVDM_VENDOR_PCI_NV | (NVDM_TYPE_COT << 24));
    let p = 8;
    put16(&mut b, p, COT_VERSION);
    put16(&mut b, p + 2, COT_PAYLOAD_SIZE as u16);
    put64(&mut b, p + 4, fmc_image_addr); // gspFmcSysmemOffset
    // p+12 frtsSysmemOffset, p+20 frtsSysmemSize: 0
    put64(&mut b, p + 24, reserved_size()); // frtsVidmemOffset (from the end of VRAM)
    put32(&mut b, p + 32, FRTS_SIZE as u32); // frtsVidmemSize
    b[p + 36..p + 36 + hash.len().min(48)].copy_from_slice(&hash[..hash.len().min(48)]);
    b[p + 84..p + 84 + key.len().min(384)].copy_from_slice(&key[..key.len().min(384)]);
    b[p + 468..p + 468 + sig.len().min(384)].copy_from_slice(&sig[..sig.len().min(384)]);
    put64(&mut b, p + 852, fmc_params_addr); // gspBootArgsSysmemOffset
    b
}

/// The FSP's reply: Ok, or the reason it is not one.
#[derive(Debug, PartialEq, Eq)]
pub enum FspReply {
    Ok,
    BadMctp(u32),
    BadNvdm(u32),
    WrongCommand(u32),
    Error(u32),
    Short(usize),
}

pub fn fsp_reply(b: &[u8]) -> FspReply {
    if b.len() < 20 {
        return FspReply::Short(b.len());
    }
    let w = |i: usize| u32::from_le_bytes(b[i..i + 4].try_into().unwrap());
    let (mctp, nvdm, cmd, err) = (w(0), w(4), w(12), w(16));
    if mctp & MCTP_SOM_EOM != MCTP_SOM_EOM {
        return FspReply::BadMctp(mctp);
    }
    if nvdm & 0x00FF_FF7F != NVDM_VENDOR_PCI_NV || nvdm >> 24 != NVDM_TYPE_FSP_RESPONSE {
        return FspReply::BadNvdm(nvdm);
    }
    if cmd != NVDM_TYPE_COT {
        return FspReply::WrongCommand(cmd);
    }
    if err != 0 {
        return FspReply::Error(err);
    }
    FspReply::Ok
}

/// Radix3 page tables over `pages` (the GSP-RM image's physical pages):
/// level 0 points at level 1, level 1 at the level-2 pages, level 2 at the
/// image pages. Returns (level 1, level 2) contents; level 0 is one entry.
pub fn radix3(
    pages: &[u64],
    lvl2_pages: &[u64],
) -> Option<([u64; PAGE / 8], alloc::vec::Vec<u64>)> {
    let need = (pages.len() * 8).div_ceil(PAGE);
    if lvl2_pages.len() < need || need > PAGE / 8 {
        return None;
    }
    let mut l1 = [0u64; PAGE / 8];
    l1[..need].copy_from_slice(&lvl2_pages[..need]);
    let mut l2 = alloc::vec![0u64; need * PAGE / 8];
    l2[..pages.len()].copy_from_slice(pages);
    Some((l1, l2))
}

/// "LOGINIT" etc. as libos's 8-byte id (r535_gsp_libos_id8).
pub fn libos_id8(name: &str) -> u64 {
    name.bytes()
        .take(8)
        .fold(0u64, |id, c| (id << 8) | c as u64)
}

pub const LIBOS_ARG_SIZE: usize = 32;

/// One LibosMemoryRegionInitArgument (contiguous, in system memory).
pub fn libos_arg(name: &str, pa: u64, size: u64) -> [u8; LIBOS_ARG_SIZE] {
    let mut b = [0u8; LIBOS_ARG_SIZE];
    put64(&mut b, 0, libos_id8(name));
    put64(&mut b, 8, pa);
    put64(&mut b, 16, size);
    b[24] = 1; // LIBOS_MEMORY_REGION_CONTIGUOUS
    b[25] = 1; // LIBOS_MEMORY_REGION_LOC_SYSMEM
    b
}

/// The shared queue memory: a page of PTEs, then the command queue, then
/// the status queue (r535_gsp_shared_init).
pub const QUEUE_SIZE: usize = 0x40000;
pub const SHM_PTES: usize = (2 * QUEUE_SIZE / PAGE) + ((2 * QUEUE_SIZE / PAGE) * 8).div_ceil(PAGE);
pub const SHM_PTE_BYTES: usize = (SHM_PTES * 8).div_ceil(PAGE) * PAGE;
pub const SHM_SIZE: usize = SHM_PTE_BYTES + 2 * QUEUE_SIZE;

/// Fills the shared memory: PTEs for every page of it, and the command
/// queue's header (msgqTxHeader; the status queue's GSP-RM writes itself).
pub fn shared_init(shm: &mut [u8], base: u64) {
    for i in 0..SHM_PTES {
        put64(shm, i * 8, base + (i * PAGE) as u64);
    }
    let q = SHM_PTE_BYTES;
    put32(shm, q, 0); // version
    put32(shm, q + 4, QUEUE_SIZE as u32); // size
    put32(shm, q + 8, PAGE as u32); // msgSize
    put32(shm, q + 12, ((QUEUE_SIZE - PAGE) / PAGE) as u32); // msgCount
    put32(shm, q + 16, 0); // writePtr
    put32(shm, q + 20, 1); // flags
    put32(shm, q + 24, 32); // rxHdrOff: the rx header follows the 32-byte tx header
    put32(shm, q + 28, PAGE as u32); // entryOff
}

/// GSP_ARGUMENTS_CACHED (r570): the queues, a cold boot, bDmemStack.
pub fn rm_args(shm_addr: u64) -> [u8; 72] {
    let mut b = [0u8; 72];
    put64(&mut b, 0, shm_addr);
    put32(&mut b, 8, SHM_PTES as u32);
    put64(&mut b, 16, SHM_PTE_BYTES as u64); // cmdQueueOffset
    put64(&mut b, 24, (SHM_PTE_BYTES + QUEUE_SIZE) as u64); // statQueueOffset
    // 32 srInitArguments (cold boot: 0), 44 gpuInstance 0
    b[48] = 1; // bDmemStack
    b
}

/// Fills a log buffer: the "put" pointer 0, then the PTE of each page.
pub fn log_init(buf: &mut [u8], base: u64) {
    for i in 0..buf.len() / PAGE {
        put64(buf, 8 + i * 8, base + (i * PAGE) as u64);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sizes_match_nouveau() {
        // 8 GiB of VRAM (the RTX 5050 Laptop): the GB20x minimum wins.
        assert_eq!(wpr_heap_size(8151 << 20), 170 << 20);
        assert_eq!(wpr_heap_size(96 << 30), 170 << 20); // still the minimum
        assert_eq!(wpr_heap_size(512 << 30), (22 + 14 + 48 + 96) << 20);
        assert_eq!(RSVD_SIZE_PMU, 0x1820000);
        assert_eq!(reserved_size(), 0x1C00000);
        assert_eq!(SHM_PTES, 129);
        assert_eq!(SHM_PTE_BYTES, 4096);
        assert_eq!(SHM_SIZE, 4096 + 0x80000);
    }

    #[test]
    fn wpr_meta_layout() {
        let m = WprMeta {
            radix3_addr: 0x1000,
            radix3_size: 0x3_c000_0000 >> 4,
            bootloader_addr: 0x2000,
            bootloader_size: 200704,
            bootloader_code_offset: 45568,
            bootloader_data_offset: 2560,
            bootloader_manifest_offset: 0,
            signature_addr: 0x3000,
            signature_size: 4096,
            fb_bytes: 8151 << 20,
        }
        .bytes();
        let q = |i: usize| u64::from_le_bytes(m[i..i + 8].try_into().unwrap());
        assert_eq!(q(0), WPR_META_MAGIC);
        assert_eq!((q(48), q(56), q(64)), (45568, 2560, 0));
        assert_eq!(q(104), 0x220000);
        assert_eq!(q(128), 170 << 20);
        assert_eq!(q(160), 0x100000);
        assert_eq!(q(192), 0x20000);
        assert_eq!(
            u32::from_le_bytes(m[244..248].try_into().unwrap()),
            0x1820000
        );
        assert_eq!(q(248), 0); // unverified
    }

    #[test]
    fn cot_and_reply() {
        let hash = [0x11u8; 48];
        let key = [0x22u8; 97];
        let sig = [0x33u8; 96];
        let m = cot_message(0x5000_0000, 0x6000_0000, &hash, &key, &sig);
        assert_eq!(m.len() % 4, 0);
        assert_eq!(&m[0..8], &[0, 0, 0, 0xC0, 0x7e, 0xde, 0x10, 0x14]);
        assert_eq!(u16::from_le_bytes([m[8], m[9]]), 2);
        assert_eq!(u16::from_le_bytes([m[10], m[11]]), 860);
        assert_eq!(
            u64::from_le_bytes(m[12..20].try_into().unwrap()),
            0x5000_0000
        );
        assert_eq!(u64::from_le_bytes(m[32..40].try_into().unwrap()), 0x1C00000);
        assert_eq!(u32::from_le_bytes(m[40..44].try_into().unwrap()), 0x100000);
        assert!(m[44..92].iter().all(|&b| b == 0x11));
        assert!(m[92..189].iter().all(|&b| b == 0x22) && m[189] == 0);
        assert!(m[476..572].iter().all(|&b| b == 0x33) && m[572] == 0);
        assert_eq!(
            u64::from_le_bytes(m[860..868].try_into().unwrap()),
            0x6000_0000
        );
        let mut r = [0u8; 20];
        r[0..4].copy_from_slice(&MCTP_SOM_EOM.to_le_bytes());
        r[4..8]
            .copy_from_slice(&(NVDM_VENDOR_PCI_NV | (NVDM_TYPE_FSP_RESPONSE << 24)).to_le_bytes());
        r[12..16].copy_from_slice(&NVDM_TYPE_COT.to_le_bytes());
        assert_eq!(fsp_reply(&r), FspReply::Ok);
        r[16] = 5;
        assert_eq!(fsp_reply(&r), FspReply::Error(5));
        assert_eq!(fsp_reply(&r[..10]), FspReply::Short(10));
    }

    #[test]
    fn params_and_tables() {
        let p = fmc_params(0xAAAA_0000, 0xBBBB_0000);
        assert_eq!(u32::from_le_bytes(p[8..12].try_into().unwrap()), 1);
        assert_eq!(u32::from_le_bytes(p[12..16].try_into().unwrap()), 256);
        assert_eq!(
            u64::from_le_bytes(p[16..24].try_into().unwrap()),
            0xAAAA_0000
        );
        // Offsets from gcc on nouveau's r570 definitions (offsetof):
        // bootGspRmParams 8 (gspRmDescOffset +8, bIsGspRmBoot +28, size 32),
        // gspRmParams 40 (bootArgsOffset +8), gspSpdmParams 56, size 80.
        // (0.18.1 put gspRmParams at 48: GSP-FMC answered 0x1c.)
        assert_eq!(FMC_PARAMS_SIZE, 80);
        assert_eq!(
            (p[36], u32::from_le_bytes(p[40..44].try_into().unwrap())),
            (1, 2)
        );
        assert_eq!(
            u64::from_le_bytes(p[48..56].try_into().unwrap()),
            0xBBBB_0000
        );
        assert!(p[56..].iter().all(|&b| b == 0));
        let pages: Vec<u64> = (0..15_000u64).map(|i| 0x1_0000_0000 + i * 4096).collect();
        let l2: Vec<u64> = (0..30u64).map(|i| 0x9000_0000 + i * 4096).collect();
        let (l1, t2) = radix3(&pages, &l2).unwrap();
        assert_eq!(&l1[..30], &l2[..]);
        assert_eq!(l1[30], 0);
        assert_eq!(t2.len(), 30 * 512);
        assert_eq!(&t2[..15_000], &pages[..]);
        assert!(radix3(&pages, &l2[..29]).is_none());
        assert_eq!(libos_id8("LOGINIT"), 0x4C_4F47_494E_4954);
        let a = libos_arg("RMARGS", 0x1234_5000, 0x1000);
        assert_eq!((a[24], a[25]), (1, 1));
        let mut shm = vec![0u8; SHM_SIZE];
        shared_init(&mut shm, 0x4000_0000);
        assert_eq!(
            u64::from_le_bytes(shm[128 * 8..129 * 8].try_into().unwrap()),
            0x4000_0000 + 128 * 4096
        );
        assert_eq!(
            u32::from_le_bytes(shm[4096 + 12..4096 + 16].try_into().unwrap()),
            63
        );
        let r = rm_args(0x4000_0000);
        assert_eq!(
            (u32::from_le_bytes(r[8..12].try_into().unwrap()), r[48]),
            (129, 1)
        );
        assert_eq!(
            u64::from_le_bytes(r[24..32].try_into().unwrap()),
            4096 + 0x40000
        );
    }
}
