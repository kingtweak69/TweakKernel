//! 802.11 management frames, as a scan sees them: beacons and probe
//! responses, the network they describe (BSSID, name, channel, security).

use alloc::string::String;
use alloc::vec::Vec;

/// Security a network asks for, from its RSN / WPA elements.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Security {
    Open,
    Wep,
    /// WPA (version 1), PSK.
    Wpa,
    Wpa2Psk,
    /// WPA2 and WPA3 both accepted (transition mode).
    Wpa2Wpa3,
    Wpa3Sae,
    /// 802.1X (enterprise).
    Enterprise,
    /// WPA3 Enhanced Open (OWE).
    Owe,
}

impl Security {
    pub fn name(self) -> &'static str {
        match self {
            Security::Open => "open",
            Security::Wep => "WEP",
            Security::Wpa => "WPA",
            Security::Wpa2Psk => "WPA2",
            Security::Wpa2Wpa3 => "WPA2/WPA3",
            Security::Wpa3Sae => "WPA3",
            Security::Enterprise => "enterprise",
            Security::Owe => "OWE",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Bss {
    pub bssid: [u8; 6],
    /// The network name; empty for a hidden network.
    pub ssid: Vec<u8>,
    /// From the DS parameter set or HT operation element, if present.
    pub channel: Option<u8>,
    pub security: Security,
    pub beacon_interval: u16,
    /// Supported and extended rates as sent (500 kb/s units, 0x80 = basic).
    pub rates: Vec<u8>,
    /// The DTIM period from the TIM element (1 when absent).
    pub dtim: u8,
    /// The AP does WMM (QoS).
    pub wmm: bool,
}

impl Bss {
    /// The name for display: printable ASCII, others as `?`.
    pub fn ssid_text(&self) -> String {
        if self.ssid.is_empty() || self.ssid.iter().all(|&b| b == 0) {
            return "(hidden)".into();
        }
        match core::str::from_utf8(&self.ssid) {
            Ok(s) => s
                .chars()
                .map(|c| if c.is_control() { '?' } else { c })
                .collect(),
            Err(_) => self
                .ssid
                .iter()
                .map(|&b| {
                    if (0x20..0x7F).contains(&b) {
                        b as char
                    } else {
                        '?'
                    }
                })
                .collect(),
        }
    }
}

/// The elements in a frame body: (id, data), stopping at a truncated one.
pub fn elements(mut b: &[u8]) -> impl Iterator<Item = (u8, &[u8])> {
    core::iter::from_fn(move || {
        if b.len() < 2 || b.len() < 2 + b[1] as usize {
            return None;
        }
        let (id, len) = (b[0], b[1] as usize);
        let d = &b[2..2 + len];
        b = &b[2 + len..];
        Some((id, d))
    })
}

const OUI_IEEE: [u8; 3] = [0x00, 0x0F, 0xAC];
const OUI_MS: [u8; 3] = [0x00, 0x50, 0xF2];

/// AKM suite types (00-0F-AC:n) in an RSN element.
fn rsn_akms(rsn: &[u8]) -> Vec<u8> {
    // version 2, group cipher 4, pairwise count 2 + 4n, AKM count 2 + 4m.
    let mut akms = Vec::new();
    if rsn.len() < 8 {
        return akms;
    }
    let pc = u16::from_le_bytes([rsn[6], rsn[7]]) as usize;
    let a = 8 + 4 * pc;
    if rsn.len() < a + 2 {
        return akms;
    }
    let ac = u16::from_le_bytes([rsn[a], rsn[a + 1]]) as usize;
    for i in 0..ac {
        let o = a + 2 + 4 * i;
        if rsn.len() < o + 4 {
            break;
        }
        if rsn[o..o + 3] == OUI_IEEE {
            akms.push(rsn[o + 3]);
        }
    }
    akms
}

/// A beacon or probe response (the whole 802.11 frame, header first).
pub fn parse_beacon(f: &[u8]) -> Option<Bss> {
    if f.len() < 24 + 12 {
        return None;
    }
    let fc = u16::from_le_bytes([f[0], f[1]]);
    let (ftype, subtype) = ((fc >> 2) & 3, (fc >> 4) & 0xF);
    if ftype != 0 || !(subtype == 8 || subtype == 5) {
        return None;
    }
    let mut bssid = [0u8; 6];
    bssid.copy_from_slice(&f[16..22]);
    let body = &f[24..];
    let beacon_interval = u16::from_le_bytes([body[8], body[9]]);
    let cap = u16::from_le_bytes([body[10], body[11]]);
    let mut ssid = Vec::new();
    let mut channel = None;
    let mut rsn: Option<Vec<u8>> = None;
    let mut wpa1 = false;
    let mut rates = Vec::new();
    let mut dtim = 1;
    let mut wmm = false;
    for (id, d) in elements(&body[12..]) {
        match id {
            0 => ssid = d.to_vec(),
            3 if d.len() == 1 => channel = Some(d[0]),
            61 if !d.is_empty() && channel.is_none() => channel = Some(d[0]),
            48 => rsn = Some(rsn_akms(d)),
            221 if d.len() >= 4 && d[..3] == OUI_MS && d[3] == 1 => wpa1 = true,
            221 if d.len() >= 4 && d[..3] == OUI_MS && d[3] == 2 => wmm = true,
            1 | 50 => rates.extend_from_slice(d),
            5 if d.len() >= 2 && d[1] != 0 => dtim = d[1],
            _ => {}
        }
    }
    let security = match rsn {
        Some(akms) => {
            let psk = akms.iter().any(|&a| a == 2 || a == 6);
            let sae = akms.iter().any(|&a| a == 8 || a == 24);
            if psk && sae {
                Security::Wpa2Wpa3
            } else if sae {
                Security::Wpa3Sae
            } else if psk {
                Security::Wpa2Psk
            } else if akms.contains(&18) {
                Security::Owe
            } else {
                Security::Enterprise
            }
        }
        None if wpa1 => Security::Wpa,
        None if cap & 0x10 != 0 => Security::Wep,
        None => Security::Open,
    };
    Some(Bss {
        bssid,
        ssid,
        channel,
        security,
        beacon_interval,
        rates,
        dtim,
        wmm,
    })
}

/// Scan results, one per BSSID, with the strongest signal heard.
#[derive(Default)]
pub struct ScanList {
    pub entries: Vec<(Bss, i8)>,
}

impl ScanList {
    pub fn add(&mut self, b: Bss, rssi: i8) {
        if let Some(e) = self.entries.iter_mut().find(|e| e.0.bssid == b.bssid) {
            if rssi > e.1 {
                e.1 = rssi;
            }
            if e.0.ssid.is_empty() && !b.ssid.is_empty() {
                e.0.ssid = b.ssid;
            }
            if e.0.channel.is_none() {
                e.0.channel = b.channel;
            }
            return;
        }
        self.entries.push((b, rssi));
    }
    /// Strongest first.
    pub fn sorted(&self) -> Vec<&(Bss, i8)> {
        let mut v: Vec<_> = self.entries.iter().collect();
        v.sort_by_key(|e| core::cmp::Reverse(e.1));
        v
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn beacon(ssid: &[u8], cap: u16, extra: &[u8]) -> Vec<u8> {
        let mut f = vec![0x80, 0x00, 0, 0];
        f.extend_from_slice(&[0xFF; 6]); // DA
        f.extend_from_slice(&[0x02, 0x11, 0x22, 0x33, 0x44, 0x55]); // SA
        f.extend_from_slice(&[0x02, 0x11, 0x22, 0x33, 0x44, 0x55]); // BSSID
        f.extend_from_slice(&[0, 0]); // seq
        f.extend_from_slice(&[0; 8]); // timestamp
        f.extend_from_slice(&100u16.to_le_bytes());
        f.extend_from_slice(&cap.to_le_bytes());
        f.push(0);
        f.push(ssid.len() as u8);
        f.extend_from_slice(ssid);
        f.extend_from_slice(&[3, 1, 6]); // channel 6
        f.extend_from_slice(extra);
        f
    }

    fn rsn(akms: &[u8]) -> Vec<u8> {
        let mut d = vec![1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4];
        d.extend_from_slice(&(akms.len() as u16).to_le_bytes());
        for &a in akms {
            d.extend_from_slice(&[0x00, 0x0F, 0xAC, a]);
        }
        d.extend_from_slice(&[0, 0]);
        let mut e = vec![48, d.len() as u8];
        e.extend_from_slice(&d);
        e
    }

    #[test]
    fn beacons() {
        let b = parse_beacon(&beacon(b"Home", 0x11, &rsn(&[2]))).unwrap();
        assert_eq!(b.ssid_text(), "Home");
        assert_eq!(b.channel, Some(6));
        assert_eq!(b.security, Security::Wpa2Psk);
        assert_eq!(b.bssid, [0x02, 0x11, 0x22, 0x33, 0x44, 0x55]);
        assert_eq!(
            parse_beacon(&beacon(b"T", 0x11, &rsn(&[2, 8])))
                .unwrap()
                .security,
            Security::Wpa2Wpa3
        );
        assert_eq!(
            parse_beacon(&beacon(b"S", 0x11, &rsn(&[8])))
                .unwrap()
                .security,
            Security::Wpa3Sae
        );
        assert_eq!(
            parse_beacon(&beacon(b"E", 0x11, &rsn(&[1])))
                .unwrap()
                .security,
            Security::Enterprise
        );
        assert_eq!(
            parse_beacon(&beacon(b"O", 0x01, &[])).unwrap().security,
            Security::Open
        );
        assert_eq!(
            parse_beacon(&beacon(b"W", 0x11, &[])).unwrap().security,
            Security::Wep
        );
        let wpa = [221, 6, 0x00, 0x50, 0xF2, 1, 1, 0];
        assert_eq!(
            parse_beacon(&beacon(b"V", 0x11, &wpa)).unwrap().security,
            Security::Wpa
        );
        assert_eq!(
            parse_beacon(&beacon(b"", 0x01, &[])).unwrap().ssid_text(),
            "(hidden)"
        );
        // Not a beacon: a data frame.
        let mut d = beacon(b"X", 1, &[]);
        d[0] = 0x08;
        assert!(parse_beacon(&d).is_none());
        // Truncations never panic.
        let f = beacon(b"Home", 0x11, &rsn(&[2, 8]));
        for cut in 0..f.len() {
            let _ = parse_beacon(&f[..cut]);
        }
        let mut l = ScanList::default();
        let x = parse_beacon(&f).unwrap();
        l.add(x.clone(), -70);
        l.add(x, -50);
        assert_eq!(l.entries.len(), 1);
        assert_eq!(l.entries[0].1, -50);
    }
}
