#!/bin/sh
# Boot the TweakKernel disk image under QEMU and require the M0-M6 serial proof.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
IMG="$BUILD/disk.img"
LOG="$BUILD/serial.log"
TIMEOUT="${QEMU_TIMEOUT:-60}"
PYTHON_BIN="${PYTHON:-python3}"

if [ ! -f "$IMG" ]; then
    echo "missing $IMG; run make first" >&2
    exit 1
fi

if [ -n "${QEMU:-}" ]; then
    QEMU_BIN=$QEMU
elif command -v qemu-system-x86_64 >/dev/null 2>&1; then
    QEMU_BIN=$(command -v qemu-system-x86_64)
elif [ -x /opt/tweak-sys/usr/bin/qemu-system-x86_64 ]; then
    QEMU_BIN=/opt/tweak-sys/usr/bin/qemu-system-x86_64
else
    echo "qemu-system-x86_64 not found. Install qemu-system-x86." >&2
    exit 1
fi

pick_fw() {
    for f in "$@"; do
        if [ -f "$f" ]; then
            echo "$f"
            return 0
        fi
    done
    return 1
}

# TWEAK_FIRMWARE=bios boots the same image through QEMU's SeaBIOS (legacy
# BIOS, as on Contabo VPSes) instead of OVMF.
FIRMWARE="${TWEAK_FIRMWARE:-uefi}"
if [ "$FIRMWARE" = bios ]; then
    FW_ARGS=""
    DISK_DEV="ide-hd,drive=disk,bootindex=0"
else
CODE=${OVMF_CODE:-$(pick_fw \
    /usr/share/OVMF/OVMF_CODE_4M.fd \
    /usr/share/ovmf/OVMF_CODE_4M.fd \
    /opt/tweak-sys/usr/share/OVMF/OVMF_CODE_4M.fd \
    /usr/share/OVMF/OVMF_CODE.fd || true)}
VARS_SRC=${OVMF_VARS:-$(pick_fw \
    /usr/share/OVMF/OVMF_VARS_4M.fd \
    /usr/share/ovmf/OVMF_VARS_4M.fd \
    /opt/tweak-sys/usr/share/OVMF/OVMF_VARS_4M.fd \
    /usr/share/OVMF/OVMF_VARS.fd || true)}
if [ -z "$CODE" ] || [ -z "$VARS_SRC" ]; then
    echo "OVMF firmware not found. Install ovmf or set OVMF_CODE and OVMF_VARS." >&2
    exit 1
fi
cp "$VARS_SRC" "$BUILD/OVMF_VARS.fd"
    FW_ARGS="-drive if=pflash,format=raw,readonly=on,file=$CODE -drive if=pflash,format=raw,file=$BUILD/OVMF_VARS.fd -device qemu-xhci,id=xhci"
    DISK_DEV="usb-storage,drive=disk,bootindex=0"
fi

case "$QEMU_BIN" in
    /opt/tweak-sys/*)
        export LD_LIBRARY_PATH="/opt/tweak-sys/usr/lib/x86_64-linux-gnu:/opt/tweak-sys/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        ;;
esac

rm -f "$LOG" "$BUILD/debugcon.log" "$BUILD/m6-screen.ppm"
# M7: an NVMe disk with a known first sector for the user-space driver to
# read back, and an AMD IOMMU in front of every device.
NVME_IMG="$BUILD/nvme.img"
"$PYTHON_BIN" - "$NVME_IMG" <<'PY'
import sys
data = bytearray(16 << 20)
sig = b"TWEAKNVME LBA0 " + bytes(range(256))
data[:len(sig)] = sig
data[512:512 + 12] = b"TWEAKNVME 1\0"
data[4096 * 100:4096 * 100 + 16] = b"TWEAKNVME LBA800"
open(sys.argv[1], "wb").write(data)
PY
# QEMU 10.1+ added amd-iommu's dma-remap property and defaults it to off:
# the IOMMU then takes our tables and commands but emulated devices bypass
# translation, so the NVMe would DMA to raw physical addresses. Older QEMU
# always translates and rejects the property.
if "$QEMU_BIN" -machine q35 -device amd-iommu,help 2>/dev/null | grep -q "dma-remap="; then
    DEFAULT_IOMMU="-device amd-iommu,dma-remap=on"
else
    DEFAULT_IOMMU="-device amd-iommu"
fi
IOMMU_ARGS="${QEMU_IOMMU:-$DEFAULT_IOMMU}"
MON="$BUILD/qemu-monitor.sock"
rm -f "$MON"
# M6: type into the guest's PS/2 keyboard once it is listening, then keep a
# picture of the screen for the record.
$PYTHON_BIN "$ROOT/scripts/qemu_monitor.py" "$MON" "$LOG" \
    "m6: keyboard ready" "keys:a,b" \
    "M6_OK" "screendump:$BUILD/m6-screen.ppm" &
MON_PID=$!
set +e
timeout "$TIMEOUT" "$QEMU_BIN" \
    -monitor unix:"$MON",server,nowait \
    -machine q35 \
    $IOMMU_ARGS \
    -m "${QEMU_MEM:-6G}" \
    -smp 1 \
    -cpu "${QEMU_CPU:-qemu64}" \
    -no-reboot \
    -no-shutdown \
    -display none \
    -vga std \
    -nic none \
    $FW_ARGS \
    -drive id=disk,if=none,format=raw,file="$IMG" \
    -device "$DISK_DEV" \
    -drive id=nvm,if=none,format=raw,file="$NVME_IMG" \
    -device nvme,serial=tweak0001,drive=nvm \
    -serial file:"$LOG" \
    -debugcon file:"$BUILD/debugcon.log"
QEMU_RC=$?
set -e
wait "$MON_PID" 2>/dev/null || true

if [ ! -f "$LOG" ]; then
    echo "QEMU produced no serial log (status $QEMU_RC)" >&2
    exit 1
fi

fail=0
for needle in \
    "tweakboot: jump" \
    "TweakKernel 0.7.0-m6" \
    "handoff: magic ok" \
    "uefi-mem:" \
    "pmm: self-test ok" \
    "vmm: self-test ok" \
    "heap: self-test ok" \
    "idt: self-test ok" \
    "timer: self-test ok" \
    "task: worker ran" \
    "M0_OK" \
    "user: ring3" \
    "syscall: pid=1" \
    "syscall: pid=2" \
    "sched: preempt" \
    "proc: exit" \
    "proc: fault" \
    "vec=6" \
    "ud: enter" \
    "init: mapped" \
    "M1_OK TweakKernel 0.3.0-m2" \
    "sleep: woke" \
    "anon: unmapped" \
    "spawn: rejected" \
    "child: perm" \
    "ipc: recv" \
    "proc: block" \
    "proc: wake" \
    "wait: stale" \
    "reap: balanced" \
    "orphan: detached" \
    "orphan: child" \
    "orphan: exited" \
    "orphan: reused" \
    "orphan: reaped" \
    "M2_OK TweakKernel 0.3.0-m2" \
    "m3: copy and protect" \
    "m3: vm reuse and exhaustion" \
    "m3: handles and queues" \
    "m3: lifecycle and faults" \
    "M3_OK TweakKernel 0.4.0-m3" \
    "fpu: per-thread x87+sse" \
    "m4: threads" \
    "m4: tls" \
    "m4: fp" \
    "m4: thread exit and join" \
    "m4: event and semaphore" \
    "m4: dup and rights" \
    "m4: vm" \
    "m4: exception" \
    "m4: compat rejected" \
    "m4: section" \
    "m4: process exit" \
    "m4: malformed and limits" \
    "m4: accounting procs=0 threads=0 objects=0 section-pages=0" \
    "M4_OK TweakKernel 0.5.0-m4" \
    "m5: handles" \
    "m5: wait-all" \
    "m5: mutex" \
    "m5: suspend" \
    "m5: context" \
    "m5: apc" \
    "m5: namespace" \
    "m5: image" \
    "m5: file" \
    "m5: completion" \
    "m5: accounting procs=0 threads=0 objects=0 section-pages=0" \
    "M5_OK TweakKernel 0.6.0-m5" \
    "ps2: keyboard on irq1" \
    "m6: terminal channel and tsh" \
    "m6: framebuffer" \
    "m6: keyboard scancodes" \
    "m6: accounting procs=0 threads=0 objects=0 devices=released" \
    "M6_OK TweakKernel 0.7.0-m6" \
    "pat: wb wt uc- uc wc wt uc- uc" \
    "pmm: above-4g" \
    "acpi: rev=" \
    "apic: lapic id=" \
    "ioapic: id=" \
    "timer: source=lapic" \
    "via=ioapic" \
    "pci: ecam seg=0" \
    "nvme class=1.8.2 pcie msix" \
    "functions via ecam" \
    "iommu: amd-vi" \
    "iommu: self-test ok" \
    "TweakKernel 0.8.0-m7" \
    "m7: claimed the nvme controller" \
    "m7: config space filtered" \
    "m7: msi-x vectors bound to events" \
    "m7: controller enabled, admin queues in DMA memory" \
    "m7: nvme read through iommu ok" \
    "m7: iommu blocked device dma to unmapped, read-only and freed memory" \
    "m7: released" \
    "device: released " \
    "m7: accounting procs=0 threads=0 objects=0 devices=0" \
    "M7_OK TweakKernel 0.8.0-m7"
do
    if ! grep -q "$needle" "$LOG"; then
        echo "missing serial marker: $needle" >&2
        fail=1
    fi
done
if grep -q "m3: FAIL" "$LOG" || grep -q "m4: FAIL" "$LOG" || grep -q "m5: FAIL" "$LOG" || grep -q "m6: FAIL" "$LOG" || grep -q "m7: FAIL" "$LOG" || grep -q "acceptance: incomplete" "$LOG" || grep -q "PANIC:" "$LOG" || grep -q "fault: leaked" "$LOG" || grep -q "ud: leaked" "$LOG" ||
    grep -q "init: invalid accepted" "$LOG" || grep -q "reap: leak" "$LOG"; then
    echo "serial log contains PANIC or a leaked fault" >&2
    fail=1
fi
first_line() {
    grep -n -m 1 "$1" "$LOG" | cut -d: -f1
}
ok_line=$(first_line "M1_OK TweakKernel 0.3.0-m2")
if [ -n "$ok_line" ]; then
    for earlier in \
        "vec=6" \
        "init: mapped" \
        "id=4 -> -5" \
        "id=99 -> -1" \
        "proc: exit pid=1" \
        "proc: exit pid=2" \
        "proc: fault pid=3"
    do
        n=$(first_line "$earlier")
        if [ -z "$n" ] || [ "$n" -gt "$ok_line" ]; then
            echo "M1_OK is not after: $earlier" >&2
            fail=1
        fi
    done
fi
m2_line=$(first_line "M2_OK TweakKernel 0.3.0-m2")
if [ -z "$ok_line" ] || [ -z "$m2_line" ] || [ "$m2_line" -lt "$ok_line" ]; then
    echo "M2_OK is not after M1_OK" >&2
    fail=1
fi
if [ -n "$m2_line" ]; then
    for earlier in \
        "sleep: woke" \
        "anon: unmapped" \
        "spawn: rejected" \
        "child: perm" \
        "ipc: recv" \
        "reap: balanced" \
        "wait: stale" \
        "orphan: detached" \
        "orphan: child" \
        "orphan: exited" \
        "orphan: reused" \
        "orphan: reaped"
    do
        n=$(first_line "$earlier")
        if [ -z "$n" ] || [ "$n" -gt "$m2_line" ]; then
            echo "M2_OK is not after: $earlier" >&2
            fail=1
        fi
    done
fi
m3_line=$(first_line "M3_OK TweakKernel 0.4.0-m3")
if [ -n "$m3_line" ]; then
    for earlier in "M2_OK" "m3: copy and protect" "m3: vm reuse and exhaustion" \
        "m3: handles and queues" "m3: lifecycle and faults" "status=0 name=m3-parent"
    do
        n=$(first_line "$earlier")
        if [ -z "$n" ] || [ "$n" -ge "$m3_line" ]; then
            echo "M3_OK is not after: $earlier" >&2
            fail=1
        fi
    done
fi
m4_line=$(first_line "M4_OK TweakKernel 0.5.0-m4")
if [ -n "$m4_line" ]; then
    if [ "$(grep -c "M4_OK" "$LOG")" -ne 1 ]; then
        echo "M4_OK printed more than once" >&2
        fail=1
    fi
    prev=0
    for earlier in "M3_OK TweakKernel 0.4.0-m3" "m4: threads" "m4: tls" "m4: fp" "m4: thread exit and join" \
        "m4: event and semaphore" "m4: dup and rights" "m4: vm" "m4: exception" "m4: compat rejected" \
        "m4: section" "m4: process exit" "m4: malformed and limits" "status=0 name=m4-parent" "m4: accounting"
    do
        n=$(first_line "$earlier")
        if [ -z "$n" ] || [ "$n" -ge "$m4_line" ] || [ "$n" -lt "$prev" ]; then
            echo "M4_OK is not after (in order): $earlier" >&2
            fail=1
        fi
        [ -n "$n" ] && prev=$n
    done
fi
m5_line=$(first_line "M5_OK TweakKernel 0.6.0-m5")
if [ -n "$m5_line" ]; then
    if [ "$(grep -c "M5_OK" "$LOG")" -ne 1 ]; then
        echo "M5_OK printed more than once" >&2
        fail=1
    fi
    prev=0
    for earlier in "M4_OK TweakKernel 0.5.0-m4" "m5: handles" "m5: wait-all" "m5: mutex" "m5: suspend" \
        "m5: context" "m5: apc" "m5: namespace" "m5: image" "m5: file" "m5: completion" "m5: done" \
        "status=0 name=m5-main" "m5: accounting"
    do
        n=$(first_line "$earlier")
        if [ -z "$n" ] || [ "$n" -ge "$m5_line" ] || [ "$n" -lt "$prev" ]; then
            echo "M5_OK is not after (in order): $earlier" >&2
            fail=1
        fi
        [ -n "$n" ] && prev=$n
    done
fi
m6_line=$(first_line "M6_OK TweakKernel 0.7.0-m6")
if [ -n "$m6_line" ]; then
    prev=0
    for earlier in "M5_OK TweakKernel 0.6.0-m5" "m6: terminal channel and tsh" "m6: framebuffer" \
        "m6: keyboard ready" "m6: keyboard scancodes" "m6: done" "status=0 name=m6-main" "m6: accounting"
    do
        n=$(first_line "$earlier")
        if [ -z "$n" ] || [ "$n" -ge "$m6_line" ] || [ "$n" -lt "$prev" ]; then
            echo "M6_OK is not after (in order): $earlier" >&2
            fail=1
        fi
        [ -n "$n" ] && prev=$n
    done
fi
if [ "$QEMU_RC" -ne 124 ] && [ "$QEMU_RC" -ne 0 ]; then
    echo "unexpected QEMU failure: $QEMU_RC" >&2
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    echo "----- serial log -----" >&2
    tail -n 160 "$LOG" >&2 || true
    exit 1
fi
echo "M7 acceptance passed (QEMU status $QEMU_RC)"
exit 0
