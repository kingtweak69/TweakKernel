//! Stage 3 (connect): the firmware records and frames for joining one
//! WPA2-PSK access point as a legacy (non-HT) station: ROC (the radio on
//! the AP's channel), STA_REC (the AP's WLAN table entry and keys),
//! BSS_INFO (association state, channel), the TX descriptors for
//! management frames and 802.3 data, TX-free notifications, and the
//! 802.11 frames themselves. Layouts per mt76 (W3 notes in docs/WIFI.md).

use alloc::vec::Vec;

/// WLAN table indices (Linux's for the first station interface).
pub const WCID_AP: u16 = 1;
pub const WCID_OWN: u16 = 19;
pub const MUAR_OWN: u8 = 0x0E;

/// UNI command ids.
pub const UNI_STA_REC_UPDATE: u16 = 0x03;
pub const UNI_ROC: u16 = 0x27;
/// The ROC grant event (UNI, unsolicited).
pub const EVENT_ROC: u8 = 0x27;

fn le16(v: u16) -> [u8; 2] {
    v.to_le_bytes()
}

/// Band numbers: the firmware's (1 = 2.4 GHz, 2 = 5 GHz).
pub fn band_of(channel: u8) -> u8 {
    if channel <= 14 { 1 } else { 2 }
}

/// UNI ROC acquire (JOIN) on a 20 MHz channel for `ms` milliseconds.
pub fn roc_acquire(token: u8, channel: u8, ms: u32) -> Vec<u8> {
    let mut p = alloc::vec![0u8; 28];
    p[4..6].copy_from_slice(&le16(0));
    p[6..8].copy_from_slice(&le16(24));
    p[9] = token;
    p[0x0A] = channel;
    p[0x0C] = band_of(channel);
    p[0x0E] = channel;
    p[0x11] = channel;
    p[0x14..0x18].copy_from_slice(&ms.to_le_bytes());
    p[0x18] = 0xFF;
    p
}

pub fn roc_abort(token: u8) -> Vec<u8> {
    let mut p = alloc::vec![0u8; 16];
    p[4..6].copy_from_slice(&le16(1));
    p[6..8].copy_from_slice(&le16(12));
    p[9] = token;
    p[0x0A] = 0xFF;
    p
}

/// A ROC grant in an event buffer (from its start): (token, status, ms).
pub fn roc_grant(b: &[u8]) -> Option<(u8, u8, u32)> {
    if b.len() < 0x3C {
        return None;
    }
    let tag = u16::from_le_bytes([b[0x28], b[0x29]]);
    (tag == 0).then(|| {
        (
            b[0x2D],
            b[0x2E],
            u32::from_le_bytes([b[0x38], b[0x39], b[0x3A], b[0x3B]]),
        )
    })
}

/// mac80211's rate tables (500 kb/s units): 2.4 GHz, and 5 GHz.
const RATES_2G: [u8; 12] = [2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108];
const RATES_5G: [u8; 8] = [12, 18, 24, 36, 48, 72, 96, 108];

/// (basic rates, supported rates) bitmaps over the band's rate table,
/// from the AP's Supported/Extended Rates elements (0x80 = basic).
pub fn rate_bitmaps(channel: u8, rates: &[u8]) -> (u16, u16) {
    let table: &[u8] = if band_of(channel) == 1 {
        &RATES_2G
    } else {
        &RATES_5G
    };
    let (mut basic, mut supp) = (0u16, 0u16);
    for &r in rates {
        if let Some(i) = table.iter().position(|&t| t == r & 0x7F) {
            supp |= 1 << i;
            if r & 0x80 != 0 {
                basic |= 1 << i;
            }
        }
    }
    (basic, supp)
}

/// The AP's station record: state 0 (none, before auth) or 2 (associated).
pub struct ApSta {
    pub mac: [u8; 6],
    pub channel: u8,
    pub aid: u16,
    pub basic_rates: u16,
    pub supp_rates: u16,
    pub rssi: i8,
}

pub const STATE_NONE: u8 = 0;
pub const STATE_ASSOC: u8 = 2;

fn tlv(tag: u16, body: &[u8]) -> Vec<u8> {
    let mut t = Vec::with_capacity(4 + body.len());
    t.extend_from_slice(&le16(tag));
    t.extend_from_slice(&le16((4 + body.len()) as u16));
    t.extend_from_slice(body);
    t
}

fn sta_hdr(wcid: u16, tlv_num: u16, muar: u8) -> Vec<u8> {
    let mut h = alloc::vec![
        0,
        (wcid & 0xFF) as u8,
        0,
        0,
        1,
        muar,
        ((wcid >> 8) & 7) as u8,
        0
    ];
    h[2..4].copy_from_slice(&le16(tlv_num));
    h
}

/// The WLAN-table container (STA_REC_WTBL): GENERIC, RX, HDR_TRANS[, SMPS].
fn wtbl(wcid: u16, peer: &[u8; 6], muar: u8, aid: u16, smps: bool) -> Vec<u8> {
    let mut nested = Vec::new();
    let mut g = alloc::vec![0u8; 16];
    g[..6].copy_from_slice(peer);
    g[6] = muar;
    g[12..14].copy_from_slice(&le16(aid));
    nested.extend(tlv(0, &g));
    nested.extend(tlv(1, &[0, 1, 1, 1, 0, 0, 0, 0]));
    nested.extend(tlv(6, &[1, 0, 1, 0])); // to_ds, from_ds, no_rx_trans
    let mut n = 3u16;
    if smps {
        nested.extend(tlv(13, &[0, 0, 0, 0]));
        n += 1;
    }
    let mut body = alloc::vec![
        (wcid & 0xFF) as u8,
        1,
        0,
        0,
        ((wcid >> 8) & 7) as u8,
        0,
        0,
        0
    ];
    body[2..4].copy_from_slice(&le16(n));
    body.extend(nested);
    tlv(0x0D, &body)
}

/// UNI STA_REC_UPDATE for the AP (wcid 1), legacy rates only.
pub fn sta_rec_ap(ap: &ApSta, state: u8) -> Vec<u8> {
    let mut p = sta_hdr(WCID_AP, 5, 0);
    let mut basic = alloc::vec![0u8; 16];
    basic[..4].copy_from_slice(&0x0001_0002u32.to_le_bytes());
    basic[4] = 2; // port secure
    basic[6..8].copy_from_slice(&le16(ap.aid));
    basic[8..14].copy_from_slice(&ap.mac);
    basic[14..16].copy_from_slice(&le16(if state == STATE_ASSOC { 1 } else { 3 }));
    p.extend(tlv(0, &basic));
    let five = band_of(ap.channel) == 2;
    let mut phy = alloc::vec![0u8; 8];
    phy[..2].copy_from_slice(&le16(ap.basic_rates));
    phy[2] = if five { 0x08 } else { 0x03 };
    phy[5] = (2 * ap.rssi as i32 + 220).clamp(0, 255) as u8;
    p.extend(tlv(0x15, &phy));
    let legacy = if five {
        ap.supp_rates << 6
    } else {
        ((ap.supp_rates >> 4) << 6) | (ap.supp_rates & 0xF)
    };
    let mut ra = alloc::vec![0u8; 12];
    ra[..2].copy_from_slice(&le16(legacy));
    p.extend(tlv(1, &ra));
    p.extend(tlv(7, &[0, 0, 0, 0, state, 0, 0, 0]));
    p.extend(wtbl(WCID_AP, &ap.mac, 0, ap.aid, true));
    p
}

/// UNI STA_REC_UPDATE for our own entry (wcid 19, group traffic), WTBL only.
pub fn sta_rec_own(bssid: &[u8; 6]) -> Vec<u8> {
    let mut p = sta_hdr(WCID_OWN, 1, MUAR_OWN);
    p.extend(wtbl(WCID_OWN, bssid, MUAR_OWN, 0, false));
    p
}

/// UNI STA_REC_UPDATE with a CCMP key: the PTK (wcid 1, key 0) or the
/// GTK (wcid 19, the GTK's index).
pub fn sta_rec_key(wcid: u16, muar: u8, key_id: u8, key: &[u8; 16]) -> Vec<u8> {
    let mut p = sta_hdr(wcid, 1, muar);
    let mut body = alloc::vec![0u8, 1, 0, 0]; // add = 0 means install (Linux's SET_KEY)
    body.extend_from_slice(&[5, 36, key_id, 16]);
    body.extend_from_slice(key);
    body.extend_from_slice(&[0; 16]);
    p.extend(tlv(0x11, &body));
    p
}

/// UNI BSS_INFO_UPDATE once associated: basic (connected, the AP's BSSID,
/// beacon interval, DTIM) and QBSS. Offsets as W2-SPEC 2 (payload-relative).
pub fn bss_info_assoc(
    bssid: &[u8; 6],
    channel: u8,
    bcn_interval: u16,
    dtim: u8,
    qos: bool,
) -> Vec<u8> {
    let five = band_of(channel) == 2;
    let mut p = alloc::vec![0u8; 44];
    p[0x04..0x06].copy_from_slice(&le16(0)); // basic
    p[0x06..0x08].copy_from_slice(&le16(32));
    p[0x08] = 1; // active
    p[0x0C..0x10].copy_from_slice(&0x0001_0001u32.to_le_bytes());
    p[0x10] = 0; // connected
    p[0x12..0x18].copy_from_slice(bssid);
    p[0x18..0x1A].copy_from_slice(&le16(WCID_OWN));
    p[0x1A..0x1C].copy_from_slice(&le16(bcn_interval));
    p[0x1C] = dtim;
    p[0x1D] = if five { 0x31 } else { 0x0E };
    p[0x1E..0x20].copy_from_slice(&le16(WCID_OWN));
    p[0x20..0x22].copy_from_slice(&le16(if five { 0x38 } else { 0x13 }));
    p[0x24..0x26].copy_from_slice(&le16(15)); // QBSS
    p[0x26..0x28].copy_from_slice(&le16(8));
    p[0x28] = qos as u8;
    p
}

/// UNI BSS_INFO_UPDATE, RLM: the channel, 20 MHz.
pub fn bss_info_rlm(channel: u8, antenna_mask: u8) -> Vec<u8> {
    let mut p = alloc::vec![0u8; 20];
    p[4..6].copy_from_slice(&le16(2));
    p[6..8].copy_from_slice(&le16(16));
    p[0x08] = channel;
    p[0x09] = channel;
    p[0x0C] = antenna_mask.count_ones() as u8;
    p[0x0D] = antenna_mask;
    p[0x0E] = 1;
    p[0x11] = band_of(channel) - 1; // NL80211 band: 0 = 2.4, 1 = 5
    p
}

/// UNI BSS_INFO_UPDATE, power save: always awake (polled driver).
pub fn bss_info_ps_awake() -> Vec<u8> {
    let mut p = alloc::vec![0u8; 12];
    p[4..6].copy_from_slice(&le16(21));
    p[6..8].copy_from_slice(&le16(8));
    p
}

// ------------------------------------------------------------ TX path

pub const TXD_LEN: usize = 32;
pub const TXWI_LEN: usize = 64; // TXD + hardware TXP

/// A host-built 802.11 management frame's TXWI (TXD + TXP): fixed lowest
/// basic rate, the ALTX0 queue.
pub fn txwi_mgmt(
    frame_len: usize,
    wcid: u16,
    subtype: u8,
    channel: u8,
    token: u16,
    frame_phys: u32,
) -> [u8; 64] {
    let mut d = [0u32; 8];
    d[0] = ((frame_len + TXD_LEN) as u32 & 0xFFFF) | (0x10 << 25);
    d[1] = (wcid as u32 & 0x3FF) | (12 << 11) | (2 << 16) | (1 << 31);
    d[2] = (subtype as u32 & 0xF) | (1 << 13) | (1 << 31);
    d[3] = (15 << 11) | (1 << 28);
    let rate: u32 = if band_of(channel) == 1 {
        0x0000
    } else {
        0x004B
    };
    d[6] = (1 << 2) | (rate << 16);
    d[7] = ((subtype as u32 & 0xF) << 16) | (24 << 11);
    txwi(d, token, frame_phys, frame_len)
}

/// An 802.3 data frame's TXWI: the hardware builds the 802.11 header from
/// the AP's WLAN entry; `protect` encrypts with the installed pairwise key.
pub fn txwi_data(
    frame_len: usize,
    wcid: u16,
    protect: bool,
    token: u16,
    frame_phys: u32,
) -> [u8; 64] {
    let mut d = [0u32; 8];
    let q_idx = 1u32; // best effort
    d[0] = ((frame_len + TXD_LEN) as u32 & 0xFFFF) | (q_idx << 25);
    d[1] = (wcid as u32 & 0x3FF) | (1 << 15) | (1 << 31); // 802.3, EtherType, long format
    d[2] = 2 << 4; // data (non-QoS: we did not ask for WMM)
    d[3] = (15 << 11) | if protect { 1 << 1 } else { 0 };
    d[7] = 2 << 20;
    txwi(d, token, frame_phys, frame_len)
}

fn txwi(d: [u32; 8], token: u16, frame_phys: u32, frame_len: usize) -> [u8; 64] {
    let mut w = [0u8; 64];
    for (i, v) in d.iter().enumerate() {
        w[4 * i..4 * i + 4].copy_from_slice(&v.to_le_bytes());
    }
    w[32..34].copy_from_slice(&le16(token | 0x8000));
    w[40..44].copy_from_slice(&frame_phys.to_le_bytes());
    w[44..46].copy_from_slice(&le16((frame_len as u16 & 0xFFF) | 0x8000));
    w
}

pub const PKT_TYPE_TXRX_NOTIFY: u8 = 6;

/// A TX-free notification: (token, status) for each frame done.
pub fn tx_free(b: &[u8]) -> Vec<(u16, u8)> {
    let mut out = Vec::new();
    if b.len() < 8 {
        return out;
    }
    let rxd0 = u32::from_le_bytes([b[0], b[1], b[2], b[3]]);
    if (rxd0 >> 27) as u8 != PKT_TYPE_TXRX_NOTIFY {
        return out;
    }
    let len = ((rxd0 & 0xFFFF) as usize).min(b.len());
    let mut o = 8;
    while o + 4 <= len {
        let e = u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]);
        if e & (1 << 31) == 0 {
            out.push((((e >> 16) & 0x7FFF) as u16, ((e >> 13) & 3) as u8));
        }
        o += 4;
    }
    out
}

// ------------------------------------------------------------ frames

fn mgmt_header(subtype: u8, da: &[u8; 6], sa: &[u8; 6], bssid: &[u8; 6]) -> Vec<u8> {
    let mut f = alloc::vec![subtype << 4, 0, 0, 0];
    f.extend_from_slice(da);
    f.extend_from_slice(sa);
    f.extend_from_slice(bssid);
    f.extend_from_slice(&[0, 0]);
    f
}

pub const SUBTYPE_ASSOC_REQ: u8 = 0x0;
pub const SUBTYPE_ASSOC_RESP: u8 = 0x1;
pub const SUBTYPE_AUTH: u8 = 0xB;
pub const SUBTYPE_DEAUTH: u8 = 0xC;
pub const SUBTYPE_DISASSOC: u8 = 0xA;

/// Open System authentication, transaction 1.
pub fn auth_frame(bssid: &[u8; 6], own: &[u8; 6]) -> Vec<u8> {
    let mut f = mgmt_header(SUBTYPE_AUTH, bssid, own, bssid);
    f.extend_from_slice(&[0, 0, 1, 0, 0, 0]);
    f
}

/// Association request: SSID, the AP's rates (split 8 + extended), RSN.
pub fn assoc_req(
    bssid: &[u8; 6],
    own: &[u8; 6],
    ssid: &[u8],
    rates: &[u8],
    rsn_ie: &[u8],
) -> Vec<u8> {
    let mut f = mgmt_header(SUBTYPE_ASSOC_REQ, bssid, own, bssid);
    f.extend_from_slice(&le16(0x0401)); // ESS, short slot time
    f.extend_from_slice(&le16(10)); // listen interval
    f.push(0);
    f.push(ssid.len().min(32) as u8);
    f.extend_from_slice(&ssid[..ssid.len().min(32)]);
    let (first, rest) = rates.split_at(rates.len().min(8));
    f.push(1);
    f.push(first.len() as u8);
    f.extend_from_slice(first);
    if !rest.is_empty() {
        f.push(50);
        f.push(rest.len() as u8);
        f.extend_from_slice(rest);
    }
    f.extend_from_slice(rsn_ie);
    f
}

pub fn deauth_frame(bssid: &[u8; 6], own: &[u8; 6], reason: u16) -> Vec<u8> {
    let mut f = mgmt_header(SUBTYPE_DEAUTH, bssid, own, bssid);
    f.extend_from_slice(&le16(reason));
    f
}

/// A management frame from `bssid` to us: (subtype, body).
pub fn mgmt_from<'a>(f: &'a [u8], own: &[u8; 6], bssid: &[u8; 6]) -> Option<(u8, &'a [u8])> {
    if f.len() < 24 || (f[0] >> 2) & 3 != 0 || f[4..10] != own[..] || f[10..16] != bssid[..] {
        return None;
    }
    Some((f[0] >> 4, &f[24..]))
}

/// Authentication response body: the status (0 = success) for transaction 2.
pub fn auth_status(body: &[u8]) -> Option<u16> {
    if body.len() < 6 || body[2..4] != [2, 0] {
        return None;
    }
    Some(u16::from_le_bytes([body[4], body[5]]))
}

/// Association response body: (status, AID).
pub fn assoc_resp(body: &[u8]) -> Option<(u16, u16)> {
    if body.len() < 6 {
        return None;
    }
    Some((
        u16::from_le_bytes([body[2], body[3]]),
        u16::from_le_bytes([body[4], body[5]]) & 0x3FFF,
    ))
}

/// The payload of an 802.11 data frame from the AP (FromDS) after the
/// LLC/SNAP header: (EtherType, payload, source address).
pub fn data_payload<'a>(f: &'a [u8], bssid: &[u8; 6]) -> Option<(u16, &'a [u8], [u8; 6])> {
    if f.len() < 24 || (f[0] >> 2) & 3 != 2 || f[1] & 3 != 2 || f[10..16] != bssid[..] {
        return None;
    }
    let mut sa = [0u8; 6];
    sa.copy_from_slice(&f[16..22]);
    let mut h = 24;
    if f[0] & 0x80 != 0 {
        h += 2; // QoS control
    }
    if f[1] & 0x80 != 0 {
        h += 4; // HT control
    }
    // The hardware may pad the header to 4 bytes: find the LLC/SNAP.
    for pad in [0usize, 2] {
        let o = h + pad;
        if f.len() >= o + 8 && f[o..o + 6] == [0xAA, 0xAA, 0x03, 0, 0, 0] {
            let et = u16::from_be_bytes([f[o + 6], f[o + 7]]);
            return Some((et, &f[o + 8..], sa));
        }
    }
    None
}

/// An Ethernet frame (for 802.3 TX): DA, SA, EtherType, payload.
pub fn ethernet(da: &[u8; 6], sa: &[u8; 6], ethertype: u16, payload: &[u8]) -> Vec<u8> {
    let mut f = Vec::with_capacity(14 + payload.len());
    f.extend_from_slice(da);
    f.extend_from_slice(sa);
    f.extend_from_slice(&ethertype.to_be_bytes());
    f.extend_from_slice(payload);
    f
}

/// 802.11 status and reason codes worth naming.
pub fn status_text(code: u16) -> &'static str {
    match code {
        0 => "success",
        1 => "unspecified failure",
        10 => "capabilities not supported",
        12 => "denied for another reason",
        13 => "authentication algorithm not supported",
        17 => "the AP has too many stations",
        18 => "basic rates not supported",
        27 => "HT required (the AP is in 802.11n-only mode)",
        30 => "try again later",
        40 | 41 | 43 | 45 => "RSN element not accepted",
        104 => "VHT required",
        _ => "",
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(s: &str) -> Vec<u8> {
        let s: alloc::string::String = s.split_whitespace().collect();
        (0..s.len())
            .step_by(2)
            .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
            .collect()
    }

    #[test]
    fn sta_rec_matches_spec() {
        // W3-SPEC 2.2: AP 02:00:00:aa:bb:cc, 2.4 GHz, basic 0x000F, supp 0x0FFF.
        let ap = ApSta {
            mac: [0x02, 0, 0, 0xaa, 0xbb, 0xcc],
            channel: 6,
            aid: 0,
            basic_rates: 0x000F,
            supp_rates: 0x0FFF,
            rssi: -110,
        };
        let want = hex("00 01 05 00 01 00 00 00 00 00 14 00 02 00 01 00
             02 00 00 00 02 00 00 aa bb cc 03 00 15 00 0c 00
             0f 00 03 00 00 00 00 00 01 00 10 00 cf 3f 00 00
             00 00 00 00 00 00 00 00 07 00 0c 00 00 00 00 00
             00 00 00 00 0d 00 3c 00 01 01 04 00 00 00 00 00
             00 00 14 00 02 00 00 aa bb cc 00 00 00 00 00 00
             00 00 00 00 01 00 0c 00 00 01 01 01 00 00 00 00
             06 00 08 00 01 00 01 00 0d 00 08 00 00 00 00 00");
        assert_eq!(sta_rec_ap(&ap, STATE_NONE), want);
        let a = sta_rec_ap(&ApSta { aid: 3, ..ap }, STATE_ASSOC);
        assert_eq!(a.len(), 128);
        assert_eq!((a[0x12], a[0x1A], a[0x40]), (3, 1, 2)); // aid, extra_info, state
        assert_eq!(&a[0x60..0x62], &[3, 0]); // partial AID
        let own = sta_rec_own(&[0x02, 0, 0, 0xaa, 0xbb, 0xcc]);
        assert_eq!((own[1], own[2], own[5], own.len()), (19, 1, 0x0E, 8 + 52));
    }

    #[test]
    fn keys_bss_txd() {
        // W3-SPEC 7: the PTK message, 52 bytes.
        let k = sta_rec_key(WCID_AP, 0, 0, &[0x11; 16]);
        assert_eq!(
            &k[..20],
            &hex("00 01 01 00 01 00 00 00 11 00 2c 00 00 01 00 00 05 24 00 10")[..]
        );
        assert_eq!(k.len(), 52);
        let g = sta_rec_key(WCID_OWN, MUAR_OWN, 1, &[0x22; 16]);
        assert_eq!((g[1], g[5], g[18]), (19, 0x0E, 1));
        let b = bss_info_assoc(&[2, 0, 0, 0xaa, 0xbb, 0xcc], 6, 100, 1, false);
        assert_eq!(b.len(), 44);
        assert_eq!(
            (b[0x08], b[0x10], b[0x12], b[0x1A], b[0x1C], b[0x24]),
            (1, 0, 2, 100, 1, 15)
        );
        assert_eq!(
            bss_info_rlm(36, 3)[0x08..0x12],
            [36, 36, 0, 0, 2, 3, 1, 0, 0, 1]
        );
        assert_eq!(roc_acquire(1, 6, 2000).len(), 28);
        // W3-SPEC 3.2 examples: auth 30 bytes at 2.4 GHz; assoc 100 bytes at 5 GHz.
        let dw = |w: &[u8; 64], i: usize| {
            u32::from_le_bytes([w[4 * i], w[4 * i + 1], w[4 * i + 2], w[4 * i + 3]])
        };
        let a = txwi_mgmt(30, 1, SUBTYPE_AUTH, 6, 5, 0x1234_0000);
        let want = [
            0x2000003e, 0x80026001, 0x8000200b, 0x10007800, 0, 0, 0x00000004, 0x000bc000,
        ];
        for (i, &v) in want.iter().enumerate() {
            assert_eq!(dw(&a, i), v, "auth DW{}", i);
        }
        let s = txwi_mgmt(100, 1, SUBTYPE_ASSOC_REQ, 36, 6, 0);
        let want = [
            0x20000084u32,
            0x80026001,
            0x80002000,
            0x10007800,
            0,
            0,
            0x004b0004,
            0x0000c000,
        ];
        for (i, &v) in want.iter().enumerate() {
            assert_eq!(dw(&s, i), v, "assoc DW{}", i);
        }
        assert_eq!(&a[32..34], &[5, 0x80]);
        assert_eq!(&a[40..46], &[0, 0, 0x34, 0x12, 30, 0x80]);
        let d = txwi_data(135, 1, false, 7, 0);
        assert_eq!(
            (dw(&d, 0), dw(&d, 1), dw(&d, 2), dw(&d, 3)),
            (0x020000A7, 0x80008001, 0x20, 0x7800)
        );
        // TX free: one wcid pair, two tokens.
        let mut f = alloc::vec![0u8; 20];
        f[..4].copy_from_slice(&((6u32 << 27) | 20).to_le_bytes());
        f[8..12].copy_from_slice(&((1u32 << 31) | (1 << 14)).to_le_bytes());
        f[12..16].copy_from_slice(&(5u32 << 16).to_le_bytes());
        f[16..20].copy_from_slice(&((6u32 << 16) | (1 << 13)).to_le_bytes());
        assert_eq!(tx_free(&f), alloc::vec![(5, 0), (6, 1)]);
    }

    #[test]
    fn frames() {
        let ap = [2, 0, 0, 0xaa, 0xbb, 0xcc];
        let me = [0xf4, 0x28, 0x9d, 1, 0xdb, 0x17];
        let a = auth_frame(&ap, &me);
        assert_eq!(a.len(), 30);
        assert_eq!(
            (a[0], &a[4..10], &a[24..30]),
            (0xB0, &ap[..], &[0u8, 0, 1, 0, 0, 0][..])
        );
        let rates = [
            0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24, 0x30, 0x48, 0x60, 0x6c,
        ];
        let r = assoc_req(
            &ap,
            &me,
            b"Fios-AB12",
            &rates,
            &crate::wpa::rsn_ie_psk_ccmp(),
        );
        assert_eq!(r[0], 0);
        assert_eq!(&r[28..30], &[0, 9]);
        assert_eq!(rate_bitmaps(6, &rates), (0x000F, 0x0FFF));
        assert_eq!(
            rate_bitmaps(36, &[0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c]),
            (0x15, 0xFF)
        );
        // A response from the AP to us.
        let mut resp = alloc::vec![0x10, 0];
        resp.extend_from_slice(&[0, 0]);
        resp.extend_from_slice(&me);
        resp.extend_from_slice(&ap);
        resp.extend_from_slice(&ap);
        resp.extend_from_slice(&[0, 0]);
        resp.extend_from_slice(&[0x01, 0x04, 0, 0, 0x02, 0xC0]);
        let (st, body) = mgmt_from(&resp, &me, &ap).unwrap();
        assert_eq!((st, assoc_resp(body)), (SUBTYPE_ASSOC_RESP, Some((0, 2))));
        assert_eq!(auth_status(&[0, 0, 2, 0, 0, 0]), Some(0));
        // A QoS data frame from the AP carrying EAPOL.
        let mut d = alloc::vec![0x88, 0x02, 0, 0];
        d.extend_from_slice(&me);
        d.extend_from_slice(&ap);
        d.extend_from_slice(&ap);
        d.extend_from_slice(&[0, 0, 7, 0]);
        d.extend_from_slice(&[0xAA, 0xAA, 3, 0, 0, 0, 0x88, 0x8E, 1, 3]);
        let (et, payload, sa) = data_payload(&d, &ap).unwrap();
        assert_eq!((et, payload, sa), (0x888E, &[1u8, 3][..], ap));
        assert_eq!(ethernet(&ap, &me, 0x888E, &[9])[12..], [0x88, 0x8E, 9]);
    }
}
