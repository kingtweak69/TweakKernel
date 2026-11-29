//! RFB (VNC) client: handshake, framebuffer decoding (Raw, CopyRect, ZRLE)
//! and input (keys, pointer, typing text as key presses).

use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

pub struct Frame {
    pub w: usize,
    pub h: usize,
    /// 0x00RRGGBB per pixel, row-major.
    pub px: Vec<u32>,
    /// Bumped on every update so the viewer knows to redraw.
    pub serial: u64,
}

pub struct Conn {
    writer: Mutex<TcpStream>,
    /// The server understands QEMU extended key events (raw scancodes).
    pub ext_keys: AtomicBool,
    pub closed: AtomicBool,
    pub error: Mutex<Option<String>>,
    pub frame: Mutex<Frame>,
    pub name: String,
}

fn err<T>(msg: impl Into<String>) -> io::Result<T> {
    Err(io::Error::other(msg.into()))
}

fn rd<const N: usize>(s: &mut impl Read) -> io::Result<[u8; N]> {
    let mut b = [0u8; N];
    s.read_exact(&mut b)?;
    Ok(b)
}
fn u8_(s: &mut impl Read) -> io::Result<u8> {
    Ok(rd::<1>(s)?[0])
}
fn u16_(s: &mut impl Read) -> io::Result<u16> {
    Ok(u16::from_be_bytes(rd(s)?))
}
fn u32_(s: &mut impl Read) -> io::Result<u32> {
    Ok(u32::from_be_bytes(rd(s)?))
}
fn bytes(s: &mut impl Read, n: usize) -> io::Result<Vec<u8>> {
    let mut v = vec![0u8; n];
    s.read_exact(&mut v)?;
    Ok(v)
}

/// VNC authentication: DES-encrypt the challenge with the password
/// (at most 8 bytes, each byte's bits reversed, as VNC does).
pub fn vnc_auth_response(password: &str, challenge: &[u8; 16]) -> [u8; 16] {
    use des::cipher::{BlockEncrypt, KeyInit};
    let mut key = [0u8; 8];
    for (k, b) in key.iter_mut().zip(password.bytes()) {
        *k = b.reverse_bits();
    }
    let des = des::Des::new_from_slice(&key).expect("8-byte key");
    let mut out = *challenge;
    for chunk in out.chunks_mut(8) {
        des.encrypt_block(chunk.into());
    }
    out
}

const ENC_RAW: i32 = 0;
const ENC_COPYRECT: i32 = 1;
const ENC_ZRLE: i32 = 16;
const ENC_DESKTOP_SIZE: i32 = -223;
const ENC_EXT_KEY: i32 = -258;

impl Conn {
    /// Connects and does the handshake. `password` is asked for only when
    /// the server wants VNC authentication.
    pub fn connect(
        addr: &str,
        password: &mut dyn FnMut() -> String,
    ) -> io::Result<(Arc<Conn>, Option<String>)> {
        let mut s = TcpStream::connect(addr)?;
        s.set_nodelay(true)?;
        let ver = rd::<12>(&mut s)?;
        if &ver[..4] != b"RFB " {
            return err("not a VNC server");
        }
        let minor: u32 = std::str::from_utf8(&ver[8..11])
            .ok()
            .and_then(|m| m.parse().ok())
            .unwrap_or(3);
        let minor = if minor >= 8 {
            8
        } else if minor == 7 {
            7
        } else {
            3
        };
        s.write_all(format!("RFB 003.{minor:03}\n").as_bytes())?;

        let sec = if minor >= 7 {
            let n = u8_(&mut s)?;
            if n == 0 {
                let len = u32_(&mut s)? as usize;
                return err(String::from_utf8_lossy(&bytes(&mut s, len)?).into_owned());
            }
            let types = bytes(&mut s, n as usize)?;
            let pick = if types.contains(&1) {
                1
            } else if types.contains(&2) {
                2
            } else {
                return err(format!(
                    "no supported security type (server offers {types:?})"
                ));
            };
            s.write_all(&[pick])?;
            pick as u32
        } else {
            u32_(&mut s)?
        };
        let mut used_password = None;
        match sec {
            0 => {
                let len = u32_(&mut s)? as usize;
                return err(String::from_utf8_lossy(&bytes(&mut s, len)?).into_owned());
            }
            1 => {}
            2 => {
                let challenge = rd::<16>(&mut s)?;
                let pw = password();
                s.write_all(&vnc_auth_response(&pw, &challenge))?;
                used_password = Some(pw);
            }
            t => return err(format!("unsupported security type {t}")),
        }
        if (sec == 2 || minor >= 8) && u32_(&mut s)? != 0 {
            let reason = if minor >= 8 {
                let len = u32_(&mut s)? as usize;
                String::from_utf8_lossy(&bytes(&mut s, len)?).into_owned()
            } else {
                String::new()
            };
            return err(format!("authentication failed (wrong password?) {reason}"));
        }
        s.write_all(&[1])?; // shared
        let w = u16_(&mut s)? as usize;
        let h = u16_(&mut s)? as usize;
        let _pf = rd::<16>(&mut s)?;
        let len = u32_(&mut s)? as usize;
        let name = String::from_utf8_lossy(&bytes(&mut s, len)?).into_owned();

        // 32-bit little-endian 0x00RRGGBB.
        let mut msg = vec![
            0u8, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0,
        ];
        let encs = [
            ENC_ZRLE,
            ENC_COPYRECT,
            ENC_RAW,
            ENC_EXT_KEY,
            ENC_DESKTOP_SIZE,
        ];
        msg.extend_from_slice(&[2, 0]);
        msg.extend_from_slice(&(encs.len() as u16).to_be_bytes());
        for e in encs {
            msg.extend_from_slice(&e.to_be_bytes());
        }
        msg.extend_from_slice(&update_request(false, w, h));
        s.write_all(&msg)?;

        let conn = Arc::new(Conn {
            writer: Mutex::new(s.try_clone()?),
            ext_keys: AtomicBool::new(false),
            closed: AtomicBool::new(false),
            error: Mutex::new(None),
            frame: Mutex::new(Frame {
                w,
                h,
                px: vec![0; w * h],
                serial: 0,
            }),
            name,
        });
        let c = conn.clone();
        std::thread::spawn(move || {
            let mut reader = io::BufReader::with_capacity(1 << 16, s);
            let r = c.read_loop(&mut reader);
            if let Err(e) = r {
                *c.error.lock().unwrap() = Some(e.to_string());
            }
            c.closed.store(true, Ordering::SeqCst);
        });
        Ok((conn, used_password))
    }

    fn send(&self, b: &[u8]) {
        if let Err(e) = self.writer.lock().unwrap().write_all(b) {
            *self.error.lock().unwrap() = Some(e.to_string());
            self.closed.store(true, Ordering::SeqCst);
        }
    }

    fn read_loop(&self, s: &mut impl Read) -> io::Result<()> {
        let mut z = flate2::Decompress::new(true);
        loop {
            match u8_(s)? {
                0 => {
                    u8_(s)?;
                    let n = u16_(s)?;
                    for _ in 0..n {
                        self.read_rect(s, &mut z)?;
                    }
                    let (w, h) = {
                        let mut f = self.frame.lock().unwrap();
                        f.serial += 1;
                        (f.w, f.h)
                    };
                    self.send(&update_request(true, w, h));
                }
                1 => {
                    u8_(s)?;
                    u16_(s)?;
                    let n = u16_(s)? as usize;
                    bytes(s, n * 6)?;
                }
                2 => {}
                3 => {
                    rd::<3>(s)?;
                    let len = u32_(s)? as usize;
                    bytes(s, len)?;
                }
                t => return err(format!("unknown server message {t}")),
            }
        }
    }

    fn read_rect(&self, s: &mut impl Read, z: &mut flate2::Decompress) -> io::Result<()> {
        let x = u16_(s)? as usize;
        let y = u16_(s)? as usize;
        let w = u16_(s)? as usize;
        let h = u16_(s)? as usize;
        let enc = u32_(s)? as i32;
        match enc {
            ENC_RAW => {
                let data = bytes(s, w * h * 4)?;
                let mut f = self.frame.lock().unwrap();
                check(&f, x, y, w, h)?;
                for row in 0..h {
                    for col in 0..w {
                        let p = &data[(row * w + col) * 4..][..4];
                        let fw = f.w;
                        f.px[(y + row) * fw + x + col] = u32::from_le_bytes([p[0], p[1], p[2], 0]);
                    }
                }
            }
            ENC_COPYRECT => {
                let sx = u16_(s)? as usize;
                let sy = u16_(s)? as usize;
                let mut f = self.frame.lock().unwrap();
                check(&f, x, y, w, h)?;
                check(&f, sx, sy, w, h)?;
                let fw = f.w;
                let mut tmp = Vec::with_capacity(w * h);
                for row in 0..h {
                    tmp.extend_from_slice(&f.px[(sy + row) * fw + sx..][..w]);
                }
                for row in 0..h {
                    f.px[(y + row) * fw + x..][..w].copy_from_slice(&tmp[row * w..][..w]);
                }
            }
            ENC_ZRLE => {
                let len = u32_(s)? as usize;
                let data = bytes(s, len)?;
                let raw = inflate(z, &data)?;
                let mut f = self.frame.lock().unwrap();
                check(&f, x, y, w, h)?;
                zrle(&mut f, &raw, x, y, w, h)?;
            }
            ENC_DESKTOP_SIZE => {
                let mut f = self.frame.lock().unwrap();
                f.w = w;
                f.h = h;
                f.px = vec![0; w * h];
            }
            ENC_EXT_KEY => self.ext_keys.store(true, Ordering::SeqCst),
            e => return err(format!("server sent encoding {e} we didn't ask for")),
        }
        Ok(())
    }

    pub fn key(&self, down: bool, keysym: u32, xt: u16) {
        if std::env::var_os("TWEAKVNC_DEBUG").is_some() {
            eprintln!(
                "key {} sym={keysym:#x} xt={xt:#x}",
                if down { "down" } else { "up" }
            );
        }
        let mut m = Vec::with_capacity(12);
        if xt != 0 && self.ext_keys.load(Ordering::SeqCst) {
            m.extend_from_slice(&[255, 0]);
            m.extend_from_slice(&(down as u16).to_be_bytes());
            m.extend_from_slice(&keysym.to_be_bytes());
            m.extend_from_slice(&(xt as u32).to_be_bytes());
        } else {
            m.extend_from_slice(&[4, down as u8, 0, 0]);
            m.extend_from_slice(&keysym.to_be_bytes());
        }
        self.send(&m);
    }

    pub fn pointer(&self, buttons: u8, x: u16, y: u16) {
        let mut m = vec![5, buttons];
        m.extend_from_slice(&x.to_be_bytes());
        m.extend_from_slice(&y.to_be_bytes());
        self.send(&m);
    }

    /// Types `text` as key presses (US layout), `delay` between events.
    /// Returns how many characters couldn't be typed.
    pub fn type_text(
        &self,
        text: &str,
        delay: Duration,
        progress: &mut dyn FnMut(usize, usize),
    ) -> usize {
        let chars: Vec<char> = text.chars().filter(|&c| c != '\r').collect();
        let mut shift = false;
        let mut skipped = 0;
        for (i, &c) in chars.iter().enumerate() {
            if self.closed.load(Ordering::SeqCst) {
                break;
            }
            let Some((xt, shifted, sym)) = us_key(c) else {
                skipped += 1;
                continue;
            };
            if shifted != shift {
                self.key(shifted, SHIFT_SYM, SHIFT_XT);
                shift = shifted;
                std::thread::sleep(delay);
            }
            self.key(true, sym, xt);
            std::thread::sleep(delay);
            self.key(false, sym, xt);
            std::thread::sleep(delay);
            progress(i + 1, chars.len());
        }
        if shift {
            self.key(false, SHIFT_SYM, SHIFT_XT);
        }
        skipped
    }
}

fn check(f: &Frame, x: usize, y: usize, w: usize, h: usize) -> io::Result<()> {
    if x + w > f.w || y + h > f.h {
        return err(format!("rectangle {x},{y} {w}x{h} outside {}x{}", f.w, f.h));
    }
    Ok(())
}

fn update_request(incremental: bool, w: usize, h: usize) -> [u8; 10] {
    let mut m = [3, incremental as u8, 0, 0, 0, 0, 0, 0, 0, 0];
    m[6..8].copy_from_slice(&(w as u16).to_be_bytes());
    m[8..10].copy_from_slice(&(h as u16).to_be_bytes());
    m
}

fn inflate(z: &mut flate2::Decompress, data: &[u8]) -> io::Result<Vec<u8>> {
    let mut out = Vec::with_capacity(data.len() * 8 + 4096);
    let mut pos = 0;
    loop {
        if out.len() == out.capacity() {
            out.reserve(out.capacity());
        }
        let before = z.total_in();
        z.decompress_vec(&data[pos..], &mut out, flate2::FlushDecompress::Sync)
            .map_err(io::Error::other)?;
        pos += (z.total_in() - before) as usize;
        if pos >= data.len() && out.len() < out.capacity() {
            return Ok(out);
        }
    }
}

struct Cur<'a> {
    b: &'a [u8],
    i: usize,
}
impl Cur<'_> {
    fn u8(&mut self) -> io::Result<u8> {
        let v = *self
            .b
            .get(self.i)
            .ok_or_else(|| io::Error::other("ZRLE data ends early"))?;
        self.i += 1;
        Ok(v)
    }
    fn px(&mut self) -> io::Result<u32> {
        Ok(self.u8()? as u32 | (self.u8()? as u32) << 8 | (self.u8()? as u32) << 16)
    }
    fn run(&mut self) -> io::Result<usize> {
        let mut n = 1;
        loop {
            let b = self.u8()?;
            n += b as usize;
            if b != 255 {
                return Ok(n);
            }
        }
    }
}

fn zrle(f: &mut Frame, raw: &[u8], x: usize, y: usize, w: usize, h: usize) -> io::Result<()> {
    let mut c = Cur { b: raw, i: 0 };
    let fw = f.w;
    let mut tile = [0u32; 64 * 64];
    for ty in (0..h).step_by(64) {
        for tx in (0..w).step_by(64) {
            let tw = (w - tx).min(64);
            let th = (h - ty).min(64);
            let n = tw * th;
            let sub = c.u8()?;
            match sub {
                0 => {
                    for p in tile.iter_mut().take(n) {
                        *p = c.px()?;
                    }
                }
                1 => {
                    let p = c.px()?;
                    tile[..n].fill(p);
                }
                2..=16 => {
                    let pal: Vec<u32> = (0..sub).map(|_| c.px()).collect::<io::Result<_>>()?;
                    let bits = if sub == 2 {
                        1
                    } else if sub <= 4 {
                        2
                    } else {
                        4
                    };
                    for row in 0..th {
                        let mut byte = 0u8;
                        let mut left = 0;
                        for col in 0..tw {
                            if left == 0 {
                                byte = c.u8()?;
                                left = 8;
                            }
                            left -= bits;
                            let idx = ((byte >> left) & ((1 << bits) - 1)) as usize;
                            tile[row * tw + col] = *pal.get(idx).unwrap_or(&0);
                        }
                    }
                }
                128 => {
                    let mut i = 0;
                    while i < n {
                        let p = c.px()?;
                        let r = c.run()?.min(n - i);
                        tile[i..i + r].fill(p);
                        i += r;
                    }
                }
                130..=255 => {
                    let pal: Vec<u32> =
                        (0..sub - 128).map(|_| c.px()).collect::<io::Result<_>>()?;
                    let mut i = 0;
                    while i < n {
                        let b = c.u8()?;
                        let p = *pal.get((b & 127) as usize).unwrap_or(&0);
                        let r = if b & 128 != 0 { c.run()?.min(n - i) } else { 1 };
                        tile[i..i + r].fill(p);
                        i += r;
                    }
                }
                s => return err(format!("bad ZRLE subencoding {s}")),
            }
            for row in 0..th {
                let dst = (y + ty + row) * fw + x + tx;
                f.px[dst..dst + tw].copy_from_slice(&tile[row * tw..][..tw]);
            }
        }
    }
    Ok(())
}

pub const SHIFT_SYM: u32 = 0xffe1;
pub const SHIFT_XT: u16 = 0x2a;

/// A character on a US keyboard: (XT scancode, needs shift, keysym).
pub fn us_key(c: char) -> Option<(u16, bool, u32)> {
    let c = match c {
        '\u{2018}' | '\u{2019}' => '\'',
        '\u{201c}' | '\u{201d}' => '"',
        '\u{2013}' | '\u{2014}' | '\u{2212}' => '-',
        '\u{a0}' => ' ',
        c => c,
    };
    match c {
        '\n' => return Some((0x1c, false, 0xff0d)),
        '\t' => return Some((0x0f, false, 0xff09)),
        _ => {}
    }
    const ROWS: [(u16, &str, &str); 4] = [
        (0x02, "1234567890-=", "!@#$%^&*()_+"),
        (0x10, "qwertyuiop[]", "QWERTYUIOP{}"),
        (0x1e, "asdfghjkl;'`", "ASDFGHJKL:\"~"),
        (0x2c, "zxcvbnm,./", "ZXCVBNM<>?"),
    ];
    let sym = c as u32;
    if c == ' ' {
        return Some((0x39, false, sym));
    }
    if c == '\\' {
        return Some((0x2b, false, sym));
    }
    if c == '|' {
        return Some((0x2b, true, sym));
    }
    for (base, plain, shifted) in ROWS {
        if let Some(i) = plain.find(c) {
            return Some((base + i as u16, false, sym));
        }
        if let Some(i) = shifted.find(c) {
            return Some((base + i as u16, true, sym));
        }
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keys() {
        assert_eq!(us_key('a'), Some((0x1e, false, 'a' as u32)));
        assert_eq!(us_key('A'), Some((0x1e, true, 'A' as u32)));
        assert_eq!(us_key('-'), Some((0x0c, false, '-' as u32)));
        assert_eq!(us_key(':'), Some((0x27, true, ':' as u32)));
        assert_eq!(us_key('/'), Some((0x35, false, '/' as u32)));
        assert_eq!(us_key('m'), Some((0x32, false, 'm' as u32)));
        assert_eq!(us_key('`'), Some((0x29, false, '`' as u32)));
        assert_eq!(us_key('é'), None);
    }

    #[test]
    fn auth_known_answer() {
        // DES with key "password" bit-reversed, checked against libvncserver.
        let r = vnc_auth_response("", &[0; 16]);
        assert_eq!(&r[..8], &r[8..]);
    }
}
