# PoyoPC Dolphin oracle

Runs PowerPC instruction sequences inside **Brawl Online's Dolphin** (its Jit64 and its Interpreter, the
real code from `brawlonline-test-all/dolphin`, linked from an existing build tree) and reports the final
CPU state and memory, so PoyoPC's reference interpreter can be diffed against it.

GPL-2.0-or-later (it links Dolphin). A separate CMake project: never part of PoyoPC's main build.

| File | What |
|---|---|
| `oracle_protocol.h` | Case / result file format, header-only, no dependencies (PoyoPC side includes it) |
| `case_gen.{h,cpp}` | Random and directed case generator per instruction family, dependency-free C++20 |
| `gen_main.cpp` | `oracle_tool`: generate / show case files, show / diff result files (no Dolphin) |
| `oracle_dolphin.{h,cpp}` | The Dolphin side: minimal bring-up, runs one case under Jit64 or the Interpreter |
| `oracle_main.cpp` | `dolphin_oracle`: `run`, `selftest` and `bench` modes |
| `oracle_host_stubs.cpp` | Dolphin's `Host_*` callbacks (no-ops) |
| `../oracle_diff/` | `oracle_diff`: replays case files on PoyoPC (`src/interp`, or the whole engine native / IR) and diffs against Dolphin |
| `../bench/` | `poyo_bench`: same-code benchmark, PoyoPC vs Jit64 on real `main.dol` functions (`run_bench.sh`) |

## Build

The Dolphin build tree must be a configured and built Ninja tree of the same source (the CI cache tree
is: `CMAKE_HOME_DIRECTORY` is the source tree, objects are newer than every source). The CMake file reads
the compile flags of Dolphin's `dolphin-tool` target from `compile_commands.json` and its link line from
`build.ninja`, so the oracle is compiled like Dolphin's own translation units. Use the compiler Dolphin
was built with (GCC here).

```sh
cd EmissaryRecomp          # the checkout; the Brawl Online trees sit next to it
CXX=g++ cmake -S poyopc/tools/dolphin_oracle -B build/dolphin-oracle -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DDOLPHIN_SOURCE_DIR=$PWD/../brawlonline-test-all/dolphin \
  -DDOLPHIN_BUILD_DIR=$PWD/../brawlonline-test-all-ci-cache/dolphin-build-linux
ninja -C build/dolphin-oracle            # dolphin_oracle, oracle_tool, liboracle_case_gen.a

# PoyoPC side (clang, builds only base / isa / mem / interp / ir from poyopc/src):
cmake -S poyopc/tools/oracle_diff -B build/dolphin-oracle-diff -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang
ninja -C build/dolphin-oracle-diff       # oracle_diff
```

## Run

```sh
O=build/dolphin-oracle
$O/oracle_tool list                                          # families
$O/oracle_tool gen --family all --count 2000 --seed 7 -o /tmp/x.cases   # random: 2000 each, directed: full tables
$O/oracle_tool show /tmp/x.cases [--id N]                    # list / dump a case
$O/dolphin_oracle run --cases /tmp/x.cases --engine both --out /tmp/x  # -> /tmp/x.jit64.results, /tmp/x.interp.results
$O/oracle_tool results /tmp/x.jit64.results [--id N]         # dump results
$O/oracle_tool diff /tmp/x.jit64.results /tmp/x.interp.results --cases /tmp/x.cases [--nan-loose] [--max N]
$O/dolphin_oracle selftest --family all --count 1000 --report /tmp/report.txt [--examples 3] [--dump-cases F]
build/dolphin-oracle-diff/oracle_diff --cases /tmp/x.cases --dolphin /tmp/x.jit64.results \
  --out /tmp/x.poyo.results [--nan-loose] [--ignore-fpscr-status] [--ignore-cr-so]
build/dolphin-oracle-diff/oracle_diff --cases /tmp/x.cases --dolphin /tmp/x.jit64.results --engine all
$O/dolphin_oracle bench --cases F --out PREFIX [--engine jit64|interp|both] [--repeat N]
```

`oracle_diff --engine native|ir|all` runs every case through the whole engine (`Engine::Run`; the end pc's word
is left zero so compiled code leaves through an Invalid exit exactly there; a watchdog `RequestStop`s runs longer
than `--timeout-ms`), diffs it exactly against PoyoPC's interpreter, and classifies every raw difference from
Dolphin into the known residual categories (`--summary`, implied): NaN payloads, FPSCR / CR SO bookkeeping, `mffs`
ps1, `rlwinm.` wrap-mask CR0, uncached sub-word stores, a branch on an SO bit right after a compare (Jit64 merges
the two), Jit64 alerts; anything else is listed as OTHER with examples. 2026-11-30, `--count 2000 --seed 7` and
`--count 10000 --seed 11` (77,454 + 197,454 cases): native and IR identical to the interpreter on every case,
no OTHER.

`bench` times each case: one cold run (memory prepared as `run` does, so every block in the case's memory is
invalidated and Jit64 compiles again) and N warm runs (MemInits re-applied without invalidation, registers
reloaded, blocks kept). Only `Jit64::Run()` (or the interpreter loop) is timed. Writes `PREFIX.<engine>.results`
(the cold run) and `PREFIX.<engine>.bench.csv` (`id,name,status,consistent,cold_ns,warm_ns` with warm times
`;`-separated); `consistent` is 0 when a warm run's state or memory differs from the cold run's. The case files
come from `tools/bench` (`poyo_bench gen`); see `tools/bench/run_bench.sh` for the whole comparison.

`dolphin_oracle` options: `--user-dir DIR` (scratch Dolphin user directory; default
`<exe dir>/oracle-user`; the real Dolphin config is never read or written: no base config layer is
loaded, only Dolphin defaults plus the oracle's CurrentRun settings), `--fprf`, `--accurate-nans`
(the settings a Brawl Mods whole-machine session pins; P+ gameplay rollback has both off),
`--fma 0|1` (default: the host's, Dolphin's default), `--no-fastmem`, `--verbose`, `--trace` (print
each case before running it, to find a case that crashes Dolphin). No window, audio or input is
created: only Config, SConfig, System (Wii), CoreTiming, Memory, PowerPC (Jit64 + Interpreter) and the
fastmem fault handler are brought up.

Throughput (this host, tiny cases): Jit64 ~115-135k cases/s, Interpreter ~300k cases/s; a full
self-test of 77k cases takes about 1 s.

## Configuration (P+ gameplay rollback)

FPRF off, AccurateNaNs off, float / divide-by-zero exceptions off, MMU off, fastmem + fastmem arena on,
`SESSION_USE_FMA` = host (FMA3 here), AccurateFmadds on, icache on, branch following on, debugging off,
`SyncOnSkipIdle` off (no GPU here). Wii mode: MEM1 24 MiB (32 MiB mapping) + MEM2 64 MiB; BATs, HID0 /
HID2 / HID4 and MSR exactly as Dolphin's Wii BS2 emulation sets them (`0x80000000` / `0x90000000`
cached, `0xC0000000` / `0xD0000000` uncached, HID2 = PSE|WPE|LSQE, MSR = FP|IR|DR|RI = `0x2032`).

Note: Brawl Online's **Brawl Mods** whole-machine sessions (`MachineSession.cpp` `MakeNetSettings`) pin
FPRF **on**, AccurateNaNs **on** and FMA on; P+ (gameplay rollback, NetPlayServer pinning Dolphin
defaults, no `RSBE01` GameSettings INI) runs with both off. `--fprf --accurate-nans` gives the former.

## Protocol (`oracle_protocol.h`)

Little-endian, length-prefixed records. Case: id, name, start address (default `0x80003000`), end pc
(default start + 4 * n), max instructions, initial `RegState` (32 GPRs, packed CR, LR, CTR, packed XER,
FPSCR, MSR, GQR0-7, 32 FPRs as (ps0, ps1) double bit patterns), memory initialisations (address, bytes),
memory ranges to report, code words. Result: id, status (`ok` / `exception` / `timeout` / `skipped` /
`aborted`), interpreter instruction count, Dolphin alert count, final `RegState` (+ pc, SRR0, SRR1) and
the requested memory. `ParseCases` / `ParseResults` / `BuildCaseFile` / `BuildResultFile` /
`DiffResults` are in the header.

Before each case the oracle zeroes the 4 KiB code window, the data windows `0x80100000` and
`0x90100000` (64 KiB each) and every range the previous case initialised or reported, applies the
memory initialisations, writes the code and puts `b .` at the end pc (when that word is zero). A replayer
must mirror this (`oracle_diff` does).

## How a case runs

- **Jit64**: registers are loaded into `PowerPCState` (FPSCR through `RoundingModeUpdated`, MSR through
  `MSRUpdated`), the CPU state word is set to Running, a CoreTiming event is scheduled `8 * max + 10000`
  cycles ahead, and `Jit64::Run()` runs Dolphin's real dispatcher. The `b .` at the end pc (and at every
  exception vector) is compiled as an idle loop, so time jumps to the stop event, whose callback sets the
  state back to Stepping and the dispatcher leaves. Code is invalidated per case with
  `JitInterface::InvalidateICache` and per-line `iCache.Invalidate` (with the BAT MSR restored first).
- **Interpreter**: `Interpreter::SingleStepInner()` per instruction plus the exception check of
  `Interpreter::SingleStep`, until the end pc, a vector (pc < `0x3000`) or the budget.
- Dolphin alerts are answered "ignore" and counted. An "Unknown instruction" alert aborts the case
  (status `aborted`): executing undecodable words would otherwise raise one alert per word.
- Determinism checked: the same file twice, and shuffled, give identical Jit64 results except for the
  `mffs` ps1 garbage below; the Interpreter is fully order-independent.

## Self-test catalogue (Jit64 vs Interpreter, P+ settings, 77,454 cases, `--count 2000 --seed 7`)

Full report with examples: `build/dolphin-oracle/selftest-pplus.txt` (and
`selftest-fprf-accuratenans.txt`). 29.5k identical; 98 differ only in NaN payloads; 44.9k only in NaN
payloads plus Jit64 bookkeeping; 2.9k otherwise. Findings (J = Jit64, I = Interpreter):

1. **CR SO is not emulated by Jit64** for record forms and compares: CR fields are stored as
   sign-extended values, so SO reads as bit 59, i.e. SO = LT (the result's sign) whatever XER[SO]
   (`Jit64::ComputeRC`, "we don't emulate SO for cmp"). I computes SO = XER[SO]. Thousands of cases;
   downstream it changes branches on an SO bit, `mfcr`, CR logic and `mtxer` from CR.
2. **FPSCR status bits are not maintained by Jit64**: FX, FEX, VX, OX, UX, ZX, XX, VXSNAN, VXISI,
   VXIDI, VXZDZ, VXIMZ, VXVC, VXCVI, FR, FI and FPRF stay as they were (I sets them); CR1 of FP record
   forms copies them. With `--fprf` part of it (FPRF / FPCC) agrees.
3. **NaN results**: J returns x86's default NaN `0xFFF8000000000000` for invalid operations (I:
   `0x7FF8000000000000`) and picks the operand NaN by host operand order; `fctiw[z]` of -0 gives
   `0xFFF8000000000000` in J, `0xFFF8000100000000` in I. With `--accurate-nans` these nearly vanish.
4. **`rlwinm.` / `rlwnm.` with a wrapping mask (MB > ME)**: J sets CR0 GT where the result is negative
   (the value is stored zero-extended), I sets LT (15 single-instruction cases in the run).
5. **J miscompile, carry kept in host flags**: `subfco r3,r7,r7 ; mulhw. r9,r0,r7 ; adde r3,r5,r3`:
   the record form clobbers the host CF holding CA, Dolphin asserts "Attempt to modify flags while flags
   locked!", and (ignored) `adde` uses the wrong carry (r3 off by one).
6. **J asserts on `mtfsb1` of an exception bit** (`BTS` with an Imm32: "WriteBitTest - illegal
   argument"); ignoring the alert emits correct code.
7. **I bug: `addme` / `subfme` with CA = 1** produce CA = 0 (true carry is always 1: `a + 1 + 0xFFFFFFFF`).
   J is right.
8. **`mffs` ps1**: J leaves ps1 of the target = whatever the host XMM register held (history dependent:
   differs when the same case runs in another order); I keeps ps1.
9. **Fused negated single ops under directed rounding**: `fnmadds`, `fnmsubs`, `ps_nmadd`, `ps_nmsub`
   with RN = +inf / -inf: J rounds the negated value (x86 FNMADD), I rounds then negates (PowerPC).
   Hundreds of cases; none with RN = nearest except via item 10.
10. **Double-denormal multiplicands of single ops** (`fmuls`, `fmadds`, `ps_mul`, `ps_muls0/1`,
    `ps_madds0/1`, ...): J treats a tiny frC as zero (its 25-bit frC rounding), giving 0 / NaN / a
    tie-to-even where I gives the exact single result (inf*denormal = inf in I, NaN in J).
11. **Alignment**: I raises an alignment exception (vector 0x600) for FP loads / stores and `lmw` /
    `stmw` at addresses not a multiple of 4; J performs the access.
12. **FPSCR reserved bit 20 (0x800)**: `mtfsf`, `mtfsfi`, `mtfsb1` set it in J, I masks it.
13. **Quantized stores of NaN to integer types** differ (e.g. J writes 0x7F / 0xFF, I writes 0).
14. **Both engines, uncached views**: 8- / 16-bit or unaligned stores through `0xC0000000` /
    `0xD0000000` write the rotated 32-bit register value duplicated over the aligned 8 bytes
    (`MMU::WriteToHardware`, hardware quirk, dolphin bug 12565) and raise a PI interrupt; cached views
    write normally. PoyoPC's "uncached and cached fold onto the same bytes" misses this.

Also observed with the PoyoPC interpreter as of 2026-11-30 (`oracle_diff` against Jit64, NaN-loose,
5,005 / 77,454 differ): the FP arithmetic families match; the differences are item 1 (PoyoPC keeps an
exact SO), item 8, item 14 (uncached sub-word stores), quantized stores (not analysed, partly item 14)
and item 4.

## Limitations

- Jit64's instruction budget is cycle based: `timeout` states are not comparable between engines.
- User-mode semantics only: no MMIO, no DEC / time base (`mtspr DEC`, `mftb` are not generated), no
  exceptions handlers (vectors hold `b .`; status `exception` reports SRR0 / SRR1 and the vector pc).
- Memory accesses outside MEM1 / MEM2 raise Dolphin alerts (counted) and read 0; the generator stays in
  the data windows.
- Executing a zero word: I treats it as a fetch failure without an exception and goes on; J falls back
  per word and raises "Unknown instruction" (the oracle aborts the case).
- The generator's directed tables are small (35 special doubles); extend `kSpecialDoubles` and the
  families as PoyoPC needs.
