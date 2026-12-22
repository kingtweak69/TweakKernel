//! Processes: exit, spawning native programs and Windows executables, and
//! waiting for them.

use alloc::vec::Vec;

use crate::error::check;
use crate::fs::File;
use crate::handle::{Handle, wait};
use crate::{Error, Result, sys};

pub fn exit(code: i32) -> ! {
    loop {
        unsafe {
            sys::call(sys::EXIT, code as i64 as u64, 0, 0);
        }
    }
}

pub fn id() -> u64 {
    unsafe { sys::call(sys::PROCESS_SELF, 0, 0, 0) as u64 }
}

/// How a child ended.
#[derive(Clone, Copy, Debug)]
pub struct ExitStatus {
    pub code: i64,
    /// 1 normal exit, 2 fault, 3 killed.
    pub reason: u32,
    /// Fault vector, when reason is 2.
    pub detail: u64,
}

impl ExitStatus {
    pub fn success(&self) -> bool {
        self.reason == 1 && self.code == 0
    }
}

pub struct Child {
    h: Handle,
}

impl Child {
    pub fn handle(&self) -> i64 {
        self.h.raw()
    }

    pub fn wait(&self) -> Result<ExitStatus> {
        wait(self.h.raw(), None)?;
        self.status().map(|s| s.unwrap())
    }

    /// `Ok(None)` while the child is still running.
    pub fn status(&self) -> Result<Option<ExitStatus>> {
        let mut info = sys::ExitInfo::default();
        let r = unsafe {
            sys::call(
                sys::EXIT_INFO,
                self.h.raw() as u64,
                &mut info as *mut _ as u64,
                core::mem::size_of::<sys::ExitInfo>() as u64,
            )
        };
        match check(r) {
            Ok(_) => Ok(Some(ExitStatus {
                code: info.status,
                reason: info.reason,
                detail: info.detail,
            })),
            Err(Error::State) => Ok(None),
            Err(e) => Err(e),
        }
    }

    pub fn kill(&self, code: i64) -> Result<()> {
        check(unsafe { sys::call(sys::PROCESS_TERMINATE, self.h.raw() as u64, code as u64, 0) })
            .map(|_| ())
    }

    /// Ends the process and every live process it started, directly or
    /// through its live descendants.
    pub fn kill_tree(&self, code: i64) -> Result<()> {
        check(unsafe {
            sys::call(sys::PROCESS_TERMINATE, self.h.raw() as u64, code as u64, sys::TERMINATE_TREE)
        })
        .map(|_| ())
    }
}

/// A native program launch: path, arguments, environment and the handles
/// for slots 0 (stdin), 1 (stdout), 2 (stderr), ... .
pub struct Command<'a> {
    path: &'a str,
    args: Vec<&'a str>,
    env: Vec<&'a str>,
    handles: [i64; 8],
    nhandles: usize,
}

impl<'a> Command<'a> {
    pub fn new(path: &'a str) -> Command<'a> {
        let name = path.rsplit(['/', '\\']).next().unwrap_or(path);
        Command {
            path,
            args: alloc::vec![name],
            env: Vec::new(),
            handles: [0; 8],
            nhandles: 0,
        }
    }

    pub fn arg(&mut self, a: &'a str) -> &mut Self {
        self.args.push(a);
        self
    }

    pub fn args(&mut self, a: &[&'a str]) -> &mut Self {
        self.args.extend_from_slice(a);
        self
    }

    pub fn env(&mut self, kv: &'a str) -> &mut Self {
        self.env.push(kv);
        self
    }

    /// Passes handle `h` (still owned by the caller) in slot `slot`.
    pub fn handle(&mut self, slot: usize, h: i64) -> &mut Self {
        if slot < 8 {
            self.handles[slot] = h;
            self.nhandles = self.nhandles.max(slot + 1);
        }
        self
    }

    pub fn spawn(&self) -> Result<Child> {
        let file = File::open(self.path)?;
        let block = |items: &[&str]| {
            let mut b = Vec::new();
            for s in items {
                b.extend_from_slice(s.as_bytes());
                b.push(0);
            }
            b
        };
        let args = block(&self.args);
        let env = block(&self.env);
        let mut name = [0u8; 16];
        let base = self.args[0].as_bytes();
        let n = core::cmp::min(base.len(), 15);
        name[..n].copy_from_slice(&base[..n]);
        let req = sys::Spawn {
            size: core::mem::size_of::<sys::Spawn>() as u32,
            version: 1,
            flags: 0,
            nhandles: self.nhandles as u32,
            args: args.as_ptr() as u64,
            args_len: args.len() as u64,
            env: env.as_ptr() as u64,
            env_len: env.len() as u64,
            handles: self.handles,
            rights: [0; 8],
            name,
        };
        let h = check(unsafe {
            sys::call(
                sys::PROCESS_SPAWN,
                file.handle() as u64,
                &req as *const _ as u64,
                core::mem::size_of::<sys::Spawn>() as u64,
            )
        })?;
        Ok(Child {
            h: unsafe { Handle::from_raw(h) },
        })
    }
}

/// An image section loaded from a Windows executable or DLL.
pub struct Image {
    h: Handle,
    pub info: sys::ImageInfo,
}

pub const IMAGE_DLL: u32 = 1;
pub const IMAGE_IMPORTS: u32 = 4;
pub const IMAGE_TLS: u32 = 8;

impl Image {
    pub fn load(path: &str) -> Result<Image> {
        let f = File::open(path)?;
        let h = check(unsafe { sys::call(sys::IMAGE_CREATE, f.handle() as u64, 0, 0) })?;
        let h = unsafe { Handle::from_raw(h) };
        let mut info = sys::ImageInfo::default();
        check(unsafe {
            sys::call(
                sys::IMAGE_QUERY,
                h.raw() as u64,
                &mut info as *mut _ as u64,
                64,
            )
        })?;
        Ok(Image { h, info })
    }

    /// Starts a Windows process from this image, optionally through a
    /// loader image that resolves its imports.
    pub fn run(&self, name: &str, loader: Option<&Image>) -> Result<Child> {
        let n = &name.as_bytes()[..core::cmp::min(name.len(), 15)];
        let h = check(unsafe {
            sys::call6(
                sys::PROCESS_CREATE_IMAGE,
                self.h.raw() as u64,
                n.as_ptr() as u64,
                n.len() as u64,
                loader.map(|l| l.h.raw()).unwrap_or(0) as u64,
                0,
                0,
            )
        })?;
        Ok(Child {
            h: unsafe { Handle::from_raw(h) },
        })
    }
}

/// Whether this thread runs before the others whenever it wakes (for work
/// that must not be late, such as sound). It loses that for a while if it
/// runs more than 50 ms without waiting. Ignored by kernels before 0.22.
pub fn set_urgent(on: bool) {
    unsafe {
        crate::sys::call(crate::sys::THREAD_URGENT, 0, on as u64, 0);
    }
}
