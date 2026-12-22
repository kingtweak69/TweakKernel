//! WAV files to and from 48 kHz stereo Q23 frames.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use tweak_rt::audio::{RATE, to_q23};

fn u16at(b: &[u8], at: usize) -> usize {
    u16::from_le_bytes([b[at], b[at + 1]]) as usize
}
fn u32at(b: &[u8], at: usize) -> usize {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]]) as usize
}

pub fn parse(b: &[u8]) -> Result<Vec<[i32; 2]>, String> {
    if b.len() < 12 || &b[..4] != b"RIFF" || &b[8..12] != b"WAVE" {
        return Err("not a WAV file".into());
    }
    let (mut at, mut fmt, mut data) = (12, None, None);
    while at + 8 <= b.len() {
        let len = u32at(b, at + 4).min(b.len() - at - 8);
        let body = &b[at + 8..at + 8 + len];
        match &b[at..at + 4] {
            b"fmt " if len >= 16 => {
                // The extensible form keeps the real format in its GUID.
                let mut tag = u16at(body, 0);
                if tag == 0xFFFE && len >= 26 {
                    tag = u16at(body, 24);
                }
                fmt = Some((tag, u16at(body, 2), u32at(body, 4), u16at(body, 14)));
            }
            b"data" => data = Some(body),
            _ => {}
        }
        at += 8 + len + (len & 1);
    }
    let (tag, ch, rate, bits) = fmt.ok_or("no format in the WAV file")?;
    let data = data.ok_or("no sound in the WAV file")?;
    if ch == 0 || !(1000..=384_000).contains(&rate) {
        return Err("a WAV format that makes no sense".into());
    }
    let one: fn(&[u8]) -> i32 = match (tag, bits) {
        (1, 8) => |s| (s[0] as i32 - 128) << 16,
        (1, 16) => |s| (i16::from_le_bytes([s[0], s[1]]) as i32) << 8,
        (1, 24) => |s| i32::from_le_bytes([0, s[0], s[1], s[2]]) >> 8,
        (1, 32) => |s| i32::from_le_bytes([s[0], s[1], s[2], s[3]]) >> 8,
        (3, 32) => |s| to_q23(u32::from_le_bytes([s[0], s[1], s[2], s[3]])),
        _ => {
            return Err(format!(
                "WAV format {} with {} bits is not supported",
                tag, bits
            ));
        }
    };
    let bytes = bits / 8;
    let src: Vec<[i32; 2]> = data
        .chunks_exact(bytes * ch)
        .map(|f| {
            let l = one(f);
            [l, if ch > 1 { one(&f[bytes..]) } else { l }]
        })
        .collect();
    if rate == RATE as usize || src.is_empty() {
        return Ok(src);
    }
    // Another rate: between the two nearest frames.
    let n = src.len() as u64 * RATE as u64 / rate as u64;
    Ok((0..n)
        .map(|i| {
            let p = i * rate as u64 * 65536 / RATE as u64;
            let (k, x) = ((p >> 16) as usize, (p & 0xFFFF) as i64);
            let (a, b) = (src[k.min(src.len() - 1)], src[(k + 1).min(src.len() - 1)]);
            core::array::from_fn(|c| a[c] + (((b[c] - a[c]) as i64 * x) >> 16) as i32)
        })
        .collect())
}

/// A 24-bit WAV file.
pub fn make(f: &[[i32; 2]]) -> Vec<u8> {
    let bytes = (f.len() * 6) as u32;
    let mut o = Vec::with_capacity(44 + f.len() * 6);
    o.extend_from_slice(b"RIFF");
    o.extend_from_slice(&(36 + bytes).to_le_bytes());
    o.extend_from_slice(b"WAVEfmt ");
    o.extend_from_slice(&16u32.to_le_bytes());
    o.extend_from_slice(&1u16.to_le_bytes());
    o.extend_from_slice(&2u16.to_le_bytes());
    o.extend_from_slice(&RATE.to_le_bytes());
    o.extend_from_slice(&(RATE * 6).to_le_bytes());
    o.extend_from_slice(&6u16.to_le_bytes());
    o.extend_from_slice(&24u16.to_le_bytes());
    o.extend_from_slice(b"data");
    o.extend_from_slice(&bytes.to_le_bytes());
    for v in f.iter().flatten() {
        let v = (*v).clamp(-(1 << 23), (1 << 23) - 1);
        o.extend_from_slice(&v.to_le_bytes()[..3]);
    }
    o
}
