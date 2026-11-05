#!/bin/sh
# Static Linux userland for the milestone-1 runtime: musl hello, a small
# musl program that exercises mmap/uname/open, and a static busybox with
# echo, cat, true, false and uname. Outputs land in build/linux/.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
BUILD="$ROOT/build/linux"
BB_VER=1.36.1
BB_SHA=b8cc24c9574d809e7279c3be349795c5d5ceb6fdf19ca709f80cde50e47de314
BB_URL="https://busybox.net/downloads/busybox-${BB_VER}.tar.bz2"
mkdir -p "$BUILD" "$ROOT/build/cache"

if ! command -v musl-gcc >/dev/null 2>&1; then
    echo "musl-gcc not found. Install the musl-tools package." >&2
    exit 1
fi

musl-gcc -static -Os -Wall -Wextra -Werror -o "$BUILD/hello" "$ROOT/user/linux/hello.c"
musl-gcc -static -Os -Wall -Wextra -Werror -o "$BUILD/basics" "$ROOT/user/linux/basics.c"
printf 'LINUX_CAT_OK\n' > "$BUILD/msg.txt"

TARBALL="$ROOT/build/cache/busybox-${BB_VER}.tar.bz2"
if [ ! -f "$TARBALL" ]; then
    python3 - "$BB_URL" "$TARBALL" << 'PY'
import sys, urllib.request
urllib.request.urlretrieve(sys.argv[1], sys.argv[2])
PY
fi
got=$(python3 - "$TARBALL" << 'PY'
import hashlib, sys
print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())
PY
)
if [ "$got" != "$BB_SHA" ]; then
    echo "busybox tarball sha256 mismatch: $got" >&2
    exit 1
fi

SRC="$ROOT/build/cache/busybox-${BB_VER}"
if [ ! -f "$SRC/Makefile" ]; then
    tar -xjf "$TARBALL" -C "$ROOT/build/cache"
fi
# Configure in the cache tree once, then rebuild the binary when sources change.
if [ ! -f "$SRC/.config" ]; then
    make -C "$SRC" allnoconfig
    python3 - "$SRC/.config" << 'PY'
import re, sys
path = sys.argv[1]
text = open(path).read()
sets = {
    "CONFIG_STATIC": "y",
    "CONFIG_ECHO": "y",
    "CONFIG_CAT": "y",
    "CONFIG_UNAME": "y",
    "CONFIG_TRUE": "y",
    "CONFIG_FALSE": "y",
    "CONFIG_FEATURE_FANCY_ECHO": "y",
}
for key, val in sets.items():
    line = f"{key}={val}"
    text2, n = re.subn(rf"^{key}=.*$", line, text, flags=re.M)
    text2, n2 = re.subn(rf"^# {key} is not set$", line, text2, flags=re.M)
    if n + n2 == 0:
        text2 += "\n" + line + "\n"
    text = text2
open(path, "w").write(text)
PY
    # Defaults for any symbol the fragment did not name. `yes` exits on SIGPIPE.
    yes "" | make -C "$SRC" oldconfig
fi
make -C "$SRC" -j"$(nproc)" CC=musl-gcc HOSTCC=gcc busybox
cp "$SRC/busybox" "$BUILD/busybox"
echo "linux userland: $BUILD/hello $BUILD/basics $BUILD/busybox"
