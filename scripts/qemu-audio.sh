#!/bin/sh
# Sound test: boot the USB image in QEMU with an HD Audio chip, play and
# record, and check the samples that came out of and went into the chip.
# The host side is ALSA's file plugin: what the guest plays is written to
# build/audio-out.raw, and its microphone hears build/audio-in.raw.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build"
IMG="$BUILD/run-audio.img"
LOG="$BUILD/serial-audio.log"
MON="$BUILD/qemu-audio.sock"
rm -f "$LOG" "$MON" "$BUILD/audio-out.raw"
cp "$BUILD/tweakos-usb.img" "$IMG"
python3 "$ROOT/scripts/audiocheck.py" make "$BUILD/audio-in.raw"
cat >"$BUILD/asound.conf" <<EOF
pcm.null { type null }
pcm.spk { type file slave.pcm "null" file "| cat >>$BUILD/audio-out.raw" format raw }
pcm.mic { type file slave.pcm "null" file "/dev/null" infile "$BUILD/audio-in.raw" format raw }
EOF
ALSA_CONFIG_PATH="$BUILD/asound.conf" timeout 150 qemu-system-x86_64 \
    -machine q35 -m 1G -smp 1 -cpu qemu64,+rdrand,+hypervisor -no-reboot -display none -vga std -nic none \
    -drive id=disk,if=none,format=raw,file="$IMG" \
    -device virtio-scsi-pci,id=scsi0 -device scsi-hd,bus=scsi0.0,drive=disk,bootindex=0 \
    -audiodev alsa,id=a0,out.dev=spk,in.dev=mic,out.frequency=48000,in.frequency=48000,out.try-poll=off,in.try-poll=off,out.format=s16,in.format=s16 \
    -device "${HDA:-ich9-intel-hda}" -device "${CODEC:-hda-micro}",audiodev=a0,mixer=off \
    -serial file:"$LOG" -monitor unix:"$MON",server,nowait 2>"$BUILD/audio-qemu.txt" &
Q=$!
rc=0
python3 "$ROOT/scripts/qemu-drive.py" "$MON" "$LOG" "$BUILD" 140 audio || rc=1
wait "$Q" || true
grep -E "^(sound|audio|init: audio)" "$LOG" || true
python3 "$ROOT/scripts/tweakfs.py" cat "$IMG" --offset 75776 Users/rec.wav >"$BUILD/audio-rec.wav" || rc=1
python3 "$ROOT/scripts/audiocheck.py" check "$BUILD/audio-out.raw" "$BUILD/audio-rec.wav" || rc=1
rm -f "$IMG"
if [ "$rc" -eq 0 ]; then echo "audio test passed"; fi
exit "$rc"
