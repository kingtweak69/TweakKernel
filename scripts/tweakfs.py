#!/usr/bin/env python3
"""TweakFS tools: build an image, check one, read files from one.

This is an independent implementation of the on-disk format documented in
include/tweak/tfs.h. The build uses it to create the native root volume, and
the QEMU acceptance run uses `check` and `cat` to verify what the kernel
wrote, so the kernel's writer is checked by code that shares nothing with it.

  tweakfs.py mkfs  OUT.img BLOCKS LABEL [DEST=HOSTFILE ...] [DEST/ ...]
  tweakfs.py check IMG [--offset LBA]
  tweakfs.py ls    IMG [--offset LBA] [--snap NAME] PATH
  tweakfs.py cat   IMG [--offset LBA] [--snap NAME] PATH
  tweakfs.py snaps IMG [--offset LBA]

mkfs writes v1 (no snapshots); the readers take v1 and v2 (snapshots,
see docs/TWEAKFS.md). --snap reads a snapshot instead of the live tree.
"""

import struct
import sys
import zlib

BLOCK = 4096
PTRS = BLOCK // 8
DIRECT = 12
INODE = 256
ROOT = 1
FILE, DIR = 1, 2
MAGIC = b"TWEAKFS1"
SNAP = 512
SNAP_MAX = 64


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def inode_bytes(typ, size, ptrs, mtime=0, gen=1):
    direct, ind, dind, tind = ptrs
    b = struct.pack("<HHIQQQQ", typ, 0, 1, size, mtime, mtime, gen)
    b += struct.pack("<12Q", *direct) + struct.pack("<QQQ", ind, dind, tind)
    return b.ljust(INODE, b"\0")


def ent_size(n):
    return (8 + n + 7) & ~7


def dir_blocks(entries):
    """entries: [(name, ino, type)] -> list of 4 KiB directory blocks."""
    blocks, cur, used = [], bytearray(BLOCK), 0
    last_off = None
    for name, ino, typ in entries:
        raw = name.encode()
        need = ent_size(len(raw))
        if used + need > BLOCK:
            struct.pack_into("<H", cur, last_off + 4, BLOCK - last_off)
            blocks.append(bytes(cur))
            cur, used, last_off = bytearray(BLOCK), 0, None
        struct.pack_into("<IHBB", cur, used, ino, need, len(raw), typ)
        cur[used + 8:used + 8 + len(raw)] = raw
        last_off, used = used, used + need
    if last_off is None:
        struct.pack_into("<IHBB", cur, 0, 0, BLOCK, 0, 0)
    else:
        struct.pack_into("<H", cur, last_off + 4, BLOCK - last_off)
    blocks.append(bytes(cur))
    return blocks


class Builder:
    def __init__(self, blocks, label):
        if blocks < 64:
            raise SystemExit("TweakFS needs at least 64 blocks")
        self.nblocks = blocks
        self.label = label
        self.data = {}  # block -> bytes
        self.next = 2
        self.inodes = {ROOT: None}  # ino -> inode bytes (filled later)
        self.dirs = {"": (ROOT, [])}  # path -> (ino, [(name, ino, type)])
        self.files = []  # (ino, content)
        self.next_ino = 2

    def alloc(self, payload=None):
        b = self.next
        if b >= self.nblocks:
            raise SystemExit("TweakFS image full")
        self.next += 1
        self.data[b] = payload if payload is not None else bytes(BLOCK)
        return b

    def store(self, chunks):
        """Writes data blocks (bytes each <= 4 KiB) and returns the pointers."""
        direct = [0] * DIRECT
        ind = dind = tind = 0
        idx = 0
        ptr_blocks = {}

        def table(key):
            if key not in ptr_blocks:
                ptr_blocks[key] = [0] * PTRS
            return ptr_blocks[key]

        layout = []
        for chunk in chunks:
            blk = self.alloc(chunk.ljust(BLOCK, b"\0"))
            layout.append((idx, blk))
            idx += 1
        for fb, blk in layout:
            if fb < DIRECT:
                direct[fb] = blk
                continue
            r = fb - DIRECT
            if r < PTRS:
                table(("ind",))[r] = blk
                continue
            r -= PTRS
            if r < PTRS * PTRS:
                table(("dind", r // PTRS))[r % PTRS] = blk
                table(("dind",))
                continue
            raise SystemExit("file too large for this builder")
        if ("ind",) in ptr_blocks:
            ind = self.alloc(struct.pack(f"<{PTRS}Q", *ptr_blocks[("ind",)]))
        if ("dind",) in ptr_blocks:
            top = [0] * PTRS
            for key, tab in sorted(ptr_blocks.items()):
                if key[0] == "dind" and len(key) == 2:
                    top[key[1]] = self.alloc(struct.pack(f"<{PTRS}Q", *tab))
            dind = self.alloc(struct.pack(f"<{PTRS}Q", *top))
        return direct, ind, dind, tind

    def mkdir(self, path):
        path = path.strip("/")
        if path in self.dirs:
            return self.dirs[path][0]
        parent, _, name = path.rpartition("/")
        pino = self.mkdir(parent)
        ino = self.next_ino
        self.next_ino += 1
        self.dirs[path] = (ino, [])
        self.dirs[parent][1].append((name, ino, DIR))
        return ino

    def add(self, path, content):
        path = path.strip("/")
        parent, _, name = path.rpartition("/")
        self.mkdir(parent)
        ino = self.next_ino
        self.next_ino += 1
        self.dirs[parent][1].append((name, ino, FILE))
        self.files.append((ino, content))

    def build(self):
        for ino, content in self.files:
            chunks = [content[i:i + BLOCK] for i in range(0, len(content), BLOCK)]
            self.inodes[ino] = inode_bytes(FILE, len(content), self.store(chunks))
        for path, (ino, entries) in self.dirs.items():
            blocks = dir_blocks(entries)
            self.inodes[ino] = inode_bytes(DIR, len(blocks) * BLOCK, self.store(blocks))
        ninodes = max(self.inodes) + 1
        ninodes = (ninodes + 15) // 16 * 16 + 16  # spare inodes before growth
        itab = bytearray(ninodes * INODE)
        for ino, raw in self.inodes.items():
            itab[ino * INODE:(ino + 1) * INODE] = raw
        itab_ptrs = self.store([bytes(itab[i:i + BLOCK]) for i in range(0, len(itab), BLOCK)])
        itab_inode = inode_bytes(FILE, len(itab), itab_ptrs)
        # The bitmap must cover its own blocks: reserve them, then fill.
        nbmap = (self.nblocks + BLOCK * 8 - 1) // (BLOCK * 8)
        placeholder = [bytes(BLOCK)] * nbmap
        first = self.next
        bmap_ptrs = self.store(placeholder)
        used = set(range(0, 2)) | set(self.data)
        bitmap = bytearray(nbmap * BLOCK)
        for b in used:
            bitmap[b // 8] |= 1 << (b % 8)
        for i in range(nbmap):
            self.data[first + i] = bytes(bitmap[i * BLOCK:(i + 1) * BLOCK])
        bmap_inode = inode_bytes(FILE, nbmap * BLOCK, bmap_ptrs)
        free = self.nblocks - len(used)
        sb = bytearray(BLOCK)
        struct.pack_into("<8sIIQQQII", sb, 0, MAGIC, 1, BLOCK, self.nblocks, 1, free, self.next_ino, 0)
        sb[48:64] = b"TWEAKOS-ROOT-V1\0"
        sb[64:96] = self.label.encode()[:31].ljust(32, b"\0")
        sb[256:512] = itab_inode
        sb[512:768] = bmap_inode
        struct.pack_into("<I", sb, BLOCK - 4, crc32(bytes(sb[:BLOCK - 4])))
        img = bytearray(self.nblocks * BLOCK)
        img[BLOCK:2 * BLOCK] = sb  # generation 1 lives in slot 1
        for b, payload in self.data.items():
            img[b * BLOCK:(b + 1) * BLOCK] = payload
        return bytes(img)


class Reader:
    """Reads and checks a TweakFS image (committed state)."""

    def __init__(self, img: bytes, offset_bytes: int = 0):
        self.img = img
        self.off = offset_bytes
        best = None
        for slot in (0, 1):
            raw = self.block(slot)
            if raw[:8] != MAGIC or crc32(raw[:BLOCK - 4]) != struct.unpack_from("<I", raw, BLOCK - 4)[0]:
                continue
            if struct.unpack_from("<I", raw, 8)[0] not in (1, 2):
                continue
            gen = struct.unpack_from("<Q", raw, 24)[0]
            if best is None or gen > best[0]:
                best = (gen, raw)
        if best is None:
            raise SystemExit("no valid TweakFS superblock")
        self.gen, sb = best
        (_, self.version, _, self.blocks, _, self.free, _, _) = struct.unpack_from("<8sIIQQQII", sb, 0)
        self.label = sb[64:96].split(b"\0")[0].decode()
        self.snap_next, self.rollback_to, self.snap_count = struct.unpack_from("<QQI", sb, 96)
        self.trial_snap, self.trial_left = struct.unpack_from("<QI", sb, 120)
        self.itab = self.parse_inode(sb[256:512])
        self.bmap = self.parse_inode(sb[512:768])
        self.held = self.parse_inode(sb[768:1024])
        self.snaps_ino = self.parse_inode(sb[1024:1280])
        if self.version == 1 and (self.held["type"] or self.snaps_ino["type"] or self.snap_count or self.rollback_to
                                  or self.trial_snap or self.trial_left):
            raise SystemExit("v1 superblock with v2 fields")
        self.live_itab = self.itab

    def block(self, b):
        return self.img[self.off + b * BLOCK:self.off + (b + 1) * BLOCK]

    @staticmethod
    def parse_inode(raw):
        typ, flags, links, size, mtime, ctime, gen = struct.unpack_from("<HHIQQQQ", raw, 0)
        direct = list(struct.unpack_from("<12Q", raw, 40))
        ind, dind, tind = struct.unpack_from("<QQQ", raw, 136)
        return {"type": typ, "links": links, "size": size, "direct": direct, "ptrs": (ind, dind, tind)}

    def fmap(self, ino, fb):
        if fb < DIRECT:
            return ino["direct"][fb]
        fb -= DIRECT
        for level in (1, 2, 3):
            span = PTRS ** level
            if fb < span:
                b = ino["ptrs"][level - 1]
                for k in range(level - 1, -1, -1):
                    if not b:
                        return 0
                    b = struct.unpack_from("<Q", self.block(b), ((fb // PTRS ** k) % PTRS) * 8)[0]
                return b
            fb -= span
        raise SystemExit("file block out of range")

    def read(self, ino):
        out = bytearray()
        for fb in range((ino["size"] + BLOCK - 1) // BLOCK):
            b = self.fmap(ino, fb)
            out += self.block(b) if b else bytes(BLOCK)
        return bytes(out[:ino["size"]])

    def inode(self, n, itab=None):
        itab = itab or self.itab
        key = (itab["size"], tuple(itab["direct"]), itab["ptrs"])
        if getattr(self, "_itab_key", None) != key:
            self._itab_key, self._itab_raw = key, self.read(itab)
        raw = self._itab_raw
        return self.parse_inode(raw[n * INODE:(n + 1) * INODE])

    def snapshots(self):
        """[(id, name, generation, time, blocks, itab inode)] in table order."""
        if not self.snaps_ino["type"]:
            return []
        raw = self.read(self.snaps_ino)
        out = []
        for off in range(0, len(raw), SNAP):
            sid, gen, t, blocks, hint, nlen = struct.unpack_from("<QQQQIH", raw, off)
            if sid:
                name = raw[off + 64:off + 64 + nlen].decode()
                out.append((sid, name, gen, t, blocks, self.parse_inode(raw[off + 256:off + 512])))
        return out

    def use_snapshot(self, name):
        for sid, sname, _, _, _, itab in self.snapshots():
            if sname.upper() == name.upper():
                self.itab = itab
                return
        raise SystemExit(f"no snapshot named {name}")

    def entries(self, ino):
        data = self.read(ino)
        out = []
        for base in range(0, len(data), BLOCK):
            off = 0
            while off < BLOCK:
                n, rec, nl, typ = struct.unpack_from("<IHBB", data, base + off)
                if rec < 8 or rec % 8 or off + rec > BLOCK or nl + 8 > rec:
                    raise SystemExit("corrupt directory block")
                if n:
                    out.append((data[base + off + 8:base + off + 8 + nl].decode(), n, typ))
                off += rec
        return out

    def lookup(self, path):
        cur = self.inode(ROOT)
        for part in [p for p in path.replace("\\", "/").split("/") if p]:
            hit = [e for e in self.entries(cur) if e[0].upper() == part.upper()]
            if not hit:
                raise SystemExit(f"not found: {path}")
            cur = self.inode(hit[0][1])
        return cur

    def walk_blocks(self, ino, used):
        def mark(b):
            if b < 2 or b >= self.blocks or b in used:
                raise SystemExit(f"block {b} out of range or used twice")
            used.add(b)

        for b in ino["direct"]:
            if b:
                mark(b)

        def tree(b, level):
            mark(b)
            if level:
                for kid in struct.unpack_from(f"<{PTRS}Q", self.block(b), 0):
                    if kid:
                        tree(kid, level - 1)

        for level, b in zip((1, 2, 3), ino["ptrs"]):
            if b:
                tree(b, level)

    def check_tree(self, itab, used):
        """Checks the tree under an inode table; marks its blocks in used."""
        self.walk_blocks(itab, used)
        n = itab["size"] // INODE
        refs = [0] * n
        files = dirs = 0
        for i in range(1, n):
            ino = self.inode(i, itab)
            if ino["type"] == 0:
                continue
            if ino["type"] not in (FILE, DIR):
                raise SystemExit(f"inode {i} has a bad type")
            self.walk_blocks(ino, used)
            if ino["type"] == DIR:
                dirs += 1
                for name, target, typ in self.entries(ino):
                    if target >= n or target == ROOT:
                        raise SystemExit(f"bad entry {name}")
                    refs[target] += 1
            else:
                files += 1
        for i in range(1, n):
            want = 0 if i == ROOT or self.inode(i, itab)["type"] == 0 else 1
            if refs[i] != want:
                raise SystemExit(f"inode {i} referenced {refs[i]} times")
        if self.inode(ROOT, itab)["type"] != DIR:
            raise SystemExit("root is not a directory")
        return files, dirs

    def check(self):
        used = {0, 1}
        files, dirs = self.check_tree(self.live_itab, used)
        self.walk_blocks(self.bmap, used)
        if self.held["type"]:
            self.walk_blocks(self.held, used)
        if self.snaps_ino["type"]:
            self.walk_blocks(self.snaps_ino, used)
        # Snapshots: each tree valid on its own; together they are `held`.
        held = set()
        snaps = self.snapshots()
        ids, names = set(), set()
        for sid, name, gen, _, _, itab in snaps:
            if sid in ids or name.upper() in names or sid >= self.snap_next or not 0 < len(name) <= 63:
                raise SystemExit(f"bad snapshot record {sid} {name!r}")
            if gen > self.gen:
                raise SystemExit(f"snapshot {name} is from the future")
            ids.add(sid)
            names.add(name.upper())
            mine = set()
            self.check_tree(itab, mine)
            held |= mine
        if len(snaps) != self.snap_count or len(snaps) > SNAP_MAX:
            raise SystemExit("snapshot count is wrong")
        if self.rollback_to and self.rollback_to not in ids:
            raise SystemExit("rollback scheduled to a missing snapshot")
        if (self.trial_snap and self.trial_snap not in ids) or (not self.trial_snap and self.trial_left) \
                or self.trial_left > 8:
            raise SystemExit("bad trial")
        if snaps and not self.held["type"]:
            raise SystemExit("snapshots without a held map")
        heldmap = self.read(self.held) if self.held["type"] else b""
        bitmap = self.read(self.bmap)
        for b in range(2, self.blocks):
            h = b // 8 < len(heldmap) and bool(heldmap[b // 8] >> (b % 8) & 1)
            if h != (b in held):
                raise SystemExit(f"held map disagrees at block {b}")
            if bool(bitmap[b // 8] >> (b % 8) & 1) != (b in used or b in held):
                raise SystemExit(f"bitmap disagrees at block {b}")
        total = used | held
        if self.free != self.blocks - len(total):
            raise SystemExit("free block count is wrong")
        return {"generation": self.gen, "version": self.version, "files": files, "dirs": dirs, "used": len(total),
                "snapshots": len(snaps), "held": len(held), "label": self.label}


def mkfs(blocks, label, items):
    """items: list of (dest path, bytes or None for a directory)."""
    b = Builder(blocks, label)
    for dest, content in items:
        if content is None:
            b.mkdir(dest)
        else:
            b.add(dest, content)
    return b.build()


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    cmd, img = sys.argv[1], sys.argv[2]
    args = sys.argv[3:]
    offset = 0
    if "--offset" in args:
        i = args.index("--offset")
        offset = int(args[i + 1]) * 512
        del args[i:i + 2]
    snap = None
    if "--snap" in args:
        i = args.index("--snap")
        snap = args[i + 1]
        del args[i:i + 2]
    if cmd == "mkfs":
        blocks, label = int(args[0]), args[1]
        items = []
        for spec in args[2:]:
            if spec.endswith("/"):
                items.append((spec, None))
            else:
                dest, _, host = spec.partition("=")
                items.append((dest, open(host, "rb").read()))
        open(img, "wb").write(mkfs(blocks, label, items))
        return
    r = Reader(open(img, "rb").read(), offset)
    if snap is not None:
        r.use_snapshot(snap)
    if cmd == "check":
        print(r.check())
    elif cmd == "ls":
        for name, ino, typ in r.entries(r.lookup(args[0] if args else "/")):
            print(("d " if typ == DIR else "f ") + name)
    elif cmd == "cat":
        sys.stdout.buffer.write(r.read(r.lookup(args[0])))
    elif cmd == "snaps":
        for sid, name, gen, t, blocks, _ in r.snapshots():
            mark = "  (rollback at next mount)" if sid == r.rollback_to else ""
            if sid == r.trial_snap:
                mark += f"  (trial fallback, {r.trial_left} boots left)"
            print(f"{sid} {name} generation={gen} blocks={blocks}{mark}")
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
