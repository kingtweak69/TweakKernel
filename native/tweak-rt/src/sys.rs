//! Raw TweakKernel syscalls (native ABI 2). Numbers and structures mirror
//! `include/tweak/syscall.h`; nothing here allocates.

use core::arch::asm;

pub const DEBUG: u64 = 0;
pub const EXIT: u64 = 2;
pub const TICKS: u64 = 5;
pub const SLEEP: u64 = 6;
pub const CLOSE: u64 = 16;
pub const WAIT_ONE: u64 = 24;
pub const HANDLE_INFO: u64 = 32;
pub const EXIT_INFO: u64 = 33;
pub const PROCESS_SELF: u64 = 34;
pub const PROCESS_TERMINATE: u64 = 35;
pub const TERMINATE_TREE: u64 = 1;
pub const MEM_INFO: u64 = 110;
pub const THREAD_URGENT: u64 = 112;
pub const VM_RESERVE: u64 = 36;
pub const VM_COMMIT: u64 = 37;
pub const VM_PROTECT: u64 = 40;
pub const ABI_INFO: u64 = 47;
pub const WAIT_MULTIPLE: u64 = 49;
pub const FILE_READ: u64 = 63;
pub const FILE_QUERY: u64 = 65;
pub const VOLUME_INFO: u64 = 71;
pub const FS_OPEN: u64 = 72;
pub const FS_READDIR: u64 = 73;
pub const IMAGE_CREATE: u64 = 74;
pub const IMAGE_QUERY: u64 = 75;
pub const PROCESS_CREATE_IMAGE: u64 = 78;
pub const PROCESS_SPAWN: u64 = 79;
pub const PIPE_CREATE: u64 = 80;
pub const PIPE_READ: u64 = 81;
pub const PIPE_WRITE: u64 = 82;
pub const INPUT_OPEN: u64 = 83;
pub const INPUT_READ: u64 = 84;
pub const DISPLAY_INFO: u64 = 85;
pub const DISPLAY_MAP: u64 = 86;
pub const FILE_WRITE: u64 = 64;
pub const FS_MKDIR: u64 = 87;
pub const FS_REMOVE: u64 = 88;
pub const FS_RENAME: u64 = 89;
pub const FILE_SET_SIZE: u64 = 90;
pub const FS_STAT: u64 = 91;
pub const FS_SNAPSHOT_CREATE: u64 = 92;
pub const FS_SNAPSHOT_LIST: u64 = 93;
pub const FS_SNAPSHOT_DELETE: u64 = 94;
pub const FS_SNAPSHOT_ROLLBACK: u64 = 95;
pub const ROLLBACK_AT_BOOT: u64 = 1;
pub const ROLLBACK_TRIAL: u64 = 2;
pub const FS_BOOT_CONFIRM: u64 = 96;
pub const CLOCK_WALL: u64 = 97;
pub const CLOCK_ADJUST: u64 = 107;
pub const KERNEL_UPDATE: u64 = 108; // 0.20.2
pub const REBOOT: u64 = 109; // 0.20.2
pub const INPUT_INFO: u64 = 98;
pub const KLOG_READ: u64 = 99;
pub const PCI_INFO: u64 = 100;
pub const PCI_CLAIM: u64 = 101;
pub const PCI_COMMAND: u64 = 102;
pub const PCI_MAP_BAR: u64 = 103;
pub const DMA_ALLOC: u64 = 104;
pub const DMA_PHYS: u64 = 105;
pub const PCI_CONFIG_READ: u64 = 106;
pub const SNAPSHOT_SCHEDULED: u32 = 1;
pub const SNAPSHOT_TRIAL: u32 = 2;

pub const OPEN_WRITE: u64 = 1;
pub const OPEN_CREATE: u64 = 2;
pub const OPEN_TRUNCATE: u64 = 4;
pub const OPEN_EXCLUSIVE: u64 = 8;
pub const FS_TWEAKFS: u32 = 0x7F5;

pub const WAIT_TIMEOUT: i64 = 0x102;
pub const WAIT_INFINITE: u64 = !0;
pub const PROT_READ: u64 = 1;
pub const PROT_WRITE: u64 = 2;
pub const VM_COMMIT_FLAG: u64 = 1;

/// One SYSCALL: rax = number, rdi rsi rdx r10 r8 r9 = arguments.
///
/// # Safety
/// The caller passes arguments that are valid for the call (pointers to
/// memory of the documented size).
#[inline(always)]
pub unsafe fn call6(n: u64, a0: u64, a1: u64, a2: u64, a3: u64, a4: u64, a5: u64) -> i64 {
    let ret: i64;
    unsafe {
        asm!("syscall",
            inlateout("rax") n as i64 => ret,
            in("rdi") a0, in("rsi") a1, in("rdx") a2, in("r10") a3, in("r8") a4, in("r9") a5,
            lateout("rcx") _, lateout("r11") _,
            options(nostack));
    }
    ret
}

/// # Safety
/// As [`call6`].
#[inline(always)]
pub unsafe fn call(n: u64, a0: u64, a1: u64, a2: u64) -> i64 {
    unsafe { call6(n, a0, a1, a2, 0, 0, 0) }
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ExitInfo {
    pub size: u32,
    pub reason: u32,
    pub status: i64,
    pub detail: u64,
    pub id: u64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Spawn {
    pub size: u32,
    pub version: u32,
    pub flags: u32,
    pub nhandles: u32,
    pub args: u64,
    pub args_len: u64,
    pub env: u64,
    pub env_len: u64,
    pub handles: [i64; 8],
    pub rights: [u32; 8],
    pub name: [u8; 16],
}

#[repr(C)]
pub struct Startup {
    pub size: u32,
    pub version: u32,
    pub pid: u64,
    pub image_base: u64,
    pub image_size: u64,
    pub stack_base: u64,
    pub stack_size: u64,
    pub argc: u32,
    pub envc: u32,
    pub argv: *const *const u8,
    pub envp: *const *const u8,
    pub nhandles: u32,
    pub flags: u32,
    pub handles: [i64; 8],
    pub reserved: [u64; 4],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct FileInfo {
    pub size: u64,
    pub capacity: u64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct VolumeInfo {
    pub size: u32,
    pub version: u32,
    pub fs_type: u32,
    pub flags: u32,
    pub sectors: u64,
    pub cluster_bytes: u64,
    pub device: u32,
    pub partition: u32,
    pub label: [u8; 24],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct DirEntry {
    pub size: u32,
    pub attr: u32,
    pub file_size: u64,
    pub name: [u8; 256],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct ImageInfo {
    pub size: u32,
    pub version: u32,
    pub image_base: u64,
    pub image_size: u64,
    pub stack_reserve: u64,
    pub stack_commit: u64,
    pub entry_rva: u32,
    pub flags: u32,
    pub subsystem: u16,
    pub sections: u16,
    pub characteristics: u16,
    pub dll_characteristics: u16,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct KeyEvent {
    pub usage: u16,
    pub pressed: u8,
    pub mods: u8,
    pub time: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct DisplayInfo {
    pub size: u32,
    pub version: u32,
    pub width: u32,
    pub height: u32,
    pub pitch: u32,
    pub format: u32,
    pub bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Stat {
    pub size: u32,
    pub kind: u32, // 1 file, 2 directory
    pub bytes: u64,
    pub mtime: u64,
    pub id: u64,
}

/// FS_SNAPSHOT_LIST record.
#[repr(C)]
pub struct Snapshot {
    pub size: u32,
    pub flags: u32,
    pub id: u64,
    pub generation: u64,
    pub time: u64,
    pub blocks: u64,
    pub name: [u8; 64],
}

impl Default for Snapshot {
    fn default() -> Snapshot {
        Snapshot {
            size: 0,
            flags: 0,
            id: 0,
            generation: 0,
            time: 0,
            blocks: 0,
            name: [0; 64],
        }
    }
}

const _: () = assert!(core::mem::size_of::<Stat>() == 32);
const _: () = assert!(core::mem::size_of::<Snapshot>() == 104);
const _: () = assert!(core::mem::size_of::<Spawn>() == 160);
const _: () = assert!(core::mem::size_of::<Startup>() == 176);
const _: () = assert!(core::mem::size_of::<DirEntry>() == 272);
const _: () = assert!(core::mem::size_of::<VolumeInfo>() == 64);
const _: () = assert!(core::mem::size_of::<ImageInfo>() == 64);
const _: () = assert!(core::mem::size_of::<KeyEvent>() == 8);

pub const INPUT_KEYBOARD: u64 = 0;
pub const INPUT_POINTER: u64 = 1;
pub const BUTTON_LEFT: u8 = 1;
pub const BUTTON_RIGHT: u8 = 2;
pub const BUTTON_MIDDLE: u8 = 4;

/// INPUT_READ on a pointer handle: relative motion (x right, y down),
/// wheel steps and the buttons held after the event.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PointerEvent {
    pub dx: i32,
    pub dy: i32,
    pub wheel: i16,
    pub buttons: u8,
    /// POINTER_* (0.20.2; 0 before).
    pub flags: u8,
    pub time: u32,
}

/// PointerEvent::flags: dx and dy are a position, 0..=POINTER_ABS_MAX
/// across the screen (a USB tablet), not motion.
pub const POINTER_ABSOLUTE: u8 = 1;
pub const POINTER_ABS_MAX: i32 = 32767;

const _: () = assert!(core::mem::size_of::<PointerEvent>() == 16);
const _: () = assert!(core::mem::size_of::<DisplayInfo>() == 32);
