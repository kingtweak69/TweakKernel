//! The framebuffer. One process at a time maps it (the session); the kernel
//! console stops drawing while it is mapped.

use crate::error::check;
use crate::{Result, sys};

pub struct Framebuffer {
    pub base: *mut u32,
    pub width: u32,
    pub height: u32,
    /// Pixels per scanline (pitch / 4).
    pub stride: u32,
    /// true: pixel = 0x00RRGGBB; false: 0x00BBGGRR.
    pub rgb: bool,
}

impl Framebuffer {
    pub fn open() -> Result<Framebuffer> {
        let mut info = sys::DisplayInfo::default();
        check(unsafe { sys::call(sys::DISPLAY_INFO, &mut info as *mut _ as u64, 32, 0) })?;
        let base = check(unsafe { sys::call(sys::DISPLAY_MAP, 0, 0, 0) })?;
        Ok(Framebuffer {
            base: base as *mut u32,
            width: info.width,
            height: info.height,
            stride: info.pitch / 4,
            rgb: info.format == 1,
        })
    }

    /// Encodes 0xRRGGBB for this framebuffer.
    pub fn color(&self, rgb: u32) -> u32 {
        if self.rgb {
            rgb
        } else {
            ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF)
        }
    }

    pub fn fill(&self, x: u32, y: u32, w: u32, h: u32, px: u32) {
        let x1 = core::cmp::min(x + w, self.width);
        let y1 = core::cmp::min(y + h, self.height);
        for yy in y..y1 {
            let row = unsafe { self.base.add((yy * self.stride) as usize) };
            for xx in x..x1 {
                unsafe { row.add(xx as usize).write_volatile(px) };
            }
        }
    }

    /// Moves rows [src, src+h) to dst (for scrolling).
    pub fn copy_rows(&self, dst: u32, src: u32, h: u32) {
        let n = (h * self.stride) as usize;
        unsafe {
            core::ptr::copy(
                self.base.add((src * self.stride) as usize),
                self.base.add((dst * self.stride) as usize),
                n,
            );
        }
    }

    pub fn put(&self, x: u32, y: u32, px: u32) {
        if x < self.width && y < self.height {
            unsafe {
                self.base
                    .add((y * self.stride + x) as usize)
                    .write_volatile(px)
            };
        }
    }
}
