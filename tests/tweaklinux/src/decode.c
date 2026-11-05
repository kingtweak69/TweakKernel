#if defined(TL_NATIVE)
#include "../native/decode_native.h"
#else
#include "internal.h"
#endif

/* Linear x86-64 length decoder. Used to rewrite `syscall` (0F 05) without
 * touching the same bytes when they appear inside an immediate. */

static int eat_modrm(const uint8_t *p, size_t n, size_t i, int *adv) {
    if (i >= n)
        return -1;
    uint8_t m = p[i];
    int len = 1;
    int mod = m >> 6;
    int rm = m & 7;
    if (mod != 3) {
        int disp = 0;
        if (mod == 1)
            disp = 1;
        else if (mod == 2)
            disp = 4;
        else if (mod == 0 && rm == 5)
            disp = 4;
        if (rm == 4) {
            if (i + (size_t)len >= n)
                return -1;
            uint8_t sib = p[i + len];
            len++;
            if (mod == 0 && (sib & 7) == 5)
                disp = 4;
        }
        len += disp;
    }
    if (i + (size_t)len > n)
        return -1;
    *adv = len;
    return 0;
}

static int modrm_0f(unsigned op) {
    switch (op) {
    case 0x05: case 0x06: case 0x07: case 0x08: case 0x09:
    case 0x0b: case 0x0e:
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x37:
    case 0x77:
    case 0xa0: case 0xa1: case 0xa2:
    case 0xa8: case 0xa9: case 0xaa:
        return 0;
    default:
        if (op >= 0x80 && op <= 0x8f)
            return 0;
        if (op >= 0xc8 && op <= 0xcf)
            return 0;
        return 1;
    }
}

static int imm8_0f(unsigned op) {
    switch (op) {
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0xa4: case 0xac:
    case 0xba:
    case 0xc2: case 0xc4: case 0xc5: case 0xc6:
        return 1;
    default:
        return 0;
    }
}

/* Immediate size after a primary opcode that has no ModRM, or the extra
 * immediate of a ModRM opcode. Returns -1 if this opcode is not primary. */
static int primary_tail(unsigned op, int has_rex_w, int pref66, int *modrm, int *imm) {
    *modrm = 0;
    *imm = 0;
    switch (op) {
    case 0x04: case 0x0c: case 0x14: case 0x1c: case 0x24: case 0x2c:
    case 0x34: case 0x3c: case 0x6a: case 0xa8: case 0xcd: case 0xe4:
    case 0xe5: case 0xe6: case 0xe7: case 0xeb:
    case 0xd4: case 0xd5:
        *imm = 1;
        return 0;
    case 0x05: case 0x0d: case 0x15: case 0x1d: case 0x25: case 0x2d:
    case 0x35: case 0x3d: case 0x68: case 0xa9:
        *imm = pref66 ? 2 : 4;
        return 0;
    case 0xe8: case 0xe9:
        *imm = 4;
        return 0;
    case 0xc2: case 0xca:
        *imm = 2;
        return 0;
    case 0xc8:
        *imm = 3;
        return 0;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3:
        *imm = pref66 ? 4 : 8; /* address-size; pref66 here is actually 67 via caller */
        return 0;
    default:
        break;
    }
    if (op >= 0x70 && op <= 0x7f) {
        *imm = 1;
        return 0;
    }
    if (op >= 0xe0 && op <= 0xe3) {
        *imm = 1;
        return 0;
    }
    if (op >= 0xb0 && op <= 0xb7) {
        *imm = 1;
        return 0;
    }
    if (op >= 0xb8 && op <= 0xbf) {
        if (has_rex_w)
            *imm = 8;
        else
            *imm = pref66 ? 2 : 4;
        return 0;
    }
    if (op >= 0x50 && op <= 0x5f)
        return 0;
    if (op >= 0x90 && op <= 0x9f)
        return 0;
    if (op >= 0x40 && op <= 0x4f)
        return -1; /* REX should already have been consumed */
    switch (op) {
    case 0x00: case 0x01: case 0x02: case 0x03:
    case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x10: case 0x11: case 0x12: case 0x13:
    case 0x18: case 0x19: case 0x1a: case 0x1b:
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x28: case 0x29: case 0x2a: case 0x2b:
    case 0x30: case 0x31: case 0x32: case 0x33:
    case 0x38: case 0x39: case 0x3a: case 0x3b:
    case 0x63: case 0x69: case 0x6b:
    case 0x80: case 0x81: case 0x82: case 0x83:
    case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8a: case 0x8b:
    case 0x8c: case 0x8d: case 0x8e: case 0x8f:
    case 0xc0: case 0xc1: case 0xc6: case 0xc7:
    case 0xd0: case 0xd1: case 0xd2: case 0xd3:
    case 0xd8: case 0xd9: case 0xda: case 0xdb:
    case 0xdc: case 0xdd: case 0xde: case 0xdf:
    case 0xf6: case 0xf7: case 0xfe: case 0xff:
        *modrm = 1;
        return 0;
    case 0x90:
        return 0;
    case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17:
    case 0x1e: case 0x1f: case 0x27: case 0x2f: case 0x37: case 0x3f:
    case 0x60: case 0x61: case 0x6c: case 0x6d: case 0x6e: case 0x6f:
    case 0x98: case 0x99: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
    case 0xa4: case 0xa5: case 0xa6: case 0xa7:
    case 0xaa: case 0xab: case 0xac: case 0xad: case 0xae: case 0xaf:
    case 0xc3: case 0xc9: case 0xcb: case 0xcc: case 0xce: case 0xcf:
    case 0xd6: case 0xd7:
    case 0xec: case 0xed: case 0xee: case 0xef:
    case 0xf1: case 0xf4: case 0xf5: case 0xf8: case 0xf9:
    case 0xfa: case 0xfb: case 0xfc: case 0xfd:
        return 0;
    default:
        return -1;
    }
}

static int extra_imm_modrm(const uint8_t *p, size_t i, unsigned op, int pref66, int rex_w) {
    (void)rex_w;
    uint8_t reg = (p[i] >> 3) & 7;
    int iz = pref66 ? 2 : 4;
    switch (op) {
    case 0x80: case 0x82: case 0x83: case 0xc0: case 0xc1: case 0xc6: case 0x6b:
        return 1;
    case 0x81: case 0xc7: case 0x69:
        return iz;
    case 0xf6:
        return (reg < 2) ? 1 : 0;
    case 0xf7:
        return (reg < 2) ? iz : 0;
    default:
        return 0;
    }
}

static int finish_from(const uint8_t *p, size_t n, size_t i, int map, unsigned opcode,
                       int pref66, int rex_w, int op_off, int addr32, struct tl_insn *out) {
    int modrm = 0;
    int imm = 0;
    if (map == 0) {
        /* A0-A3 immediate is an address, sized by the address-size override. */
        int p66 = pref66;
        if (opcode >= 0xa0 && opcode <= 0xa3)
            p66 = addr32 ? 1 : 0;
        if (primary_tail(opcode, rex_w, p66, &modrm, &imm) != 0)
            return -1;
    } else if (map == 1) {
        if (opcode == 0x0f) {
            /* 3DNow: modrm + imm8 */
            modrm = 1;
            imm = 8; /* marker: imm8 after modrm, handled below */
        } else if (!modrm_0f(opcode)) {
            if (opcode >= 0x80 && opcode <= 0x8f)
                imm = 4;
        } else {
            modrm = 1;
            if (imm8_0f(opcode))
                imm = 1;
        }
    } else if (map == 2) {
        modrm = 1;
    } else if (map == 3) {
        modrm = 1;
        imm = 1;
    } else {
        return -1;
    }

    if (modrm) {
        int adv = 0;
        size_t mod_at = i;
        if (eat_modrm(p, n, i, &adv) != 0)
            return -1;
        if (map == 0) {
            int extra = extra_imm_modrm(p, mod_at, opcode, pref66, rex_w);
            imm += extra;
        } else if (map == 1 && opcode == 0x0f) {
            imm = 1;
        }
        i += (size_t)adv;
    }
    if (i + (size_t)imm > n)
        return -1;
    i += (size_t)imm;

    out->len = (int)i;
    out->op_off = op_off;
    out->is_syscall = (map == 1 && opcode == 0x05 && op_off >= 0);
    return 0;
}

int tl_decode(const uint8_t *p, size_t n, struct tl_insn *out) {
    size_t i = 0;
    int pref66 = 0;
    int rex_w = 0;
    int saw_rex = 0;
    int addr32 = 0;
    if (n == 0)
        return -1;
    for (int k = 0; k < 14; k++) {
        if (i >= n)
            return -1;
        uint8_t c = p[i];
        if (c == 0x66) {
            pref66 = 1;
            i++;
            continue;
        }
        if (c == 0x67) {
            addr32 = 1;
            i++;
            continue;
        }
        if (c == 0xf0 || c == 0xf2 || c == 0xf3 || c == 0x2e || c == 0x36 ||
            c == 0x3e || c == 0x26 || c == 0x64 || c == 0x65) {
            i++;
            continue;
        }
        if (c >= 0x40 && c <= 0x4f) {
            rex_w = (c & 0x08) != 0;
            saw_rex = 1;
            i++;
            continue;
        }
        break;
    }
    if (i >= n)
        return -1;

    /* VEX / EVEX are not encoded after REX. */
    if (!saw_rex && (p[i] == 0xc4 || p[i] == 0xc5 || p[i] == 0x62)) {
        int map = 1;
        if (p[i] == 0xc5) {
            if (i + 3 > n)
                return -1;
            i += 2;
        } else if (p[i] == 0xc4) {
            if (i + 4 > n)
                return -1;
            int mmm = p[i + 1] & 0x1f;
            if (mmm == 1)
                map = 1;
            else if (mmm == 2)
                map = 2;
            else if (mmm == 3)
                map = 3;
            else
                return -1;
            rex_w = (p[i + 2] & 0x80) != 0;
            i += 3;
        } else {
            if (i + 5 > n)
                return -1;
            int mm = p[i + 1] & 0x3;
            if (mm == 1)
                map = 1;
            else if (mm == 2)
                map = 2;
            else if (mm == 3)
                map = 3;
            else
                return -1;
            rex_w = (p[i + 2] & 0x80) != 0;
            i += 4;
        }
        unsigned opcode = p[i++];
        /* VEX immediates follow the opcode map; operand-size prefix is inside VEX. */
        return finish_from(p, n, i, map, opcode, 0, rex_w, -1, addr32, out);
    }

    int op_off = (int)i;
    unsigned opcode = p[i++];
    int map = 0;
    if (opcode == 0x0f) {
        if (i >= n)
            return -1;
        map = 1;
        opcode = p[i++];
        if (opcode == 0x38 || opcode == 0x3a) {
            map = (opcode == 0x3a) ? 3 : 2;
            if (i >= n)
                return -1;
            opcode = p[i++];
        }
    }
    /* A real syscall is 0F 05 with no operand-size or rep prefix. REX is harmless. */
    int rc = finish_from(p, n, i, map, opcode, pref66, rex_w, op_off, addr32, out);
    if (rc != 0)
        return -1;
    if (out->is_syscall && (pref66 || addr32))
        out->is_syscall = 0;
    /* Reject rep-prefixed syscall. The prefix loop does not record F2/F3 separately
     * beyond consuming them; scan the prefix bytes. */
    if (out->is_syscall) {
        for (int k = 0; k < op_off; k++) {
            if (p[k] == 0xf2 || p[k] == 0xf3 || p[k] == 0x66)
                out->is_syscall = 0;
        }
    }
    return 0;
}

int tl_next(const uint8_t *p, size_t n, struct tl_insn *out, int *pad) {
    /* Section alignment is zero-filled. Opcode 00 is `add r/m8, r8`, which
     * the toolchains we load do not place at an instruction boundary. */
    if (n && p[0] == 0x00) {
        *pad = 1;
        out->len = 1;
        out->op_off = 0;
        out->is_syscall = 0;
        return 0;
    }
    *pad = 0;
    return tl_decode(p, n, out);
}
