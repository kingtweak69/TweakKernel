# TweakKernel M13 engineering report

Milestone 13 makes USB input usable on real machines: **USB hubs** and
**hot-plug**. Branch `develop/m7-acceptance`. Version `0.13.0-m13`. No ABI
change.

## 1. Implemented

- **Job-driven xHCI driver** (`kernel/drivers/xhci.c`, rewritten). All
  device work runs from the timer tick as queued jobs: "root port changed"
  and "hub port changed". Each is a coroutine that resumes on command or
  transfer completion, with deadlines. Boot enumeration uses the same path.
- **USB 2.0/1.1 hubs**, up to five tiers. The driver reads the hub
  descriptor, sets the hub slot context (ports, TT think time), powers the
  ports, opens the status-change endpoint, and reads, acknowledges and
  resets ports. Children get their route string and transaction
  translator.
- **Hot-plug and unplug** on root ports and hub ports, including quick
  re-plugs. Unplugging releases held keys, disables slots leaves-first and
  frees every page.
- **Stalled control requests** (devices that refuse SET_IDLE or
  SET_PROTOCOL) are recovered with Reset Endpoint and Set TR Dequeue.
- Pure helpers in `kernel/core/hid.c`: hub descriptor parsing, port speed,
  route strings, key release.

## 2. Verified

- **QEMU:** the session is typed on a keyboard behind a hub. A mouse is
  hot-plugged behind the hub while the root-port mouse is unplugged, and the
  new mouse's motion and clicks arrive exactly. A keyboard is hot-plugged on
  a root port while the hub's keyboard is unplugged, and typing continues on
  it. Removing the hub tears down its devices. All earlier boots still pass.
- **Host:** `test_m8` 455 checks (hub descriptors, speeds, routes, key
  release), under sanitizers too; every other suite unchanged.

## 3. Limits

- USB 3 hubs are recognised and skipped. Their USB 2 half, which carries
  keyboards and mice, works.
- Report-protocol HID (gamepads, extra mouse buttons, tablets) is still
  missing.
- Polling: up to 10 ms of latency, and up to about 130 ms before a device
  plugged into a full-speed hub is noticed.
- Real hardware is still untested.

## 4. Next

1. Report-protocol HID with a report descriptor parser (gamepads).
2. Interrupts: IOAPIC/MSI, then interrupt-driven xHCI and NVMe.
3. A real-hardware boot (USB stick image).
