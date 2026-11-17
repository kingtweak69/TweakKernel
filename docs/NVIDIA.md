# NVIDIA GPUs on TweakOS Native

Bringing up NVIDIA's Blackwell laptop GPUs (GB20x, RTX 50 series), first
the GB207 in an MSI laptop (RTX 5050 Laptop, 10de:2d98). The driver is a
program, `gpu` (`native/gpu`), using the kernel's device calls (PCI_*,
DMA_*; SYSCALLS.md 0.18.0 and 0.18.1). The structures it hands to the GPU
are built by the pure `nvfw` crate (`native/nvfw`), host-tested.

The reference is Linux's nouveau driver (MIT). The paths below are under
`drivers/gpu/drm/nouveau/nvkm/` in Linux. The firmware is NVIDIA's
(linux-firmware, `scripts/fetch-nvidia-firmware.sh`; see the licence note
in REAL-HARDWARE.md).

## Stage 1: read-only report (`gpu nvidia`)

| What | Register | On the GB207 laptop |
|---|---|---|
| chip id | `PMC_BOOT_42` 0xa00, bits 28:20 | 0x1b7 |
| VRAM, MiB | 0x1183a4 | 8151 |
| FSP secure boot done | 0xad00bc = 0xff | 0xff |
| FSP command queue 0 head/tail | 0x8f2c00 / 0x8f2c04 | 0 / 0 |
| FSP message queue 0 head/tail | 0x8f2c80 / 0x8f2c84 | 0 / 0 |
| GSP mailbox0/1, HWCFG2 | 0x110040, 0x110044, 0x1100f4 | 0xbadf4100 (locked) |
| GSP RISC-V CPUCTL | 0x111388 (bit 7 active, 4 halted) | locked |

BAR0 is 64 MiB of registers; BAR1 maps all 8 GiB of VRAM.

## Stage 2a: GSP-FMC boot (`gpu nvidia boot`)

On Hopper and Blackwell the FSP (the GPU's security processor) boots
GSP-FMC after checking its signature. GSP-FMC lays out the WPR in VRAM,
loads the RISC-V bootloader and GSP-RM from system memory, and unlocks the
GSP. Everything below lives in DMA memory (system RAM below 4 GiB, bus
mastering on).

| Buffer | Contents | Source |
|---|---|---|
| FMC image | the `image` section of `fmc-570.144.bin` (195 KiB, contiguous) | gsp/gh100.c `gh100_gsp_oneinit` |
| GSP-RM image | `.fwimage` of `gsp-570.144.bin` (60 MiB, pages) | gsp/rm/r535/gsp.c `r535_gsp_oneinit` |
| radix3 | level 0: one pointer to level 1; level 1: the level-2 pages; level 2: the image's pages | `nvkm_gsp_radix3_sg` |
| signature | `.fwsignature_gb20x` (4 KiB) | `gb202_gsp.sig_section` |
| bootloader | `bootloader-570.144.bin`: `nvfw_bin_hdr` (magic 0x10de), data at +108, 200,704 bytes; `RM_RISCV_UCODE_DESC` v5: code +45,568, data +2,560, manifest +0, appVersion 0 | `r535_gsp_rm_boot_ctor` |
| log buffers | LOGINIT, LOGINTR, LOGRM, 64 KiB each: u64 put pointer, then each page's address | `r535_gsp_libos_init` |
| queues | one page of 129 PTEs, command queue (256 KiB), status queue (256 KiB); `msgqTxHeader` msgSize 4 KiB, 63 entries, rxHdrOff 32, entryOff 4 KiB | `r535_gsp_shared_init` |
| RM arguments | `GSP_ARGUMENTS_CACHED` (r570): the queues, cold boot, `bDmemStack` 1 | `r570_gsp_set_rmargs` |
| libos arguments | four `LibosMemoryRegionInitArgument` (32 bytes): the logs and RMARGS | `r535_gsp_libos_init` |
| WPR meta | `GspFwWprMeta` (256 bytes, r570): sysmem addresses and sizes above; nonWprHeapSize 0x220000; gspFwHeapSize 170 MiB; frtsSize 1 MiB; vgaWorkspaceSize 128 KiB; pmuReservedSize 0x1820000 | `gh100_gsp_wpr_meta_init`, rm/r570/rm.c `r570_wpr_libos3_gb20x` |
| FMC parameters | `GSP_FMC_BOOT_PARAMS` (80 bytes: bootGspRmParams at 8, 32 bytes; gspRmParams at 40; gspSpdmParams at 56): GSP-RM descriptor = the WPR meta (coherent sysmem), boot arguments = the libos page (non-coherent) | `gh100_gsp_init` |

The heap is `max(22 MiB + 14 MiB + ⌈96 KiB × GiB of VRAM⌉ + 96 MiB, 170 MiB)`
(`tu102_gsp_wpr_heap_size`). The reserved size is `align(0x220000 + 0x1820000,
2 MiB)` = 0x1c00000, which is where the FRTS region (1 MiB) starts, counted
from the end of VRAM.

The **chain-of-trust message** (`fsp/gh100.c`) is 868 bytes:
- an MCTP header (SOM and EOM set);
- an NVDM header (vendor PCI 0x7e, vendor 0x10de, type 0x14 COT);
- `NVDM_PAYLOAD_COT` version 2: the FMC image address, the FRTS VRAM
  offset and size, and the hash (48 bytes), public key (97 bytes) and
  signature (96 bytes) from the FMC file, then the FMC parameters'
  address.

It is written to the FSP's EMEM through port 0 (`0x8f2ac0` = bit 24 |
offset, then dwords to `0x8f2ac4`). Command queue tail = length − 4, then
head = 0. The reply comes back the same way (bit 25 to read), at message
queue head/tail. It is an NVDM type 0x15 response naming command 0x14,
error code 0.

The GSP then unlocks (`gh100_gsp_lockdown_released`):
- mailbox0 stops reading 0xbadf41xx;
- while FMC runs, mailbox0/1 may hold the FMC parameters' address, and
  any other non-zero value is an error;
- HWCFG2 bit 13 (RISC-V boot-ROM lockdown) clears.

After the unlock, mailbox0 must be 0. The driver writes the bootloader's
appVersion to GSP register 0x080, and the RISC-V core should be active
(CPUCTL bit 7).

`gpu nvidia boot` then watches GSP-RM for ten seconds. GSP-RM writing
to its log buffers proves it runs.

## Results on the laptop

- **0.18.1, first run:**
  - the FSP accepted the chain of trust, so it read the FMC image from
    system memory over DMA and verified it;
  - GSP-FMC then stopped with mailbox0 = 0x1c, an ACR error code.

  The FMC parameters were wrong: `gspRmParams` was at offset 48 instead
  of 40, because the 32-byte `GSP_ACR_BOOT_GSP_RM_PARAMS` had been taken
  as 40 bytes. So GSP-FMC read a "local FB" target and a bogus boot
  arguments address. Fixed. Every structure's offsets are now checked
  against gcc's layout of nouveau's r570 definitions.

- **0.18.1 with the fix, second run:**
  - the FSP accepted the chain of trust;
  - mailbox0 read 0 and the lockdown was released ("GSP-FMC booted");
  - RISC-V CPUCTL read 0x180 (active);
  - **GSP-RM ran.** Over ten seconds LOGINIT grew from 5,439 to 6,999
    and LOGRM from 181 to 300, while LOGINTR stayed at 0. The status
    queue's write pointer was already at 62.

  So stage 2a is done.

The same laptop's network controllers (`log net`):
- Realtek RTL8111/8168 gigabit Ethernet, 10ec:8168, subsystem 1462:1499;
- MediaTek MT7922 Wi-Fi 6E, 14c3:0616, subsystem 14c3:e616.

- **Why the status queue stopped at 62.** It has 63 entries, and GSP-RM
  posts only while one is free. Our read pointer (the rx header in the
  command queue) never moved, so the queue filled up and GSP-RM waited.
  0.19.0's `gpu nvidia boot` reads the queue for 15 s instead of
  watching. For each `GSP_MSG_QUEUE_ELEMENT` it decodes the RPC header's
  function and length (events from 0x1000: 0x1001 GSP_INIT_DONE, 0x1002
  RUN_CPU_SEQUENCER, 0x100c LIBOS_PRINT, ...), then advances the read
  pointer.

## Stage 2b: GSP-RM init (`gpu nvidia boot`, 0.20.0)

GSP-RM reads two RPCs before anything else. nouveau queues them before
the boot, and so does `gpu nvidia boot` now:
- `GSP_SET_SYSTEM_INFO` (function 72, `r570_gsp_set_system_info`): the
  928-byte `GspSystemInfo`. It holds:
  - the BAR0, BAR1 and BAR2 (PCI BAR 3) addresses;
  - bus/device/function, the PCI IDs and revision;
  - `maxUserVa` (Linux's x86-64 TASK_SIZE);
  - the PCI config mirror (`NV_EP_PCFGM`, 0x92000, 4 KiB on GB20x).

  There is no ACPI data (`bValid` 0), and `bIsPrimary` is 0 because the
  screen is on the integrated GPU.
- `SET_REGISTRY` (function 73): nouveau's three keys, `RMSecBusResetEnable`,
  `RMForcePcieConfigSave` and `RMDevidCheckIgnore`, all 1, as a
  `PACKED_REGISTRY_TABLE`.

How a message goes on the queue (`r535_gsp_cmdq_push`):
- the element header (48 bytes) carries the checksum, the sequence number
  and the element count;
- then the RPC header (32 bytes): version 0x03000000, signature "CPRV",
  length, function, result 0xffffffff;
- the whole thing is padded to 4 KiB entries;
- the checksum is the folded XOR of the element's 64-bit words.

The write pointer moves, and after the unlock the doorbell (GSP falcon
register 0xc00) rings.

Then the status queue is read until `GSP_INIT_DONE`, for up to 30 s
(`r535_gsp_rpc_poll`):
- `RUN_CPU_SEQUENCER`: its register writes, read-modify-writes, polls,
  delays and reads run as nouveau runs them. The falcon core commands are
  for the Turing-to-Ada boot flow and stop the run if they appear.
- `OS_ERROR_LOG`: printed with its text.
- Replies to our two RPCs: printed with their result.

The queue code is `nvfw::rpc`, host-tested:
- element layout and checksum;
- pushes that wrap round the end and respect GSP-RM's read pointer;
- multi-entry messages read across the end;
- corrupt lengths refused;
- the payload offsets, checked against gcc's layout of nouveau's r570
  structures;
- sequencer decoding.

## Stage 2b result on the laptop (0.20.0)

GSP-RM finished initialising: `GSP_INIT_DONE`, result 0, as message 19 of
19 in the status queue. The others were all events, no errors:
- `GSP_LOCKDOWN_NOTICE` ×14 (one-byte payloads);
- `LIBOS_PRINT` ×2;
- `POST_NOCAT_RECORD` ×2 (1212 bytes each).

There were no `RUN_CPU_SEQUENCER` requests. Neither RPC sent a reply
message, as nouveau's NOSEQ/NOWAIT policies expect. The logs grew to
LOGINIT 535, LOGINTR 2 and LOGRM 246, and mailbox0 stayed 0.

Next (stage 3): `GET_GSP_STATIC_INFO` (the GPU's static configuration:
name, VRAM regions, engines), then an RM client, device and subdevice, as
nouveau's `r535_gsp_oneinit` and `nvkm_gsp_client_device_ctor` set them up.

## Stage 3: the GPU describes itself (`gpu nvidia boot`, 0.20.0)

After `GSP_INIT_DONE`, `gpu nvidia boot` goes on as nouveau's
`r570_gsp_get_static_info` does:

1. **`GET_GSP_STATIC_INFO`** (function 65). The reply is the 1656-byte
   `GspStaticConfigInfo`. It holds:
   - the GPU's name and short name;
   - VRAM size, bus width, RAM type and L2 size;
   - the VRAM regions;
   - the BAR1/BAR2 page directory bases;
   - the handles of GSP-RM's internal client, device and subdevice.

   The offsets come from gcc on nouveau's r570 definitions.
2. **GPCs and TPCs.** Two `GSP_RM_CONTROL` calls (function 76) go to the
   internal subdevice: `GET_FERMI_GPC_INFO` (0x20800137), then
   `GET_FERMI_TPC_INFO` (0x20800138) for each GPC.
3. **Our own driver session.** `GSP_RM_ALLOC` (function 103) creates:
   - an RM client (`NV01_ROOT`, handle 0xc1d00001, r570's 120-byte
     `NV0000_ALLOC_PARAMETERS`);
   - a device (`NV01_DEVICE_0`);
   - a subdevice (`NV20_SUBDEVICE_0`).

   One control call runs through them, then `FREE` (function 10) releases
   the client and everything under it.

Events arriving meanwhile go through the same handler as in stage 2b.

## Stage 3 result on the laptop (0.20.0)

- Name: "NVIDIA GeForce RTX 5050 Laptop GPU" (short name "GB207-A"),
  mobile.
- VRAM: 8151 MiB in four regions. Region 0 is 0x0-0x1e6e2ffff
  (compressible, ISO); region 3 runs up to 0x1fd6fffff.
- BAR1 PDE 0x1ece96000, BAR2 PDE 0x1ed0a2000.
- GSP-RM's internal client is 0xc2000006, its device 0xabcd0080 and its
  subdevice 0xabcd2080.
- 2 GPCs (mask 0x3) and 10 TPCs, so 20 SMs: the RTX 5050 Laptop's 2560
  CUDA cores.
- Our client 0xc1d00001 allocated a device and a subdevice. A control
  through them saw GPC mask 0x3, and FREE returned status 0.

Not right yet: bus width read 0, RAM type 128 and L2 0. On this firmware
those fields sit differently from nouveau's r570 header (the name, right
after them, reads correctly). `gpu nvidia boot` now prints the raw bytes
from fb_length to the name, so the next run shows the real layout.

## Stage 4: VRAM from the CPU (`gpu nvidia boot`, 0.20.0)

Under GSP-RM, the driver manages its own VRAM, as nouveau does
(`r535_gsp_get_static_info_fb`). The regions that are its to use are the
ones that are:
- not reserved;
- not protected;
- both compressible and ISO-capable.

On the GB207 that is region 0, 0x0-0x1e6e2ffff (7790 MiB). The other three
regions are the firmware's.

Stage 4 writes VRAM through the BAR0 window, as nouveau's slow instmem
path does:
- `NV_XAL_EP_BAR0_WINDOW` (0x10fd40) takes the VRAM address >> 16;
- 1 MiB from there shows at BAR0 + 0x700000.

It writes 64 KiB of an address-dependent pattern at 256 MiB, and again in
the last 1 MiB window of region 0. Then it reads both back and puts the
window register back. Writing the second spot moves the window away, so
reading the first one back also shows the data stayed in VRAM.

Next (stage 5): BAR1. RM gives the driver BAR1's page directory
(`bar1PdeBase`); the driver fills in Hopper's MMU page tables in VRAM for
fast linear CPU access. Then come channels, so the GPU itself works on
that memory.

## Stage 4 result on the laptop (0.20.0)

Both 64 KiB patterns came back intact:
- 0x10000000;
- 0x1e6d00000, the last 1 MiB window of region 0.

TweakOS reads and writes the GPU's VRAM. The driver's VRAM is 0x0-0x1e6e2ffff
(7790 MiB).

The raw `GspStaticConfigInfo` words from offset 1224 start with
fb_length = 0x1fd700000 (8151 MiB, as expected). The words after it, where
bus width, RAM type and L2 size should be, hold small values (as read from
a photo: 3, 0, 0, 0x80?, 0x15, 0, 3). This firmware seems to leave those
fields mostly unset. Nothing depends on them; they need a clearer reading
before being decoded.

## Stage 5: the GPU runs our work (`gpu nvidia boot`, 0.20.0)

A copy-engine job submitted through a GPFIFO channel, following nouveau's
GSP path for GB20x. The values come from NVIDIA's 570.144 headers, with
layouts checked by gcc.

1. **Page tables.** `nvfw::mmu` builds them in Hopper/Blackwell's MMU v3
   format (PD4, PD3, PD2, PD1, dual-entry PD0, PT; 4 KiB pages) in driver
   VRAM. They are written through the BAR0 window and read back. They map:
   - 16 KiB of system memory (GPFIFO ring, push buffer, semaphore) at
     VA 0x200000000;
   - a 64 KiB VRAM source at 0x300000000;
   - a 64 KiB VRAM destination at 0x300100000.
2. **RM objects.** A second client, device and subdevice. Then:
   - a `FERMI_VASPACE_A` (0x90f1), externally owned (flags 0x8);
   - `NV0080_CTRL_CMD_DMA_SET_PAGE_DIRECTORY` (0x801813) on the device:
     root, 2 entries, VIDMEM;
   - a TLB invalidate through BAR0 0xb830a0/a4/b0 (`tu102_vmm_flush`).
3. **The copy engine.** It is picked from `FIFO_GET_DEVICE_INFO_TABLE`
   (0x20801112) as nouveau picks its CE channel: the lowest runlist with a
   copy engine and no graphics, skipping copy engines in the GRCE mask
   (BAR0 0x1040d8). The method buffer size comes from
   `CE_GET_FAULT_METHOD_BUFFER_SIZE` (0x20802a08).
4. **The channel.** `BLACKWELL_CHANNEL_GPFIFO_B` (0xca6f), chid 1,
   privileged. It uses the r570 368-byte `NV_CHANNEL_ALLOC_PARAMS`:
   - instance block and USERD in VRAM;
   - method buffer in system memory;
   - 1024 GPFIFO entries.

   Then BIND (0xa06f0104), GPFIFO_SCHEDULE (0xa06f0103), and a
   `BLACKWELL_DMA_COPY_B` (0xcab5) object in the channel.
5. **The job.** In the push buffer:
   - SET_OBJECT on subchannel 4;
   - the copy (`LAUNCH_DMA` 0x186);
   - a semaphore release (`LAUNCH_DMA` 0x0c), as NVIDIA's UVM does it.

   One GPFIFO entry, then GP_PUT = 1 in USERD+0x8c. The doorbell is
   BAR0 0xbb0090, written with `1<<30 | runlist<<16 | chid`
   (`gb202_chan_doorbell_handle`).
6. **Checking.** The CPU polls the semaphore for 2 s, prints anything
   GSP-RM posted (faults show up there), then compares the destination
   word by word through the BAR0 window. Freeing the client tears the
   whole thing down.

Unproven, from the spec's open questions:
- whether GSP-RM fills the instance block itself (nouveau also writes the
  PDB fields first);
- the copy engine and runlist numbering on GB207, which are read at run
  time;
- the one-launch versus two-launch semaphore.

### Stage 5, first run on the laptop

The page tables were built (root 0x20000000, 8 tables). RM accepted the
externally owned VA space and `SET_PAGE_DIRECTORY`. Then the TLB
invalidate register (BAR0 0xb830b0) never cleared its trigger bit, which
stopped the run. With GSP-RM the CPU may not own that register. The
driver now waits 2 s, prints what the register reads, asks RM instead
(`NV0080_CTRL_CMD_DMA_INVALIDATE_TLB`, 0x80180c, {hVASpace, ALL}), and
goes on even if that fails: a fresh address space has nothing cached.

### Stage 5, second run on the laptop

The TLB invalidate register reads 0xffffffff with GSP-RM running (the CPU
cannot reach it); RM's `DMA_INVALIDATE_TLB` worked. The engine list came
back, then the method buffer's DMA allocation failed: the gpu program had
used all 64 of its VM regions. The kernel now allows 256 (0.20.0, 80e6883).

### Stage 5 result on the laptop (third run)

    engines (RM type@runlist): 1@0 31@4 25@5 1d@9 9@0 d@13 10@16 36@17 3e@21 2d@21
    copy engine 4 (NV2080 type 0xd) on runlist 13; method buffer 16384 bytes
    channel 1 allocated, bound, scheduled; copy engine object 0xcab5
    submitted: 18 dwords, GP_PUT 1, doorbell 0x400d0001
    semaphore 0x7ea40001 (want 0x7ea40001), USERD GP_GET 0
    the GPU copied 64 KiB of VRAM and every word matches
    stage 5 done: the GPU ran TweakOS's work (copy engine, channel 1)

The GPU executes work TweakOS submits: our page tables, our channel, our
push buffer, its copy engine. (USERD's GP_GET reads 0: the copy finished,
so RM's USERD copy just was not written back yet; the semaphore is what
counts.) Next: BAR1 mappings for fast CPU access to VRAM, then the
graphics engine (class 0xcd97 on Blackwell) and the display.
