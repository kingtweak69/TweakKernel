//! Stage 2 (scan): the payloads that set the radio up and start a
//! firmware scan, and the parsing of what comes back: received 802.11
//! frames (RXD + groups) and the scan-done event. Layouts per mt76
//! (mt7921/, mt76_connac_mcu.*, mt76_connac2_mac.h).

use alloc::vec::Vec;

/// 2.4 GHz channels in the world domain, and which are passive only.
pub const CH_2G: [(u8, u32); 13] = [
    (1, 0),
    (2, 0),
    (3, 0),
    (4, 0),
    (5, 0),
    (6, 0),
    (7, 0),
    (8, 0),
    (9, 0),
    (10, 0),
    (11, 0),
    (12, NO_IR),
    (13, NO_IR),
];
/// 5 GHz channels in the world domain.
pub const CH_5G: [(u8, u32); 25] = [
    (36, NO_IR),
    (40, NO_IR),
    (44, NO_IR),
    (48, NO_IR),
    (52, NO_IR | RADAR),
    (56, NO_IR | RADAR),
    (60, NO_IR | RADAR),
    (64, NO_IR | RADAR),
    (100, NO_IR | RADAR),
    (104, NO_IR | RADAR),
    (108, NO_IR | RADAR),
    (112, NO_IR | RADAR),
    (116, NO_IR | RADAR),
    (120, NO_IR | RADAR),
    (124, NO_IR | RADAR),
    (128, NO_IR | RADAR),
    (132, NO_IR | RADAR),
    (136, NO_IR | RADAR),
    (140, NO_IR | RADAR),
    (144, NO_IR | RADAR),
    (149, NO_IR),
    (153, NO_IR),
    (157, NO_IR),
    (161, NO_IR),
    (165, NO_IR),
];
pub const NO_IR: u32 = 1 << 1;
pub const RADAR: u32 = 1 << 3;

/// CE SET_CHAN_DOMAIN: the world domain ("00").
pub fn chan_domain(has_5g: bool) -> Vec<u8> {
    let five: &[(u8, u32)] = if has_5g { &CH_5G } else { &[] };
    let mut p = alloc::vec![
        b'0',
        b'0',
        0,
        0,
        0,
        3,
        3,
        0,
        CH_2G.len() as u8,
        five.len() as u8,
        0,
        0
    ];
    for &(ch, flags) in CH_2G.iter().chain(five) {
        p.extend_from_slice(&(ch as u16).to_le_bytes());
        p.extend_from_slice(&[0, 0]);
        p.extend_from_slice(&flags.to_le_bytes());
    }
    p
}

/// EXT SET_RX_PATH: channel 1, 20 MHz, these antennas.
pub fn rx_path(antenna_mask: u8) -> Vec<u8> {
    let mut p = alloc::vec![0u8; 76];
    p[0] = 1;
    p[1] = 1;
    p[3] = antenna_mask.count_ones() as u8;
    p[4] = antenna_mask;
    p
}

/// EXT MAC_INIT_CTRL: band 0 on.
pub const MAC_ENABLE: [u8; 4] = [1, 0, 0, 0];
/// EXT EFUSE_BUFFER_MODE: calibration from the eFuse, whole format.
pub const EFUSE_MODE: [u8; 4] = [0, 1, 0, 0];

/// EXT PROTECT_CTRL: RTS threshold 0x92B, packet threshold 2.
pub fn rts_threshold() -> Vec<u8> {
    let mut p = alloc::vec![1, 0, 0, 0];
    p.extend_from_slice(&0x92Bu32.to_le_bytes());
    p.extend_from_slice(&2u32.to_le_bytes());
    p
}

/// CE CHIP_CONFIG with a text command, e.g. "KeepFullPwr 1".
pub fn chip_config(text: &str) -> Vec<u8> {
    let mut p = alloc::vec![0u8; 328];
    let t = text.as_bytes();
    p[8..8 + t.len().min(319)].copy_from_slice(&t[..t.len().min(319)]);
    p
}

/// TX power channels per band (2.4, then 5), as mt76's tables.
pub fn txpower_channels(five: bool) -> Vec<u8> {
    if !five {
        return (1..=14).collect();
    }
    let mut v: Vec<u8> = (36..=64).step_by(2).collect();
    v.extend((100..=128).step_by(2));
    v.extend((132..=144).step_by(2));
    v.extend((149..=161).step_by(2));
    v.extend([165, 169, 173, 177]);
    v
}

/// CE SET_RATE_TX_POWER messages for one band (8 channels each): every
/// rate at `half_db` (0.5 dB units); `last` marks the chip's last band.
pub fn txpower_messages(five: bool, half_db: i8, last: bool) -> Vec<Vec<u8>> {
    let chans = txpower_channels(five);
    let n = chans.len();
    chans
        .chunks(8)
        .enumerate()
        .map(|(i, batch)| {
            let mut p = alloc::vec![0u8; 44];
            p[4] = batch.len() as u8;
            p[5] = if five { 2 } else { 1 };
            p[6] = (last && (i + 1) * 8 >= n) as u8;
            p[8] = b'0';
            p[9] = b'0';
            for &ch in batch {
                let mut sku = [half_db as u8; 162];
                sku[0] = ch;
                if five {
                    sku[1..5].fill(127); // no CCK on 5 GHz
                }
                for k in 0..4 {
                    // VHT: 10 rates used of each 12.
                    let o = 1 + 29 + k * 12;
                    sku[o + 10] = 127;
                    sku[o + 11] = 127;
                }
                p.extend_from_slice(&sku);
            }
            p
        })
        .collect()
}

/// CE REG_READ of `addr` (pacing after each TX power message).
pub fn reg_read(addr: u32) -> [u8; 8] {
    let mut p = [0u8; 8];
    p[..4].copy_from_slice(&addr.to_le_bytes());
    p
}

/// UNI DEV_INFO_UPDATE: interface 0 active with our address.
pub fn dev_info(mac: [u8; 6]) -> Vec<u8> {
    let mut p = alloc::vec![0u8; 16];
    p[6] = 12; // tlv len
    p[8] = 1; // active
    p[10..16].copy_from_slice(&mac);
    p
}

/// The WLAN table index of our first station interface.
pub const STA_WCID: u16 = 19;

/// UNI BSS_INFO_UPDATE, basic: BSS 0, an infrastructure station.
pub fn bss_info_basic() -> Vec<u8> {
    let mut p = alloc::vec![0u8; 36];
    p[6] = 32; // tlv len (tag 0 = basic)
    p[8] = 1; // active
    p[0xC..0x10].copy_from_slice(&0x0001_0001u32.to_le_bytes());
    p[0x10] = 1; // conn_state
    p[0x18..0x1A].copy_from_slice(&STA_WCID.to_le_bytes());
    p[0x1E..0x20].copy_from_slice(&STA_WCID.to_le_bytes());
    p
}

/// CE SET_RX_FILTER: firmware filtering on (mode 1, enable bit).
pub fn rx_filter() -> Vec<u8> {
    let mut p = alloc::vec![0u8; 68];
    p[4] = 1;
    p[8..12].copy_from_slice(&0x8000_0000u32.to_le_bytes());
    p
}

/// CE START_HW_SCAN: every world channel, wildcard; `active` sends probe
/// requests (with a minimal rates IE), otherwise listens only.
pub fn hw_scan(seq: u8, active: bool, has_5g: bool) -> Vec<u8> {
    let mut p = alloc::vec![0u8; 1186];
    p[0] = seq & 0x7F;
    p[1] = 0; // bss_idx
    p[2] = active as u8;
    p[3] = 0x01; // wildcard SSID
    p[5] = if active { 2 } else { 0 };
    p[6] = 0x20; // split scan
    p[7] = 1;
    let mut chans: Vec<(u8, u8)> = CH_2G.iter().map(|&(c, _)| (1, c)).collect();
    if has_5g {
        chans.extend(CH_5G.iter().map(|&(c, _)| (2, c)));
    }
    p[0x9E] = 4; // the listed channels
    p[0x9F] = chans.len().min(32) as u8;
    for (i, &(b, c)) in chans.iter().take(32).enumerate() {
        p[0xA0 + 2 * i] = b;
        p[0xA1 + 2 * i] = c;
    }
    if active {
        let ies = [
            1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 50, 4, 0x30, 0x48, 0x60, 0x6c,
        ];
        p[0xE0..0xE2].copy_from_slice(&(ies.len() as u16).to_le_bytes());
        p[0xE2..0xE2 + ies.len()].copy_from_slice(&ies);
    }
    let ext = chans.len().saturating_sub(32).min(32);
    p[0x33A] = ext as u8;
    for (i, &(b, c)) in chans.iter().skip(32).take(32).enumerate() {
        p[0x33E + 2 * i] = b;
        p[0x33F + 2 * i] = c;
    }
    p[0x456..0x45C].fill(0xFF);
    p
}

/// A received 802.11 frame from the RX ring.
#[derive(Debug, PartialEq, Eq)]
pub struct RxFrame<'a> {
    /// The 802.11 frame (header first), or an 802.3 frame if `translated`.
    pub frame: &'a [u8],
    /// The channel it was received on.
    pub channel: u8,
    /// dBm, the strongest chain, if the descriptor carried RCPI.
    pub rssi: Option<i8>,
    pub translated: bool,
}

pub const PKT_TYPE_NORMAL: u8 = 2;
pub const PKT_TYPE_NORMAL_MCU: u8 = 8;

/// Whether a buffer holds a frame (as opposed to an event or TX status).
pub fn is_frame(b: &[u8]) -> bool {
    if b.len() < 4 {
        return false;
    }
    let rxd0 = u32::from_le_bytes([b[0], b[1], b[2], b[3]]);
    let (t, flag) = ((rxd0 >> 27) as u8, ((rxd0 >> 16) & 0xF) as u8);
    t == PKT_TYPE_NORMAL || t == PKT_TYPE_NORMAL_MCU || (t == 7 && flag == 1)
}

fn d(b: &[u8], i: usize) -> u32 {
    u32::from_le_bytes([b[4 * i], b[4 * i + 1], b[4 * i + 2], b[4 * i + 3]])
}

/// Parses an RX buffer (RXD, optional groups, frame); None for one to drop.
pub fn rx_frame(b: &[u8]) -> Option<RxFrame<'_>> {
    if b.len() < 24 || !is_frame(b) {
        return None;
    }
    let (rxd1, rxd2, rxd3) = (d(b, 1), d(b, 2), d(b, 3));
    if rxd1 & (1 << 28) != 0 || rxd1 & (1 << 27) != 0 || rxd2 & ((1 << 23) | (1 << 24)) != 0 {
        return None; // band 1, FCS error, A-MSDU or length error
    }
    let g1 = rxd1 & (1 << 11) != 0;
    let g2 = rxd1 & (1 << 12) != 0;
    let g3 = rxd1 & (1 << 13) != 0;
    let g4 = rxd1 & (1 << 14) != 0;
    let g5 = rxd1 & (1 << 15) != 0;
    let mut o = 24 + if g4 { 16 } else { 0 } + if g1 { 16 } else { 0 } + if g2 { 8 } else { 0 };
    let mut rssi = None;
    if g3 {
        if b.len() < o + 8 {
            return None;
        }
        let rcpi = u32::from_le_bytes([b[o + 4], b[o + 5], b[o + 6], b[o + 7]]);
        let chain = |i: u32| (((rcpi >> (8 * i)) & 0xFF) as i32 - 220) / 2;
        rssi = Some(chain(0).max(chain(1)).clamp(-127, 0) as i8);
        o += 8;
    }
    if g5 {
        o += 72;
    }
    o += 2 * ((rxd2 >> 14) & 3) as usize;
    let len = ((d(b, 0) & 0xFFFF) as usize).min(b.len());
    if o >= len {
        return None;
    }
    Some(RxFrame {
        frame: &b[o..len],
        channel: ((rxd3 >> 8) & 0xFF) as u8,
        rssi,
        translated: rxd2 & (1 << 13) != 0,
    })
}

pub const EVENT_SCAN_DONE: u8 = 0x0D;
pub const EVENT_COREDUMP: u8 = 0xF0;

/// The scan-done event's payload (after the 36-byte header).
#[derive(Debug, PartialEq, Eq)]
pub struct ScanDone {
    pub seq: u8,
    pub beacons: u32,
    pub beacons_2g: u32,
    pub beacons_5g: u32,
    pub channels: u8,
}

pub fn scan_done(p: &[u8]) -> Option<ScanDone> {
    if p.len() < 0x15C {
        return None;
    }
    let u = |o: usize| u32::from_le_bytes([p[o], p[o + 1], p[o + 2], p[o + 3]]);
    Some(ScanDone {
        seq: p[0],
        beacons: u(8),
        beacons_2g: u(0x154),
        beacons_5g: u(0x158),
        channels: p[4],
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn payloads() {
        let c = chan_domain(true);
        assert_eq!(c.len(), 12 + 38 * 8);
        assert_eq!(&c[..12], &[b'0', b'0', 0, 0, 0, 3, 3, 0, 13, 25, 0, 0]);
        assert_eq!(&c[12 + 11 * 8..12 + 12 * 8], &[12, 0, 0, 0, 2, 0, 0, 0]);
        assert_eq!(rx_path(3)[..5], [1, 1, 0, 2, 3]);
        assert_eq!(chip_config("KeepFullPwr 1").len(), 328);
        let m = crate::command(0xCA, crate::Kind::CeSet, 1, &chip_config("KeepFullPwr 1"));
        assert_eq!(u32::from_le_bytes([m[0], m[1], m[2], m[3]]), 0x4100_0188);
        // W2-SPEC: EXT EFUSE_BUFFER_MODE, L 68.
        let e = crate::command(0, crate::Kind::Ext(0x21), 2, &EFUSE_MODE);
        assert_eq!(
            (e[0], e[3], e[0x24], e[0x26], e[0x29], e[0x2B]),
            (0x44, 0x41, 0xED, 1, 0x21, 1)
        );
        assert_eq!(txpower_channels(false).len(), 14);
        assert_eq!(txpower_channels(true).len(), 48);
        let t = txpower_messages(true, 40, true);
        assert_eq!(t.len(), 6);
        assert_eq!(t[0].len(), 44 + 8 * 162);
        assert_eq!((t[5][4], t[5][5], t[5][6], t[0][6]), (8, 2, 1, 0));
        assert_eq!(t[5][44 + 7 * 162], 177);
        let t2 = txpower_messages(false, 40, false);
        assert_eq!((t2.len(), t2[1][4], t2[1][6]), (2, 6, 0));
        assert_eq!(64 + t2[0].len(), 1404);
        // UNI: DEV_INFO L 64, BSS_INFO L 84.
        let u = crate::uni_command(1, 3, &dev_info([0xf4, 0x28, 0x9d, 1, 0xdb, 0x17]));
        assert_eq!(
            (u.len(), u[0x20], u[0x22], u[0x25], u[0x27], u[0x2B]),
            (64, 0x20, 1, 0xA0, 3, 7)
        );
        assert_eq!(&u[0x30 + 10..], &[0xf4, 0x28, 0x9d, 1, 0xdb, 0x17]);
        assert_eq!(crate::uni_command(2, 4, &bss_info_basic()).len(), 84);
        assert_eq!(rx_filter().len(), 68);
    }

    #[test]
    fn scan_request() {
        // W2-SPEC 3: 38 world channels, wildcard active scan, seq 1.
        let p = hw_scan(1, true, true);
        assert_eq!(p.len(), 1186);
        assert_eq!(&p[..8], &[1, 0, 1, 1, 0, 2, 0x20, 1]);
        assert_eq!(&p[0x9E..0xA0], &[4, 32]);
        assert_eq!(&p[0xA0..0xA4], &[1, 1, 1, 2]);
        assert_eq!(&p[0xBA..0xBE], &[2, 0x24, 2, 0x28]); // 36, 40 after 13 2.4 GHz
        assert_eq!(&p[0xDE..0xE0], &[2, 0x8c]); // the 32nd: 140
        assert_eq!(&p[0x33A..0x33E], &[6, 0, 0, 0]);
        assert_eq!(
            &p[0x33E..0x34A],
            &[2, 0x90, 2, 0x95, 2, 0x99, 2, 0x9d, 2, 0xa1, 2, 0xa5]
        );
        assert_eq!(&p[0x456..0x45C], &[0xFF; 6]);
        assert_eq!(p[0x4A1], 0);
        let q = hw_scan(2, false, true);
        assert_eq!((q[2], q[3], q[5], q[0xE0]), (0, 1, 0, 0));
        let m = crate::command(crate::cmd::START_HW_SCAN, crate::Kind::CeSet, 1, &p);
        assert_eq!(u32::from_le_bytes([m[0], m[1], m[2], m[3]]), 0x4100_04E2);
    }

    #[test]
    fn rx_frames() {
        // A beacon with group 3 (RCPI 160 and 150 -> -30 and -35 dBm), HDR_OFFSET 1.
        let mut b = alloc::vec![0u8; 24 + 8 + 2];
        let body = [0x80u8, 0, 0, 0, 1, 2, 3];
        b.extend_from_slice(&body);
        let len = b.len() as u32;
        b[0..4].copy_from_slice(&((2u32 << 27) | len).to_le_bytes());
        b[4..8].copy_from_slice(&(1u32 << 13).to_le_bytes());
        b[8..12].copy_from_slice(&(1u32 << 14).to_le_bytes());
        b[12..16].copy_from_slice(&(6u32 << 8).to_le_bytes());
        b[24 + 4] = 160;
        b[24 + 5] = 150;
        let f = rx_frame(&b).unwrap();
        assert_eq!(
            (f.frame, f.channel, f.rssi, f.translated),
            (&body[..], 6, Some(-30), false)
        );
        // FCS error: dropped. An event: not a frame.
        let mut e = b.clone();
        e[7] |= 1 << 3;
        assert!(rx_frame(&e).is_none());
        let mut ev = b.clone();
        ev[0..4].copy_from_slice(&((7u32 << 27) | len).to_le_bytes());
        assert!(!is_frame(&ev));
        ev[0..4].copy_from_slice(&((7u32 << 27) | (1 << 16) | len).to_le_bytes());
        assert!(is_frame(&ev));
        for cut in 0..b.len() {
            let _ = rx_frame(&b[..cut]);
        }
        let mut sd = alloc::vec![0u8; 0x200];
        sd[0] = 5;
        sd[8] = 42;
        sd[0x154] = 30;
        sd[0x158] = 12;
        assert_eq!(
            scan_done(&sd),
            Some(ScanDone {
                seq: 5,
                beacons: 42,
                beacons_2g: 30,
                beacons_5g: 12,
                channels: 0
            })
        );
        assert!(scan_done(&sd[..0x100]).is_none());
    }
}
