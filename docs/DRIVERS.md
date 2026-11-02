# TweakKernel driver model (design, post-M6)

Status: design. Nothing here is implemented yet unless marked **exists**.
This document fixes the direction so that work from M7 on does not paint the
kernel into a corner. It is read together with `LINUX-COMPAT.md`.

## Goals

1. Drive real hardware on the target laptop (MSI Cyborg A17: Ryzen 7 260,
   Radeon 780M iGPU, RTX 5050 Laptop dGPU, NVMe, MT7922 Wi-Fi), starting with
   storage and the Radeon.
2. A driver bug must not take the kernel down. A GPU hang or a crashed driver
   is a restarted process, not a reboot.
3. Drivers are developed on Linux first (VFIO) and moved to TweakKernel with a
   thin shim, not a rewrite.
4. The same device layer serves three consumers: native TweakOS programs, the
   Linux compatibility runtime (`LINUX-COMPAT.md`), and later GPU passthrough
   to a virtual machine.

## Decision: drivers are user processes holding device handles

The kernel owns the things only the kernel can own: discovery (ACPI, PCIe),
the IOMMU, interrupt routing, physical memory, and handles. A driver is an
ordinary process that is given a **device handle** and from it gets exactly
the resources of that one device: its register windows, its interrupts, and
DMA mappings the IOMMU confines to memory the driver chose.

This is deliberately the same shape as Linux VFIO (device fd, region mmap,
IOMMU DMA map, eventfd interrupts). A driver written against a small
"device access" interface runs on Debian over VFIO and on TweakKernel over
device handles; only that interface's backend changes.

What stays in the kernel: interrupt controller, timer, the framebuffer
console (**exists**, `fbcon.c`), PS/2 (**exists**, `ps2.c`), the IOMMU
driver, and the ACPI/PCIe enumeration. Everything with a large or vendor
specific surface (NVMe, GPU, network, USB host controllers) is a user driver.

The cost of user drivers is one IPC hop between client and driver. Hot paths
avoid it with shared-memory rings (below), so the per-operation cost is a
memory write plus a doorbell, not a syscall round trip.

## Kernel work, in order

**Status (M7, `docs/M7-REPORT.md`):** steps 1–4 are done and proven under
QEMU by a ring-3 NVMe driver, except where noted: SMP and interrupt
remapping are not done, x2APIC is used only when firmware enabled it, and
claiming is not yet namespace-gated. Steps 5–7 are next.

Each step is testable in QEMU (which emulates PCIe, an AMD IOMMU, MSI-X,
NVMe and virtio-gpu) before any real hardware.

### 1. Platform foundations

- **Local APIC and I/O APIC** replace the 8259 PIC and PIT (**the PIC/PIT
  exist** and stay as the fallback). MSI and MSI-X need the local APIC; the
  APIC timer replaces the PIT tick.
- **Physical memory above 4 GiB.** The bitmap allocator and the HHDM are both
  capped at 4 GiB today. The laptop has 16 GiB and GPU BARs (64-bit, often
  resizable to the full VRAM size) live high in the physical address space.
  The HHDM grows to cover all RAM; device windows are never in the HHDM.
- **PAT** programmed so mappings can be write-back, write-combining or
  uncached. Write-combining is required for framebuffer and VRAM windows;
  uncached for registers.
- **SMP** comes after this list, but every new subsystem documents its lock
  points the way `vm.h` and `process.c` already do.

### 2. ACPI tables and PCIe enumeration

- Parse RSDP (**the handoff already carries it**), XSDT, MADT (APIC layout),
  MCFG (PCIe ECAM windows), and the IVRS (AMD IOMMU description).
- Walk every bus through ECAM; build a device list (vendor, device, class,
  BARs, capabilities, MSI/MSI-X tables).
- The AML interpreter (DSDT/SSDT bytecode) is a separate, later step. It is
  required for laptop power control: the dGPU's power resources
  (`_PR3`, `_PS0`/`_PS3`), backlight, lid, battery and suspend all live in
  AML. Without it the RTX 5050 may never power on.

### 3. IOMMU (AMD-Vi)

- One protection domain per device handle. A device can only DMA to pages
  its driver mapped into that domain; everything else faults and is logged.
- Interrupt remapping, so a device cannot forge interrupts.
- Later: PASID support, letting a device share a process's page tables
  (shared virtual memory). This is what serious GPU compute wants.

### 4. Device handles (new handle type `HANDLE_DEVICE`)

Syscalls (names indicative; numbers assigned when implemented, append-only
as always):

| Call | Purpose |
|---|---|
| `DEVICE_LIST` | Enumerate devices the caller may claim (namespace-gated) |
| `DEVICE_CLAIM` | Get exclusive `HANDLE_DEVICE` for one PCI function |
| `DEVICE_CONFIG` | Read/write config space (filtered: no BAR or MSI rewrites behind the kernel's back) |
| `DEVICE_MAP_REGION` | Map a BAR into the caller as a `VR_DEVICE` region (**region kind exists** since M6) with a chosen cache mode |
| `DEVICE_IRQ` | Bind MSI/MSI-X vector *n* to an event handle; the kernel masks/acks |
| `DMA_ALLOC` | Allocate pinned, physically backed memory, map it in the caller and in the device's IOMMU domain, return both addresses |
| `DMA_MAP` / `DMA_UNMAP` | Map existing caller memory into the IOMMU domain (pins it) |
| `DEVICE_RESET` | Function-level reset where supported |

Releasing the handle (or the driver dying) resets the device, tears down
its IOMMU domain and unpins its memory. A crashed driver is restarted by a
supervisor and re-claims the device.

### 5. Buffer and fence objects

For GPUs and the compositor:

- **Buffer objects**: a section whose pages may be DMA-mapped by a driver and
  mapped by clients. Sections are capped at 4 MiB today (`SECTION_MAX_BYTES`);
  that cap goes. Buffers are passed between processes as handles (an app
  renders, hands the buffer handle to TweakDesktop, zero copies). This is
  TweakKernel's equivalent of Linux dma-buf.
- **Fence objects**: signalled when the device finishes work; waitable with
  the existing wait calls (`WAIT_ONE`/`WAIT_ANY`/`WAIT_MULTIPLE`,
  **exist**), exportable to other processes. Equivalent of Linux sync files
  and DRM syncobjs.
- **Handle passing over ports.** `SEND`/`RECV` (**exist**) gain the ability
  to carry handles, as `SPAWN_EX`/`INHERIT_EX` already do at spawn time.

### 6. Submission rings

A client and a driver share a ring (section) and an event pair. Submitting
work is: write the descriptor into the ring, signal the doorbell event. The
driver drains the ring and signals fences. No syscall per command and no
copy of command buffers. The Linux runtime's GPU ioctls translate onto these
rings, which keeps frame times close to native.

### 7. Firmware

GPUs (and the Wi-Fi chip) do not run without vendor firmware that is signed
and cannot be replaced. Loading it is unavoidable for any OS on this
hardware. Firmware is data handed to the device, never executed by the CPU.
Source of the blobs: first embedded in the boot image, later read from disk
(needs the NVMe driver and a filesystem).

## Drivers, in order

1. **NVMe** (QEMU first, then the Micron 2500). Proves claim, BAR mapping,
   MSI-X, DMA and the IOMMU end to end. Unblocks firmware loading and a real
   root filesystem.
2. **virtio-gpu** (QEMU). Proves buffer objects, fences, rings and the
   TweakDesktop path without real-GPU risk.
3. **Radeon 780M (RDNA3, Phoenix)**, developed over VFIO on Debian, then
   moved:
   1. Display (DCN): modesetting, page flips on vblank, hardware cursor,
      external monitors. Replaces the UEFI GOP framebuffer.
   2. Bring-up: PSP firmware load, GART/VM page tables, interrupt handler
      ring, command queues.
   3. SDMA (the copy engine): fills and copies with no shaders. Takes most
      2D work off the CPU.
   4. Small hand-written shaders (RDNA3 ISA, which AMD documents) for glyphs,
      quads and blending: enough for TweakShell, TweakDesktop and TweakBrowser
      paint.
   5. The amdgpu DRM interface (see `LINUX-COMPAT.md`) so Mesa (RADV) runs
      unmodified under the Linux runtime. That is the gaming path for the
      iGPU.
   The power and clock controller (SMU) is left on AMD firmware defaults. The
   driver never changes voltages, clocks or fan behaviour.
4. **RTX 5050 (Blackwell)**. NVIDIA's open kernel modules are the reference
   for its firmware (GSP) message interface. Needs AML for power. Two
   possible upper interfaces for the Linux runtime: NVIDIA's own resource
   manager ioctls (the only road to NVIDIA's Vulkan driver and CUDA, and the
   userspace must match one pinned driver version), or the nouveau interface
   for Mesa's NVK (no CUDA). Decided when we get there.

## Development on Linux (VFIO)

- The driver is a normal program. Its device-access backend uses VFIO on
  Debian and device handles on TweakKernel.
- The Radeon drives the laptop panel. Unbinding it from amdgpu for VFIO
  blanks the internal display; work happens over SSH. AMD iGPUs often cannot
  be reset without a reboot, so expect one between some runs.
- The RTX can be unbound without losing the display, so NVIDIA work is easier
  to iterate on, but it needs the hybrid power handling to stay powered.

## Non-goals

- A general shader compiler in the kernel or its drivers. Shader compilation
  for games is Mesa's job under the Linux runtime.
- Replacing vendor firmware.
- Changing power, clock or thermal behaviour of any device.
