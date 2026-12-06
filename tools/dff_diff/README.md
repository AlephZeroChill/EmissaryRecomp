# GX `.dff` Headless Diff & Microbenchmark Suite

Hardware-level accuracy and performance harness comparing Aurora's direct-FIFO GX renderer (`aurora_dff_runner`) against Dolphin (`dolphin-emu-nogui`, Vulkan and Software Renderer) on identical Dolphin v6 `.dff` captures.

## 1. Capture live `.dff` frames from EmissaryRecomp

Set `BRAWL_RECORD_DFF` (output path) and `BRAWL_RECORD_DFF_FRAMES=<start>:<count>` when running `WiiCompiled`:

```bash
BRAWL_RECORD_DFF=/tmp/match.dff BRAWL_RECORD_DFF_FRAMES=1200:4 ./WiiCompiled ...
```

The recorder captures the full hardware snapshot (`bpMem`, `cpMem`, `xfMem`, `xfRegs`, `texMem`) at frame `<start>`, streams raw `0xCC008000` FIFO bytes (32-byte NOP-padded), and deduplicates referenced MEM1/MEM2 textures, TLUTs, display lists, and vertex arrays into Dolphin v6 `MemoryUpdate` records.

## 2. Generate synthetic GX hardware edge-case tests

```bash
python3 tools/dff_diff/gen_synthetic_dffs.py build/dff-smoke/synth20
```

Generates 20 standalone hardware `.dff` tests covering EFB clear, direct vertex colors, multi-stage TEV (`KONST`, add/sub/bias/scale, wrap/compare, swap tables), depth/alpha blend & alpha compare, dst-alpha blend, indexed RGBA8 / CMPR / IA8 textures, CI8 TMEM TLUT palettes, wrap/mirror/mipmaps, indirect texture warping, linear/exp fog, XF diffuse/specular lighting, dual-texcoord post-transform matrices, `ZFREEZE` planes, inverted depth ranges, point/line widths, `BP 0x52` EFB `CopyTex` roundtrips, and `GX_BM_LOGIC` XOR.

## 3. Fetch official Dolphin FifoCI captures (optional)

```bash
python3 tools/dff_diff/fetch_fifoci.py build/dff-smoke/fifoci-full --tier full
```

Downloads from the 141-test manifest in `fifoci_manifest.json` (`--tier smash|core|extra|curated|full`, `--jobs 6`, `--reuse-dir <dir>`) into `build/dff-smoke/` (never commit `.dff` binaries to git).

## 4. Run automated pixel diffs & headless microbenchmarks

```bash
python3 tools/dff_diff/dff_diff.py build/dff-smoke/fifoci-full \
  --runner <path/to/aurora_dff_runner> \
  --dolphin <path/to/dolphin-emu-nogui> \
  --dolphin-cache build/dff-smoke/dolphin-ref \
  --jobs 4 \
  --out-dir build/dff-smoke/report-full
```

Outputs:
- `summary.json`: per-test MAE, RMSE, PSNR, `% pixels > 2/8/16`, and `aurora_dff_runner` `ms/frame`.
- `panels/<name>_{vk,sw}.png`: side-by-side `[Aurora | Dolphin | 8x Amplified Diff]` comparison strips.
