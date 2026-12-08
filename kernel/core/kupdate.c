#include "kernel/platform/pc/uart.h"
#include "tweak/kupdate.h"

#include "tweak/arch.h"
#include "tweak/blk.h"
#include "tweak/console.h"
#include "tweak/heap.h"
#include "tweak/string.h"
#include "tweak/syscall.h"
#include "tweak/usercopy.h"

/* The BIOS boot partition the image's loader lives in (scripts/mkusb.py):
 * stage 2 at its start, "TWKBIOS1" at byte 8 of its first sector, then at
 * byte 16 the kernel's absolute sector and byte length. Kernels go in one
 * of two slots after stage 2; an update writes the slot not booted from,
 * flushes, and only then points stage 2 at it (one sector), so a failure
 * at any point leaves the old kernel booting, and the previous kernel
 * stays on the disk. */
#define SLOT_A 128u /* sectors into the partition: where mkusb.py puts the kernel */
#define CHUNK (64u * 1024u)

static const u8 BIOS_TYPE[16] = {'H', 'a', 'h', '!', 'I', 'd', 'o', 'n', 't', 'N', 'e', 'e', 'd', 'E', 'F', 'I'};

typedef struct {
    BlockDev *dev;
    u64 first, sectors; /* the BIOS boot partition */
} BootPart;

static u64 rd64(const u8 *p) {
    u64 v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}
static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static void wr64(u8 *p, u64 v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (u8)(v >> (8 * i));
    }
}

/* The first disk with a GPT BIOS boot partition holding TweakOS's stage 2. */
static int find_boot(BootPart *out, u8 *sec) {
    for (u32 d = 0; d < blk_count(); d++) {
        BlockDev *b = blk_get(d);
        if (!b || !b->write || b->read(b, 1, 1, sec) != 0 || tweak_memcmp(sec, "EFI PART", 8) != 0) {
            continue;
        }
        const u64 entries = rd64(sec + 72);
        const u32 count = rd32(sec + 80), esize = rd32(sec + 84);
        if (esize < 128 || esize > BLK_SECTOR || count > 256) {
            continue;
        }
        const u32 per = BLK_SECTOR / esize;
        for (u32 i = 0; i < count; i++) {
            if (i % per == 0 && b->read(b, entries + i / per, 1, sec) != 0) {
                break;
            }
            const u8 *e = sec + (i % per) * esize;
            if (tweak_memcmp(e, BIOS_TYPE, 16) != 0) {
                continue;
            }
            const u64 first = rd64(e + 32), last = rd64(e + 40);
            if (last < first + SLOT_A + 16 || last >= b->sectors) {
                break;
            }
            if (b->read(b, first, 1, sec) != 0 || tweak_memcmp(sec + 8, "TWKBIOS1", 8) != 0) {
                break;
            }
            out->dev = b;
            out->first = first;
            out->sectors = last - first + 1;
            return 0;
        }
    }
    return -1;
}

i64 kupdate_from_user(u64 cr3, u64 user, u64 len) {
    u8 *buf = kmalloc(CHUNK);
    if (!buf) {
        return -TWEAK_ERR_NOMEM;
    }
    i64 rc = 0;
    BootPart bp;
    if (find_boot(&bp, buf) != 0) {
        klog("kupdate: no BIOS boot partition with TweakOS's loader\n");
        rc = -TWEAK_ERR_NOENT;
        goto out;
    }
    /* Two slots after stage 2; write the one not booted from. */
    const u64 slot_sectors = (bp.sectors - SLOT_A) / 2;
    const u64 slot_a = bp.first + SLOT_A, slot_b = slot_a + slot_sectors;
    const u64 cur = rd64(buf + 16);
    const u64 target = cur == slot_a ? slot_b : slot_a;
    if (len < 64 || len > slot_sectors * BLK_SECTOR) {
        klog("kupdate: %u bytes do not fit a %u-byte slot\n", (unsigned)len, (unsigned)(slot_sectors * BLK_SECTOR));
        rc = -TWEAK_ERR_INVAL;
        goto out;
    }
    for (u64 done = 0; done < len; done += CHUNK) {
        const u64 n = len - done < CHUNK ? len - done : CHUNK;
        tweak_memset(buf, 0, CHUNK);
        if (copy_from_user(cr3, buf, user + done, n) != 0) {
            rc = -TWEAK_ERR_FAULT;
            goto out;
        }
        /* An x86-64 ELF executable, or nothing is written. */
        if (done == 0 && (tweak_memcmp(buf, "\x7f" "ELF", 4) != 0 || buf[4] != 2 || buf[18] != 0x3E || buf[16] != 2)) {
            klog("kupdate: not an x86-64 ELF executable\n");
            rc = -TWEAK_ERR_INVAL;
            goto out;
        }
        if (bp.dev->write(bp.dev, target + done / BLK_SECTOR, (u32)((n + BLK_SECTOR - 1) / BLK_SECTOR), buf) != 0) {
            klog("kupdate: writing %s sector %u failed\n", bp.dev->name, (unsigned)(target + done / BLK_SECTOR));
            rc = -TWEAK_ERR_IO;
            goto out;
        }
    }
    if (bp.dev->flush && bp.dev->flush(bp.dev) != 0) {
        rc = -TWEAK_ERR_IO;
        goto out;
    }
    /* Point stage 2 at it: one sector, read again so nothing else changes. */
    if (bp.dev->read(bp.dev, bp.first, 1, buf) != 0 || tweak_memcmp(buf + 8, "TWKBIOS1", 8) != 0) {
        rc = -TWEAK_ERR_IO;
        goto out;
    }
    wr64(buf + 16, target);
    wr64(buf + 24, len);
    if (bp.dev->write(bp.dev, bp.first, 1, buf) != 0 || (bp.dev->flush && bp.dev->flush(bp.dev) != 0)) {
        rc = -TWEAK_ERR_IO;
        goto out;
    }
    klog("kupdate: %u bytes to %s sector %u (slot %s); the old kernel stays at sector %u\n", (unsigned)len,
         bp.dev->name, (unsigned)target, target == slot_a ? "A" : "B", (unsigned)cur);
out:
    kfree(buf);
    return rc;
}

void machine_reboot(void) {
    for (u32 d = 0; d < blk_count(); d++) {
        BlockDev *b = blk_get(d);
        if (b && b->flush) {
            b->flush(b);
        }
    }
    klog("reboot: disks flushed, restarting\n");
    uart_flush();
    arch_reset();
}
