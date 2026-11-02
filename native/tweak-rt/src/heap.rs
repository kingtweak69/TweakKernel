//! The process heap: a first-fit, address-ordered free list with
//! coalescing, over one large VM reservation committed on demand.
//! Native programs are single-threaded today; the allocator is not
//! reentrant and must gain a lock before threads arrive.

use core::alloc::{GlobalAlloc, Layout};
use core::cell::UnsafeCell;
use core::ptr;

use crate::sys;

const RESERVE: u64 = 1 << 30; // address space, not memory
const GROW: u64 = 1 << 20;
const HDR: usize = 16;

#[repr(C)]
struct Free {
    size: usize, // whole block, header included
    next: *mut Free,
}

struct State {
    base: u64,
    committed: u64,
    free: *mut Free,
}

pub struct Heap(UnsafeCell<State>);

unsafe impl Sync for Heap {}

impl Heap {
    pub const fn new() -> Heap {
        Heap(UnsafeCell::new(State {
            base: 0,
            committed: 0,
            free: ptr::null_mut(),
        }))
    }
}

impl Default for Heap {
    fn default() -> Self {
        Self::new()
    }
}

unsafe fn insert(st: &mut State, b: *mut Free) {
    unsafe {
        let mut prev: *mut Free = ptr::null_mut();
        let mut cur = st.free;
        while !cur.is_null() && (cur as usize) < (b as usize) {
            prev = cur;
            cur = (*cur).next;
        }
        (*b).next = cur;
        if prev.is_null() {
            st.free = b;
        } else {
            (*prev).next = b;
        }
        // Coalesce with the next block, then with the previous one.
        if !cur.is_null() && (b as usize) + (*b).size == cur as usize {
            (*b).size += (*cur).size;
            (*b).next = (*cur).next;
        }
        if !prev.is_null() && (prev as usize) + (*prev).size == b as usize {
            (*prev).size += (*b).size;
            (*prev).next = (*b).next;
        }
    }
}

unsafe fn grow(st: &mut State, need: usize) -> bool {
    unsafe {
        if st.base == 0 {
            let r = sys::call6(
                sys::VM_RESERVE,
                0,
                RESERVE,
                sys::PROT_READ | sys::PROT_WRITE,
                0,
                0,
                0,
            );
            if r <= 0 {
                return false;
            }
            st.base = r as u64;
        }
        let want = (need as u64).div_ceil(GROW) * GROW;
        if st.committed + want > RESERVE {
            return false;
        }
        let at = st.base + st.committed;
        let mut done = 0;
        while done < want {
            let chunk = core::cmp::min(want - done, 16 << 20);
            if sys::call(
                sys::VM_COMMIT,
                at + done,
                chunk,
                sys::PROT_READ | sys::PROT_WRITE,
            ) < 0
            {
                return false;
            }
            done += chunk;
        }
        st.committed += want;
        let b = at as *mut Free;
        (*b).size = want as usize;
        insert(st, b);
        true
    }
}

unsafe fn take(st: &mut State, size: usize) -> *mut u8 {
    unsafe {
        loop {
            let mut prev: *mut Free = ptr::null_mut();
            let mut cur = st.free;
            while !cur.is_null() {
                if (*cur).size >= size {
                    let rest = (*cur).size - size;
                    let next = if rest >= HDR * 2 {
                        let r = (cur as usize + size) as *mut Free;
                        (*r).size = rest;
                        (*r).next = (*cur).next;
                        (*cur).size = size;
                        r
                    } else {
                        (*cur).next
                    };
                    if prev.is_null() {
                        st.free = next;
                    } else {
                        (*prev).next = next;
                    }
                    return (cur as *mut u8).add(HDR);
                }
                prev = cur;
                cur = (*cur).next;
            }
            if !grow(st, size) {
                return ptr::null_mut();
            }
        }
    }
}

unsafe impl GlobalAlloc for Heap {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        unsafe {
            let st = &mut *self.0.get();
            let body = (layout.size().max(1) + 15) & !15;
            if layout.align() <= HDR {
                return take(st, body + HDR);
            }
            // Over-aligned: keep the block start just below the aligned pointer.
            let raw = take(st, body + layout.align() + HDR);
            if raw.is_null() {
                return raw;
            }
            let aligned =
                ((raw as usize + 8 + layout.align() - 1) & !(layout.align() - 1)) as *mut u8;
            *(aligned.sub(8) as *mut usize) = raw as usize;
            aligned
        }
    }

    unsafe fn dealloc(&self, p: *mut u8, layout: Layout) {
        unsafe {
            let st = &mut *self.0.get();
            let raw = if layout.align() <= HDR {
                p
            } else {
                *(p.sub(8) as *const usize) as *mut u8
            };
            insert(st, raw.sub(HDR) as *mut Free);
        }
    }
}
