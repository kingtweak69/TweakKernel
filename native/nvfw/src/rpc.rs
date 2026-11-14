//! GSP-RM's message queues (stage 2b): the RPCs the CPU sends and the
//! messages GSP-RM answers with, as Linux's nouveau speaks them for
//! firmware 570.144 (nvkm/subdev/gsp/rm/r535/rpc.c, r535/gsp.c,
//! r570/gsp.c and r570/nvrm/*.h; MIT).
//!
//! Both queues live in the shared memory `boot::shared_init` lays out: a
//! page of PTEs, the command queue (ours to write), the status queue
//! (GSP-RM's). Each queue starts with a page holding its tx header (and,
//! 32 bytes in, the rx header the *other* side uses to say how far it has
//! read), then `msgCount` 4 KiB entries. A message is one or more entries:
//!
//! - element header, 48 bytes: auth tag (16), AAD (16), checksum, sequence,
//!   element count, pad;
//! - RPC header, 32 bytes: version 0x03000000, signature "CPRV", length
//!   (RPC header + payload), function, result, private result, sequence,
//!   spare;
//! - the payload.
//!
//! Pure: everything works on byte slices, so the host tests cover it.

use alloc::vec;
use alloc::vec::Vec;

use crate::boot::{PAGE, QUEUE_SIZE, SHM_PTE_BYTES};

pub const ELEM_HDR: usize = 48;
pub const RPC_HDR: usize = 32;
/// The largest message: 16 entries.
pub const MAX_ELEMS: usize = 16;

// r570/nvrm/rpcfn.h
pub const FN_CONTINUATION_RECORD: u32 = 71;
pub const FN_GSP_SET_SYSTEM_INFO: u32 = 72;
pub const FN_SET_REGISTRY: u32 = 73;
// r570/nvrm/msgfn.h
pub const EV_GSP_INIT_DONE: u32 = 0x1001;
pub const EV_RUN_CPU_SEQUENCER: u32 = 0x1002;
pub const EV_POST_EVENT: u32 = 0x1003;
pub const EV_OS_ERROR_LOG: u32 = 0x1006;
pub const EV_LIBOS_PRINT: u32 = 0x100C;

const CMDQ: usize = SHM_PTE_BYTES;
const STATQ: usize = SHM_PTE_BYTES + QUEUE_SIZE;
// Header offsets inside a queue's first page.
const TX_MSG_COUNT: usize = 12;
const TX_WRITE_PTR: usize = 16;
const TX_ENTRY_OFF: usize = 28;
const RX_READ_PTR: usize = 32;

fn rd32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn wr32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

/// One message, padded to whole 4 KiB entries, checksummed: the XOR of its
/// 64-bit words (checksum field zero), folded to 32 bits
/// (r535_gsp_cmdq_push).
pub fn element(sequence: u32, function: u32, payload: &[u8]) -> Vec<u8> {
    let len = (ELEM_HDR + RPC_HDR + payload.len()).div_ceil(PAGE) * PAGE;
    let mut m = vec![0u8; len];
    wr32(&mut m, 36, sequence);
    wr32(&mut m, 40, (len / PAGE) as u32);
    let r = ELEM_HDR;
    wr32(&mut m, r, 0x0300_0000);
    wr32(&mut m, r + 4, u32::from_be_bytes(*b"CPRV"));
    wr32(&mut m, r + 8, (RPC_HDR + payload.len()) as u32);
    wr32(&mut m, r + 12, function);
    wr32(&mut m, r + 16, 0xFFFF_FFFF);
    wr32(&mut m, r + 20, 0xFFFF_FFFF);
    m[r + RPC_HDR..r + RPC_HDR + payload.len()].copy_from_slice(payload);
    let mut x = 0u64;
    for w in m.chunks(8) {
        x ^= u64::from_le_bytes(w.try_into().unwrap());
    }
    wr32(&mut m, 32, (x >> 32) as u32 ^ x as u32);
    m
}

#[derive(Debug, PartialEq)]
pub enum QueueError {
    /// GSP-RM has not consumed enough of the command queue.
    Full,
    /// The message does not fit 16 entries.
    TooBig,
    /// A queue header or message holds impossible values.
    Corrupt,
}

/// Puts a message on the command queue (wrapping round its end) and moves
/// its write pointer. The caller then rings GSP's doorbell. Returns the
/// new write pointer.
pub fn cmdq_push(
    shm: &mut [u8],
    sequence: u32,
    function: u32,
    payload: &[u8],
) -> Result<u32, QueueError> {
    let m = element(sequence, function, payload);
    let pages = (m.len() / PAGE) as u32;
    if pages as usize > MAX_ELEMS {
        return Err(QueueError::TooBig);
    }
    let cnt = rd32(shm, CMDQ + TX_MSG_COUNT);
    let mut wptr = rd32(shm, CMDQ + TX_WRITE_PTR);
    let rptr = rd32(shm, STATQ + RX_READ_PTR);
    if cnt == 0 || wptr >= cnt || rptr >= cnt {
        return Err(QueueError::Corrupt);
    }
    let free = (rptr + cnt - wptr - 1) % cnt;
    if free < pages {
        return Err(QueueError::Full);
    }
    for p in 0..pages as usize {
        let at = CMDQ + PAGE + wptr as usize * PAGE;
        shm[at..at + PAGE].copy_from_slice(&m[p * PAGE..(p + 1) * PAGE]);
        wptr = (wptr + 1) % cnt;
    }
    wr32(shm, CMDQ + TX_WRITE_PTR, wptr);
    Ok(wptr)
}

/// A message from GSP-RM.
#[derive(Debug, PartialEq)]
pub struct Msg {
    pub function: u32,
    pub result: u32,
    pub sequence: u32,
    pub elems: u32,
    pub payload: Vec<u8>,
}

/// Takes the next message off the status queue and moves our read pointer
/// past it (r535_gsp_msgq_recv_one_elem). None when the queue is empty or
/// GSP-RM has not set it up yet.
pub fn msgq_pop(shm: &mut [u8]) -> Option<Result<Msg, QueueError>> {
    let cnt = rd32(shm, STATQ + TX_MSG_COUNT);
    let wptr = rd32(shm, STATQ + TX_WRITE_PTR);
    let entry0 = rd32(shm, STATQ + TX_ENTRY_OFF) as usize;
    let rptr = rd32(shm, CMDQ + RX_READ_PTR);
    if cnt == 0 || entry0 == 0 || rptr == wptr {
        return None;
    }
    if wptr >= cnt
        || rptr >= cnt
        || !entry0.is_multiple_of(PAGE)
        || entry0 + cnt as usize * PAGE > QUEUE_SIZE
    {
        return Some(Err(QueueError::Corrupt));
    }
    let at = |i: u32| STATQ + entry0 + ((rptr + i) % cnt) as usize * PAGE;
    let elems = rd32(shm, at(0) + 40);
    let avail = (wptr + cnt - rptr) % cnt;
    if elems == 0 || elems as usize > MAX_ELEMS || elems > avail {
        return Some(Err(QueueError::Corrupt));
    }
    let mut m = Vec::with_capacity(elems as usize * PAGE);
    for i in 0..elems {
        m.extend_from_slice(&shm[at(i)..at(i) + PAGE]);
    }
    let len = rd32(&m, ELEM_HDR + 8) as usize;
    if len < RPC_HDR || ELEM_HDR + len > m.len() {
        return Some(Err(QueueError::Corrupt));
    }
    let msg = Msg {
        function: rd32(&m, ELEM_HDR + 12),
        result: rd32(&m, ELEM_HDR + 16),
        sequence: rd32(&m, 36),
        elems,
        payload: m[ELEM_HDR + RPC_HDR..ELEM_HDR + len].to_vec(),
    };
    wr32(shm, CMDQ + RX_READ_PTR, (rptr + elems) % cnt);
    Some(Ok(msg))
}

/// What r570_gsp_set_system_info fills in.
#[derive(Clone, Copy, Debug, Default)]
pub struct SystemInfo {
    pub bar0: u64,
    pub bar1: u64,
    pub bar2: u64,
    pub bus: u8,
    pub dev: u8,
    pub func: u8,
    pub vendor: u16,
    pub device: u16,
    pub subsystem_vendor: u16,
    pub subsystem_device: u16,
    pub revision: u8,
}

/// sizeof(GspSystemInfo) for r570 (gcc on nouveau's definition).
pub const SYSTEM_INFO_SIZE: usize = 928;
/// GB20x (gh100_pci): NV_EP_PCFGM, the PCI configuration mirror in BAR0.
pub const PCI_CONFIG_MIRROR: u32 = 0x92000;
pub const PCI_CONFIG_MIRROR_SIZE: u32 = 0x1000;
/// Linux's TASK_SIZE on x86-64 (4-level paging), which nouveau passes.
pub const MAX_USER_VA: u64 = 0x7FFF_FFFF_F000;

/// GspSystemInfo (r570). Offsets from gcc on nouveau's r570 definition:
/// gpuPhysAddr 0, FbAddr 8, InstAddr 16, nvDomainBusDeviceFunc 32,
/// maxUserVa 72, pciConfigMirrorBase 80 / Size 84, PCIDeviceID 88,
/// PCISubDeviceID 92, PCIRevisionID 96, acpiMethodData 160 (bValid 0: no
/// ACPI data), bIsPrimary 896, bPreserveVideoMemoryAllocations 908.
pub fn system_info(s: &SystemInfo) -> [u8; SYSTEM_INFO_SIZE] {
    let mut b = [0u8; SYSTEM_INFO_SIZE];
    let put64 = |b: &mut [u8], at: usize, v: u64| b[at..at + 8].copy_from_slice(&v.to_le_bytes());
    put64(&mut b, 0, s.bar0);
    put64(&mut b, 8, s.bar1);
    put64(&mut b, 16, s.bar2);
    let bdf = ((s.bus as u64) << 8) | ((s.dev as u64) << 3) | s.func as u64;
    put64(&mut b, 32, bdf);
    put64(&mut b, 72, MAX_USER_VA);
    wr32(&mut b, 80, PCI_CONFIG_MIRROR);
    wr32(&mut b, 84, PCI_CONFIG_MIRROR_SIZE);
    wr32(&mut b, 88, ((s.device as u32) << 16) | s.vendor as u32);
    wr32(
        &mut b,
        92,
        ((s.subsystem_device as u32) << 16) | s.subsystem_vendor as u32,
    );
    wr32(&mut b, 96, s.revision as u32);
    // bIsPrimary 0: the laptop's screen is on the integrated GPU.
    b
}

/// The registry entries nouveau always sends (r535_registry_entries).
pub const REGISTRY: [(&str, u32); 3] = [
    ("RMSecBusResetEnable", 1),
    ("RMForcePcieConfigSave", 1),
    ("RMDevidCheckIgnore", 1),
];

/// PACKED_REGISTRY_TABLE of 32-bit values: size, numEntries, then 16-byte
/// PACKED_REGISTRY_ENTRYs (nameOffset, type at +4 (1: DWORD), data at +8,
/// length at +12), then the NUL-terminated names (build_registry).
pub fn registry(entries: &[(&str, u32)]) -> Vec<u8> {
    let names: usize = entries.iter().map(|(k, _)| k.len() + 1).sum();
    let size = 8 + 16 * entries.len() + names;
    let mut b = vec![0u8; size];
    wr32(&mut b, 0, size as u32);
    wr32(&mut b, 4, entries.len() as u32);
    let mut str_off = 8 + 16 * entries.len();
    for (i, (k, v)) in entries.iter().enumerate() {
        let e = 8 + 16 * i;
        wr32(&mut b, e, str_off as u32);
        b[e + 4] = 1;
        wr32(&mut b, e + 8, *v);
        wr32(&mut b, e + 12, 4);
        b[str_off..str_off + k.len()].copy_from_slice(k.as_bytes());
        str_off += k.len() + 1;
    }
    b
}

/// One CPU sequencer command (GSP_SEQ_BUF_OPCODE).
#[derive(Debug, PartialEq, Clone, Copy)]
pub enum SeqOp {
    Write {
        addr: u32,
        val: u32,
    },
    Modify {
        addr: u32,
        mask: u32,
        val: u32,
    },
    Poll {
        addr: u32,
        mask: u32,
        val: u32,
        timeout_us: u32,
    },
    DelayUs(u32),
    Store {
        addr: u32,
        slot: u32,
    },
    CoreReset,
    CoreStart,
    CoreWaitForHalt,
    CoreResume,
}

/// rpc_run_cpu_sequencer_v17_00: bufferSizeDWord, cmdIndex (dwords used),
/// regSaveArea[8], then the commands: an opcode and its payload words.
pub fn sequencer(payload: &[u8]) -> Result<Vec<SeqOp>, QueueError> {
    if payload.len() < 40 {
        return Err(QueueError::Corrupt);
    }
    let used = rd32(payload, 4) as usize;
    let words: Vec<u32> = payload[40..]
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes(c.try_into().unwrap()))
        .collect();
    if used > words.len() {
        return Err(QueueError::Corrupt);
    }
    let w = &words[..used];
    let mut ops = Vec::new();
    let mut i = 0;
    while i < w.len() {
        let op = w[i];
        let n = match op {
            0 | 4 => 2,
            1 => 3,
            2 => 5,
            3 => 1,
            5..=8 => 0,
            _ => return Err(QueueError::Corrupt),
        };
        if i + 1 + n > w.len() {
            return Err(QueueError::Corrupt);
        }
        let p = &w[i + 1..i + 1 + n];
        ops.push(match op {
            0 => SeqOp::Write {
                addr: p[0],
                val: p[1],
            },
            1 => SeqOp::Modify {
                addr: p[0],
                mask: p[1],
                val: p[2],
            },
            2 => SeqOp::Poll {
                addr: p[0],
                mask: p[1],
                val: p[2],
                timeout_us: if p[3] == 0 { 4_000_000 } else { p[3] },
            },
            3 => SeqOp::DelayUs(p[0]),
            4 => SeqOp::Store {
                addr: p[0],
                slot: p[1],
            },
            5 => SeqOp::CoreReset,
            6 => SeqOp::CoreStart,
            7 => SeqOp::CoreWaitForHalt,
            _ => SeqOp::CoreResume,
        });
        i += 1 + n;
    }
    Ok(ops)
}

/// The text of a NUL-terminated (or full-length) string field.
pub fn c_string(b: &[u8]) -> alloc::string::String {
    b.iter()
        .take_while(|&&c| c != 0)
        .map(|&c| {
            if (32..127).contains(&c) {
                c as char
            } else {
                '.'
            }
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::boot::{SHM_SIZE, shared_init};

    fn fold(m: &[u8]) -> u32 {
        let mut x = 0u64;
        for w in m.chunks(8) {
            x ^= u64::from_le_bytes(w.try_into().unwrap());
        }
        (x >> 32) as u32 ^ x as u32
    }

    #[test]
    fn element_layout_and_checksum() {
        let m = element(7, FN_SET_REGISTRY, &[1, 2, 3, 4, 5]);
        assert_eq!(m.len(), PAGE);
        assert_eq!((rd32(&m, 36), rd32(&m, 40)), (7, 1));
        assert_eq!(rd32(&m, 48), 0x0300_0000);
        assert_eq!(&m[52..56], b"VRPC"); // 'C'<<24|'P'<<16|'R'<<8|'V', little-endian
        assert_eq!(
            (rd32(&m, 56), rd32(&m, 60), rd32(&m, 64)),
            (37, 73, 0xFFFF_FFFF)
        );
        assert_eq!(&m[80..85], &[1, 2, 3, 4, 5]);
        // With its checksum in place, the folded XOR of the element is 0.
        assert_eq!(fold(&m), 0);
        // A message over one page takes two entries.
        assert_eq!(element(0, 1, &vec![9u8; 5000]).len(), 2 * PAGE);
    }

    /// Plays GSP-RM's side: a status queue header and a reader of ours.
    fn gsp_side(shm: &mut [u8]) {
        wr32(shm, STATQ + TX_MSG_COUNT, 63);
        wr32(shm, STATQ + TX_ENTRY_OFF, PAGE as u32);
    }

    #[test]
    fn push_wraps_and_respects_the_reader() {
        let mut shm = vec![0u8; SHM_SIZE];
        shared_init(&mut shm, 0x1000_0000);
        // 62 one-page messages fit (one entry always stays free)...
        for i in 0..62 {
            assert_eq!(cmdq_push(&mut shm, i, 1, &[i as u8]), Ok(i + 1));
        }
        assert_eq!(cmdq_push(&mut shm, 62, 1, &[]), Err(QueueError::Full));
        // ...and once GSP-RM has read 10, a 2-page one wraps round the end.
        wr32(&mut shm, STATQ + RX_READ_PTR, 10);
        assert_eq!(cmdq_push(&mut shm, 62, 2, &vec![7u8; 5000]), Ok(1));
        let e = |i: usize| CMDQ + PAGE + i * PAGE;
        assert_eq!((rd32(&shm, e(62) + 36), rd32(&shm, e(62) + 40)), (62, 2));
        assert_eq!(shm[e(0)], 7); // the second page landed in entry 0
        assert_eq!(
            cmdq_push(&mut shm, 63, 1, &vec![0u8; 70_000]),
            Err(QueueError::TooBig)
        );
    }

    #[test]
    fn pop_reads_messages_across_the_end() {
        let mut shm = vec![0u8; SHM_SIZE];
        shared_init(&mut shm, 0);
        assert_eq!(msgq_pop(&mut shm), None); // GSP-RM has not set it up
        gsp_side(&mut shm);
        // A two-entry event starting in the last entry.
        let m = element(3, EV_OS_ERROR_LOG, &vec![0x41u8; 4200]);
        let e = |i: usize| STATQ + PAGE + i * PAGE;
        shm[e(62)..e(62) + PAGE].copy_from_slice(&m[..PAGE]);
        shm[e(0)..e(0) + PAGE].copy_from_slice(&m[PAGE..]);
        wr32(&mut shm, CMDQ + RX_READ_PTR, 62);
        wr32(&mut shm, STATQ + TX_WRITE_PTR, 1);
        let got = msgq_pop(&mut shm).unwrap().unwrap();
        assert_eq!(
            (got.function, got.sequence, got.elems, got.payload.len()),
            (EV_OS_ERROR_LOG, 3, 2, 4200)
        );
        assert!(got.payload.iter().all(|&b| b == 0x41));
        assert_eq!(rd32(&shm, CMDQ + RX_READ_PTR), 1);
        assert_eq!(msgq_pop(&mut shm), None);
        // A length running past the message is refused, the pointer kept.
        let mut bad = element(4, EV_GSP_INIT_DONE, &[]);
        wr32(&mut bad, ELEM_HDR + 8, 5000);
        shm[e(1)..e(1) + PAGE].copy_from_slice(&bad);
        wr32(&mut shm, STATQ + TX_WRITE_PTR, 2);
        assert_eq!(msgq_pop(&mut shm), Some(Err(QueueError::Corrupt)));
        assert_eq!(rd32(&shm, CMDQ + RX_READ_PTR), 1);
    }

    #[test]
    fn payloads() {
        let s = system_info(&SystemInfo {
            bar0: 0xA000_0000,
            bar1: 0x40_0000_0000,
            bar2: 0x42_0000_0000,
            bus: 1,
            dev: 0,
            func: 0,
            vendor: 0x10DE,
            device: 0x2D98,
            subsystem_vendor: 0x1462,
            subsystem_device: 0x1599,
            revision: 0xA1,
        });
        let r64 = |at: usize| u64::from_le_bytes(s[at..at + 8].try_into().unwrap());
        assert_eq!(
            (r64(0), r64(8), r64(16), r64(32), r64(72)),
            (
                0xA000_0000,
                0x40_0000_0000,
                0x42_0000_0000,
                0x100,
                MAX_USER_VA
            )
        );
        assert_eq!((rd32(&s, 80), rd32(&s, 84)), (0x92000, 0x1000));
        assert_eq!(
            (rd32(&s, 88), rd32(&s, 92), rd32(&s, 96)),
            (0x2D98_10DE, 0x1599_1462, 0xA1)
        );
        assert_eq!((s[160], s[896]), (0, 0));

        let r = registry(&REGISTRY);
        let names = 20 + 22 + 19;
        assert_eq!(r.len(), 8 + 48 + names);
        assert_eq!((rd32(&r, 0) as usize, rd32(&r, 4)), (r.len(), 3));
        assert_eq!(
            (rd32(&r, 8), r[12], rd32(&r, 16), rd32(&r, 20)),
            (56, 1, 1, 4)
        );
        assert_eq!(&r[56..76], b"RMSecBusResetEnable\0");
        assert_eq!(rd32(&r, 8 + 32), 56 + 20 + 22);
        assert_eq!(&r[r.len() - 19..], b"RMDevidCheckIgnore\0");
    }

    #[test]
    fn sequencer_commands() {
        let mut p = vec![0u8; 40];
        let cmds: [u32; 17] = [
            0, 0x10, 1, 1, 0x20, 0xF, 2, 2, 0x30, 1, 1, 0, 0xBAD, 3, 50, 6, 4,
        ];
        for c in cmds {
            p.extend_from_slice(&c.to_le_bytes());
        }
        p.extend_from_slice(&[0x40, 0, 0, 0, 2, 0, 0, 0]); // the store's payload
        wr32(&mut p, 4, 19);
        assert_eq!(
            sequencer(&p).unwrap(),
            vec![
                SeqOp::Write { addr: 0x10, val: 1 },
                SeqOp::Modify {
                    addr: 0x20,
                    mask: 0xF,
                    val: 2
                },
                SeqOp::Poll {
                    addr: 0x30,
                    mask: 1,
                    val: 1,
                    timeout_us: 4_000_000
                },
                SeqOp::DelayUs(50),
                SeqOp::CoreStart,
                SeqOp::Store {
                    addr: 0x40,
                    slot: 2
                },
            ]
        );
        wr32(&mut p, 4, 18); // the store's payload cut short
        assert_eq!(sequencer(&p), Err(QueueError::Corrupt));
        wr32(&mut p, 4, 99);
        assert_eq!(sequencer(&p), Err(QueueError::Corrupt));
    }
}
