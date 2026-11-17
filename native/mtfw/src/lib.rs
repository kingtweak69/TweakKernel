//! MediaTek MT7922 (MT7921 family, "connac2") Wi-Fi, the parts with no I/O:
//! chip address to BAR0 offset, the ROM patch and RAM firmware files, the
//! MCU command header, MCU events and the NIC capability reply. `net wifi`
//! drives the chip with these; the host tests run them on MediaTek's real
//! files (scripts/fetch-mediatek-firmware.sh).
//!
//! Layouts follow the mt76 driver (mt7921/, mt792x_*, mt76_connac*); the
//! register map and definitions derived from it are Copyright (C) 2020, 2023
//! MediaTek Inc. and (C) 2016 Felix Fietkau, under the 3-clause BSD licence
//! in LICENSE-mt76 (installed as /TweakOS/Share/Licenses/mt76.txt).

#![cfg_attr(not(test), no_std)]

extern crate alloc;

pub mod conn;
pub mod scan;
pub mod wlan;
pub mod wpa;

use alloc::string::String;
use alloc::vec::Vec;

// ------------------------------------------------------------ registers

/// Where a chip address is in BAR0.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Reg {
    /// At this BAR0 offset.
    Direct(u32),
    /// Through the L1 window: write `base` into the low 16 bits of
    /// [`REMAP_L1`], then access `REMAP_L1_WINDOW + off`.
    L1 { base: u16, off: u32 },
}

/// The L1 remap register (BAR0 offset) and the 64 KiB window it moves.
pub const REMAP_L1: u32 = 0xFE24C;
pub const REMAP_L1_WINDOW: u32 = 0x40000;

/// mt7921/pci.c fixed_map: (chip address, BAR0 offset, size). Searched in
/// this order, first match wins, and the size bound is inclusive (as mt76).
const FIXED_MAP: [(u32, u32, u32); 44] = [
    (0x820d0000, 0x30000, 0x10000),
    (0x820ed000, 0x24800, 0x00800),
    (0x820e4000, 0x21000, 0x00400),
    (0x820e7000, 0x21e00, 0x00200),
    (0x820eb000, 0x24200, 0x00400),
    (0x820e2000, 0x20800, 0x00400),
    (0x820e3000, 0x20c00, 0x00400),
    (0x820e5000, 0x21400, 0x00800),
    (0x00400000, 0x80000, 0x10000),
    (0x00410000, 0x90000, 0x10000),
    (0x40000000, 0x70000, 0x10000),
    (0x54000000, 0x02000, 0x01000),
    (0x55000000, 0x03000, 0x01000),
    (0x58000000, 0x06000, 0x01000),
    (0x59000000, 0x07000, 0x01000),
    (0x7c000000, 0xf0000, 0x10000),
    (0x7c020000, 0xd0000, 0x10000),
    (0x7c060000, 0xe0000, 0x10000),
    (0x80020000, 0xb0000, 0x10000),
    (0x81020000, 0xc0000, 0x10000),
    (0x820c0000, 0x08000, 0x04000),
    (0x820c8000, 0x0c000, 0x02000),
    (0x820cc000, 0x0e000, 0x01000),
    (0x820cd000, 0x0f000, 0x01000),
    (0x74030000, 0x10000, 0x10000),
    (0x820ce000, 0x21c00, 0x00200),
    (0x820cf000, 0x22000, 0x01000),
    (0x820e0000, 0x20000, 0x00400),
    (0x820e1000, 0x20400, 0x00200),
    (0x820e9000, 0x23400, 0x00200),
    (0x820ea000, 0x24000, 0x00200),
    (0x820ec000, 0x24600, 0x00200),
    (0x820f0000, 0xa0000, 0x00400),
    (0x820f1000, 0xa0600, 0x00200),
    (0x820f2000, 0xa0800, 0x00400),
    (0x820f3000, 0xa0c00, 0x00400),
    (0x820f4000, 0xa1000, 0x00400),
    (0x820f5000, 0xa1400, 0x00800),
    (0x820f7000, 0xa1e00, 0x00200),
    (0x820f9000, 0xa3400, 0x00200),
    (0x820fa000, 0xa4000, 0x00200),
    (0x820fb000, 0xa4200, 0x00400),
    (0x820fc000, 0xa4600, 0x00200),
    (0x820fd000, 0xa4800, 0x00800),
];

/// __mt7921_reg_addr: where chip address `addr` is, or None.
pub fn reg(addr: u32) -> Option<Reg> {
    if addr < 0x100000 {
        return Some(Reg::Direct(addr));
    }
    for &(phys, maps, size) in &FIXED_MAP {
        if addr < phys {
            continue;
        }
        let ofs = addr - phys;
        if ofs > size {
            continue;
        }
        return Some(Reg::Direct(maps + ofs));
    }
    if (0x18000000..0x18c00000).contains(&addr)
        || (0x70000000..0x78000000).contains(&addr)
        || (0x7c000000..0x7c400000).contains(&addr)
    {
        return Some(l1(addr));
    }
    None
}

/// The L1 window for `addr`, whatever the fixed map says (mt7921_l1_rr).
pub fn l1(addr: u32) -> Reg {
    Reg::L1 {
        base: (addr >> 16) as u16,
        off: REMAP_L1_WINDOW + (addr & 0xFFFF),
    }
}

/// Chip addresses `net wifi` uses.
pub mod addr {
    pub const CONN_ON_LPCTL: u32 = 0x7C060010;
    pub const CONN_ON_MISC: u32 = 0x7C0600F0;
    pub const HW_CHIPID: u32 = 0x70010200;
    pub const HW_REV: u32 = 0x70010204;
    pub const WFSYS_RST: u32 = 0x18000140;
    pub const TOP_LPCR_HOST_BAND0: u32 = 0x18060010;
    pub const SWDEF_MODE: u32 = 0x0041F23C;
    pub const WFDMA_DUMMY_CR: u32 = 0x54000120;
    pub const DMASHDL_SW_CONTROL: u32 = 0x7C026004;
}

/// WFDMA0 and PCIe MAC registers (BAR0 offsets, no remapping).
pub mod wfdma {
    pub const PCIE_MAC_INT_ENABLE: u32 = 0x10188;
    pub const PCIE_MAC_PM: u32 = 0x10194;
    pub const RST: u32 = 0xD4100;
    pub const MCU2HOST_SW_INT_ENA: u32 = 0xD41F4;
    pub const HOST_INT_ENA: u32 = 0xD4204;
    pub const GLO_CFG: u32 = 0xD4208;
    pub const RST_DTX_PTR: u32 = 0xD420C;
    pub const GLO_CFG_EXT0: u32 = 0xD42B0;
    pub const PRI_DLY_INT_CFG0: u32 = 0xD42F0;
    /// Ring registers: base, size, CPU index, DMA index (+0, +4, +8, +0xC).
    pub const fn tx_ring(n: u32) -> u32 {
        0xD4300 + n * 0x10
    }
    pub const RX0: u32 = 0xD4500;
    pub const RX2: u32 = 0xD4520;
    pub const RX4: u32 = 0xD4540;
    pub const fn tx_ext_ctrl(n: u32) -> u32 {
        0xD4600 + n * 4
    }
    pub const fn rx_ext_ctrl(n: u32) -> u32 {
        0xD4680 + n * 4
    }
    /// mt792x_dma_prefetch (the MT7921/MT7922 branch): (register, value).
    pub const PREFETCH: [(u32, u32); 14] = [
        (rx_ext_ctrl(0), 0x0000_0004),
        (rx_ext_ctrl(2), 0x0040_0004),
        (rx_ext_ctrl(3), 0x0080_0004),
        (rx_ext_ctrl(4), 0x00C0_0004),
        (rx_ext_ctrl(5), 0x0100_0004),
        (tx_ext_ctrl(0), 0x0140_0004),
        (tx_ext_ctrl(1), 0x0180_0004),
        (tx_ext_ctrl(2), 0x01C0_0004),
        (tx_ext_ctrl(3), 0x0200_0004),
        (tx_ext_ctrl(4), 0x0240_0004),
        (tx_ext_ctrl(5), 0x0280_0004),
        (tx_ext_ctrl(6), 0x02C0_0004),
        (tx_ext_ctrl(16), 0x0340_0004),
        (tx_ext_ctrl(17), 0x0380_0004),
    ];
    /// GLO_CFG bits set by mt792x_dma_enable before turning DMA on.
    pub const GLO_CFG_ENABLE_BITS: u32 = 0x5020_B870;
    pub const GLO_TX_DMA_EN: u32 = 1 << 0;
    pub const GLO_TX_DMA_BUSY: u32 = 1 << 1;
    pub const GLO_RX_DMA_EN: u32 = 1 << 2;
    pub const GLO_RX_DMA_BUSY: u32 = 1 << 3;
    /// Cleared by mt792x_dma_disable.
    pub const GLO_CFG_DISABLE_BITS: u32 = 0x1820_8005;
}

/// DMA descriptor control word (struct mt76_desc).
pub mod desc {
    pub const DMA_DONE: u32 = 1 << 31;
    pub const LAST_SEC0: u32 = 1 << 30;
    pub const fn len0(ctrl: u32) -> usize {
        ((ctrl >> 16) & 0x3FFF) as usize
    }
    /// A single-buffer TX descriptor's control word.
    pub const fn tx_ctrl(len: usize) -> u32 {
        ((len as u32 & 0x3FFF) << 16) | LAST_SEC0
    }
    /// An empty RX descriptor's control word for a `len`-byte buffer.
    pub const fn rx_ctrl(len: usize) -> u32 {
        (len as u32 & 0x3FFF) << 16
    }
    /// RX frames to drop (TO_HOST_A, DROP).
    pub const RX_DROP: u32 = (1 << 12) | (1 << 14);
}

// ------------------------------------------------------- firmware files

#[derive(Debug, PartialEq, Eq)]
pub enum FwError {
    TooShort,
    /// A count or offset in the file points outside it.
    Bad(&'static str),
}

fn be32(b: &[u8], o: usize) -> u32 {
    u32::from_be_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}
fn le32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}
fn le16(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}
fn text(b: &[u8]) -> String {
    b.iter()
        .take_while(|&&c| c != 0)
        .map(|&c| {
            if (0x20..0x7F).contains(&c) {
                c as char
            } else {
                '.'
            }
        })
        .collect()
}

/// One section of the ROM patch.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PatchSection {
    pub addr: u32,
    pub len: u32,
    /// Where its bytes start in the file.
    pub offset: usize,
    /// sec_key_idx: the encryption type and key.
    pub info: u32,
}

impl PatchSection {
    /// The download mode for init_download (mt76_connac2_get_data_mode).
    pub fn mode(&self) -> u32 {
        let mut mode = DL_NEED_RSP;
        if self.info != 0xFFFF_FFFF {
            match self.info >> 24 {
                1 => mode |= DL_ENCRYPT | ((self.info & 0xFF) << 1 & 0x6) | DL_RESET_SEC_IV,
                2 => mode |= DL_ENCRYPT | DL_ENCRY_MODE_SEL | DL_RESET_SEC_IV,
                _ => {}
            }
        }
        mode
    }
    /// The command that starts its download: PATCH_START_REQ for the
    /// patch area, TARGET_ADDRESS_LEN_REQ otherwise.
    pub fn start_cmd(&self) -> u8 {
        if self.addr == 0x900000 || self.addr == 0x200000 {
            cmd::PATCH_START_REQ
        } else {
            cmd::TARGET_ADDRESS_LEN_REQ
        }
    }
}

pub const DL_NEED_RSP: u32 = 1 << 31;
pub const DL_ENCRYPT: u32 = 1 << 0;
pub const DL_RESET_SEC_IV: u32 = 1 << 3;
pub const DL_ENCRY_MODE_SEL: u32 = 1 << 6;

/// The ROM patch file (WIFI_MT7922_patch_mcu_1_1_hdr.bin): big-endian.
#[derive(Debug)]
pub struct Patch {
    pub build_date: String,
    pub platform: String,
    pub sections: Vec<PatchSection>,
}

impl Patch {
    pub fn parse(f: &[u8]) -> Result<Patch, FwError> {
        if f.len() < 96 {
            return Err(FwError::TooShort);
        }
        let n = be32(f, 0x2C) as usize;
        if n > (f.len() - 96) / 64 {
            return Err(FwError::Bad("patch section count"));
        }
        let mut sections = Vec::new();
        for i in 0..n {
            let s = 96 + i * 64;
            if be32(f, s) & 0xFFFF != 2 {
                return Err(FwError::Bad("patch section type"));
            }
            let offs = be32(f, s + 4) as usize;
            let len = be32(f, s + 0x10);
            if offs > f.len() || len as usize > f.len() - offs {
                return Err(FwError::Bad("patch section outside the file"));
            }
            sections.push(PatchSection {
                addr: be32(f, s + 0xC),
                len,
                offset: offs,
                info: be32(f, s + 0x14),
            });
        }
        Ok(Patch {
            build_date: text(&f[..16]).trim_end_matches('.').into(),
            platform: text(&f[16..20]),
            sections,
        })
    }
}

/// One region of the RAM firmware.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Region {
    pub addr: u32,
    pub len: u32,
    pub feature_set: u8,
    /// Where its bytes start in the file.
    pub offset: usize,
}

pub const FS_ENCRYPT: u8 = 1 << 0;
pub const FS_ENCRY_MODE: u8 = 1 << 4;
pub const FS_OVERRIDE_ADDR: u8 = 1 << 5;
pub const FS_NON_DL: u8 = 1 << 6;

impl Region {
    pub fn download(&self) -> bool {
        self.feature_set & FS_NON_DL == 0
    }
    /// mt76_connac_mcu_gen_dl_mode (WM firmware, connac2).
    pub fn mode(&self) -> u32 {
        let fs = self.feature_set as u32;
        let mut mode = if fs & 1 != 0 {
            DL_ENCRYPT | DL_RESET_SEC_IV
        } else {
            0
        };
        if fs & FS_ENCRY_MODE as u32 != 0 {
            mode |= DL_ENCRY_MODE_SEL;
        }
        mode | (((fs >> 1) & 3) << 1) | DL_NEED_RSP
    }
}

/// The RAM firmware (WIFI_RAM_CODE_MT7922_1.bin): little-endian trailer.
#[derive(Debug)]
pub struct Ram {
    pub fw_ver: String,
    pub build_date: String,
    pub regions: Vec<Region>,
    /// The release information's build string (tag 1), if there is one.
    pub build: Option<String>,
}

impl Ram {
    pub fn parse(f: &[u8]) -> Result<Ram, FwError> {
        if f.len() < 36 {
            return Err(FwError::TooShort);
        }
        let t = f.len() - 36;
        let n = f[t + 2] as usize;
        if n > (f.len() - 36) / 40 {
            return Err(FwError::Bad("RAM region count"));
        }
        let table = t - 40 * n;
        let mut regions = Vec::new();
        let mut offset = 0usize;
        for i in 0..n {
            let r = table + i * 40;
            let len = le32(f, r + 0x14);
            if len as usize > table - offset.min(table) || offset > table {
                return Err(FwError::Bad("RAM region outside the file"));
            }
            regions.push(Region {
                addr: le32(f, r + 0x10),
                len,
                feature_set: f[r + 0x18],
                offset,
            });
            offset += len as usize;
        }
        Ok(Ram {
            fw_ver: text(&f[t + 7..t + 17]),
            build_date: text(&f[t + 17..t + 32]),
            regions,
            build: release_build(f, offset, table),
        })
    }

    /// FW_START_REQ's payload: {option, address}.
    pub fn start_payload(&self) -> [u8; 8] {
        let ov = self
            .regions
            .iter()
            .filter(|r| r.download() && r.feature_set & FS_OVERRIDE_ADDR != 0)
            .map(|r| r.addr)
            .next_back();
        let mut p = [0u8; 8];
        if let Some(a) = ov {
            p[..4].copy_from_slice(&1u32.to_le_bytes());
            p[4..].copy_from_slice(&a.to_le_bytes());
        }
        p
    }
}

/// The release information after the regions' data: 16 bytes of padding,
/// a {le16 len, pad, tag} header, then entries in the same form.
fn release_build(f: &[u8], data_end: usize, table: usize) -> Option<String> {
    let mut o = data_end + 16 + 4;
    let end = (data_end + 16 + 4 + le16(f, data_end + 16) as usize).min(table);
    while o + 4 <= end {
        let len = le16(f, o) as usize;
        let pad = f[o + 2] as usize;
        let tag = f[o + 3];
        let body = o + 4;
        if body + len > end {
            return None;
        }
        if tag == 1 {
            return Some(text(&f[body..body + len]));
        }
        o = body + len + pad;
    }
    None
}

// ---------------------------------------------------------- MCU commands

/// Legacy command ids, and the CE ones.
pub mod cmd {
    pub const TARGET_ADDRESS_LEN_REQ: u8 = 0x01;
    pub const FW_START_REQ: u8 = 0x02;
    pub const NIC_POWER_CTRL: u8 = 0x04;
    pub const PATCH_START_REQ: u8 = 0x05;
    pub const PATCH_FINISH_REQ: u8 = 0x07;
    pub const PATCH_SEM_CONTROL: u8 = 0x10;
    pub const FW_SCATTER: u8 = 0xEE;
    /// CE commands.
    pub const GET_NIC_CAPAB: u8 = 0x8A;
    pub const START_HW_SCAN: u8 = 0x03;
    pub const SET_RX_FILTER: u8 = 0x0A;
    pub const SET_CHAN_DOMAIN: u8 = 0x0F;
    pub const CANCEL_HW_SCAN: u8 = 0x1B;
    pub const SET_RATE_TX_POWER: u8 = 0x5D;
    pub const REG_READ: u8 = 0xC0;
    pub const FWLOG_2_HOST: u8 = 0xC5;
    pub const CHIP_CONFIG: u8 = 0xCA;
    /// EXT commands (cid 0xED, this extended id).
    pub const EXT_EFUSE_BUFFER_MODE: u8 = 0x21;
    pub const EXT_PROTECT_CTRL: u8 = 0x3E;
    pub const EXT_MAC_INIT_CTRL: u8 = 0x46;
    pub const EXT_SET_RX_PATH: u8 = 0x4E;
    /// UNI commands.
    pub const UNI_DEV_INFO_UPDATE: u16 = 0x01;
    pub const UNI_BSS_INFO_UPDATE: u16 = 0x02;
}

/// PATCH_SEM_CONTROL replies.
pub mod sem {
    pub const GET: u32 = 1;
    pub const RELEASE: u32 = 0;
    pub const NOT_DL_SEM_FAIL: u8 = 0;
    pub const IS_DL: u8 = 1;
    pub const NOT_DL_SEM_SUCCESS: u8 = 2;
    pub const REL_SEM_SUCCESS: u8 = 3;
}

/// The MCU sequence number: 1..15, never 0 (mt76_connac2_mcu_fill_message).
#[derive(Default)]
pub struct Seq(u8);

impl Seq {
    pub fn take(&mut self) -> u8 {
        self.0 = self.0.wrapping_add(1);
        let mut s = self.0 & 0xF;
        if s == 0 {
            self.0 = self.0.wrapping_add(1);
            s = self.0 & 0xF;
        }
        s
    }
}

/// Kind of a command: plain (legacy), CE (set, or query), or EXT (cid
/// 0xED with this extended id).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Legacy,
    CeSet,
    CeQuery,
    Ext(u8),
}

pub const TXD_LEN: usize = 64;

/// A command with its 64-byte TXD (struct mt76_connac2_mcu_txd).
pub fn command(cid: u8, kind: Kind, seq: u8, payload: &[u8]) -> Vec<u8> {
    let total = TXD_LEN + payload.len();
    let mut m = alloc::vec![0u8; total];
    let txd0 = (total as u32 & 0xFFFF) | (2 << 23) | (0x20 << 25);
    m[0..4].copy_from_slice(&txd0.to_le_bytes());
    m[4..8].copy_from_slice(&0x8001_0000u32.to_le_bytes());
    m[0x20..0x22].copy_from_slice(&((total - 32) as u16).to_le_bytes());
    m[0x22..0x24].copy_from_slice(&0x8000u16.to_le_bytes());
    m[0x24] = if let Kind::Ext(_) = kind { 0xED } else { cid };
    m[0x25] = 0xA0;
    m[0x26] = match kind {
        Kind::Legacy => 3,
        Kind::CeSet | Kind::Ext(_) => 1,
        Kind::CeQuery => 0,
    };
    m[0x27] = seq;
    if let Kind::Ext(ext) = kind {
        m[0x29] = ext;
        m[0x2B] = 1;
    }
    m[TXD_LEN..].copy_from_slice(payload);
    m
}

pub const UNI_TXD_LEN: usize = 48;

/// A UNI command with its 48-byte TXD (struct mt76_connac2_mcu_uni_txd).
pub fn uni_command(cid: u16, seq: u8, payload: &[u8]) -> Vec<u8> {
    let total = UNI_TXD_LEN + payload.len();
    let mut m = alloc::vec![0u8; total];
    let txd0 = (total as u32 & 0xFFFF) | (2 << 23) | (0x20 << 25);
    m[0..4].copy_from_slice(&txd0.to_le_bytes());
    m[4..8].copy_from_slice(&0x8001_0000u32.to_le_bytes());
    m[0x20..0x22].copy_from_slice(&((total - 32) as u16).to_le_bytes());
    m[0x22..0x24].copy_from_slice(&cid.to_le_bytes());
    m[0x25] = 0xA0;
    m[0x27] = seq;
    m[0x2B] = 0x07; // ACK | UNI | SET
    m[UNI_TXD_LEN..].copy_from_slice(payload);
    m
}

/// init_download's payload: {addr, len, mode}.
pub fn download_payload(addr: u32, len: u32, mode: u32) -> [u8; 12] {
    let mut p = [0u8; 12];
    p[..4].copy_from_slice(&addr.to_le_bytes());
    p[4..8].copy_from_slice(&len.to_le_bytes());
    p[8..].copy_from_slice(&mode.to_le_bytes());
    p
}

// ------------------------------------------------------------ MCU events

pub const RXD_LEN: usize = 36;
pub const PKT_TYPE_RX_EVENT: u8 = 7;

/// An event from the MCU (struct mt76_connac2_mcu_rxd).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Event {
    pub pkt_type: u8,
    pub pkt_flag: u8,
    pub eid: u8,
    pub seq: u8,
    pub option: u8,
    pub ext_eid: u8,
}

impl Event {
    /// The header of a received buffer, if it is long enough for one.
    pub fn parse(b: &[u8]) -> Option<Event> {
        if b.len() < 33 {
            return None;
        }
        let rxd0 = le32(b, 0);
        Some(Event {
            pkt_type: (rxd0 >> 27) as u8,
            pkt_flag: ((rxd0 >> 16) & 0xF) as u8,
            eid: b[0x1C],
            seq: b[0x1D],
            option: b[0x1E],
            ext_eid: b[0x20],
        })
    }
    /// An MCU event (not a received frame or TX status).
    pub fn is_mcu_event(&self) -> bool {
        self.pkt_type == PKT_TYPE_RX_EVENT && self.pkt_flag != 1
    }
    /// Sent by the MCU on its own, not a reply (mt7921_mcu_rx_event).
    pub fn unsolicited(&self) -> bool {
        self.eid != 0x06
            && (self.option & 0x04 != 0
                || self.seq == 0
                || matches!(
                    self.eid,
                    0x13 | 0x23 | 0x96 | 0x0D | 0x0F | 0x27 | 0xF0 | 0x07
                ))
    }
}

/// What GET_NIC_CAPAB returned.
#[derive(Debug, Default)]
pub struct NicCap {
    pub mac: Option<[u8; 6]>,
    /// (type, data) for every element, MAC included.
    pub elements: Vec<(u32, Vec<u8>)>,
}

pub const NIC_CAP_MAC_ADDR: u32 = 7;

/// Parses the reply's payload (after the 36-byte header).
pub fn nic_cap(p: &[u8]) -> NicCap {
    let mut cap = NicCap::default();
    if p.len() < 4 {
        return cap;
    }
    let n = le16(p, 0) as usize;
    let mut o = 4;
    for _ in 0..n {
        if p.len() - o < 8 {
            break;
        }
        let t = le32(p, o);
        let len = le32(p, o + 4) as usize;
        o += 8;
        if len > p.len() - o {
            break;
        }
        let d = &p[o..o + len];
        if t == NIC_CAP_MAC_ADDR && len >= 6 {
            let mut m = [0u8; 6];
            m.copy_from_slice(&d[..6]);
            cap.mac = Some(m);
        }
        cap.elements.push((t, d.to_vec()));
        o += len;
    }
    cap
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn registers() {
        assert_eq!(reg(addr::CONN_ON_LPCTL), Some(Reg::Direct(0xE0010)));
        assert_eq!(reg(addr::CONN_ON_MISC), Some(Reg::Direct(0xE00F0)));
        assert_eq!(reg(addr::SWDEF_MODE), Some(Reg::Direct(0x9F23C)));
        assert_eq!(reg(addr::WFDMA_DUMMY_CR), Some(Reg::Direct(0x2120)));
        assert_eq!(reg(addr::DMASHDL_SW_CONTROL), Some(Reg::Direct(0xD6004)));
        assert_eq!(
            reg(addr::HW_CHIPID),
            Some(Reg::L1 {
                base: 0x7001,
                off: 0x40200
            })
        );
        assert_eq!(
            reg(addr::HW_REV),
            Some(Reg::L1 {
                base: 0x7001,
                off: 0x40204
            })
        );
        assert_eq!(
            reg(addr::WFSYS_RST),
            Some(Reg::L1 {
                base: 0x1800,
                off: 0x40140
            })
        );
        assert_eq!(
            reg(addr::TOP_LPCR_HOST_BAND0),
            Some(Reg::L1 {
                base: 0x1806,
                off: 0x40010
            })
        );
        assert_eq!(reg(0xD4208), Some(Reg::Direct(0xD4208)));
        assert_eq!(reg(0x9000_0000), None);
        // The inclusive bound: one past a region's size still maps (mt76).
        assert_eq!(reg(0x820e7200), Some(Reg::Direct(0x22000)));
    }

    #[test]
    fn command_matches_mt76() {
        // W1-SPEC 6.6: PATCH_SEM_CONTROL(GET), seq 2.
        let m = command(
            cmd::PATCH_SEM_CONTROL,
            Kind::Legacy,
            2,
            &sem::GET.to_le_bytes(),
        );
        let want: [u8; 68] = {
            let mut w = [0u8; 68];
            w[..8].copy_from_slice(&[0x44, 0, 0, 0x41, 0, 0, 0x01, 0x80]);
            w[0x20..0x28].copy_from_slice(&[0x24, 0, 0, 0x80, 0x10, 0xa0, 0x03, 0x02]);
            w[0x40] = 1;
            w
        };
        assert_eq!(&m[..], &want[..]);
        let c = command(cmd::GET_NIC_CAPAB, Kind::CeQuery, 5, &[]);
        assert_eq!(le32(&c, 0), 0x4100_0040);
        assert_eq!(le16(&c, 0x20), 0x20);
        assert_eq!((c[0x24], c[0x26], c[0x27]), (0x8A, 0, 5));
        let mut s = Seq::default();
        let v: Vec<u8> = (0..17).map(|_| s.take()).collect();
        assert_eq!(
            &v[..16],
            &[1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 1]
        );
        assert!(!v.contains(&0));
    }

    #[test]
    fn events() {
        let mut b = [0u8; 40];
        b[..4].copy_from_slice(&((7u32 << 27) | 40).to_le_bytes());
        b[0x1C] = 0x04;
        b[0x1D] = 3;
        b[0x20] = sem::NOT_DL_SEM_SUCCESS;
        let e = Event::parse(&b).unwrap();
        assert!(e.is_mcu_event() && !e.unsolicited());
        assert_eq!((e.seq, e.ext_eid), (3, 2));
        b[0x1D] = 0;
        assert!(Event::parse(&b).unwrap().unsolicited());
        b[..4].copy_from_slice(&((7u32 << 27) | (1 << 16)).to_le_bytes());
        assert!(!Event::parse(&b).unwrap().is_mcu_event());
        assert_eq!(Event::parse(&b[..20]), None);
    }

    #[test]
    fn nic_capability() {
        let mut p = alloc::vec![2, 0, 0, 0];
        p.extend_from_slice(&8u32.to_le_bytes());
        p.extend_from_slice(&3u32.to_le_bytes());
        p.extend_from_slice(&[1, 2, 3]);
        p.extend_from_slice(&7u32.to_le_bytes());
        p.extend_from_slice(&8u32.to_le_bytes());
        p.extend_from_slice(&[0x00, 0x0a, 0xf5, 0x12, 0x34, 0x56, 0, 0]);
        let c = nic_cap(&p);
        assert_eq!(c.mac, Some([0x00, 0x0a, 0xf5, 0x12, 0x34, 0x56]));
        assert_eq!(c.elements.len(), 2);
        // Truncated: stops, no panic.
        for cut in 0..p.len() {
            let _ = nic_cap(&p[..cut]);
        }
    }

    fn firmware(name: &str) -> Option<Vec<u8>> {
        let dir = std::env::var("MTFW_DIR").unwrap_or_else(|_| {
            concat!(env!("CARGO_MANIFEST_DIR"), "/../../build/firmware/mediatek").into()
        });
        std::fs::read(format!("{dir}/{name}")).ok()
    }

    /// MediaTek's files (scripts/fetch-mediatek-firmware.sh), when present.
    #[test]
    fn real_patch() {
        let Some(f) = firmware("WIFI_MT7922_patch_mcu_1_1_hdr.bin") else {
            eprintln!("mtfw: no downloaded firmware; skipping");
            return;
        };
        let p = Patch::parse(&f).unwrap();
        assert_eq!(p.platform, "ALPS");
        assert!(p.build_date.starts_with("2026"));
        assert_eq!(p.sections.len(), 1);
        let s = &p.sections[0];
        assert_eq!((s.addr, s.len, s.offset), (0x900000, 0x21900, 0xA0));
        assert_eq!(s.offset + s.len as usize, f.len());
        assert_eq!(s.mode(), 0x8000_0009);
        assert_eq!(s.start_cmd(), cmd::PATCH_START_REQ);
        for cut in (0..200).chain((f.len() - 64)..f.len()) {
            let _ = Patch::parse(&f[..cut]);
        }
    }

    #[test]
    fn real_ram() {
        let Some(f) = firmware("WIFI_RAM_CODE_MT7922_1.bin") else {
            eprintln!("mtfw: no downloaded firmware; skipping");
            return;
        };
        let r = Ram::parse(&f).unwrap();
        assert_eq!(r.regions.len(), 6);
        assert_eq!(r.regions[0].addr, 0x91B000);
        assert_eq!(r.regions[0].offset, 0);
        assert_eq!(r.regions[1].offset, 0x53790);
        assert!(
            r.regions[..5]
                .iter()
                .all(|x| x.download() && x.mode() == 0x8000_0009)
        );
        assert!(!r.regions[5].download());
        assert_eq!(r.start_payload(), [1, 0, 0, 0, 0x00, 0xB0, 0x91, 0x00]);
        assert!(r.build.as_deref().unwrap_or("").contains("mt7922"));
        assert_eq!(r.fw_ver.len(), 10);
        for cut in 0..200 {
            let _ = Ram::parse(&f[f.len() - cut..]);
            let _ = Ram::parse(&f[..cut]);
        }
    }
}
