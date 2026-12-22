# Sound for any TweakOS program (0.22)

The audio service (`audio service`, native/audio) owns the sound chip and
mixes what programs play. `init` starts it when the machine has a sound
chip; without one it starts when a program first wants sound, and players
then run at the right speed, unheard. It creates a named section,
`audio.mixer`, with 24 stream slots. A program claims one and moves frames
through its ring. Rust programs use `tweak_rt::audio`
(`Client::open()?.stream(PLAY)?`); TweakWin speaks the same layout from C.

A frame is two 32-bit floats, left and right (1.0 is full scale), at
48 kHz, for playing and recording alike.

All fields are little-endian u32, accessed atomically. Offsets:

| Section header | |
|---|---|
| 0 | magic `TWAU`, written last |
| 4 | version (1) |
| 8 / 12 | slots (24), slot size (131584) |
| 16 | beat: bumped by the service on every pass (each 10 ms tick) |
| 20 / 24 | 1 while there is an output / an input |
| 28 / 32 | master volume 0..100, mute; any program may set them |
| 36 / 40 | frames between the mixer and the speaker, the microphone and a program |
| 44 | 1 while headphones are plugged in |
| 48 | set to end the service |
| 52 / 56 | how often the speaker ran dry because the service was held up; the longest time between two passes, in frames |
| 64 / 128 | the output's and the input's name, UTF-8, NUL-padded, 64 bytes |

Slot *i* starts at 4096 + *i* × 131584:

| Offset | Field |
|---|---|
| 0 | state: 0 free, 1 claimed, 2 open, 3 closing |
| 4 | kind: 1 play, 2 record |
| 8 | owner process id |
| 12 | this stream's volume, 16.16 (65536 = unchanged, at most 4×) |
| 16 | 1: the stream moves, 0: paused |
| 20 / 24 | ring head (frames written) and tail (frames read), wrapping at 2^32 |
| 28 | frames a running player was late with (silence was played), or a recorder lost |
| 32 | the loudest sample of the last pass, 0..65536 |
| 512 | the ring: 16384 frames; frame *n* is at *n* mod 16384 |

To open a stream: compare-and-swap the state free → claimed, zero the run,
head, tail, late and peak fields, fill kind, owner and volume, then set
open. To let go, set closing.

A program using sound keeps a named mutex `audio.owner.<pid>` open for its
whole life. When the name is gone (it exited or crashed), the service frees
its slots within a second.

## Timing

The mixer keeps 30 ms ahead of the speaker, more (up to 200 ms) on a machine
that recently kept it from running for longer; offset 36 says how much. The
service marks itself urgent (`THREAD_URGENT`, system call 112): an urgent
thread is scheduled before the others when it wakes. One that runs 50 ms
without waiting takes turns again until it waits, so it cannot hang the
machine.

## The driver

native/audio/src/hda.rs drives Intel High Definition Audio controllers
(PCI class 0403), written from the HD Audio specification 1.0a. That is the
sound of nearly every PC and laptop, whatever the brand of the codec
behind it. It reads the codec's widgets and finds the ways from its
converters to the speaker, headphone, line-out and microphone pins, by the
pin configuration the machine's firmware set. Plugging in headphones
silences the speakers; a plugged microphone replaces the built-in one.

Not driven yet: USB audio, microphones wired to an AMD or Intel digital
microphone controller instead of the codec, HDMI and DisplayPort sound, and
speaker amplifiers that need their own setup over I2C.

## Commands

    audio                     the devices, the volume, who plays
    audio play FILE.wav       audio record FILE.wav [SECONDS]
    audio tone [HZ] [SECONDS]
    audio volume 0-100        audio mute, audio unmute
    audio codec               the codec's nodes and the paths found
    audio stop

`scripts/qemu-audio.sh` boots the USB image in QEMU with an HD Audio chip,
plays and records, and checks the samples on both sides.

`scripts/qemu-winaudio.sh TWEAKWIN SOUND.exe` does the same for a Windows
program (tweakwin's tests/pe/sound.c): WASAPI and waveOut playback, and a
WASAPI recording.
