#!/usr/bin/env python3
"""The sound files of qemu-audio.sh.

usage: audiocheck.py make IN.raw        a 700 Hz tone, 48 kHz stereo s16
       audiocheck.py check OUT.raw REC.wav
       audiocheck.py win OUT.wav REC.wav   the same for qemu-winaudio.sh
check: OUT.raw holds the tones the guest played, clean and unbroken; REC.wav
the tone its microphone heard.
"""

import array
import math
import sys

RATE = 48000


def fit(x, freqs):
    """The amplitudes of `freqs` in x and what is left over (its peak)."""
    n = len(x)
    left = list(x)
    amps = []
    for f in freqs:
        w = 2 * math.pi * f / RATE
        c = 2 / n * sum(v * math.cos(w * i) for i, v in enumerate(x))
        s = 2 / n * sum(v * math.sin(w * i) for i, v in enumerate(x))
        amps.append(math.hypot(c, s))
        left = [v - c * math.cos(w * i) - s * math.sin(w * i) for i, v in enumerate(left)]
    return amps, max(map(abs, left))


def sounds(x):
    """The stretches of x with sound in them: (start, end)."""
    out, start, quiet = [], None, 0
    for i in range(0, len(x), 48):
        loud = max(map(abs, x[i : i + 48])) > 0.002
        if loud and start is None:
            start = i
        quiet = 0 if loud else quiet + 48
        if start is not None and quiet > RATE // 5:
            out.append((start, i + 48 - quiet))
            start = None
    if start is not None:
        out.append((start, len(x)))
    return out


def tone(name, x, freqs, amp, tol=0.02):
    n = RATE // 50 * (len(x) // (RATE // 50))  # whole periods of every tone
    amps, left = fit(x[:n], freqs)
    good = all(abs(a - amp) < tol for a in amps) and left < tol / 2
    print(f"audiocheck: {name}: {len(x) / RATE:.2f} s, {freqs} Hz at {[round(a, 3) for a in amps]}, "
          f"left over {left:.5f}: {'ok' if good else 'WRONG'}")
    return good


def samples(path):
    """The left channel or only channel of a 16-bit WAV with a plain header."""
    b = open(path, "rb").read()
    a = array.array("h", b[44 : len(b) // 4 * 4])
    return [v / 32768 for v in a[:: b[22]]]


def check_win(out, rec):
    x = samples(out)
    s = sounds(x)
    print("audiocheck: played", [(round(b / RATE, 2), round((e - b) / RATE, 3)) for b, e in s])
    if len(s) != 2:
        print("audiocheck: two sounds were played")
        return 1
    ok = True
    for (b, e), name, f, secs in zip(s, ("WASAPI", "waveOut"), (1000, 500), (6, 1)):
        ok &= abs((e - b) / RATE - secs) < 0.01 and tone(name, x[b + 480 : e - 480], [f], 0.25)
    r = samples(rec)
    ok &= len(r) == 2 * RATE and tone("microphone", r[RATE // 10 :], [700], 0.25)
    return 0 if ok else 1


def main():
    if sys.argv[1] == "win":
        return check_win(sys.argv[2], sys.argv[3])
    if sys.argv[1] == "make":
        a = array.array("h")
        for i in range(RATE * 60):
            v = round(8192 * math.sin(2 * math.pi * 700 * i / RATE))
            a.extend((v, v))
        open(sys.argv[2], "wb").write(a.tobytes())
        return 0
    raw = open(sys.argv[2], "rb").read()
    a = array.array("h", raw[: len(raw) // 4 * 4])
    left, right = [v / 32768 for v in a[::2]], [v / 32768 for v in a[1::2]]
    ok = left == right
    s = sounds(left)
    print("audiocheck: played", [(round(b / RATE, 2), round((e - b) / RATE, 2)) for b, e in s])
    if len(s) < 3:
        print("audiocheck: fewer sounds than were played")
        return 1
    b, e = s[0]
    ok &= abs((e - b) / RATE - 3) < 0.02 and tone("tone", left[b + 960 : e - 960], [1000], 0.25)
    # The two programs' tones, where both sound: 500 Hz starts first.
    b, e = s[1]
    ok &= tone("two programs", left[b + RATE * 3 // 2 : b + RATE * 2], [500, 3000], 0.25)
    b, e = s[2]
    ok &= tone("the recording, played", left[b + 9600 : e - 960], [700], 0.25, 0.1)
    w = open(sys.argv[3], "rb").read()[44:]
    rec = [int.from_bytes(w[i : i + 3], "little", signed=True) / (1 << 23) for i in range(0, len(w) - 5, 6)]
    ok &= tone("microphone", rec[RATE // 2 :], [700], 0.25, 0.1)
    return 0 if ok else 1


sys.exit(main())
