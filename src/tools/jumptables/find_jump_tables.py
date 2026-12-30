"""Jump table finder for Torchlight's default.xex.

XenonAnalyse looks for fixed instruction orders, and Torchlight's compiler
interleaves them differently, so it finds nothing. This tool instead follows
the registers backwards from every `bctr` to work out the table address, the
entry format, the bound check and the default label.

Usage: python find_jump_tables.py <image.bin> <out.toml> [--no-pause]
  image.bin = decrypted/decompressed image written by xexinfo.exe
Progress is printed every 5%.
"""
import struct
import sys

BASE = 0x82000000


class Img:
    def __init__(self, path):
        self.d = open(path, "rb").read()
        pdata_addr, pdata_size = self.section(".pdata")
        self.text_start, text_size = self.section(".text")
        self.text_end = self.text_start + text_size
        self.funcs = []
        for i in range(0, pdata_size, 8):
            begin, packed = struct.unpack_from(">II", self.d, pdata_addr - BASE + i)
            if begin == 0:
                continue
            length = ((packed >> 8) & 0x3FFFFF) * 4
            self.funcs.append((begin, begin + length))
        self.funcs.sort()
        self.func_starts = [f[0] for f in self.funcs]

    def section(self, name):
        # PE section headers are mapped at the image base.
        pe = struct.unpack_from("<I", self.d, 0x3C)[0]
        count = struct.unpack_from("<H", self.d, pe + 6)[0]
        opt = struct.unpack_from("<H", self.d, pe + 20)[0]
        sh = pe + 24 + opt
        for i in range(count):
            n = self.d[sh + i * 40:sh + i * 40 + 8].rstrip(b"\0").decode()
            vsize, vaddr = struct.unpack_from("<II", self.d, sh + i * 40 + 8)
            if n == name:
                return BASE + vaddr, vsize
        raise KeyError(name)

    def w(self, a):
        return struct.unpack_from(">I", self.d, a - BASE)[0]

    def func_of(self, a):
        import bisect
        i = bisect.bisect_right(self.func_starts, a) - 1
        if i >= 0 and self.funcs[i][0] <= a < self.funcs[i][1]:
            return self.funcs[i]
        return None

    def branch_target(self, b):
        x = self.w(b)
        op = x >> 26
        if x & 1:  # bl / bcl are calls, not jumps
            return None
        if op == 18:
            off = x & 0x03FFFFFC
            return b + (off - 0x04000000 if off & 0x02000000 else off)
        if op == 16:
            off = x & 0xFFFC
            return b + (off - 0x10000 if off & 0x8000 else off)
        return None

    def branches_cross(self, lo, mid, hi):
        """True if code in [lo, mid) jumps into [mid, hi) or the other way."""
        for b in range(lo, mid, 4):
            t = self.branch_target(b)
            if t is not None and mid <= t < hi:
                return True
        for b in range(mid, hi, 4):
            t = self.branch_target(b)
            if t is not None and lo <= t < mid:
                return True
        return False

    def gap_func_of(self, a):
        """For code not covered by .pdata: guesses the function around `a` as
        running from the previous .pdata function's end to the next one's start."""
        import bisect
        i = bisect.bisect_right(self.func_starts, a)
        prev_end = self.funcs[i - 1][1] if i > 0 else self.text_start
        next_start = self.funcs[i][0] if i < len(self.funcs) else self.text_end
        # Start after the last blr, then keep merging the chunk before it while
        # branches cross between the two (a function with an early return).
        start = a
        while start - 4 >= prev_end and self.w(start - 4) != 0x4E800020:
            start -= 4
        while start > prev_end:
            prev = start - 4
            while prev - 4 >= prev_end and self.w(prev - 4) != 0x4E800020:
                prev -= 4
            if not self.branches_cross(prev, start, next_start):
                break
            start = prev
        while start < a and self.w(start) in (0, 0x60000000):  # alignment padding
            start += 4
        return (start, next_start)


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def decode(x):
    """Returns (name, dest_reg, fields) for the few instructions we care about."""
    if x == 0x60000000:
        return "nop", None, ()
    op = x >> 26
    rd, ra, rb = (x >> 21) & 31, (x >> 16) & 31, (x >> 11) & 31
    if op == 14:
        return "addi", rd, (ra, s16(x & 0xFFFF))
    if op == 15:
        return "addis", rd, (ra, s16(x & 0xFFFF))
    if op == 24:
        return "ori", ra, (rd, x & 0xFFFF)
    if op == 21:
        return "rlwinm", ra, (rd, rb, (x >> 6) & 31, (x >> 1) & 31)
    if op == 10:
        return "cmplwi", None, ((x >> 23) & 7, ra, x & 0xFFFF)
    if op == 16:
        return "bc", None, ((x >> 21) & 31, (x >> 16) & 31, s16(x & 0xFFFC), x & 1)
    if op == 19 and ((x >> 1) & 0x3FF) == 16:
        return "bclr", None, ((x >> 21) & 31, (x >> 16) & 31, x & 1)
    if op == 31:
        xo = (x >> 1) & 0x3FF
        if xo == 467 and (((x >> 16) & 31) | (((x >> 11) & 31) << 5)) == 9:
            return "mtctr", None, (rd,)
        names = {23: "lwzx", 87: "lbzx", 279: "lhzx", 343: "lhax", 266: "add"}
        if xo in names:
            return names[xo], rd, (ra, rb)
        if xo == 444 and rd == rb:
            return "mr", ra, (rd,)
        dest = ra if xo in (444, 24, 28, 536, 824, 26, 954, 922) else rd
        return "x31", dest, ()
    if op in (32, 33, 34, 35, 40, 41, 42, 43, 7, 8, 12, 13, 28, 29, 25, 26, 27, 20, 30, 58):
        dest = ra if op in (28, 29, 25, 26, 27, 20, 30) else rd
        return "op%d" % op, dest, ()
    return "other", None, ()


class Finder:
    def __init__(self, img):
        self.img = img

    def writer(self, reg, a, lo):
        """Address of the closest instruction before `a` (not below lo) that writes reg."""
        b = a - 4
        while b >= lo:
            name, dest, _ = decode(self.img.w(b))
            if dest == reg:
                return b
            b -= 4
        return None

    def const(self, reg, a, lo, depth=0):
        if depth > 6:
            return None
        b = self.writer(reg, a, lo)
        if b is None:
            return None
        name, dest, f = decode(self.img.w(b))
        if name in ("addi", "addis"):
            ra, imm = f
            val = imm if name == "addi" else imm << 16
            if ra == 0:
                return val & 0xFFFFFFFF
            base = self.const(ra, b, lo, depth + 1)
            return None if base is None else (base + val) & 0xFFFFFFFF
        if name == "ori":
            base = self.const(f[0], b, lo, depth + 1)
            return None if base is None else base | f[1]
        if name == "mr":
            return self.const(f[0], b, lo, depth + 1)
        return None

    def index_source(self, reg, a, lo):
        """Follows shifts/moves back to the register that holds the raw index."""
        for _ in range(4):
            b = self.writer(reg, a, lo)
            if b is None:
                return reg, a
            name, dest, f = decode(self.img.w(b))
            if name == "rlwinm" and f[1] <= 4 and f[3] == 31 - f[1]:
                reg, a = f[0], b
            elif name == "mr":
                reg, a = f[0], b
            else:
                return reg, a
        return reg, a

    def bound(self, idx_reg, a, lo):
        """Finds `cmplwi crN, idx, max` + `bgt/ble crN`. Returns (count, default)."""
        b = a - 4
        branch = None
        while b >= lo:
            x = self.img.w(b)
            name, dest, f = decode(x)
            if name in ("bc", "bclr") and branch is None:
                bo, bi = f[0], f[1]
                if bi % 4 == 1 and bo in (12, 4):
                    branch = (b, bo, bi // 4, name, f)
            elif name == "cmplwi" and branch is not None and f[0] == branch[2]:
                if f[1] != idx_reg:
                    # The index may have been copied/shifted after the compare.
                    pass
                bb, bo, cr, bname, bf = branch
                if bname == "bclr":
                    default = 0
                elif bo == 12:  # bgt -> default is branch target
                    default = (bb + bf[2]) & 0xFFFFFFFF
                else:  # ble -> table on branch target, default is fall-through
                    default = bb + 4
                return f[2] + 1, default, f[1], b
            elif dest == idx_reg and branch is None and name not in ("rlwinm", "mr"):
                pass
            b -= 4
        return None

    def at_bctr(self, a):
        fn = self.img.func_of(a)
        gap = fn is None
        if gap:
            fn = self.img.gap_func_of(a)
        lo = max(fn[0] if fn else a - 0x80, a - 0x80)
        m = a - 4
        while m >= a - 0x20:
            name, _, f = decode(self.img.w(m))
            if name == "mtctr":
                break
            m -= 4
        else:
            return None, "no mtctr"
        ctr_reg = f[0]
        b = self.writer(ctr_reg, m, lo)
        if b is None:
            return None, "ctr source not found"
        name, _, f = decode(self.img.w(b))
        if name == "lwzx":
            # absolute: ctr = *(table + idx*4)
            ta, tb = f
            table = self.const(ta, b, lo)
            off_reg = tb
            if table is None:
                table, off_reg = self.const(tb, b, lo), ta
            if table is None:
                return None, "table address unknown"
            idx, _ = self.index_source(off_reg, b, lo)
            kind, shift, target_base = "absolute", 2, None
        elif name == "add":
            r1, r2 = f
            target_base, off_reg = self.const(r1, b, lo), r2
            if target_base is None:
                target_base, off_reg = self.const(r2, b, lo), r1
            if target_base is None:
                return None, "add base unknown"
            # off_reg = (load[table + idx]) << shift
            ob = self.writer(off_reg, b, lo)
            if ob is None:
                return None, "offset source not found"
            oname, _, of = decode(self.img.w(ob))
            shift = 0
            if oname == "rlwinm":
                shift = of[1]
                ob = self.writer(of[0], ob, lo)
                if ob is None:
                    return None, "offset load not found"
                oname, _, of = decode(self.img.w(ob))
            if oname not in ("lbzx", "lhzx"):
                return None, "offset load is %s" % oname
            kind = "byte" if oname == "lbzx" else "short"
            ta, tb = of
            table = self.const(ta, ob, lo)
            ireg = tb
            if table is None:
                table, ireg = self.const(tb, ob, lo), ta
            if table is None:
                return None, "offset table unknown"
            idx, _ = self.index_source(ireg, ob, lo)
        else:
            return None, "ctr from %s" % name
        bd = self.bound(idx, b, lo)
        inferred = False
        if bd is None:
            # The bound check happened in an earlier block. When the table
            # sits right after the bctr we can size it by reading entries
            # until one stops pointing inside the function.
            if kind != "absolute" or not fn or table != a + 4:
                return None, "no bound check"
            count = 0
            while table + count * 4 < fn[1]:
                l = self.img.w(table + count * 4)
                if not (table <= l < fn[1]) or l & 3:
                    break
                count += 1
            if count == 0:
                return None, "no bound check"
            bd = (count, 0, idx, b)
            inferred = True
        count, default, cmp_reg, cmp_at = bd
        # The recompiler switches on the register at the bctr, so it must
        # still hold the index there (not overwritten after the compare).
        q = cmp_at + 4
        while q < a:
            if decode(self.img.w(q))[1] == cmp_reg:
                return None, "index register overwritten before bctr"
            q += 4
        labels = []
        for i in range(count):
            if kind == "absolute":
                labels.append(self.img.w(table + i * 4))
            elif kind == "byte":
                labels.append(target_base + (self.img.d[table - BASE + i] << shift))
            else:
                labels.append(target_base + (struct.unpack_from(">H", self.img.d, table - BASE + i * 2)[0] << shift))
        if fn:
            bad = [l for l in labels if not (fn[0] <= l < fn[1])]
            if bad:
                return None, "labels outside function"
        if inferred:
            kind += " (size inferred)"
        t = {"base": a, "r": cmp_reg, "default": default, "labels": labels, "kind": kind}
        if gap:
            # XenonRecomp must be told this function's extent, or it splits
            # the case blocks into separate tiny functions.
            end = max(labels + [a]) + 4
            while end < fn[1] and self.img.w(end - 4) != 0x4E800020:
                end += 4
            t["function"] = (fn[0], end - fn[0])
        return t, None


def main():
    args = [x for x in sys.argv[1:] if not x.startswith("--")]
    pause = "--no-pause" not in sys.argv
    try:
        img = Img(args[0])
        f = Finder(img)
        bctrs = [a for a in range(img.text_start, img.text_end, 4) if img.w(a) == 0x4E800420]
        print("%d functions in .pdata, %d bctr instructions" % (len(img.funcs), len(bctrs)))
        found, failed = [], {}
        next_pct = 5
        for i, a in enumerate(bctrs):
            t, why = f.at_bctr(a)
            if t:
                found.append(t)
            else:
                failed.setdefault(why, []).append(a)
            while (i + 1) * 100 // len(bctrs) >= next_pct and next_pct <= 100:
                print("  %3d%%  (%d tables so far)" % (next_pct, len(found)))
                next_pct += 5
        with open(args[1], "w") as out:
            out.write("# Generated by find_jump_tables.py\n")
            for t in found:
                out.write("[[switch]]\nbase = 0x%X\nr = %d\ndefault = 0x%X\nlabels = [\n" % (t["base"], t["r"], t["default"]))
                for l in t["labels"]:
                    out.write("    0x%X,\n" % l)
                out.write("]\n\n")
        sizes = {}
        for t in found:
            if "function" in t:
                s, n = t["function"]
                sizes[s] = max(n, sizes.get(s, 0))
        extra = sorted(sizes.items())
        extra_path = args[1].rsplit(".", 1)[0] + "_functions.txt"
        with open(extra_path, "w") as out:
            out.write("# Paste into [main] of the XenonRecomp config: functions not in .pdata that hold jump tables\n")
            out.write("functions = [\n")
            for s, n in extra:
                out.write("    { address = 0x%X, size = 0x%X },\n" % (s, n))
            out.write("]\n")
        print("%d jump tables live in functions missing from .pdata -> %s" % (len(extra), extra_path))
        kinds = {}
        for t in found:
            kinds[t["kind"]] = kinds.get(t["kind"], 0) + 1
        print("\nJump tables found: %d  %s" % (len(found), kinds))
        print("bctr not turned into a table (most are virtual/tail calls, which is normal):")
        for why, lst in sorted(failed.items(), key=lambda kv: -len(kv[1])):
            print("  %5d  %s   e.g. %s" % (len(lst), why, " ".join("%X" % x for x in lst[:4])))
        print("Wrote %s" % args[1])
    finally:
        if pause:
            input("Press Enter to close...")


if __name__ == "__main__":
    main()
