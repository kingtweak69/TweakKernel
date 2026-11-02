#pragma once

#include "tweak/types.h"

/* AMD GPU IP discovery (0.17.0): the table the GPU's firmware leaves at the
 * top of its memory, listing the hardware blocks the chip has (graphics,
 * PSP, SMU, SDMA, display, ...) and each one's version and register base.
 * A driver picks its code paths and firmware files from these versions.
 * Layout: AMD's discovery.h (MIT licensed), read here independently.
 * Pure code: no hardware access, so the host tests feed it tables. */

#define AMDIP_BINARY_SIGNATURE 0x28211407u
#define AMDIP_TABLE_SIGNATURE 0x53445049u /* "IPDS" */
#define AMDIP_TMR_SIZE (10u * 1024u)      /* what a driver reads */
#define AMDIP_TMR_OFFSET (64u * 1024u)    /* from the top of VRAM */
#define AMDIP_MAX 128

typedef struct {
    u16 hw_id;
    u8 die, instance;
    u8 major, minor, revision, sub_revision;
    u32 base0; /* first register base (dword offset), 0 when none */
} AmdIp;

typedef struct {
    u16 binary_major, binary_minor;
    u16 table_version;
    u16 dies;
    u32 count;
    AmdIp ip[AMDIP_MAX];
} AmdIpList;

#define AMDIP_OK 0
#define AMDIP_ERR_SIGNATURE (-1)
#define AMDIP_ERR_CHECKSUM (-2)
#define AMDIP_ERR_BOUNDS (-3)
#define AMDIP_ERR_TABLE (-4)

/* Parses `len` bytes of a discovery binary. AMDIP_OK, or an error with
 * *out holding what was read before it. */
int amdip_parse(const u8 *bin, u32 len, AmdIpList *out);
/* "GC", "PSP", ... for a hardware id, or 0 when it has no short name. */
const char *amdip_name(u16 hw_id);
/* The first block with this hardware id, or 0. */
const AmdIp *amdip_find(const AmdIpList *list, u16 hw_id);

/* Hardware ids (soc15_hw_ip.h numbering). */
#define AMDIP_MP1 1   /* SMU */
#define AMDIP_GC 11   /* graphics and compute */
#define AMDIP_VCN 12  /* video codec */
#define AMDIP_MMHUB 34
#define AMDIP_ATHUB 35
#define AMDIP_OSSSYS 40 /* interrupt handler */
#define AMDIP_HDP 41
#define AMDIP_SDMA0 42
#define AMDIP_NBIF 108 /* NBIO */
#define AMDIP_MP0 255  /* PSP */
#define AMDIP_DMU 271  /* display */
