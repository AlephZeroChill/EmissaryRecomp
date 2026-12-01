#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Attributes a perf profile of poyo_bench (native mode) to PoyoPC's compiled regions.

  taskset -c N perf record -F 20000 -o P.data -- poyo_bench run --cases F --modes native --only W --repeat 50 \
      --dump-regions DIR --quiet
  perf_regions.py P.data DIR/W.regions.txt [--map MAP_full.txt] [--code DIR/W.code.bin] [--annotate N] [--top N]

perf shows compiled code as offsets into the "memfd:poyopc" mapping (the code arena); the region map written by
--dump-regions turns them into guest entry pcs (and MAP symbols). --annotate N disassembles the N hottest regions
from the dumped code bytes with per-instruction sample counts (objdump).
"""
import argparse
import bisect
import collections
import re
import subprocess
import sys


def load_map(path):
    syms = []
    if not path:
        return syms
    with open(path) as f:
        for line in f:
            p = line.split()
            if len(p) >= 2:
                try:
                    syms.append((int(p[0], 16), p[1]))
                except ValueError:
                    pass
    syms.sort()
    return syms


def symbol(syms, pc):
    if 0x80003000 <= pc < 0x80004000:
        return "(driver window)"
    if not syms:
        return ""
    i = bisect.bisect_right(syms, (pc, "\xff")) - 1
    if i < 0:
        return ""
    a, n = syms[i]
    return n if a == pc else f"{n}+{pc - a:#x}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("perf_data")
    ap.add_argument("regions")
    ap.add_argument("--map", default="")
    ap.add_argument("--code", default="")
    ap.add_argument("--top", type=int, default=15)
    ap.add_argument("--annotate", type=int, default=0)
    a = ap.parse_args()

    regions = []  # (offset, size, pc)
    with open(a.regions) as f:
        for line in f:
            if line.startswith("#"):
                continue
            o, s, pc = line.split()
            regions.append((int(o, 16), int(s), int(pc, 16)))
    regions.sort()
    starts = [r[0] for r in regions]
    syms = load_map(a.map)

    # Raw samples with the mmap events: an ip inside the executable memfd:poyopc mapping is an arena offset.
    out = subprocess.run(["perf", "script", "-i", a.perf_data, "-F", "ip,sym,dso", "--show-mmap-events"],
                         capture_output=True, text=True).stdout
    maps = []  # (start, end, pgoff) of memfd:poyopc executable mappings
    by_dso = collections.Counter()
    by_sym = collections.Counter()
    jit = collections.Counter()  # arena offset -> samples
    total = 0
    mmap_re = re.compile(r"PERF_RECORD_MMAP2? .*\[(0x[0-9a-f]+)\((0x[0-9a-f]+)\) @ (0x[0-9a-f]+|0) .*\]: (\S+) (.*)$")
    for line in out.splitlines():
        if "PERF_RECORD_MMAP" in line:
            m = mmap_re.search(line)
            if m and "memfd:poyopc" in m.group(5) and "x" in m.group(4):
                start, length, pgoff = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
                maps.append((start, start + length, pgoff))
            continue
        p = line.split()
        if not p:
            continue
        try:
            ip = int(p[0], 16)
        except ValueError:
            continue
        total += 1
        if "memfd:poyopc" in line:
            off = None
            for s, e, pg in maps:
                if s <= ip < e:
                    off = ip - s + pg
                    break
            by_dso["JIT code (memfd:poyopc)"] += 1
            if off is not None:
                jit[off] += 1
            continue
        dso = line[line.rfind("(") + 1:line.rfind(")")] if "(" in line else "?"
        if ip >= 0xffff800000000000:
            dso = "kernel"
        sym = " ".join(p[1:]).rsplit("(", 1)[0].strip()
        by_dso[dso.split("/")[-1]] += 1
        by_sym[(dso.split("/")[-1], sym[:110])] += 1

    if total == 0:
        print("no samples")
        return 1
    print(f"{total} samples")
    print("by dso:")
    for d, n in by_dso.most_common(8):
        print(f"  {100.0 * n / total:6.2f}%  {d}")
    print("top non-JIT symbols:")
    for (d, s), n in by_sym.most_common(a.top):
        print(f"  {100.0 * n / total:6.2f}%  {d:14s} {s}")

    per_region = collections.Counter()
    unmapped = 0
    for off, n in jit.items():
        i = bisect.bisect_right(starts, off) - 1
        if i < 0 or (regions[i][1] and off >= regions[i][0] + regions[i][1]):
            unmapped += n
        else:
            per_region[i] += n
    print("JIT regions (guest entry pc):")
    for i, n in per_region.most_common(a.top):
        o, s, pc = regions[i]
        print(f"  {100.0 * n / total:6.2f}%  pc {pc:08x} {symbol(syms, pc):40s} code {o:#x} +{s}")
    if unmapped:
        print(f"  {100.0 * unmapped / total:6.2f}%  (stubs / outside known regions)")

    if a.annotate and a.code:
        for i, _ in per_region.most_common(a.annotate):
            o, s, pc = regions[i]
            s = s or 4096
            dis = subprocess.run(["objdump", "-D", "-b", "binary", "-mi386:x86-64", "-M", "intel",
                                  f"--start-address={o:#x}", f"--stop-address={o + s:#x}", a.code],
                                 capture_output=True, text=True).stdout
            print(f"\n== region pc {pc:08x} {symbol(syms, pc)} (code {o:#x}, {s} bytes): samples per instruction")
            for line in dis.splitlines():
                m = re.match(r"\s*([0-9a-f]+):\t", line)
                if not m:
                    continue
                addr = int(m.group(1), 16)
                n = jit.get(addr, 0)
                print(f"{n:7d} {line}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
