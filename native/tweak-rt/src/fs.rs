//! Files on mounted volumes. Paths are `N:/dir/file` (volume N) or
//! relative to the root volume; both separators work and matching is
//! case-insensitive. FAT volumes are read-only; TweakFS volumes (the native
//! root) are writable, and every change is one atomic, durable commit.
//! TweakFS volumes also keep snapshots: whole-volume restore points that
//! cost nothing until files change, and can be rolled back to now or at the
//! next boot.

use alloc::string::String;
use alloc::vec::Vec;

use crate::error::check;
use crate::handle::Handle;
use crate::{Error, Result, sys};

/// The volume the system booted from (`TWEAKOS_ROOT`), 0 if unknown.
pub fn root_volume() -> u64 {
    crate::start::var("TWEAKOS_ROOT")
        .and_then(|v| v.parse().ok())
        .unwrap_or(0)
}

/// Splits `"1:/a/b"` into (1, "/a/b"); a path without a prefix is on the
/// root volume.
pub fn split_volume(path: &str) -> (u64, &str) {
    if let Some((v, rest)) = path.split_once(':')
        && let Ok(n) = v.parse::<u64>()
    {
        return (n, rest);
    }
    (root_volume(), path)
}

fn vol_path(path: &str) -> (u64, &str) {
    let (vol, p) = split_volume(path);
    (vol, p.trim_matches(['/', '\\']))
}

pub struct File {
    h: Handle,
    size: u64,
}

impl File {
    pub fn open(path: &str) -> Result<File> {
        File::open_with(path, 0)
    }

    /// Creates (or truncates) a file for writing.
    pub fn create(path: &str) -> Result<File> {
        File::open_with(
            path,
            sys::OPEN_WRITE | sys::OPEN_CREATE | sys::OPEN_TRUNCATE,
        )
    }

    /// Opens with `sys::OPEN_*` flags.
    pub fn open_with(path: &str, flags: u64) -> Result<File> {
        let (vol, p) = vol_path(path);
        if p.is_empty() {
            return Err(Error::Inval);
        }
        let h = check(unsafe {
            sys::call6(
                sys::FS_OPEN,
                vol,
                p.as_ptr() as u64,
                p.len() as u64,
                flags,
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

    /// Writes all of `buf` at `offset`, at most 1 MiB per (atomic) call.
    pub fn write_at(&mut self, buf: &[u8], offset: u64) -> Result<()> {
        let mut done = 0usize;
        while done < buf.len() {
            let n = core::cmp::min(buf.len() - done, 1 << 20);
            check(unsafe {
                sys::call6(
                    sys::FILE_WRITE,
                    self.h.raw() as u64,
                    buf[done..].as_ptr() as u64,
                    n as u64,
                    offset + done as u64,
                    0,
                    0,
                )
            })?;
            done += n;
        }
        self.size = core::cmp::max(self.size, offset + buf.len() as u64);
        Ok(())
    }

    /// Appends at the current end of the file.
    pub fn append(&mut self, buf: &[u8]) -> Result<()> {
        let end = self.refresh_size()?;
        self.write_at(buf, end)
    }

    pub fn set_len(&mut self, size: u64) -> Result<()> {
        check(unsafe { sys::call(sys::FILE_SET_SIZE, self.h.raw() as u64, size, 0) })?;
        self.size = size;
        Ok(())
    }

    pub fn refresh_size(&mut self) -> Result<u64> {
        let mut info = sys::FileInfo::default();
        check(unsafe {
            sys::call(
                sys::FILE_QUERY,
                self.h.raw() as u64,
                &mut info as *mut _ as u64,
                0,
            )
        })?;
        self.size = info.size;
        Ok(info.size)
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
    let (vol, p) = vol_path(path);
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

pub fn create_dir(path: &str) -> Result<()> {
    let (vol, p) = vol_path(path);
    check(unsafe { sys::call(sys::FS_MKDIR, vol, p.as_ptr() as u64, p.len() as u64) }).map(|_| ())
}

/// Removes a file or an empty directory.
pub fn remove(path: &str) -> Result<()> {
    let (vol, p) = vol_path(path);
    check(unsafe { sys::call(sys::FS_REMOVE, vol, p.as_ptr() as u64, p.len() as u64) }).map(|_| ())
}

/// Renames within one volume (a file may replace a file).
pub fn rename(from: &str, to: &str) -> Result<()> {
    let (va, a) = vol_path(from);
    let (vb, b) = vol_path(to);
    if va != vb {
        return Err(Error::Inval);
    }
    check(unsafe {
        sys::call6(
            sys::FS_RENAME,
            va,
            a.as_ptr() as u64,
            a.len() as u64,
            b.as_ptr() as u64,
            b.len() as u64,
            0,
        )
    })
    .map(|_| ())
}

pub fn stat(path: &str) -> Result<sys::Stat> {
    let (vol, p) = vol_path(path);
    let mut st = sys::Stat::default();
    check(unsafe {
        sys::call6(
            sys::FS_STAT,
            vol,
            p.as_ptr() as u64,
            p.len() as u64,
            &mut st as *mut _ as u64,
            32,
            0,
        )
    })?;
    Ok(st)
}

/// Copies a file (possibly across volumes); returns the bytes copied.
pub fn copy(from: &str, to: &str) -> Result<u64> {
    let src = File::open(from)?;
    let mut dst = File::create(to)?;
    let mut buf = alloc::vec![0u8; 256 << 10];
    let mut off = 0u64;
    loop {
        let n = src.read_at(&mut buf, off)?;
        if n == 0 {
            break;
        }
        dst.write_at(&buf[..n], off)?;
        off += n as u64;
    }
    Ok(off)
}

pub struct Volume {
    pub index: u64,
    pub fs_type: u32,
    pub label: String,
    pub bytes: u64,
    pub writable: bool,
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
            writable: v.flags & 1 == 0,
        });
    }
    out
}

/// A snapshot of a TweakFS volume.
pub struct Snapshot {
    pub id: u64,
    pub name: String,
    pub generation: u64,
    /// Seconds since the Unix epoch (0: unknown).
    pub time: u64,
    /// 4 KiB blocks it referenced when taken.
    pub blocks: u64,
    /// The volume rolls back to it at the next boot.
    pub scheduled: bool,
    /// The fallback of a running boot trial: boots it still allows before
    /// rolling back.
    pub trial: Option<u32>,
}

pub fn snapshots(vol: u64) -> Result<Vec<Snapshot>> {
    let mut out = Vec::new();
    let mut s = sys::Snapshot::default();
    for i in 0.. {
        let r = check(unsafe {
            sys::call6(
                sys::FS_SNAPSHOT_LIST,
                vol,
                i,
                &mut s as *mut _ as u64,
                core::mem::size_of::<sys::Snapshot>() as u64,
                0,
                0,
            )
        })?;
        if r == 0 {
            break;
        }
        let len = s.name.iter().position(|&b| b == 0).unwrap_or(s.name.len());
        out.push(Snapshot {
            id: s.id,
            name: String::from_utf8_lossy(&s.name[..len]).into_owned(),
            generation: s.generation,
            time: s.time,
            blocks: s.blocks,
            scheduled: s.flags & sys::SNAPSHOT_SCHEDULED != 0,
            trial: (s.flags & sys::SNAPSHOT_TRIAL != 0).then_some((s.flags >> 8) & 0xFF),
        });
    }
    Ok(out)
}

/// The snapshot called `name` (case-insensitive).
pub fn find_snapshot(vol: u64, name: &str) -> Result<Snapshot> {
    snapshots(vol)?
        .into_iter()
        .find(|s| s.name.eq_ignore_ascii_case(name))
        .ok_or(Error::NoEnt)
}

/// Takes a snapshot of the whole volume; returns its id.
pub fn create_snapshot(vol: u64, name: &str) -> Result<u64> {
    let r = check(unsafe {
        sys::call(
            sys::FS_SNAPSHOT_CREATE,
            vol,
            name.as_ptr() as u64,
            name.len() as u64,
        )
    })?;
    Ok(r as u64)
}

pub fn delete_snapshot(vol: u64, id: u64) -> Result<()> {
    check(unsafe { sys::call(sys::FS_SNAPSHOT_DELETE, vol, id, 0) }).map(|_| ())
}

/// Makes the volume what it was when the snapshot was taken. Fails with
/// `State` while any file on the volume is open.
pub fn rollback(vol: u64, id: u64) -> Result<()> {
    check(unsafe { sys::call(sys::FS_SNAPSHOT_ROLLBACK, vol, id, 0) }).map(|_| ())
}

/// Rolls back at the next boot, before anything runs; `None` cancels.
pub fn rollback_at_boot(vol: u64, id: Option<u64>) -> Result<()> {
    check(unsafe {
        sys::call(
            sys::FS_SNAPSHOT_ROLLBACK,
            vol,
            id.unwrap_or(0),
            sys::ROLLBACK_AT_BOOT,
        )
    })
    .map(|_| ())
}

/// Starts a boot trial (after a risky change such as an update): the next
/// `boots` boots (1..8) run normally, and if none of them calls
/// [`confirm_boot`] the boot after them rolls back to snapshot `id`.
/// `None` ends a running trial.
pub fn trial(vol: u64, id: Option<u64>, boots: u32) -> Result<()> {
    check(unsafe {
        sys::call6(
            sys::FS_SNAPSHOT_ROLLBACK,
            vol,
            id.unwrap_or(0),
            sys::ROLLBACK_TRIAL,
            boots as u64,
            0,
            0,
        )
    })
    .map(|_| ())
}

/// This boot works: ends a running trial. True when one was running.
pub fn confirm_boot(vol: u64) -> Result<bool> {
    check(unsafe { sys::call(sys::FS_BOOT_CONFIRM, vol, 0, 0) }).map(|r| r == 1)
}
