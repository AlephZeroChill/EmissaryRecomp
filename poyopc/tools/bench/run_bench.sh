#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# One command: build poyo_bench (and dolphin_oracle), generate the cases from main.dol, time them under Dolphin Jit64
# and PoyoPC (native, IR, reference interpreter) pinned to one CPU, and print / write the comparison table.
#
#   poyopc/tools/bench/run_bench.sh [--cpu N] [--repeat K] [--repeat-slow K2] [--target-insns N] [--only a,b]
#                                   [--poyo-root DIR] [--out DIR] [--no-build] [--no-gen]
#
# Defaults: --cpu auto (the first CPU of the physical core whose SMT siblings were least busy over a 2 s sample;
# both engines run there), --repeat 15 (Dolphin and PoyoPC native warm runs), --repeat-slow 3 (IR / interpreter),
# --target-insns 10000000 per run, --out build/bench-poyo/results. --poyo-root builds the engine from another copy of
# the PoyoPC tree (e.g. a snapshot while the main tree is mid-edit). Builds happen before any timing, never during.
# Outputs: OUT/table.txt, OUT/bench.csv, OUT/bench.json, OUT/source-state.txt, Dolphin's OUT/dolphin.jit64.*.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)  # the EmissaryRecomp checkout
CPU=auto
REPEAT=15
REPEAT_SLOW=3
TARGET=10000000
ONLY=""
POYO_ROOT=""
OUT=""
BUILD=1
GEN=1
while [[ $# -gt 0 ]]; do
  case "$1" in
    --cpu) CPU=$2; shift 2 ;;
    --repeat) REPEAT=$2; shift 2 ;;
    --repeat-slow) REPEAT_SLOW=$2; shift 2 ;;
    --target-insns) TARGET=$2; shift 2 ;;
    --only) ONLY=$2; shift 2 ;;
    --poyo-root) POYO_ROOT=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    --no-build) BUILD=0; shift ;;
    --no-gen) GEN=0; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done

B=$ROOT/build/bench-poyo
D=$ROOT/build/dolphin-oracle

# The least busy physical core (all its SMT siblings summed) over a 2 s /proc/stat sample; prints its first CPU.
pick_cpu() {
  python3 -I - <<'PY'
import time
def snap():
    d = {}
    for l in open('/proc/stat'):
        if l.startswith('cpu') and l[3] != ' ':
            p = l.split(); v = list(map(int, p[1:])); d[int(p[0][3:])] = (sum(v), v[3] + v[4])
    return d
a = snap(); time.sleep(2); b = snap()
busy = {c: (b[c][0] - a[c][0]) - (b[c][1] - a[c][1]) for c in a}
best = None
for c in sorted(busy):
    try:
        sib = open(f'/sys/devices/system/cpu/cpu{c}/topology/thread_siblings_list').read().strip()
    except OSError:
        sib = str(c)
    cpus = []
    for part in sib.split(','):
        lo, _, hi = part.partition('-'); cpus += range(int(lo), int(hi or lo) + 1)
    if c != min(cpus) or c == 0:
        continue
    load = sum(busy.get(x, 0) for x in cpus)
    if best is None or load < best[0]:
        best = (load, c)
print(best[1])
PY
}
OUT=${OUT:-$B/results}
DOL=$ROOT/Disc/DATA/sys/main.dol
MAP=$ROOT/wiicompiled/projects/brawl/MAP_full.txt
CASES=$B/bench.cases
mkdir -p "$OUT"

if [[ ! -f $DOL ]]; then echo "main.dol not found at $DOL" >&2; exit 1; fi

if [[ $BUILD == 1 ]]; then
  cmake -S "$HERE" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang \
    -DPOYO_ROOT_OVERRIDE="$POYO_ROOT" >/dev/null
  ninja -C "$B" poyo_bench
  if [[ ! -f $D/build.ninja ]]; then
    echo "dolphin_oracle is not configured in $D: see poyopc/tools/dolphin_oracle/README.md (Build)" >&2
    exit 1
  fi
  ninja -C "$D" dolphin_oracle
fi

# What was measured: the engine sources' content hash (poyopc is not a git checkout of its own).
SRC=${POYO_ROOT:-$ROOT/poyopc}
{
  echo "date: $(date -Is)"
  echo "engine tree: $SRC"
  echo "src content sha256: $( (cd "$SRC" && find src include -type f -print0 | sort -z | xargs -0 sha256sum) | sha256sum | cut -c1-16)"
  echo "newest src file: $(cd "$SRC" && find src include -type f -printf '%TY-%Tm-%Td %TH:%TM %p\n' | sort | tail -1)"
  echo "load before: $(cut -d' ' -f1-3 /proc/loadavg)"
} > "$OUT/source-state.txt"

ONLY_ARG=()
[[ -n $ONLY ]] && ONLY_ARG=(--only "$ONLY")
if [[ $GEN == 1 || ! -f $CASES ]]; then
  "$B/poyo_bench" gen --dol "$DOL" --map "$MAP" --out "$CASES" --target-insns "$TARGET" "${ONLY_ARG[@]}" \
    | tee "$OUT/gen.txt"
fi

C=$CPU; [[ $C == auto ]] && C=$(pick_cpu)
echo "cpu: $C (requested: $CPU; siblings $(cat /sys/devices/system/cpu/cpu$C/topology/thread_siblings_list))" \
  >> "$OUT/source-state.txt"
echo "== Dolphin Jit64 (cpu $C)"
taskset -c "$C" "$D/dolphin_oracle" bench --cases "$CASES" --out "$OUT/dolphin" --repeat "$REPEAT" \
  2> >(tee "$OUT/dolphin.log" >&2)
echo "== PoyoPC (cpu $C)"
taskset -c "$C" "$B/poyo_bench" run --cases "$CASES" --dolphin "$OUT/dolphin" --out-dir "$OUT" \
  --repeat "$REPEAT" --repeat-slow "$REPEAT_SLOW" "${ONLY_ARG[@]}" 2>"$OUT/poyo.log" | tee "$OUT/table.txt"
echo "load after: $(cut -d' ' -f1-3 /proc/loadavg)" >> "$OUT/source-state.txt"
cat "$OUT/source-state.txt"
