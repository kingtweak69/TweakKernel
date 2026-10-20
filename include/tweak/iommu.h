#pragma once

#include "tweak/types.h"

/* M7: AMD-Vi (AMD I/O Virtualization Technology) IOMMU.
 *
 * Every PCI function starts blocked: its device table entry is valid, with
 * translation on, mode 0 and no read or write permission, so any DMA it
 * attempts is refused and logged as an event. A device handle (M7d) moves
 * its function into a protection domain whose I/O page tables contain only
 * the pages its driver mapped. Interrupts are not remapped yet (MSIs pass
 * through); see docs/DRIVERS.md. */

/* ---- I/O page tables (pure apart from pmm_alloc/vmm_hhdm; host-tested) --- */

#define IOPT_LEVELS 4u
#define IOPT_IOVA_LIMIT (1ULL << 48)

typedef struct {
    u64 root;  /* physical address of the top-level table */
    u32 pages; /* page-table pages owned */
} IoPt;

int iopt_init(IoPt *pt);
/* Maps one 4 KiB page. -1 when already mapped, misaligned or out of range,
 * -2 out of memory. */
int iopt_map(IoPt *pt, u64 iova, u64 phys, int write);
int iopt_unmap(IoPt *pt, u64 iova, u64 *phys_out);
int iopt_lookup(const IoPt *pt, u64 iova, u64 *phys_out, int *write_out);
/* Frees every table page (never the mapped pages). Returns tables freed. */
u32 iopt_destroy(IoPt *pt);

/* ---- the IOMMU ------------------------------------------------------------- */

typedef struct IommuDomain IommuDomain;

int iommu_init(void);
int iommu_present(void);
IommuDomain *iommu_domain_new(void);
/* Maps [iova, iova+len) to [phys, phys+len), page by page; all or nothing. */
int iommu_map(IommuDomain *d, u64 iova, u64 phys, u64 len, int write);
int iommu_unmap(IommuDomain *d, u64 iova, u64 len);
/* Translation as the domain's tables say (for tests and diagnostics). */
int iommu_lookup(IommuDomain *d, u64 iova, u64 *phys_out);
void iommu_domain_free(IommuDomain *d);
u16 iommu_domain_id(const IommuDomain *d);
/* Puts a function (bus<<8 | dev<<3 | fn) in the domain, or back to blocked. */
int iommu_attach(IommuDomain *d, u16 bdf);
int iommu_block(u16 bdf);
/* Drains the event log (also done from the IOMMU's MSI). */
void iommu_poll_events(void);
/* I/O page faults logged for a function since boot. */
u32 iommu_faults(u16 bdf);
int iommu_self_test(void);
