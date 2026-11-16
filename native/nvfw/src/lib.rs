//! NVIDIA GPU firmware files, as TweakOS's `gpu` driver reads them: the
//! GSP-FMC image the FSP boots on Hopper/Blackwell (an ELF32 container of
//! hash, signature, public key and image) and the GSP-RM ELF64. Pure code
//! with no I/O, so the host tests run it on real firmware files.
//!
//! The FMC checks follow what Linux's nouveau driver accepts
//! (nvkm/subdev/gsp/gh100.c, MIT): the exact ELF header, six sections,
//! PROGBITS with fixed flags except the string table, every section inside
//! the file, and a CRC-32 in `sh_info` when it is non-zero.

#![cfg_attr(not(test), no_std)]

extern crate alloc;

pub mod boot;
pub mod chan;
pub mod mmu;
pub mod rpc;

/// CRC-32 (IEEE 802.3), as `sh_info` holds it.
pub fn crc32(data: &[u8]) -> u32 {
    let mut crc = !0u32;
    for &b in data {
        crc ^= b as u32;
        for _ in 0..8 {
            crc = if crc & 1 != 0 {
                (crc >> 1) ^ 0xEDB8_8320
            } else {
                crc >> 1
            };
        }
    }
    !crc
}

fn le16(b: &[u8], at: usize) -> Option<u16> {
    Some(u16::from_le_bytes(b.get(at..at + 2)?.try_into().ok()?))
}
fn le32(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(b.get(at..at + 4)?.try_into().ok()?))
}
fn le64(b: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_le_bytes(b.get(at..at + 8)?.try_into().ok()?))
}

/// The ELF header every FMC image has (52 bytes; nouveau's `elf_header`).
pub const FMC_ELF_HEADER: [u8; 52] = [
    0x7f, b'E', b'L', b'F', 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, //
    0, 0, 0, 0, 1, 0, 0, 0, // e_type, e_machine, e_version
    0, 0, 0, 0, 0, 0, 0, 0, // e_entry, e_phoff
    52, 0, 0, 0, 0, 0, 0, 0, // e_shoff, e_flags
    52, 0, 0, 0, // e_ehsize, e_phentsize
    0, 0, 40, 0, // e_phnum, e_shentsize
    6, 0, 1, 0, // e_shnum, e_shstrndx
];
const SHT_PROGBITS: u32 = 1;
const SHT_STRTAB: u32 = 3;
const SHF_STRINGS: u32 = 0x20;
/// SHF_MASKPROC | SHF_MASKOS | SHF_OS_NONCONFORMING | SHF_ALLOC
pub const FMC_SHF_FLAGS: u32 = 0xF000_0000 | 0x0FF0_0000 | 0x100 | 0x2;

#[derive(Debug, PartialEq, Eq)]
pub enum FmcError {
    Header,
    Section(u32),
    Crc(u32),
    Missing(&'static str),
    Sizes,
}

/// The parts of a valid FMC image.
#[derive(Debug)]
pub struct Fmc<'a> {
    pub hash: &'a [u8],
    pub signature: &'a [u8],
    pub public_key: &'a [u8],
    pub image: &'a [u8],
}

impl<'a> Fmc<'a> {
    pub fn parse(elf: &'a [u8]) -> Result<Fmc<'a>, FmcError> {
        if elf.len() < 52 || elf[..52] != FMC_ELF_HEADER {
            return Err(FmcError::Header);
        }
        let shoff = 52usize;
        let shnum = 6usize;
        let begin = shoff + shnum * 40;
        if begin > elf.len() {
            return Err(FmcError::Header);
        }
        let sh = |i: usize, f: usize| le32(elf, shoff + i * 40 + f).unwrap_or(0);
        for i in 1..shnum {
            let (ty, flags, off, size, info) = (
                sh(i, 4),
                sh(i, 8),
                sh(i, 16) as usize,
                sh(i, 20) as usize,
                sh(i, 28),
            );
            let ok_kind = if i == 1 {
                ty == SHT_STRTAB && flags == SHF_STRINGS
            } else {
                ty == SHT_PROGBITS && flags == FMC_SHF_FLAGS
            };
            if !ok_kind || off < begin || off.checked_add(size).is_none_or(|e| e > elf.len()) {
                return Err(FmcError::Section(i as u32));
            }
            if info != 0 && crc32(&elf[off..off + size]) != info {
                return Err(FmcError::Crc(i as u32));
            }
        }
        let names = {
            let (off, size) = (sh(1, 16) as usize, sh(1, 20) as usize);
            &elf[off..off + size]
        };
        let find = |name: &'static str| -> Result<&'a [u8], FmcError> {
            for i in 1..shnum {
                let n = sh(i, 0) as usize;
                let s = names.get(n..).unwrap_or(&[]);
                let end = s.iter().position(|&c| c == 0).unwrap_or(s.len());
                if &s[..end] == name.as_bytes() {
                    let (off, size) = (sh(i, 16) as usize, sh(i, 20) as usize);
                    return Ok(&elf[off..off + size]);
                }
            }
            Err(FmcError::Missing(name))
        };
        Ok(Fmc {
            hash: find("hash")?,
            signature: find("signature")?,
            public_key: find("publickey")?,
            image: find("image")?,
        })
    }

    /// Blackwell (GB20x) FSP chain-of-trust sizes: 48-byte hash, 97-byte
    /// public key, 96-byte signature (nouveau fsp/gb202.c).
    pub fn check_gb20x(&self) -> Result<(), FmcError> {
        if self.hash.len() == 48 && self.public_key.len() == 97 && self.signature.len() == 96 {
            Ok(())
        } else {
            Err(FmcError::Sizes)
        }
    }
}

/// An ELF64 file's section table, read through a callback (the GSP-RM
/// image is 60+ MB; only its headers are read).
pub struct Elf64Sections {
    pub count: u16,
    shoff: u64,
    shentsize: u16,
    names_off: u64,
    names_size: u64,
}

#[derive(Debug, PartialEq, Eq)]
pub enum ElfError {
    Header,
    Read,
}

pub struct Section {
    pub offset: u64,
    pub size: u64,
}

impl Elf64Sections {
    pub fn new(
        read: &mut dyn FnMut(u64, &mut [u8]) -> bool,
        file_size: u64,
    ) -> Result<Elf64Sections, ElfError> {
        let mut h = [0u8; 64];
        if !read(0, &mut h) {
            return Err(ElfError::Read);
        }
        if h[..4] != [0x7f, b'E', b'L', b'F'] || h[4] != 2 || h[5] != 1 {
            return Err(ElfError::Header);
        }
        let shoff = le64(&h, 40).ok_or(ElfError::Header)?;
        let shentsize = le16(&h, 58).ok_or(ElfError::Header)?;
        let count = le16(&h, 60).ok_or(ElfError::Header)?;
        let shstrndx = le16(&h, 62).ok_or(ElfError::Header)?;
        if shentsize < 64 || count == 0 || shstrndx >= count {
            return Err(ElfError::Header);
        }
        let end = shoff
            .checked_add(count as u64 * shentsize as u64)
            .ok_or(ElfError::Header)?;
        if end > file_size {
            return Err(ElfError::Header);
        }
        let mut s = Elf64Sections {
            count,
            shoff,
            shentsize,
            names_off: 0,
            names_size: 0,
        };
        let names = s.header(read, shstrndx)?;
        if names
            .offset
            .checked_add(names.size)
            .is_none_or(|e| e > file_size)
        {
            return Err(ElfError::Header);
        }
        s.names_off = names.offset;
        s.names_size = names.size;
        Ok(s)
    }

    fn header(
        &self,
        read: &mut dyn FnMut(u64, &mut [u8]) -> bool,
        i: u16,
    ) -> Result<Section, ElfError> {
        let mut e = [0u8; 64];
        if !read(self.shoff + i as u64 * self.shentsize as u64, &mut e) {
            return Err(ElfError::Read);
        }
        Ok(Section {
            offset: le64(&e, 24).ok_or(ElfError::Header)?,
            size: le64(&e, 32).ok_or(ElfError::Header)?,
        })
    }

    /// The section called `name`, if any.
    pub fn find(
        &self,
        read: &mut dyn FnMut(u64, &mut [u8]) -> bool,
        name: &str,
    ) -> Result<Option<Section>, ElfError> {
        for i in 1..self.count {
            let mut e = [0u8; 64];
            if !read(self.shoff + i as u64 * self.shentsize as u64, &mut e) {
                return Err(ElfError::Read);
            }
            let n = le32(&e, 0).ok_or(ElfError::Header)? as u64;
            if n + name.len() as u64 >= self.names_size {
                continue;
            }
            let mut buf = [0u8; 64];
            let want = name.len() + 1;
            if want > buf.len() || !read(self.names_off + n, &mut buf[..want]) {
                continue;
            }
            if &buf[..name.len()] == name.as_bytes() && buf[name.len()] == 0 {
                return Ok(Some(Section {
                    offset: le64(&e, 24).unwrap_or(0),
                    size: le64(&e, 32).unwrap_or(0),
                }));
            }
        }
        Ok(None)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A synthetic FMC image laid out like NVIDIA's.
    fn fmc(hash: usize, key: usize, sig: usize, img: usize) -> Vec<u8> {
        let names = b"\0.shstrtab\0hash\0signature\0publickey\0image\0";
        let name_at = |n: &str| {
            names
                .windows(n.len() + 1)
                .position(|w| &w[..n.len()] == n.as_bytes() && w[n.len()] == 0)
                .unwrap() as u32
        };
        let mut f = FMC_ELF_HEADER.to_vec();
        let begin = 52 + 6 * 40;
        f.resize(begin, 0);
        let mut data = Vec::new();
        let mut secs = Vec::new();
        let mut add = |name: &str, bytes: Vec<u8>, ty: u32, flags: u32, data: &mut Vec<u8>| {
            let off = begin + data.len();
            let crc = if ty == SHT_PROGBITS { crc32(&bytes) } else { 0 };
            secs.push((
                name_at(name),
                ty,
                flags,
                off as u32,
                bytes.len() as u32,
                crc,
            ));
            data.extend(bytes);
        };
        add(
            ".shstrtab",
            names.to_vec(),
            SHT_STRTAB,
            SHF_STRINGS,
            &mut data,
        );
        add(
            "hash",
            (0..hash).map(|i| i as u8).collect(),
            SHT_PROGBITS,
            FMC_SHF_FLAGS,
            &mut data,
        );
        add(
            "signature",
            vec![0x5a; sig],
            SHT_PROGBITS,
            FMC_SHF_FLAGS,
            &mut data,
        );
        add(
            "publickey",
            vec![0x33; key],
            SHT_PROGBITS,
            FMC_SHF_FLAGS,
            &mut data,
        );
        add(
            "image",
            (0..img).map(|i| (i * 7) as u8).collect(),
            SHT_PROGBITS,
            FMC_SHF_FLAGS,
            &mut data,
        );
        for (i, (n, ty, fl, off, size, crc)) in secs.iter().enumerate() {
            let at = 52 + (i + 1) * 40;
            f[at..at + 4].copy_from_slice(&n.to_le_bytes());
            f[at + 4..at + 8].copy_from_slice(&ty.to_le_bytes());
            f[at + 8..at + 12].copy_from_slice(&fl.to_le_bytes());
            f[at + 16..at + 20].copy_from_slice(&off.to_le_bytes());
            f[at + 20..at + 24].copy_from_slice(&size.to_le_bytes());
            f[at + 28..at + 32].copy_from_slice(&crc.to_le_bytes());
        }
        f.extend(data);
        f
    }

    #[test]
    fn crc_reference() {
        assert_eq!(crc32(b"123456789"), 0xCBF4_3926);
    }

    #[test]
    fn synthetic_fmc() {
        let f = fmc(48, 97, 96, 4096);
        let p = Fmc::parse(&f).unwrap();
        assert_eq!(
            (
                p.hash.len(),
                p.public_key.len(),
                p.signature.len(),
                p.image.len()
            ),
            (48, 97, 96, 4096)
        );
        assert!(p.check_gb20x().is_ok());
        assert_eq!(
            Fmc::parse(&fmc(32, 97, 96, 16)).unwrap().check_gb20x(),
            Err(FmcError::Sizes)
        );
        // A changed image byte breaks its CRC; a changed header is refused.
        let mut bad = f.clone();
        let last = bad.len() - 1;
        bad[last] ^= 1;
        assert_eq!(Fmc::parse(&bad).unwrap_err(), FmcError::Crc(5));
        let mut bad = f.clone();
        bad[48] = 7;
        assert_eq!(Fmc::parse(&bad).unwrap_err(), FmcError::Header);
        assert_eq!(Fmc::parse(&f[..200]).unwrap_err(), FmcError::Header);
        assert!(matches!(
            Fmc::parse(&f[..f.len() - 1]).unwrap_err(),
            FmcError::Section(_)
        ));
        // Every truncation and single-byte change is either refused or still valid.
        for cut in (0..f.len()).step_by(37) {
            let _ = Fmc::parse(&f[..cut]);
        }
        for i in (0..f.len()).step_by(3) {
            let mut m = f.clone();
            m[i] = m[i].wrapping_add(0x41);
            let _ = Fmc::parse(&m);
        }
    }

    fn firmware(rel: &str) -> Option<Vec<u8>> {
        let dir = std::env::var("NVFW_DIR").unwrap_or_else(|_| {
            concat!(env!("CARGO_MANIFEST_DIR"), "/../../build/firmware/nvidia").into()
        });
        std::fs::read(format!("{dir}/{rel}")).ok()
    }

    /// NVIDIA's own files (scripts/fetch-nvidia-firmware.sh), when present.
    #[test]
    fn real_gb202_fmc() {
        let Some(f) = firmware("gb202/gsp/fmc-570.144.bin") else {
            eprintln!("nvfw: no downloaded firmware; skipping");
            return;
        };
        let p = Fmc::parse(&f).expect("NVIDIA's FMC parses");
        p.check_gb20x().expect("GB20x chain-of-trust sizes");
        assert!(p.image.len() > 4096);
    }

    #[test]
    fn real_gsp_rm_sections() {
        let Some(f) = firmware("ga102/gsp/gsp-570.144.bin") else {
            return;
        };
        let mut read = |off: u64, buf: &mut [u8]| {
            let (o, n) = (off as usize, buf.len());
            if o + n > f.len() {
                return false;
            }
            buf.copy_from_slice(&f[o..o + n]);
            true
        };
        let s = Elf64Sections::new(&mut read, f.len() as u64).expect("GSP-RM is an ELF64");
        let img = s.find(&mut read, ".fwimage").unwrap().expect(".fwimage");
        assert!(img.size > 1 << 20);
        let sig = s
            .find(&mut read, ".fwsignature_gb20x")
            .unwrap()
            .expect("GB20x signature");
        assert!(sig.size > 0);
        assert!(s.find(&mut read, ".no-such-section").unwrap().is_none());
    }
}
