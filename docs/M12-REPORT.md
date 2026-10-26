# TweakKernel M12 engineering report

Milestone 12 adds **USB keyboards and mice**: an xHCI host controller driver
and a USB HID boot-protocol layer, with mouse input exposed to programs.
Branch `develop/m7-acceptance`. Version `0.12.0-m12`. ABI 2; no new calls
(`INPUT_OPEN` gains the pointer device).

## 1. Implemented

- **xHCI driver** (`kernel/drivers/xhci.c`), polled. It takes the
  controller from the firmware (legacy-support handoff), resets it, and
  sets up the device context array, scratchpad, command ring and event
  ring. Each connected root port is reset if needed, then gets a slot,
  is addressed (with an EP0 packet-size fix for full speed), and has its
  device and configuration descriptors read. Boot keyboards and mice get
  their configuration selected, boot protocol set, the interrupt IN
  endpoint configured, and eight transfers queued. The timer tick drains
  events and re-queues transfers. Every field the controller returns is
  checked against what was submitted.
- **HID layer** (`kernel/core/hid.c`): bounds-checked descriptor parsing,
  interval conversion, keyboard reports to presses and releases (rollover
  ignored), mouse reports to motion, wheel and buttons.
- **Input:** a pointer queue next to the keyboard queue (`INPUT_OPEN 1`,
  16-byte events, motion merging). USB and PS/2 keyboards share the
  keyboard queue.
- **Shared MMIO window** allocator (`pci_map_bar`) and a timer tick hook.
- **Userland:** `tweak-rt` `input::Mouse` and `sys::PointerEvent`; `tsh`
  `mouse` totals motion and clicks until a key is pressed.

## 2. Verified

- **QEMU:** the first boot attaches `usb-kbd` and `usb-mouse`. The whole
  session is typed over USB (and PS/2 provably receives nothing), and
  monitor mouse moves and clicks arrive exactly (`moved +35,-7 ... left 1
  right 1`). The boot USB stick is enumerated and left alone. Later boots
  without USB input use PS/2. All earlier acceptance still passes.
- **Host:** `test_m8` 441 checks (pointer queue, HID parsing including
  20,000 mutated descriptors, report decoding), under sanitizers too; all
  other suites unchanged.

## 3. Limits

- Root-port devices only: no hubs, so keyboards behind a hub (including
  many laptop internal keyboards and monitor hubs) are not found yet.
- No hot-plug after boot; no report-protocol HID (extra mouse buttons,
  tablets, gamepads); no interrupts (10 ms polling).
- Real hardware is untested; controller quirks will show up there.

## 4. Next

1. USB hubs and hot-plug (needed for real PCs).
2. Report-protocol HID with a report descriptor parser (gamepads, gaming
   mice).
3. Interrupts: IOAPIC and MSI, then interrupt-driven NVMe and xHCI.
