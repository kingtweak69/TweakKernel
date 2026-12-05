//! WPA2-PSK (CCMP) for a station: the passphrase to PMK (PBKDF2-SHA1),
//! PTK derivation (the 802.11 PRF), EAPOL-Key frames and the supplicant's
//! side of the 4-way handshake, with the GTK unwrapped (AES key wrap,
//! RFC 3394). SHA-1, HMAC and AES-128 are here too, so the crate stays
//! dependency-free; checked against the IEEE 802.11 and RFC test vectors.

use alloc::vec::Vec;

// ------------------------------------------------------------------ SHA-1

pub fn sha1(data: &[u8]) -> [u8; 20] {
    let mut h: [u32; 5] = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0];
    let mut msg = data.to_vec();
    let bits = (data.len() as u64) * 8;
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&bits.to_be_bytes());
    for block in msg.chunks(64) {
        let mut w = [0u32; 80];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([
                block[4 * i],
                block[4 * i + 1],
                block[4 * i + 2],
                block[4 * i + 3],
            ]);
        }
        for i in 16..80 {
            w[i] = (w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16]).rotate_left(1);
        }
        let [mut a, mut b, mut c, mut d, mut e] = h;
        for (i, wi) in w.iter().enumerate() {
            let (f, k) = match i {
                0..=19 => ((b & c) | (!b & d), 0x5A827999),
                20..=39 => (b ^ c ^ d, 0x6ED9EBA1),
                40..=59 => ((b & c) | (b & d) | (c & d), 0x8F1BBCDC),
                _ => (b ^ c ^ d, 0xCA62C1D6),
            };
            let t = a
                .rotate_left(5)
                .wrapping_add(f)
                .wrapping_add(e)
                .wrapping_add(k)
                .wrapping_add(*wi);
            e = d;
            d = c;
            c = b.rotate_left(30);
            b = a;
            a = t;
        }
        for (x, y) in h.iter_mut().zip([a, b, c, d, e]) {
            *x = x.wrapping_add(y);
        }
    }
    let mut out = [0u8; 20];
    for (i, v) in h.iter().enumerate() {
        out[4 * i..4 * i + 4].copy_from_slice(&v.to_be_bytes());
    }
    out
}

pub fn hmac_sha1(key: &[u8], parts: &[&[u8]]) -> [u8; 20] {
    let mut k = [0u8; 64];
    if key.len() > 64 {
        k[..20].copy_from_slice(&sha1(key));
    } else {
        k[..key.len()].copy_from_slice(key);
    }
    let mut inner: Vec<u8> = k.iter().map(|b| b ^ 0x36).collect();
    for p in parts {
        inner.extend_from_slice(p);
    }
    let ih = sha1(&inner);
    let mut outer: Vec<u8> = k.iter().map(|b| b ^ 0x5C).collect();
    outer.extend_from_slice(&ih);
    sha1(&outer)
}

/// The PMK from a passphrase and SSID (PBKDF2-HMAC-SHA1, 4096 rounds).
pub fn psk(passphrase: &[u8], ssid: &[u8]) -> [u8; 32] {
    let mut out = [0u8; 32];
    for block in 1..=2u32 {
        let mut u = hmac_sha1(passphrase, &[ssid, &block.to_be_bytes()]);
        let mut t = u;
        for _ in 1..4096 {
            u = hmac_sha1(passphrase, &[&u]);
            for (x, y) in t.iter_mut().zip(u.iter()) {
                *x ^= y;
            }
        }
        let o = (block as usize - 1) * 20;
        let n = (32 - o).min(20);
        out[o..o + n].copy_from_slice(&t[..n]);
    }
    out
}

/// The 802.11 PRF (SHA-1) for `len` bytes.
pub fn prf(key: &[u8], label: &[u8], data: &[u8], len: usize) -> Vec<u8> {
    let mut out = Vec::new();
    let mut i = 0u8;
    while out.len() < len {
        out.extend_from_slice(&hmac_sha1(key, &[label, &[0], data, &[i]]));
        i += 1;
    }
    out.truncate(len);
    out
}

/// The PTK for CCMP: KCK (16), KEK (16), TK (16).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Ptk {
    pub kck: [u8; 16],
    pub kek: [u8; 16],
    pub tk: [u8; 16],
}

pub fn ptk(
    pmk: &[u8; 32],
    aa: &[u8; 6],
    spa: &[u8; 6],
    anonce: &[u8; 32],
    snonce: &[u8; 32],
) -> Ptk {
    let mut data = Vec::with_capacity(76);
    let (a1, a2) = if aa < spa { (aa, spa) } else { (spa, aa) };
    data.extend_from_slice(a1);
    data.extend_from_slice(a2);
    let (n1, n2) = if anonce < snonce {
        (anonce, snonce)
    } else {
        (snonce, anonce)
    };
    data.extend_from_slice(n1);
    data.extend_from_slice(n2);
    let k = prf(pmk, b"Pairwise key expansion", &data, 48);
    let mut p = Ptk {
        kck: [0; 16],
        kek: [0; 16],
        tk: [0; 16],
    };
    p.kck.copy_from_slice(&k[..16]);
    p.kek.copy_from_slice(&k[16..32]);
    p.tk.copy_from_slice(&k[32..48]);
    p
}

// ---------------------------------------------------------------- AES-128

const SBOX: [u8; 256] = {
    let mut s = [0u8; 256];
    let mut p: u8 = 1;
    let mut q: u8 = 1;
    loop {
        // p * 3 in GF(2^8); q / 3.
        p = p ^ (p << 1) ^ if p & 0x80 != 0 { 0x1B } else { 0 };
        q ^= q << 1;
        q ^= q << 2;
        q ^= q << 4;
        if q & 0x80 != 0 {
            q ^= 0x09;
        }
        let x = q ^ q.rotate_left(1) ^ q.rotate_left(2) ^ q.rotate_left(3) ^ q.rotate_left(4);
        s[p as usize] = x ^ 0x63;
        if p == 1 {
            break;
        }
    }
    s[0] = 0x63;
    s
};

const INV_SBOX: [u8; 256] = {
    let mut inv = [0u8; 256];
    let mut i = 0;
    while i < 256 {
        inv[SBOX[i] as usize] = i as u8;
        i += 1;
    }
    inv
};

fn xtime(x: u8) -> u8 {
    (x << 1) ^ if x & 0x80 != 0 { 0x1B } else { 0 }
}
fn mul(mut a: u8, mut b: u8) -> u8 {
    let mut r = 0;
    while b != 0 {
        if b & 1 != 0 {
            r ^= a;
        }
        a = xtime(a);
        b >>= 1;
    }
    r
}

/// AES-128 with its expanded key.
pub struct Aes128 {
    rk: [[u8; 16]; 11],
}

impl Aes128 {
    pub fn new(key: &[u8; 16]) -> Aes128 {
        let mut w = [[0u8; 4]; 44];
        for i in 0..4 {
            w[i].copy_from_slice(&key[4 * i..4 * i + 4]);
        }
        let mut rcon = 1u8;
        for i in 4..44 {
            let mut t = w[i - 1];
            if i % 4 == 0 {
                t = [
                    SBOX[t[1] as usize] ^ rcon,
                    SBOX[t[2] as usize],
                    SBOX[t[3] as usize],
                    SBOX[t[0] as usize],
                ];
                rcon = xtime(rcon);
            }
            for j in 0..4 {
                w[i][j] = w[i - 4][j] ^ t[j];
            }
        }
        let mut rk = [[0u8; 16]; 11];
        for r in 0..11 {
            for c in 0..4 {
                rk[r][4 * c..4 * c + 4].copy_from_slice(&w[4 * r + c]);
            }
        }
        Aes128 { rk }
    }

    pub fn encrypt(&self, b: &mut [u8; 16]) {
        xor(b, &self.rk[0]);
        for r in 1..11 {
            for x in b.iter_mut() {
                *x = SBOX[*x as usize];
            }
            shift_rows(b);
            if r != 10 {
                for c in 0..4 {
                    let col = [b[4 * c], b[4 * c + 1], b[4 * c + 2], b[4 * c + 3]];
                    for i in 0..4 {
                        b[4 * c + i] = mul(col[i], 2)
                            ^ mul(col[(i + 1) % 4], 3)
                            ^ col[(i + 2) % 4]
                            ^ col[(i + 3) % 4];
                    }
                }
            }
            xor(b, &self.rk[r]);
        }
    }

    pub fn decrypt(&self, b: &mut [u8; 16]) {
        xor(b, &self.rk[10]);
        for r in (0..10).rev() {
            inv_shift_rows(b);
            for x in b.iter_mut() {
                *x = INV_SBOX[*x as usize];
            }
            xor(b, &self.rk[r]);
            if r != 0 {
                for c in 0..4 {
                    let col = [b[4 * c], b[4 * c + 1], b[4 * c + 2], b[4 * c + 3]];
                    for i in 0..4 {
                        b[4 * c + i] = mul(col[i], 14)
                            ^ mul(col[(i + 1) % 4], 11)
                            ^ mul(col[(i + 2) % 4], 13)
                            ^ mul(col[(i + 3) % 4], 9);
                    }
                }
            }
        }
    }
}

fn xor(b: &mut [u8; 16], k: &[u8; 16]) {
    for (x, y) in b.iter_mut().zip(k) {
        *x ^= y;
    }
}
fn shift_rows(b: &mut [u8; 16]) {
    let t = *b;
    for c in 0..4 {
        for r in 0..4 {
            b[4 * c + r] = t[4 * ((c + r) % 4) + r];
        }
    }
}
fn inv_shift_rows(b: &mut [u8; 16]) {
    let t = *b;
    for c in 0..4 {
        for r in 0..4 {
            b[4 * ((c + r) % 4) + r] = t[4 * c + r];
        }
    }
}

/// AES key unwrap (RFC 3394); None when the integrity check fails.
pub fn aes_unwrap(kek: &[u8; 16], c: &[u8]) -> Option<Vec<u8>> {
    if c.len() < 24 || !c.len().is_multiple_of(8) {
        return None;
    }
    let n = c.len() / 8 - 1;
    let aes = Aes128::new(kek);
    let mut a = [0u8; 8];
    a.copy_from_slice(&c[..8]);
    let mut r: Vec<[u8; 8]> = c[8..].chunks(8).map(|x| x.try_into().unwrap()).collect();
    for j in (0..6).rev() {
        for i in (0..n).rev() {
            let t = (n * j + i + 1) as u64;
            let mut b = [0u8; 16];
            for (k, x) in t.to_be_bytes().iter().enumerate() {
                b[k] = a[k] ^ x;
            }
            b[8..].copy_from_slice(&r[i]);
            aes.decrypt(&mut b);
            a.copy_from_slice(&b[..8]);
            r[i].copy_from_slice(&b[8..]);
        }
    }
    if a != [0xA6; 8] {
        return None;
    }
    Some(r.concat())
}

// --------------------------------------------------------------- EAPOL-Key

/// Key information bits.
pub mod info {
    pub const VERSION_HMAC_SHA1_AES: u16 = 2;
    pub const PAIRWISE: u16 = 1 << 3;
    pub const INSTALL: u16 = 1 << 6;
    pub const ACK: u16 = 1 << 7;
    pub const MIC: u16 = 1 << 8;
    pub const SECURE: u16 = 1 << 9;
    pub const ENCRYPTED: u16 = 1 << 12;
}

/// An EAPOL-Key frame (the 802.1X body, from the version byte).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KeyFrame {
    pub info: u16,
    pub replay: [u8; 8],
    pub nonce: [u8; 32],
    pub mic: [u8; 16],
    pub data: Vec<u8>,
}

/// The EtherType of EAPOL.
pub const ETHERTYPE_EAPOL: u16 = 0x888E;

impl KeyFrame {
    /// Parses EAPOL (version, type 3 = Key, length, descriptor 2 = RSN).
    pub fn parse(b: &[u8]) -> Option<KeyFrame> {
        if b.len() < 99 || b[1] != 3 || b[4] != 2 {
            return None;
        }
        let len = u16::from_be_bytes([b[2], b[3]]) as usize;
        if b.len() < 4 + len || len < 95 {
            return None;
        }
        let dlen = u16::from_be_bytes([b[97], b[98]]) as usize;
        if 99 + dlen > 4 + len {
            return None;
        }
        let mut k = KeyFrame {
            info: u16::from_be_bytes([b[5], b[6]]),
            replay: b[9..17].try_into().ok()?,
            nonce: b[17..49].try_into().ok()?,
            mic: b[81..97].try_into().ok()?,
            data: b[99..99 + dlen].to_vec(),
        };
        if k.data.len() != dlen {
            k.data.truncate(dlen);
        }
        Some(k)
    }

    /// The frame's bytes, with the MIC field as given.
    pub fn build(&self) -> Vec<u8> {
        let body = 95 + self.data.len();
        let mut b = alloc::vec![0u8; 4 + body];
        b[0] = 1; // 802.1X-2001, as most APs expect
        b[1] = 3;
        b[2..4].copy_from_slice(&(body as u16).to_be_bytes());
        b[4] = 2;
        b[5..7].copy_from_slice(&self.info.to_be_bytes());
        b[7..9].copy_from_slice(&16u16.to_be_bytes()); // key length (CCMP)
        b[9..17].copy_from_slice(&self.replay);
        b[17..49].copy_from_slice(&self.nonce);
        b[81..97].copy_from_slice(&self.mic);
        b[97..99].copy_from_slice(&(self.data.len() as u16).to_be_bytes());
        b[99..].copy_from_slice(&self.data);
        b
    }
}

/// The MIC (HMAC-SHA1 truncated) over a frame whose MIC field is zero.
pub fn mic(kck: &[u8; 16], frame: &[u8]) -> [u8; 16] {
    let mut m = [0u8; 16];
    m.copy_from_slice(&hmac_sha1(kck, &[frame])[..16]);
    m
}

/// Checks a received frame's MIC.
pub fn mic_ok(kck: &[u8; 16], raw: &[u8]) -> bool {
    if raw.len() < 97 {
        return false;
    }
    let mut z = raw.to_vec();
    z[81..97].fill(0);
    let len = 4 + u16::from_be_bytes([raw[2], raw[3]]) as usize;
    mic(kck, &z[..len.min(z.len())])[..] == raw[81..97]
}

/// The group key in decrypted key data (the GTK KDE): (key index, key).
pub fn find_gtk(key_data: &[u8]) -> Option<(u8, Vec<u8>)> {
    let mut o = 0;
    while o + 2 <= key_data.len() {
        let (id, len) = (key_data[o], key_data[o + 1] as usize);
        if id == 0xDD && len == 0 {
            break; // padding
        }
        let d = key_data.get(o + 2..o + 2 + len)?;
        if id == 0xDD && len >= 6 && d[..4] == [0x00, 0x0F, 0xAC, 1] {
            return Some((d[4] & 3, d[6..].to_vec()));
        }
        o += 2 + len;
    }
    None
}

/// Where the supplicant's side of the 4-way handshake is.
#[derive(Debug, PartialEq, Eq)]
pub enum Step {
    /// Send this frame (message 2 or 4).
    Send(Vec<u8>),
    /// Send message 4, then install these keys: PTK, (GTK index, GTK).
    Done {
        msg4: Vec<u8>,
        tk: [u8; 16],
        gtk: Option<(u8, Vec<u8>)>,
    },
    /// Ignore this frame.
    Ignore,
}

/// The supplicant (station) side of the 4-way handshake with WPA2-PSK.
pub struct Supplicant {
    pub pmk: [u8; 32],
    pub aa: [u8; 6],
    pub spa: [u8; 6],
    pub snonce: [u8; 32],
    /// Our RSN element, as sent in the association request.
    pub rsn_ie: Vec<u8>,
    ptk: Option<Ptk>,
    replay: Option<[u8; 8]>,
}

/// The RSN element for WPA2-PSK with CCMP.
pub fn rsn_ie_psk_ccmp() -> Vec<u8> {
    alloc::vec![
        48, 20, 1, 0, // version 1
        0x00, 0x0F, 0xAC, 4, // group: CCMP
        1, 0, 0x00, 0x0F, 0xAC, 4, // pairwise: CCMP
        1, 0, 0x00, 0x0F, 0xAC, 2, // AKM: PSK
        0, 0, // capabilities
    ]
}

impl Supplicant {
    pub fn new(pmk: [u8; 32], aa: [u8; 6], spa: [u8; 6], snonce: [u8; 32]) -> Supplicant {
        Supplicant {
            pmk,
            aa,
            spa,
            snonce,
            rsn_ie: rsn_ie_psk_ccmp(),
            ptk: None,
            replay: None,
        }
    }

    /// Handles a received EAPOL frame; errors name what was wrong.
    pub fn handle(&mut self, raw: &[u8]) -> Result<Step, &'static str> {
        let Some(k) = KeyFrame::parse(raw) else {
            return Ok(Step::Ignore);
        };
        if k.info & info::ACK == 0 || k.info & info::PAIRWISE == 0 {
            return Ok(Step::Ignore);
        }
        if let Some(r) = self.replay
            && k.replay <= r
        {
            return Ok(Step::Ignore);
        }
        let version = k.info & 7;
        if version != info::VERSION_HMAC_SHA1_AES {
            return Err("the AP uses a key descriptor this driver lacks (not WPA2 CCMP)");
        }
        if k.info & info::MIC == 0 {
            // Message 1: derive the PTK, answer with our nonce and RSN IE.
            let ptk = ptk(&self.pmk, &self.aa, &self.spa, &k.nonce, &self.snonce);
            let mut m2 = KeyFrame {
                info: info::VERSION_HMAC_SHA1_AES | info::PAIRWISE | info::MIC,
                replay: k.replay,
                nonce: self.snonce,
                mic: [0; 16],
                data: self.rsn_ie.clone(),
            };
            let bytes = m2.build();
            m2.mic = mic(&ptk.kck, &bytes);
            self.ptk = Some(ptk);
            self.replay = Some(k.replay);
            return Ok(Step::Send(m2.build()));
        }
        // Message 3: check the MIC, unwrap the GTK, answer with message 4.
        let ptk = self.ptk.clone().ok_or("message 3 before message 1")?;
        if !mic_ok(&ptk.kck, raw) {
            return Err("message 3 MIC is wrong (is the password right?)");
        }
        if k.info & info::INSTALL == 0 {
            return Err("message 3 without the install bit");
        }
        self.replay = Some(k.replay);
        let gtk = if k.info & info::ENCRYPTED != 0 {
            let plain = aes_unwrap(&ptk.kek, &k.data).ok_or("could not unwrap the key data")?;
            find_gtk(&plain)
        } else {
            None
        };
        let mut m4 = KeyFrame {
            info: info::VERSION_HMAC_SHA1_AES | info::PAIRWISE | info::MIC | info::SECURE,
            replay: k.replay,
            nonce: [0; 32],
            mic: [0; 16],
            data: Vec::new(),
        };
        let bytes = m4.build();
        m4.mic = mic(&ptk.kck, &bytes);
        Ok(Step::Done {
            msg4: m4.build(),
            tk: ptk.tk,
            gtk,
        })
    }

    /// The group key handshake after association: the AP's message 1 of 2
    /// carries a new group key (routers change it every so often). Returns
    /// message 2 of 2 and the key to install; None for frames that are not
    /// one (or replays).
    pub fn handle_group(&mut self, raw: &[u8]) -> Result<Option<(Vec<u8>, (u8, Vec<u8>))>, &'static str> {
        let Some(k) = KeyFrame::parse(raw) else {
            return Ok(None);
        };
        if k.info & info::ACK == 0 || k.info & info::PAIRWISE != 0 || k.info & info::MIC == 0 {
            return Ok(None);
        }
        if let Some(r) = self.replay
            && k.replay <= r
        {
            return Ok(None);
        }
        let ptk = self.ptk.clone().ok_or("a group key before the 4-way handshake")?;
        if !mic_ok(&ptk.kck, raw) {
            return Err("group key message MIC is wrong");
        }
        if k.info & info::ENCRYPTED == 0 {
            return Err("group key message without encrypted key data");
        }
        let plain = aes_unwrap(&ptk.kek, &k.data).ok_or("could not unwrap the group key")?;
        let gtk = find_gtk(&plain).ok_or("group key message without a group key")?;
        self.replay = Some(k.replay);
        let mut m2 = KeyFrame {
            info: info::VERSION_HMAC_SHA1_AES | info::MIC | info::SECURE,
            replay: k.replay,
            nonce: [0; 32],
            mic: [0; 16],
            data: Vec::new(),
        };
        let bytes = m2.build();
        m2.mic = mic(&ptk.kck, &bytes);
        Ok(Some((m2.build(), gtk)))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(s: &str) -> Vec<u8> {
        (0..s.len())
            .step_by(2)
            .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
            .collect()
    }

    #[test]
    fn primitives() {
        assert_eq!(
            sha1(b"abc").to_vec(),
            hex("a9993e364706816aba3e25717850c26c9cd0d89d")
        );
        assert_eq!(
            sha1(b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").to_vec(),
            hex("84983e441c3bd26ebaae4aa1f95129e5e54670f1")
        );
        // RFC 2202 test 2.
        assert_eq!(
            hmac_sha1(b"Jefe", &[b"what do ya want for nothing?"]).to_vec(),
            hex("effcdf6ae5eb2fa2d27416d5f184df9c259a7c79")
        );
        // IEEE 802.11i annex H.4.
        assert_eq!(
            psk(b"password", b"IEEE").to_vec(),
            hex("f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e")
        );
        // FIPS-197 appendix C.1.
        let key: [u8; 16] = hex("000102030405060708090a0b0c0d0e0f").try_into().unwrap();
        let aes = Aes128::new(&key);
        let mut b: [u8; 16] = hex("00112233445566778899aabbccddeeff").try_into().unwrap();
        aes.encrypt(&mut b);
        assert_eq!(b.to_vec(), hex("69c4e0d86a7b0430d8cdb78070b4c55a"));
        aes.decrypt(&mut b);
        assert_eq!(b.to_vec(), hex("00112233445566778899aabbccddeeff"));
        // RFC 3394 4.1.
        let c = hex("1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5");
        assert_eq!(
            aes_unwrap(&key, &c).unwrap(),
            hex("00112233445566778899aabbccddeeff")
        );
        let mut bad = c.clone();
        bad[5] ^= 1;
        assert!(aes_unwrap(&key, &bad).is_none());
    }

    #[test]
    fn prf_vector() {
        // IEEE 802.11 annex J.3 (PRF test vector 1): key 0x0b*20, "prefix", "Hi There".
        let out = prf(&[0x0b; 20], b"prefix", b"Hi There", 64);
        assert_eq!(
            out,
            hex(
                "bcd4c650b30b9684951829e0d75f9d54b862175ed9f00606e17d8da35402ffee75df78c3d31e0f889f012120c0862beb67753e7439ae242edb8373698356cf5a"
            )
        );
    }

    /// A whole handshake against a simulated AP using the same functions
    /// the other way round.
    #[test]
    fn handshake() {
        let pmk = psk(b"correct horse", b"Home");
        let aa = [0x02, 0x11, 0x22, 0x33, 0x44, 0x55];
        let spa = [0xf4, 0x28, 0x9d, 0x01, 0xdb, 0x17];
        let anonce = [0x5A; 32];
        let snonce = [0x3C; 32];
        let mut s = Supplicant::new(pmk, aa, spa, snonce);
        let m1 = KeyFrame {
            info: info::VERSION_HMAC_SHA1_AES | info::PAIRWISE | info::ACK,
            replay: [0, 0, 0, 0, 0, 0, 0, 1],
            nonce: anonce,
            mic: [0; 16],
            data: Vec::new(),
        };
        let Step::Send(m2) = s.handle(&m1.build()).unwrap() else {
            panic!()
        };
        // The AP's side: same PTK, checks message 2's MIC.
        let p = ptk(&pmk, &aa, &spa, &anonce, &snonce);
        assert!(mic_ok(&p.kck, &m2));
        assert_eq!(KeyFrame::parse(&m2).unwrap().nonce, snonce);
        // Message 3 with a wrapped GTK KDE (key index 1).
        let mut kde = alloc::vec![0xDD, 22, 0x00, 0x0F, 0xAC, 1, 1, 0];
        kde.extend_from_slice(&[0x77; 16]);
        let wrapped = wrap(&p.kek, &kde);
        let mut m3 = KeyFrame {
            info: info::VERSION_HMAC_SHA1_AES
                | info::PAIRWISE
                | info::ACK
                | info::MIC
                | info::INSTALL
                | info::SECURE
                | info::ENCRYPTED,
            replay: [0, 0, 0, 0, 0, 0, 0, 2],
            nonce: anonce,
            mic: [0; 16],
            data: wrapped,
        };
        let raw = m3.build();
        m3.mic = mic(&p.kck, &raw);
        match s.handle(&m3.build()).unwrap() {
            Step::Done { msg4, tk, gtk } => {
                assert!(mic_ok(&p.kck, &msg4));
                assert_eq!(tk, p.tk);
                assert_eq!(gtk, Some((1, alloc::vec![0x77; 16])));
            }
            other => panic!("{:?}", other),
        }
        // Later the AP changes the group key (group handshake, key index 2).
        let mut kde2 = alloc::vec![0xDD, 22, 0x00, 0x0F, 0xAC, 1, 2, 0];
        kde2.extend_from_slice(&[0x99; 16]);
        let mut g1 = KeyFrame {
            info: info::VERSION_HMAC_SHA1_AES | info::ACK | info::MIC | info::SECURE | info::ENCRYPTED,
            replay: [0, 0, 0, 0, 0, 0, 0, 3],
            nonce: [0; 32],
            mic: [0; 16],
            data: wrap(&p.kek, &kde2),
        };
        let raw = g1.build();
        g1.mic = mic(&p.kck, &raw);
        let (g2, gtk2) = s.handle_group(&g1.build()).unwrap().unwrap();
        assert!(mic_ok(&p.kck, &g2));
        let g2k = KeyFrame::parse(&g2).unwrap();
        assert_eq!(g2k.replay, [0, 0, 0, 0, 0, 0, 0, 3]);
        assert_eq!(g2k.info & info::PAIRWISE, 0);
        assert_eq!(gtk2, (2, alloc::vec![0x99; 16]));
        // The same message again is a replay; a forged one fails its MIC.
        assert_eq!(s.handle_group(&g1.build()).unwrap(), None);
        let mut forged = g1.clone();
        forged.replay = [0, 0, 0, 0, 0, 0, 0, 4];
        assert!(s.handle_group(&forged.build()).is_err());
        // A wrong password: message 3's MIC fails.
        let mut s2 = Supplicant::new(psk(b"wrong", b"Home"), aa, spa, snonce);
        let _ = s2.handle(&m1.build()).unwrap();
        assert!(s2.handle(&m3.build()).is_err());
    }

    /// RFC 3394 wrap, for the test's AP side.
    fn wrap(kek: &[u8; 16], p: &[u8]) -> Vec<u8> {
        let aes = Aes128::new(kek);
        let n = p.len() / 8;
        let mut a = [0xA6u8; 8];
        let mut r: Vec<[u8; 8]> = p.chunks(8).map(|x| x.try_into().unwrap()).collect();
        for j in 0..6 {
            for i in 0..n {
                let mut b = [0u8; 16];
                b[..8].copy_from_slice(&a);
                b[8..].copy_from_slice(&r[i]);
                aes.encrypt(&mut b);
                let t = (n * j + i + 1) as u64;
                for (k, x) in t.to_be_bytes().iter().enumerate() {
                    a[k] = b[k] ^ x;
                }
                r[i].copy_from_slice(&b[8..]);
            }
        }
        let mut out = a.to_vec();
        out.extend(r.concat());
        out
    }
}
