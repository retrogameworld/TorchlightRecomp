"""Read-only STFS (LIVE/PIRS/CON) extractor for Xbox 360 packages.

Usage: python stfs_extract.py <package> <output_dir> [--no-pause]

Never writes to the package. Every data block is checked against the
package's own SHA-1 hash table, so a bad block mapping shows up as a failure.
Progress is printed every 5%.
"""
import hashlib
import os
import struct
import sys

BLOCK = 0x1000


def u24le(b, o):
    return b[o] | (b[o + 1] << 8) | (b[o + 2] << 16)


def u24be(b, o):
    return (b[o] << 16) | (b[o + 1] << 8) | b[o + 2]


class Stfs:
    def __init__(self, path):
        self.f = open(path, "rb")
        h = self.f.read(0xA000)
        self.magic = h[0:4].decode("ascii", "replace")
        if self.magic not in ("LIVE", "PIRS", "CON "):
            raise ValueError("not an STFS package (magic %r)" % h[0:4])
        self.header_size = struct.unpack_from(">I", h, 0x340)[0]
        self.content_type = struct.unpack_from(">I", h, 0x344)[0]
        self.media_id = struct.unpack_from(">I", h, 0x354)[0]
        self.version = struct.unpack_from(">I", h, 0x358)[0]
        self.base_version = struct.unpack_from(">I", h, 0x35C)[0]
        self.title_id = struct.unpack_from(">I", h, 0x360)[0]
        self.display_name = h[0x411:0x411 + 0x80].decode("utf-16-be", "replace").split("\0")[0]
        self.title_name = h[0x1691:0x1691 + 0x80].decode("utf-16-be", "replace").split("\0")[0]
        vd = 0x379
        self.block_sep = h[vd + 2]
        self.ft_block_count = struct.unpack_from("<H", h, vd + 3)[0]
        self.ft_block = u24le(h, vd + 5)
        self.total_blocks = struct.unpack_from(">I", h, vd + 0x1C)[0]
        # "sex": 0 = one hash table per level (read-only packages), 1 = two
        self.sex = (~self.block_sep) & 1
        self.step0 = 0xAB if self.sex == 0 else 0xAC
        self.first_hash = (self.header_size + 0xFFF) & 0xFFFFF000
        self.hash_fail = 0

    def data_block(self, n):
        r = (((n + 0xAA) // 0xAA) << self.sex) + n
        if n < 0xAA:
            return r
        if n < 0x70E4:
            return r + (((n + 0x70E4) // 0x70E4) << self.sex)
        return (1 << self.sex) + r + (((n + 0x70E4) // 0x70E4) << self.sex)

    def level0_hash_block(self, n):
        if n < 0xAA:
            return 0
        num = (n // 0xAA) * self.step0
        num += ((n // 0x70E4) + 1) << self.sex
        if n // 0x70E4 == 0:
            return num
        return num + (1 << self.sex)

    def hash_entry(self, n):
        # Packages with two tables per level would need the active table from
        # the level above; Torchlight's package uses one table, so we don't.
        off = self.first_hash + (self.level0_hash_block(n) << 12) + (n % 0xAA) * 0x18
        self.f.seek(off)
        e = self.f.read(0x18)
        return e[:20], e[20], u24be(e, 21)

    def read_block(self, n):
        self.f.seek(self.first_hash + (self.data_block(n) << 12))
        return self.f.read(BLOCK)

    def checked_block(self, n):
        d = self.read_block(n)
        sha, _, nxt = self.hash_entry(n)
        if hashlib.sha1(d).digest() != sha:
            self.hash_fail += 1
        return d, nxt

    def chain(self, start, count, consecutive):
        n = start
        for _ in range(count):
            d, nxt = self.checked_block(n)
            yield d
            n = n + 1 if consecutive else nxt

    def file_table(self):
        raw = b"".join(self.chain(self.ft_block, self.ft_block_count, False))
        entries = []
        for i in range(0, len(raw), 0x40):
            e = raw[i:i + 0x40]
            flags = e[0x28]
            if flags & 0x3F == 0:
                continue
            entries.append({
                "index": i // 0x40,
                "name": e[:flags & 0x3F].decode("ascii", "replace"),
                "dir": bool(flags & 0x80),
                "consecutive": bool(flags & 0x40),
                "blocks": u24le(e, 0x29),
                "start": u24le(e, 0x2F),
                "parent": struct.unpack_from(">h", e, 0x32)[0],
                "size": struct.unpack_from(">I", e, 0x34)[0],
            })
        by_index = {x["index"]: x for x in entries}
        for x in entries:
            parts, p = [x["name"]], x["parent"]
            while p != -1 and p in by_index:
                parts.insert(0, by_index[p]["name"])
                p = by_index[p]["parent"]
            x["path"] = "/".join(parts)
        return entries


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    pause = "--no-pause" not in sys.argv
    ok = False
    try:
        if len(args) != 2:
            print(__doc__)
            return
        pkg, out = args
        s = Stfs(pkg)
        print("Package     : %s" % pkg)
        print("Magic       : %s" % s.magic)
        print("Display name: %s" % s.display_name)
        print("Title name  : %s" % s.title_name)
        print("Title ID    : %08X" % s.title_id)
        print("Content type: %08X" % s.content_type)
        print("Media ID    : %08X" % s.media_id)
        print("Version     : %08X (base %08X)" % (s.version, s.base_version))
        print("Header size : 0x%X, block sep 0x%02X, tables/level %d" % (s.header_size, s.block_sep, s.sex + 1))
        entries = s.file_table()
        files = [e for e in entries if not e["dir"]]
        total = sum(e["size"] for e in files) or 1
        print("File table  : %d entries (%d files, %d folders), %.1f MB of file data"
              % (len(entries), len(files), len(entries) - len(files), total / 1048576))
        for e in entries:
            if e["dir"]:
                os.makedirs(os.path.join(out, e["path"]), exist_ok=True)
        os.makedirs(out, exist_ok=True)
        done, next_pct = 0, 5
        for e in files:
            dst = os.path.join(out, e["path"])
            os.makedirs(os.path.dirname(dst) or out, exist_ok=True)
            left = e["size"]
            with open(dst, "wb") as w:
                for d in s.chain(e["start"], e["blocks"], e["consecutive"]):
                    w.write(d[:min(left, BLOCK)])
                    done += min(left, BLOCK)
                    left -= BLOCK
                    while done * 100 // total >= next_pct and next_pct <= 100:
                        print("  %3d%%  (%d MB)" % (next_pct, done // 1048576))
                        next_pct += 5
                    if left <= 0:
                        break
        print("\nExtracted %d files to %s" % (len(files), out))
        if s.hash_fail:
            print("WARNING: %d blocks failed their hash check" % s.hash_fail)
        else:
            print("All blocks passed their hash check.")
            ok = True
    except Exception as ex:
        print("ERROR: %s" % ex)
    finally:
        print("RESULT: %s" % ("OK" if ok else "FAILED"))
        if pause:
            input("Press Enter to close...")


if __name__ == "__main__":
    main()
