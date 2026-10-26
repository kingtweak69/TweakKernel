#include "kernel/platform/pc/rtc.h"

#include "tweak/arch.h"

#define CMOS_ADDR 0x70
#define CMOS_DATA 0x71

static u8 cmos(u8 reg) {
    arch_outb(CMOS_ADDR, (u8)(0x80 | reg)); /* keep NMI masked while reading */
    return arch_inb(CMOS_DATA);
}

static u32 bcd(u8 v) {
    return (u32)(v & 0x0F) + (u32)(v >> 4) * 10;
}

u64 rtc_to_epoch(u32 y, u32 mo, u32 d, u32 h, u32 mi, u32 s) {
    /* Howard Hinnant's days_from_civil. */
    int yy = (int)y - (mo <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    u32 yoe = (u32)(yy - era * 400);
    u32 doy = (153 * (mo + (mo > 2 ? (u32)-3 : 9)) + 2) / 5 + d - 1;
    u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    i64 days = (i64)era * 146097 + (i64)doe - 719468;
    return (u64)(days * 86400 + h * 3600 + mi * 60 + s);
}

u64 rtc_read_epoch(void) {
    /* Wait out an update in progress, then read twice until stable. */
    u8 r[2][7];
    for (int attempt = 0; attempt < 8; attempt++) {
        for (int k = 0; k < 2; k++) {
            for (u32 spin = 0; spin < 100000 && (cmos(0x0A) & 0x80); spin++) {
                arch_pause();
            }
            r[k][0] = cmos(0x00);
            r[k][1] = cmos(0x02);
            r[k][2] = cmos(0x04);
            r[k][3] = cmos(0x07);
            r[k][4] = cmos(0x08);
            r[k][5] = cmos(0x09);
            r[k][6] = cmos(0x32); /* century, where present */
        }
        int same = 1;
        for (int i = 0; i < 7; i++) {
            same &= r[0][i] == r[1][i];
        }
        if (same) {
            break;
        }
    }
    u8 b = cmos(0x0B);
    int binary = (b & 0x04) != 0;
    int h24 = (b & 0x02) != 0;
    u8 hour = r[0][2];
    int pm = (hour & 0x80) != 0;
    hour &= 0x7F;
    u32 sec = binary ? r[0][0] : bcd(r[0][0]);
    u32 min = binary ? r[0][1] : bcd(r[0][1]);
    u32 hr = binary ? hour : bcd(hour);
    u32 day = binary ? r[0][3] : bcd(r[0][3]);
    u32 mon = binary ? r[0][4] : bcd(r[0][4]);
    u32 yr = binary ? r[0][5] : bcd(r[0][5]);
    u32 cen = binary ? r[0][6] : bcd(r[0][6]);
    if (!h24) {
        hr = (hr % 12) + (pm ? 12 : 0);
    }
    u32 year = (cen >= 19 && cen <= 30) ? cen * 100 + yr : 2000 + yr;
    if (sec > 59 || min > 59 || hr > 23 || day < 1 || day > 31 || mon < 1 || mon > 12 || year < 2020 || year > 2200) {
        return 0;
    }
    return rtc_to_epoch(year, mon, day, hr, min, sec);
}
