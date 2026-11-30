#!/bin/sh
# Boot the TweakKernel disk image under QEMU, drive the native session, and
# require the M0-M11 serial proof; then boot the same disks three more times:
# the scheduled rollback, a boot trial that cannot start a session, and the
# boot that falls back.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
IMG="$BUILD/disk.img"
DATA="$BUILD/data.img"
RUNDATA="$BUILD/run-data.img" # writable copy: the session writes to TweakFS
TFS_LBA=100352                # partition 3 (scripts/mkdata.py)
LOG="$BUILD/serial.log"
TIMEOUT="${QEMU_TIMEOUT:-120}"

if [ ! -f "$IMG" ] || [ ! -f "$DATA" ]; then
    echo "missing $IMG or $DATA; run make first" >&2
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
cp "$DATA" "$RUNDATA"

case "$QEMU_BIN" in
    /opt/tweak-sys/*)
        export LD_LIBRARY_PATH="/opt/tweak-sys/usr/lib/x86_64-linux-gnu:/opt/tweak-sys/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        ;;
esac

MON="$BUILD/qemu-monitor.sock"
LOG2="$BUILD/serial-reboot.log"
rm -f "$LOG" "$LOG2" "$BUILD/debugcon.log" "$MON" "$BUILD/screen.ppm" "$BUILD/screen.png"

# boot SERIAL_LOG DRIVE_SCRIPT: one boot of the disks, driven over the
# monitor; sets DRIVE_RC and QEMU_RC. USB_INPUT adds QEMU devices (M12: the
# first boot types through a USB keyboard and moves a USB mouse; the others
# use PS/2).
boot() {
    rm -f "$MON"
    set +e
    timeout "$TIMEOUT" "$QEMU_BIN" \
        -machine q35 \
        -m 512M \
        -smp 1 \
        -cpu qemu64,+rdrand \
        -no-reboot \
        -no-shutdown \
        -display none \
        -vga std \
        -nic none \
        -drive if=pflash,format=raw,readonly=on,file="$CODE" \
        -drive if=pflash,format=raw,file="$BUILD/OVMF_VARS.fd" \
        -device qemu-xhci,id=xhci \
        -drive id=disk,if=none,format=raw,file="$IMG"${DISK_OPTS:-} \
        -device usb-storage,drive=disk,bootindex=0 \
        $USB_INPUT \
        -drive id=data,if=none,format=raw,file="$RUNDATA" \
        -device nvme,serial=tweakm7,drive=data \
        -serial file:"$1" \
        -debugcon file:"$BUILD/debugcon.log" \
        -monitor unix:"$MON",server,nowait &
    QEMU_PID=$!
    # M8: type into the native session once it is up, then quit.
    python3 "$ROOT/scripts/qemu-drive.py" "$MON" "$1" "$BUILD" "$TIMEOUT" "$2"
    DRIVE_RC=$?
    wait "$QEMU_PID"
    QEMU_RC=$?
    set -e
}

# 0.18.0: a second display controller the firmware has no driver for (QEMU's
# ATI Rage 128 Pro), for the gpu tool to claim. 0.19.0: an Intel e1000 on
# QEMU's user network, whose host side (10.0.2.2) reaches the servers of
# qemu-netserve.py here: HTTP, HTTPS with a test CA, and DNS.
WWW="$BUILD/www"
mkdir -p "$WWW"
echo "hello from the QEMU host" >"$WWW/tweakos.txt"
printf 't1\necho remote works\nvols\n' >"$WWW/remote-cmd.txt"
printf 'github_pat_TESTONLY0123456789\n' >"$WWW/remote-token.txt"
python3 -c 'import sys; sys.stdout.buffer.write(bytes((i * 13 + (i >> 11)) & 0xFF for i in range(2 << 20)))' >"$WWW/big.bin"
python3 "$ROOT/scripts/qemu-netserve.py" "$WWW" 18080 18443 >"$BUILD/netserve.log" 2>&1 &
WWW_PID=$!
for _ in $(seq 100); do
    grep -q ready "$BUILD/netserve.log" 2>/dev/null && break
    sleep 0.1
done
if grep -q "ready dns" "$BUILD/netserve.log"; then
    export TWEAKOS_QEMU_DNS=1
else
    echo "qemu.sh: cannot bind UDP port 53 here, so the guest's DNS steps are skipped" >&2
    export TWEAKOS_QEMU_DNS=0
fi
USB_INPUT="-device usb-hub,bus=xhci.0,port=2,id=hub -device usb-kbd,bus=xhci.0,port=2.1,id=kbd0 -device usb-mouse,bus=xhci.0,port=3,id=mouse0 -device ati-vga -netdev user,id=n0 -device e1000,netdev=n0"
boot "$LOG" session
kill "$WWW_PID" 2>/dev/null || true
USB_INPUT=""
if [ ! -f "$LOG" ]; then
    echo "QEMU produced no serial log (status $QEMU_RC)" >&2
    exit 1
fi

fail=0
for needle in \
    "tweakboot: jump" \
    "TweakKernel 0.20.0-m16" \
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
    "nvme: nvme0" \
    "vol: 0 nvme0 part 1 fat32 label=TWEAKGAMES" \
    "vol: 1 nvme0 part 2 fat16 label=TWEAKDATA2" \
    "storage: nvme=1 virtio=0 usb=1 disks=2 volumes=4" \
    "gpu: 0:1.0 QEMU 1234:1111 class 0300" \
    "gpu: the screen (framebuffer 0x" \
    ") is on 0:1.0 (1234:1111) bar0" \
    "usb: usb0 QEMU     QEMU HARDDISK   , 33 MiB" \
    "vol: 3 usb0 part 1 fat16 label=TWEAKKERNEL" \
    "m7: volumes" \
    "m7: files" \
    "m7: fragmented read" \
    "m7: directories" \
    "image: rejected (32-bit PE" \
    "m7: image rejected" \
    "m7: image map and relocate" \
    "pe: hello from a windows exe" \
    "status=119 name=Hello World.ex" \
    "m7: windows exe ran" \
    "ldr: imports bound" \
    "pe: imports resolved by the loader" \
    "status=120 name=imports.exe" \
    "m7: imports via loader" \
    "m7: accounting procs=0 threads=0 objects=0 section-pages=0" \
    "M7_OK TweakKernel 0.7.0-m7" \
    "ps2: keyboard on irq1" \
    "native: starting init" \
    "init: TweakOS Native" \
    "init: hello| hello from native TweakOS" \
    "init: hello|   argv[1] = world" \
    "init: pipe ok" \
    "init: tsh --stdio ok" \
    "init: session program 2:/TweakOS/System/tsh []" \
    "init: wall clock 20" \
    "init: self-test ok" \
    "init: session started" \
    "tsh: display " \
    "tsh: ready" \
    "tsh| hello from native TweakOS" \
    "tsh|   argv[2] = two" \
    "tsh| [exit 3]" \
    "pe: hello from a windows exe" \
    "tsh| [exit 119]" \
    "tsh| [exit 120]" \
    "tsh| TweakOS Native session ok" \
    "rtc: epoch=" \
    "vol: 2 nvme0 part 3 tweakfs label=TWEAKOS" \
    "from volume 2 (tweakfs)" \
    "tsh| copied 307323 bytes" \
    "tsh| hello tweakfs" \
    "directory not empty" \
    "tfs: volume 2 snapshot 1 \"base\"" \
    "tfs: volume 2 rolled back to snapshot 1" \
    "tsh| base will be restored at the next boot" \
    "xhci: " \
    "usb: port 6 full-speed 0409:55aa hub with 8 ports" \
    "usb: port 6.1 full-speed 0627:0001 keyboard ep 81" \
    "usb: port 7 high-speed 0627:0001 mouse ep 81" \
    "usb: devices=4 keyboards=1 mice=1 hubs=1" \
    "usb: port 6.1 first keyboard report" \
    "usb: port 7 first mouse report" \
    "tsh| mouse: moved +35,-7  wheel -1  clicks: left 1 right 1 middle 0" \
    "mouse: report protocol, 5 buttons, x 8 bits, wheel yes" \
    "usb: port 7 disconnected" \
    "usb: port 6.2 first mouse report" \
    "tsh| mouse: moved -7,+9  wheel +0  clicks: left 0 right 0 middle 1" \
    "usb: port 8 first keyboard report" \
    "usb: port 6.2 disconnected" \
    "usb: port 6 disconnected"
do
    if ! grep -qF "$needle" "$LOG"; then
        echo "missing serial marker: $needle" >&2
        fail=1
    fi
done
# M12: the first boot is typed on the USB keyboard only; the second, without
# USB input devices, on PS/2.
if grep -qF "ps2: first key" "$LOG"; then
    echo "keys reached PS/2 in the USB boot" >&2
    fail=1
fi
if grep -q "m3: FAIL" "$LOG" || grep -q "m4: FAIL" "$LOG" || grep -q "m5: FAIL" "$LOG" || grep -q "m7: FAIL" "$LOG" || grep -q "acceptance: incomplete" "$LOG" || grep -q "PANIC:" "$LOG" || grep -q "fault: leaked" "$LOG" || grep -q "ud: leaked" "$LOG" ||
    grep -q "init: invalid accepted" "$LOG" || grep -q "reap: leak" "$LOG" || grep -q "panic: " "$LOG" ||
    grep -q "init: self-test FAILED" "$LOG"; then
    echo "serial log contains PANIC or a leaked fault" >&2
    fail=1
fi
first_line() {
    grep -nF -m 1 "$1" "$LOG" | cut -d: -f1
}
ok_line=$(first_line "M1_OK TweakKernel 0.3.0-m2")
if [ -n "$ok_line" ]; then
    for earlier in \
        "vec=6" \
        "init: mapped" \
        "id=4 -> -5" \
        "id=32767 -> -1" \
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
m7_line=$(first_line "M7_OK TweakKernel 0.7.0-m7")
if [ -n "$m7_line" ]; then
    if [ "$(grep -c "M7_OK" "$LOG")" -ne 1 ]; then
        echo "M7_OK printed more than once" >&2
        fail=1
    fi
    prev=0
    for earlier in "M5_OK TweakKernel 0.6.0-m5" "m7: volumes" "m7: files" "m7: fragmented read" \
        "m7: directories" "m7: image rejected" "m7: image map and relocate" "pe: hello from a windows exe" \
        "m7: windows exe ran" "ldr: imports bound" "m7: imports via loader" "m7: done" \
        "status=0 name=m7-main" "m7: accounting"
    do
        n=$(first_line "$earlier")
        if [ -z "$n" ] || [ "$n" -ge "$m7_line" ] || [ "$n" -lt "$prev" ]; then
            echo "M7_OK is not after (in order): $earlier" >&2
            fail=1
        fi
        [ -n "$n" ] && prev=$n
    done
fi
# M9: what the kernel wrote to TweakFS, read back by the independent tool.
if ! python3 "$ROOT/scripts/tweakfs.py" check "$RUNDATA" --offset "$TFS_LBA"; then
    echo "TweakFS check of the written volume failed" >&2
    fail=1
fi
NOTES=$(python3 "$ROOT/scripts/tweakfs.py" cat "$RUNDATA" --offset "$TFS_LBA" Users/test/notes.txt 2>&1 || true)
if [ "$NOTES" != "$(printf 'hello tweakfs\nsecond line')" ]; then
    echo "TweakFS: Users/test/notes.txt is not what the session wrote: $NOTES" >&2
    fail=1
fi
HELLO_OUT=$(python3 "$ROOT/scripts/tweakfs.py" cat "$RUNDATA" --offset "$TFS_LBA" Users/test/hello.out 2>&1 || true)
case "$HELLO_OUT" in
    "hello from native TweakOS"*) ;;
    *) echo "TweakFS: Users/test/hello.out does not hold the program's output" >&2; fail=1 ;;
esac
case "$HELLO_OUT" in
    *"[exit"*) echo "TweakFS: the shell's status line leaked into a redirected file" >&2; fail=1 ;;
esac
# 0.20.0: the remote link ran the command file and uploaded its output.
if ! grep -q "remote works" "$WWW/remote-out-t1.txt" 2>/dev/null || ! grep -q "exit 0" "$WWW/remote-out-t1.txt"; then
    echo "remote link: no uploaded output with the command's result ($WWW/remote-out-t1.txt)" >&2
    fail=1
fi
if python3 "$ROOT/scripts/tweakfs.py" ls "$RUNDATA" --offset "$TFS_LBA" Users/test | grep -q big.bin; then
    echo "TweakFS: the removed file is still there" >&2
    fail=1
fi
# M10: the immediate rollback undid the session's changes; the scheduled
# one is recorded and waits for the next mount.
if python3 "$ROOT/scripts/tweakfs.py" ls "$RUNDATA" --offset "$TFS_LBA" Users/test | grep -q scratch; then
    echo "TweakFS: the rolled-back directory is still there" >&2
    fail=1
fi
SNAPS=$(python3 "$ROOT/scripts/tweakfs.py" snaps "$RUNDATA" --offset "$TFS_LBA" 2>&1 || true)
case "$SNAPS" in
    "1 base "*"(rollback at next mount)") ;;
    *) echo "TweakFS: expected snapshot base scheduled for rollback, got: $SNAPS" >&2; fail=1 ;;
esac
if ! python3 "$ROOT/scripts/tweakfs.py" ls "$RUNDATA" --offset "$TFS_LBA" Users/test | grep -q temp.txt ||
    python3 "$ROOT/scripts/tweakfs.py" ls "$RUNDATA" --offset "$TFS_LBA" --snap base Users/test | grep -q temp.txt; then
    echo "TweakFS: temp.txt should be in the live tree only" >&2
    fail=1
fi
if [ "$DRIVE_RC" -ne 0 ]; then
    echo "native session drive failed" >&2
    fail=1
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

# M10: boot the same disk again. The kernel applies the scheduled rollback
# while mounting, before init runs.
boot "$LOG2" reboot
for needle in \
    "TweakKernel 0.20.0-m16" \
    "vol: 2 nvme0 part 3 tweakfs label=TWEAKOS" \
    "rw snapshots=1" \
    "vol: 2 scheduled rollback to snapshot 1: done" \
    "tsh: ready" \
    "tsh| snapshot base deleted" \
    "tsh| no snapshots" \
    "tsh| TweakOS Native reboot ok" \
    "ps2: first key" \
    "usb: devices=1 keyboards=0 mice=0 hubs=0"
do
    if ! grep -qF "$needle" "$LOG2"; then
        echo "missing serial marker (second boot): $needle" >&2
        fail=1
    fi
done
if grep -q "PANIC:" "$LOG2" || grep -q "panic: " "$LOG2"; then
    echo "second boot panicked" >&2
    fail=1
fi
if ! python3 "$ROOT/scripts/tweakfs.py" check "$RUNDATA" --offset "$TFS_LBA"; then
    echo "TweakFS check after the second boot failed" >&2
    fail=1
fi
if python3 "$ROOT/scripts/tweakfs.py" ls "$RUNDATA" --offset "$TFS_LBA" Users/test | grep -q temp.txt; then
    echo "TweakFS: after the second boot, temp.txt should be gone" >&2
    fail=1
fi
SNAPS=$(python3 "$ROOT/scripts/tweakfs.py" snaps "$RUNDATA" --offset "$TFS_LBA" 2>&1 || true)
case "$SNAPS" in
    "3 good "*"(trial fallback, 1 boots left)") ;;
    *) echo "TweakFS: expected only snapshot good as a trial fallback, got: $SNAPS" >&2; fail=1 ;;
esac
NOTES=$(python3 "$ROOT/scripts/tweakfs.py" cat "$RUNDATA" --offset "$TFS_LBA" Users/test/notes.txt 2>&1 || true)
if [ "$NOTES" != "$(printf 'hello tweakfs\nsecond line')" ]; then
    echo "TweakFS: notes.txt changed across the reboot: $NOTES" >&2
    fail=1
fi
if [ "$DRIVE_RC" -ne 0 ] || { [ "$QEMU_RC" -ne 124 ] && [ "$QEMU_RC" -ne 0 ]; }; then
    echo "second boot failed (drive $DRIVE_RC, QEMU $QEMU_RC)" >&2
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    echo "----- serial log (second boot) -----" >&2
    tail -n 80 "$LOG2" >&2 || true
    exit 1
fi

# M11: the trial boot. The "update" replaced the session shell with a text
# file, so init cannot start a session and nothing confirms the boot.
LOG3="$BUILD/serial-trial.log"
LOG4="$BUILD/serial-recovered.log"
rm -f "$LOG3" "$LOG4"
boot "$LOG3" broken
for needle in \
    "vol: 2 trial boot, fallback snapshot 3, 0 more boots before it falls back" \
    "init: spawn tsh --stdio failed" \
    "init: self-test FAILED"
do
    if ! grep -qF "$needle" "$LOG3"; then
        echo "missing serial marker (trial boot): $needle" >&2
        fail=1
    fi
done
if grep -qF "tfs: volume 2 boot confirmed" "$LOG3" || [ "$DRIVE_RC" -ne 0 ]; then
    echo "the broken trial boot was confirmed or never got as far as init (drive $DRIVE_RC)" >&2
    fail=1
fi
# The next boot falls back to `good` while mounting, before init runs.
boot "$LOG4" recovered
for needle in \
    "vol: 2 unconfirmed trial, rollback to snapshot 3: done" \
    "init: session started" \
    "tsh: ready" \
    "tfs: volume 2 trial armed, fallback snapshot 3 within 2 boots" \
    "tfs: volume 2 boot confirmed, trial ended" \
    "tsh| no trial to confirm" \
    "tsh| TweakOS Native recovered"
do
    if ! grep -qF "$needle" "$LOG4"; then
        echo "missing serial marker (recovered boot): $needle" >&2
        fail=1
    fi
done
if grep -q "PANIC:" "$LOG3" "$LOG4" || grep -q "panic: " "$LOG3" "$LOG4"; then
    echo "a trial boot panicked" >&2
    fail=1
fi
if ! python3 "$ROOT/scripts/tweakfs.py" check "$RUNDATA" --offset "$TFS_LBA"; then
    echo "TweakFS check after the recovered boot failed" >&2
    fail=1
fi
if [ "$(python3 "$ROOT/scripts/tweakfs.py" cat "$RUNDATA" --offset "$TFS_LBA" TweakOS/System/tsh | head -c 4 | od -An -tx1 | tr -d ' ')" != "7f454c46" ]; then
    echo "TweakFS: the session shell was not restored" >&2
    fail=1
fi
case "$(python3 "$ROOT/scripts/tweakfs.py" snaps "$RUNDATA" --offset "$TFS_LBA" 2>&1 || true)" in
    *"trial"*|*"rollback"*) echo "TweakFS: a trial or rollback is still pending" >&2; fail=1 ;;
esac
if [ "$DRIVE_RC" -ne 0 ] || { [ "$QEMU_RC" -ne 124 ] && [ "$QEMU_RC" -ne 0 ]; }; then
    echo "recovered boot failed (drive $DRIVE_RC, QEMU $QEMU_RC)" >&2
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    echo "----- serial log (trial boot) -----" >&2
    tail -n 40 "$LOG3" >&2 || true
    echo "----- serial log (recovered boot) -----" >&2
    tail -n 60 "$LOG4" >&2 || true
    exit 1
fi
# Boot 5: a PC that is not set up for TweakOS (a laptop). Its NVMe drive has
# an EFI system partition and other data, and no TweakOS. The kernel must
# boot, say plainly that there is no TweakOS root, and not change a byte of
# the drive.
LOG5="$BUILD/serial-laptop.log"
FOREIGN="$BUILD/laptop-drive.img"
cp "$IMG" "$FOREIGN"
truncate -s 192M "$FOREIGN"
python3 -c "import os,sys; f=open(sys.argv[1],'r+b'); f.seek(64<<20); f.write(os.urandom(64<<20))" "$FOREIGN"
before="$(sha256sum "$FOREIGN" | cut -d' ' -f1)"
SAVED_RUNDATA="$RUNDATA"
RUNDATA="$FOREIGN"
USB_INPUT="-device usb-kbd,bus=xhci.0,port=2"
boot "$LOG5" laptop
USB_INPUT=""
RUNDATA="$SAVED_RUNDATA"
for needle in \
    "hw: cpu " \
    "m7: skipped, no test data disk" \
    "native: no TweakOS/System/init on any volume" \
    "TweakKernel 0.20.0-m16 is running on this machine." \
    "  cpu      " \
    "  volume   0: fat \"TWEAKKERNEL\" (read-only here)" \
    "start. Your disks were only read, never written."
do
    if ! grep -qF "$needle" "$LOG5"; then
        echo "missing serial marker (laptop boot): $needle" >&2
        fail=1
    fi
done
if grep -q "PANIC:\|FAIL" "$LOG5"; then
    echo "the laptop boot panicked or failed a self-test" >&2
    fail=1
fi
if [ "$(sha256sum "$FOREIGN" | cut -d' ' -f1)" != "$before" ]; then
    echo "the laptop boot changed the machine's own drive" >&2
    fail=1
fi
if [ "$DRIVE_RC" -ne 0 ]; then
    echo "laptop boot: the report did not reach the screen (drive $DRIVE_RC)" >&2
    fail=1
fi
if [ "$fail" -ne 0 ]; then
    tail -n 40 "$LOG5" >&2 || true
    exit 1
fi

# Boots 6 and 7 (M16): TweakOS on a USB stick, on the same PC. The stick
# (build/tweakos-usb.img: EFI partition + TweakFS root) is the only boot
# disk; the kernel reads and writes it through USB mass storage, starts the
# session from it, and what the session writes is there at the next boot.
# The PC's own drive is still never written.
LOG6="$BUILD/serial-usb.log"
LOG7="$BUILD/serial-usb2.log"
STICK="$BUILD/run-stick.img"
cp "$BUILD/tweakos-usb.img" "$STICK"
SAVED_IMG="$IMG"
SAVED_RUNDATA="$RUNDATA"
IMG="$STICK"
RUNDATA="$FOREIGN"
# 0.16.8: the keyboard and a mouse are on a second xHCI controller, as on
# laptops whose ports are spread over several; the session is typed there.
USB_INPUT="-device qemu-xhci,id=xhci2 -device usb-kbd,bus=xhci2.0,port=1 -device usb-mouse,bus=xhci2.0,port=2"
# 0.16.9: the stick is throttled to 4 operations a second in the first of
# the two boots, so every disk wait is long and typing on the other
# controller's keyboard overlaps it. Before 0.16.9 those keys overflowed
# the keyboard's queue and were lost ("echo writtent").
DISK_OPTS=",throttling.iops-total=4"
boot "$LOG6" usbroot
DISK_OPTS=""
RC6="$DRIVE_RC"
boot "$LOG7" usbroot2
RC7="$DRIVE_RC"
USB_INPUT=""
IMG="$SAVED_IMG"
RUNDATA="$SAVED_RUNDATA"
for needle in \
    "xhci: 2 controllers, 2 running" \
    "usb: devices=3 keyboards=1 mice=1 hubs=0" \
    "usb: usb0 QEMU     QEMU HARDDISK" \
    "vol: 2 usb0 part 3 tweakfs label=TWEAKOS" \
    "native: starting init" \
    "init: tsh --stdio ok" \
    "tsh| TweakOS from USB ok"
do
    if ! grep -qF "$needle" "$LOG6"; then
        echo "missing serial marker (USB root boot): $needle" >&2
        fail=1
    fi
done
if ! grep -qF "tsh| TweakOS from USB again" "$LOG7"; then
    echo "missing serial marker (USB root, second boot): what the first boot wrote" >&2
    fail=1
fi
if grep -q "PANIC:\|FAIL" "$LOG6" "$LOG7"; then
    echo "a USB root boot panicked or failed a self-test" >&2
    fail=1
fi
if [ "$RC6" -ne 0 ] || [ "$RC7" -ne 0 ]; then
    echo "USB root boots: the session script failed (drive $RC6, $RC7)" >&2
    fail=1
fi
if ! python3 "$ROOT/scripts/tweakfs.py" check "$STICK" --offset 75776 >/dev/null; then
    echo "TweakFS on the stick does not check after two boots" >&2
    fail=1
fi
if [ "$(python3 "$ROOT/scripts/tweakfs.py" cat "$STICK" --offset 75776 Users/me/note.txt)" != "written to the stick" ]; then
    echo "the stick does not hold what the session wrote" >&2
    fail=1
fi
if [ "$(sha256sum "$FOREIGN" | cut -d' ' -f1)" != "$before" ]; then
    echo "a USB root boot changed the machine's own drive" >&2
    fail=1
fi
rm -f "$STICK"
if [ "$fail" -ne 0 ]; then
    tail -n 40 "$LOG6" >&2 || true
    tail -n 20 "$LOG7" >&2 || true
    exit 1
fi

# Boots 8 and 9: Ventoy, simulated (scripts/mkventoy.py). Ventoy cannot run
# here, so its handover is stood in for: the loader reads the same
# VentoyOsParam block and location data from EFI/TWEAK/VTOYTEST.BIN (boot
# 8, normal mode: the image lies in three fragments on a second "Ventoy"
# stick and is read and written in place), or the image itself from
# EFI/TWEAK/VTOYRAM.IMG (boot 9, memdisk mode: a copy in memory).
LOG8="$BUILD/serial-ventoy.log"
LOG9="$BUILD/serial-ventoyram.log"
VBOOT="$BUILD/run-vtoy-boot.img"
VDISK="$BUILD/run-vtoy-disk.img"
python3 "$ROOT/scripts/mkventoy.py" "$BUILD/BOOTX64.EFI" "$BUILD/kernel.elf" "$BUILD/tweakos-usb.img" "$VBOOT" "$VDISK"
SAVED_IMG="$IMG"
SAVED_RUNDATA="$RUNDATA"
IMG="$VBOOT"
RUNDATA="$FOREIGN"
USB_INPUT="-drive id=vdisk,if=none,format=raw,file=$VDISK -device usb-storage,bus=xhci.0,port=3,drive=vdisk -device usb-kbd,bus=xhci.0,port=2"
boot "$LOG8" ventoy
RC8="$DRIVE_RC"
TWEAK_ROOT_MIB=32 python3 "$ROOT/scripts/mkusb.py" "$BUILD/BOOTX64.EFI" "$BUILD/kernel.elf" "$BUILD/run-small.img" \
    "TweakOS/System/init=$BUILD/native/init" "TweakOS/System/tsh=$BUILD/native/tsh" "TweakOS/System/hello=$BUILD/native/hello"
python3 "$ROOT/scripts/mkventoy.py" --ram "$BUILD/BOOTX64.EFI" "$BUILD/kernel.elf" "$BUILD/run-small.img" "$VBOOT"
USB_INPUT="-device usb-kbd,bus=xhci.0,port=2"
boot "$LOG9" ventoyram
RC9="$DRIVE_RC"
USB_INPUT=""
IMG="$SAVED_IMG"
RUNDATA="$SAVED_RUNDATA"
for needle in \
    "tweakboot: Ventoy image /TweakOS/tweakos-usb.img" \
    "ventoy: /TweakOS/tweakos-usb.img on usb1 as vtoy0, 229 MiB in 3 regions" \
    "vtoy0 part 3 tweakfs label=TWEAKOS" \
    "tsh| TweakOS Native from Ventoy ok"
do
    if ! grep -qF "$needle" "$LOG8"; then
        echo "missing serial marker (Ventoy boot): $needle" >&2
        fail=1
    fi
done
for needle in \
    "tweakboot: Ventoy memdisk test image (VTOYRAM.IMG)" \
    "ventoy: memdisk mode, the image is a copy in memory" \
    "vtoyram part 3 tweakfs label=TWEAKOS" \
    "tsh| TweakOS Native from Ventoy memdisk ok"
do
    if ! grep -qF "$needle" "$LOG9"; then
        echo "missing serial marker (Ventoy memdisk boot): $needle" >&2
        fail=1
    fi
done
if grep -q "PANIC:\|FAIL" "$LOG8" "$LOG9"; then
    echo "a Ventoy boot panicked or failed a self-test" >&2
    fail=1
fi
if [ "$RC8" -ne 0 ] || [ "$RC9" -ne 0 ]; then
    echo "Ventoy boots: the session script failed (drive $RC8, $RC9)" >&2
    fail=1
fi
python3 "$ROOT/scripts/mkventoy.py" --extract "$VDISK" "$BUILD/run-vtoy-image.img"
if ! python3 "$ROOT/scripts/tweakfs.py" check "$BUILD/run-vtoy-image.img" --offset 75776 >/dev/null ||
    [ "$(python3 "$ROOT/scripts/tweakfs.py" cat "$BUILD/run-vtoy-image.img" --offset 75776 Users/me/note.txt)" != "written through ventoy" ]; then
    echo "the image inside the Ventoy stick does not hold what the session wrote" >&2
    fail=1
fi
if [ "$(sha256sum "$FOREIGN" | cut -d' ' -f1)" != "$before" ]; then
    echo "a Ventoy boot changed the machine's own drive" >&2
    fail=1
fi
rm -f "$FOREIGN" "$VBOOT" "$VDISK" "$BUILD/run-vtoy-image.img" "$BUILD/run-small.img"
if [ "$fail" -ne 0 ]; then
    tail -n 30 "$LOG8" >&2 || true
    tail -n 30 "$LOG9" >&2 || true
    exit 1
fi
# Boot 10 (0.20.0): a KVM VPS, the kind Contabo rents: PC BIOS (SeaBIOS,
# no UEFI), the stick image as a virtio-scsi disk, a virtio-net card. The
# BIOS loader in the image's protective MBR and BIOS boot partition starts
# the same kernel; the session writes to TweakFS through virtio-scsi and
# fetches a page over virtio-net. The disk is throttled (40 operations a
# second) so typing overlaps disk waits, as on a slow host.
LOG10="$BUILD/serial-vps.log"
# Its own, longer limit: the throttled disk makes every program start slow,
# and this boot runs a dozen network steps (about 2 minutes on its own).
VPS_TIMEOUT=$((TIMEOUT * 2))
VPSIMG="$BUILD/run-vps.img"
cp "$BUILD/tweakos-usb.img" "$VPSIMG"
# 0.20.1: the VPS's disk is bigger than the image (Contabo's are hundreds
# of GiB); the kernel grows the GPT and the TweakFS root to fill it.
truncate -s 2G "$VPSIMG"
python3 "$ROOT/scripts/qemu-netserve.py" "$WWW" 18080 18443 >"$BUILD/netserve-vps.log" 2>&1 &
WWW_PID=$!
for _ in $(seq 100); do
    grep -q ready "$BUILD/netserve-vps.log" 2>/dev/null && break
    sleep 0.1
done
rm -f "$MON"
# 0.20.2: the VNC console's pointer, as libvirt gives a "pc" VPS: a USB
# tablet on the PIIX3's UHCI controller, moved through QMP (absolute).
QMP10="$BUILD/qmp-vps.sock"
rm -f "$QMP10"
set +e
timeout "$VPS_TIMEOUT" "$QEMU_BIN" \
    -machine pc -m 1G -smp 1 -cpu qemu64,+rdrand,+hypervisor -no-reboot -no-shutdown -display none -vga std \
    -drive id=disk,if=none,format=raw,file="$VPSIMG",throttling.iops-total=40 \
    -device virtio-scsi-pci,id=scsi0 -device scsi-hd,bus=scsi0.0,drive=disk,bootindex=0 \
    -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
    -usb -device usb-tablet \
    -serial file:"$LOG10" -monitor unix:"$MON",server,nowait -qmp unix:"$QMP10",server,nowait &
QEMU_PID=$!
TWEAKOS_QMP="$QMP10" python3 "$ROOT/scripts/qemu-drive.py" "$MON" "$LOG10" "$BUILD" "$VPS_TIMEOUT" vps
RC10=$?
wait "$QEMU_PID"
set -e
kill "$WWW_PID" 2>/dev/null || true
for needle in \
    "tweakboot: TweakKernel BIOS loader 0.20.0-m16" \
    "tweakboot: jump" \
    "firmware: PC BIOS" \
    "virtio: vscsi0 at" \
    "storage: nvme=0 virtio=1 usb=0 disks=1 volumes=2" \
    "vol: vscsi0 part 3 grown to 2010 MiB (the disk is bigger than the image)" \
    "vol: vscsi0 part 3 tweakfs grown from 192 to 2010 MiB: done" \
    "vscsi0 part 3 tweakfs label=TWEAKOS" \
    "tsh| TweakOS on a VPS ok"
do
    if ! grep -qF "$needle" "$LOG10"; then
        echo "missing serial marker (VPS boot): $needle" >&2
        fail=1
    fi
done
if grep -q "PANIC:\|FAIL" "$LOG10"; then
    echo "the VPS boot panicked or failed a self-test" >&2
    fail=1
fi
if [ "$RC10" -ne 0 ]; then
    echo "VPS boot: the session script failed (drive $RC10)" >&2
    fail=1
fi
if [ "$(python3 "$ROOT/scripts/tweakfs.py" cat "$VPSIMG" --offset 75776 Users/vps.txt 2>/dev/null)" != "written on the vps" ]; then
    echo "the VPS disk does not hold what the session wrote" >&2
    fail=1
fi
# The grown root checks clean, and both GPT headers are valid with the
# backup at the end of the disk.
if ! python3 "$ROOT/scripts/tweakfs.py" check "$VPSIMG" --offset 75776 >"$BUILD/vps-check.txt" 2>&1; then
    echo "the grown VPS root does not check clean: $(cat "$BUILD/vps-check.txt")" >&2
    fail=1
fi
if ! python3 "$ROOT/scripts/gptcheck.py" "$VPSIMG" 3 >"$BUILD/vps-gpt.txt" 2>&1; then
    echo "the grown VPS partition table is wrong: $(cat "$BUILD/vps-gpt.txt")" >&2
    fail=1
fi
rm -f "$VPSIMG"
if [ "$fail" -ne 0 ]; then
    tail -n 40 "$LOG10" >&2 || true
    exit 1
fi
echo "M16 acceptance passed (ten boots, QEMU status $QEMU_RC, screenshots build/screen.png build/laptop.png build/usbroot.png)"
exit 0
