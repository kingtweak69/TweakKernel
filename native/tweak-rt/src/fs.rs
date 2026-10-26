//! Files on mounted volumes. Paths are `N:/dir/file` (volume N) or
//! volume-relative; both separators work and matching is
//! case-insensitive (FAT semantics). Read-only for now.

use alloc::string::String;
use alloc::vec::Vec;

use crate::error::check;
use crate::handle::Handle;
use crate::{Error, Result, sys};

/// Splits `"1:/a/b"` into (1, "/a/b"); a path without a prefix is on volume 0.
pub fn split_volume(path: &str) -> (u64, &str) {
    if let Some((v, rest)) = path.split_once(':')
        && let Ok(n) = v.parse::<u64>()
    {
        return (n, rest);
    }
    (0, path)
}

pub struct File {
    h: Handle,
    size: u64,
}

impl File {
    pub fn open(path: &str) -> Result<File> {
        let (vol, p) = split_volume(path);
        let p = p.trim_start_matches(['/', '\\']);
        if p.is_empty() {
            return Err(Error::Inval);
        }
        let h = check(unsafe {
            sys::call6(
                sys::FS_OPEN,
                vol,
                p.as_ptr() as u64,
                p.len() as u64,
                0,
                0,
                0,
            )
        })?;
        let h = unsafe { Handle::from_raw(h) };
        let mut info = sys::FileInfo::default();
        check(unsafe {
            sys::call(
                sys::FILE_QUERY,
                h.raw() as u64,
                &mut info as *mut _ as u64,
                0,
            )
        })?;
        Ok(File { h, size: info.size })
    }

    pub fn size(&self) -> u64 {
        self.size
    }

    pub fn handle(&self) -> i64 {
        self.h.raw()
    }

    pub fn read_at(&self, buf: &mut [u8], offset: u64) -> Result<usize> {
        let n = core::cmp::min(buf.len(), 1 << 20);
        let r = check(unsafe {
            sys::call6(
                sys::FILE_READ,
                self.h.raw() as u64,
                buf.as_mut_ptr() as u64,
                n as u64,
                offset,
                0,
                0,
            )
        })?;
        Ok(r as usize)
    }

    pub fn read_all(&self) -> Result<Vec<u8>> {
        let mut out = alloc::vec![0u8; self.size as usize];
        let mut off = 0usize;
        while off < out.len() {
            let n = self.read_at(&mut out[off..], off as u64)?;
            if n == 0 {
                break;
            }
            off += n;
        }
        out.truncate(off);
        Ok(out)
    }
}

pub fn read_to_string(path: &str) -> Result<String> {
    let bytes = File::open(path)?.read_all()?;
    String::from_utf8(bytes).map_err(|_| Error::Inval)
}

pub struct DirEntry {
    pub name: String,
    pub size: u64,
    pub is_dir: bool,
}

/// Lists a directory (`"0:/"` for a volume root).
pub fn read_dir(path: &str) -> Result<Vec<DirEntry>> {
    let (vol, p) = split_volume(path);
    let p = p.trim_matches(['/', '\\']);
    let mut out = Vec::new();
    let mut e = sys::DirEntry {
        size: 0,
        attr: 0,
        file_size: 0,
        name: [0; 256],
    };
    for i in 0.. {
        let r = check(unsafe {
            sys::call6(
                sys::FS_READDIR,
                vol,
                p.as_ptr() as u64,
                p.len() as u64,
                i,
                &mut e as *mut _ as u64,
                core::mem::size_of::<sys::DirEntry>() as u64,
            )
        })?;
        if r == 0 {
            break;
        }
        let len = e.name.iter().position(|&b| b == 0).unwrap_or(e.name.len());
        out.push(DirEntry {
            name: String::from_utf8_lossy(&e.name[..len]).into_owned(),
            size: e.file_size,
            is_dir: e.attr & 0x10 != 0,
        });
    }
    Ok(out)
}

pub struct Volume {
    pub index: u64,
    pub fs_type: u32,
    pub label: String,
    pub bytes: u64,
}

pub fn volumes() -> Vec<Volume> {
    let mut out = Vec::new();
    for index in 0..16u64 {
        let mut v = core::mem::MaybeUninit::<sys::VolumeInfo>::zeroed();
        let r = unsafe {
            sys::call(
                sys::VOLUME_INFO,
                index,
                v.as_mut_ptr() as u64,
                core::mem::size_of::<sys::VolumeInfo>() as u64,
            )
        };
        if r != 0 {
            break;
        }
        let v = unsafe { v.assume_init() };
        let len = v
            .label
            .iter()
            .position(|&b| b == 0)
            .unwrap_or(v.label.len());
        out.push(Volume {
            index,
            fs_type: v.fs_type,
            label: String::from_utf8_lossy(&v.label[..len]).into_owned(),
            bytes: v.sectors * 512,
        });
    }
    out
}
