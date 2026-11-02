# M7 report: platform foundations, PCIe, IOMMU, device handles

`0.8.0-m7` on `develop/m6`. Steps 1–4 of `DRIVERS.md`, proven by a
user-space NVMe driver that runs in ring 3 against QEMU's NVMe controller,
behind QEMU's AMD IOMMU, with every M0–M6 acceptance check still passing.

## What was added

* **RAM above 4 GiB** (M7a). The PMM keeps its static bitmap for the low
  4 GiB and gains a second bitmap for high RAM, sized from the memory map
  and carved out of the first high region. High pages are handed out first
  (`pmm_alloc_low` stays below 4 GiB), so every acceptance test now runs
  with page tables, stacks and sections above 4 GiB. The HHDM covers RAM
  and ACPI regions above 4 GiB with exact edges (2 MiB pages inside,
  4 KiB at the ends), up to one PML4 slot. `pmm_alloc_contig` gives
  physically contiguous runs (the IOMMU device table).
* **PAT** (M7a). WB, WT, UC-, UC, WC, WT, UC-, UC. Mappings carry an
  abstract `TWEAK_VMM_WC`/`TWEAK_VMM_UC` that paging turns into PAT bits.
  Bit 7 of a 4 KiB leaf is now treated as PAT, not PS, everywhere that
  walks user leaves (it was a latent bug for any WC user map). The
  framebuffer is write-combining for the kernel console and for user maps;
  user maps are bounded by MAXPHYADDR instead of 4 GiB (BARs live high).
* **MMIO window** (M7a): a PML4 slot, created before any user address space,
  for register windows (LAPIC, IOAPIC, ECAM, IOMMU, MSI-X tables), uncached.
* **ACPI tables** (M7a): RSDP, XSDT/RSDT with checksums, lookup by signature.
* **APIC** (M7a): LAPIC (xAPIC; x2APIC when firmware left it on), IOAPICs and
  ISA source overrides from the MADT. The LAPIC timer, calibrated against
  the PIT, takes over the 100 Hz tick on vector 32; the keyboard routes
  through the IOAPIC. The 8259/PIT remain the fallback; EOI and unmasking
  go through one `pc_irq_*` seam. The TSC is calibrated for `udelay`.
* **PCIe** (M7b): ECAM from the MCFG (legacy 0xCF8 without one), a full
  bus/device/function scan, BAR sizing with decode off, capability walks
  (MSI, MSI-X with table/PBA location, PCIe, ACS/ATS/PASID).
* **AMD-Vi IOMMU** (M7c): device table for all 65536 functions, command
  buffer with COMPLETION_WAIT, event log on the IOMMU's own MSI. Every
  function starts **blocked**; a claimed function gets its own protection
  domain with 4-level I/O page tables holding only its driver's buffers.
* **Device handles** (M7d), syscalls 81–88 (SYSCALLS.md): `DEVICE_LIST`,
  `DEVICE_CLAIM` (exclusive, endpoints only, refused without an IOMMU),
  `DEVICE_CONFIG` (filtered), `DEVICE_MAP_REGION` (BARs uncached or WC, with
  the MSI-X table and PBA pages left unmapped as in VFIO), `DEVICE_IRQ`
  (MSI-X entry or MSI to an event), `DMA_ALLOC`/`DMA_FREE` (pinned sections
  mapped in the caller and in the device's domain), `DEVICE_RESET` (FLR,
  header restored). Releasing stops bus mastering, resets, blocks the
  function in the IOMMU, and only then unpins its memory.

## Verification

* Host suites: main 196 (new: high-memory PMM including contiguous runs,
  BAR decoding, ACPI checksums, AMD-Vi page tables), M3 70+69 (new: PAT
  bits, WC user leaves unmap and are never freed as frames), M4 474,
  M5 711, M6 173.
* `make qemu` (q35, 6 GiB, AMD IOMMU, NVMe disk) ends with
  `M7_OK TweakKernel 0.8.0-m7`. `m7-main`, in ring 3:
  - enumerates devices, is refused the host bridge, an absent function and a
    second claim, and claims the NVMe controller;
  - reads config space, and is refused BAR, interrupt-line, misaligned and
    out-of-range accesses; reserved command bits are filtered;
  - maps BAR0 (refused WC: not prefetchable), resets and enables the
    controller with admin queues in DMA memory, binds MSI-X vectors 0 and 1
    to events, identifies the controller (`QEMU NVMe Ctrl`, serial
    `tweak0001`) and namespace 1, creates an I/O queue pair, and reads LBA 0
    and LBA 800, checking the signatures `scripts/qemu.sh` wrote;
  - shows the IOMMU confines the device: data written to the disk from a
    device-read-only buffer reads back, while a read *into* that buffer, into
    a freed buffer, and into a never-mapped address all leave memory
    untouched; the queues keep working afterwards;
  - resets the function (FLR), unbinds, unmaps, closes, and sees the device
    unclaimed. The kernel then checks no device, vector, DMA buffer, object
    or page is left.
* Passes under OVMF and SeaBIOS (`TWEAK_FIRMWARE=bios`), and with 512 MiB
  (no high RAM). `make shell-qemu` still boots TweakShell (now with its page
  tables above 4 GiB and a WC framebuffer).

## Limits

* **Real hardware is untested.** Everything above ran under QEMU 8.2 (TCG).
* **x2APIC is untested**: QEMU 8.2's TCG cannot emulate it (9.0 can). The
  kernel uses x2APIC only when firmware already enabled it, and never
  switches to it itself.
* **IOMMU fault events are not exercised.** QEMU 8.2's AMD-Vi model checks
  permissions on directory entries but not on the leaf, and returns silently
  on an absent entry, so with correct tables it blocks DMA without ever
  logging a fault. The event-log drain is written to the specification but
  has only been seen empty. (Blocking itself is proven by the data checks.)
* **No interrupt remapping** yet: MSIs pass through the IOMMU. The MSI-X
  table pages are kept out of the driver's mapping, but a device can still
  write to the interrupt range. Interrupt remapping is the next IOMMU step.
* **No INTx**: devices need MSI or MSI-X.
* **Claiming is not namespace-gated yet**: any process may claim an
  unclaimed endpoint (the IOMMU still confines what the device can reach).
* DMA buffers are sections: at most 4 MiB each, 16 per device, and sections
  are a system-wide pool of 16. `DMA_MAP` of existing memory is not done.
* The low 4 GiB of the HHDM still maps the MMIO holes write-back (MTRRs
  make them uncached in practice; nothing accesses them through it).
* Still uniprocessor; the MADT CPU count is recorded for SMP.
* No AML interpreter: power resources (the RTX 5050), lid, battery and
  suspend still need it.
