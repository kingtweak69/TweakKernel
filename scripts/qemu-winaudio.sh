#!/bin/sh
# Windows sound test: qemu-winaudio.sh TWEAKWIN SOUND.exe
# Boots an image with TweakWin and its tests/pe/sound.c program twice at
# once: with a speaker that runs in real time (no microphone data) to check
# what is played, and with a fake microphone to check what is recorded. The
# second one's speaker swallows data at once, which makes QEMU run the chip
# about 39% fast, so its playback is not judged.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
B="$ROOT/build"
W="$B/winaudio"
rm -rf "$W"
mkdir -p "$W/play" "$W/rec"
set -- "$1" "$2" "$B/BOOTX64.EFI" "$B/kernel.elf" "$W/usb.img"
tw=$1 exe=$2
shift 2
for b in init tsh hello gpu net nc claude audio; do set -- "$@" "TweakOS/System/$b=$B/native/$b"; done
python3 "$ROOT/scripts/mkusb.py" "$@" "TweakOS/System/tweakwin=$tw" "TweakOS/System/version.txt=$ROOT/native/VERSION" "Users/sound.exe=$exe" >/dev/null
python3 "$ROOT/scripts/audiocheck.py" make "$W/in.raw"
cat >"$W/asound.conf" <<EOF
pcm.null { type null }
pcm.spk { type null }
pcm.mic { type file slave.pcm "null" file "/dev/null" infile "$W/in.raw" format raw }
EOF
run() { # DIR AUDIODEV
    cp "$W/usb.img" "$1/disk.img"
    ALSA_CONFIG_PATH="$W/asound.conf" timeout 100 qemu-system-x86_64 \
        -machine q35 -m 1G -smp 1 -cpu qemu64,+rdrand,+hypervisor -no-reboot -display none -vga std -nic none \
        -drive id=disk,if=none,format=raw,cache=unsafe,file="$1/disk.img" \
        -device virtio-scsi-pci,id=scsi0 -device scsi-hd,bus=scsi0.0,drive=disk,bootindex=0 \
        -audiodev "$2" -device ich9-intel-hda -device hda-micro,audiodev=a0,mixer=off \
        -serial file:"$1/log" -monitor unix:"$1/mon",server,nowait 2>"$1/qemu.txt" &
    q=$!
    python3 "$ROOT/scripts/qemu-drive.py" "$1/mon" "$1/log" "$1" 90 winaudio >"$1/drive.txt" 2>&1 || true
    wait "$q" || true
    grep -h "^drive: .*did not\|^tsh| sound:" "$1/drive.txt" "$1/log" || true
}
run "$W/play" "wav,id=a0,path=$W/play/out.wav,out.frequency=48000,out.format=s16" &
p=$!
run "$W/rec" "alsa,id=a0,out.dev=spk,in.dev=mic,out.frequency=48000,in.frequency=48000,out.try-poll=off,in.try-poll=off,out.format=s16,in.format=s16"
wait "$p"
python3 "$ROOT/scripts/tweakfs.py" cat "$W/rec/disk.img" --offset 75776 Users/rec.wav >"$W/rec/rec.wav"
rm -f "$W/usb.img" "$W"/*/disk.img
python3 "$ROOT/scripts/audiocheck.py" win "$W/play/out.wav" "$W/rec/rec.wav"
echo "Windows sound test passed"
