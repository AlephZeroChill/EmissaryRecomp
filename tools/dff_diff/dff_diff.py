#!/usr/bin/env python3
"""Automated pixel-diff harness: Aurora (`aurora_dff_runner`) vs Dolphin (`dolphin-emu-nogui`).

Runs each .dff file through Aurora and Dolphin (Vulkan and optionally Software Renderer),
computes pixel-level error metrics (MAE, RMSE, PSNR, % differing pixels), writes
side-by-side + amplified diff heatmaps, and optionally runs Aurora headless microbenchmarks.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np
from PIL import Image


BENCH_RE = re.compile(r"BENCH\s+(\d+)\s+frames\s+in\s+([0-9.]+)\s+ms\s+\(([0-9.]+)\s+ms/frame\)")


def run_aurora(runner: Path, dff: Path, out_dir: Path, cache_dir: Path,
               bench_iters: int, timeout: int) -> Tuple[List[Path], Optional[float], str]:
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        str(runner),
        str(dff),
        "--out-dir", str(out_dir),
        "--cache-dir", str(cache_dir),
    ]
    if bench_iters > 0:
        cmd += ["--bench-iters", str(bench_iters)]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    combined = proc.stdout + "\n" + proc.stderr
    bench_ms = None
    m = BENCH_RE.search(combined)
    if m:
        bench_ms = float(m.group(3))
    frames = sorted(out_dir.glob("frame_*.png"), key=lambda p: int(p.stem.split("_")[1]))
    if proc.returncode != 0:
        raise RuntimeError(f"aurora_dff_runner exited {proc.returncode}:\n{combined[-1200:]}")
    return frames, bench_ms, combined


def run_dolphin(
    dolphin: Path,
    dff: Path,
    user_dir: Path,
    backend: str,
    timeout: int,
    ref_cache_dir: Optional[Path] = None,
    dolphin_mode: str = "auto",
) -> List[Path]:
    if ref_cache_dir is not None and ref_cache_dir.exists():
        cached = sorted(ref_cache_dir.glob("framedump_*.png"), key=lambda p: int(p.stem.split("_")[1]))
        if cached:
            return cached

    if user_dir.exists():
        shutil.rmtree(user_dir)
    user_dir.mkdir(parents=True, exist_ok=True)
    mode = dolphin_mode
    if mode == "auto":
        mode = "legacy" if "nogui" in dolphin.name.lower() else "modern"

    env = os.environ.copy()
    if mode == "modern":
        # Run upstream Dolphin GUI binary completely offscreen inside headless gamescope
        # with DISPLAY/WAYLAND_DISPLAY stripped so it never touches the user's desktop.
        env.pop("DISPLAY", None)
        env.pop("WAYLAND_DISPLAY", None)
        gamescope = shutil.which("gamescope")
        if not gamescope:
            raise RuntimeError("gamescope is required for headless upstream Dolphin playback")
        cmd = [
            gamescope, "--backend", "headless", "-W", "1280", "-H", "720", "--",
            str(dolphin.resolve()),
            "-b",
            "-u", str(user_dir),
            "-v", backend,
            "-a", "HLE",
            "-C", "Dolphin.Analytics.PermissionAsked=True",
            "-C", "Dolphin.Analytics.Enabled=False",
            "-C", "Dolphin.Interface.ConfirmStop=False",
            "-C", "Dolphin.Interface.UsePanicHandlers=False",
            "-C", "Dolphin.FifoPlayer.LoopReplay=False",
            "-C", "Dolphin.Movie.DumpFrames=True",
            "-C", "Dolphin.Movie.DumpFramesSilent=True",
            "-C", "Graphics.Settings.DumpFramesAsImages=True",
            "-C", "Graphics.Settings.FrameDumpsResolutionType=2",
            "-C", "Graphics.Settings.ShaderCompilationMode=0",
            "-C", "Graphics.Settings.WaitForShadersBeforeStarting=True",
            "-C", "Graphics.Settings.EFBScale=1",
            "-C", "Graphics.Settings.AspectRatio=2",
            "-C", "Graphics.Settings.ShowFPS=False",
            "-C", "Graphics.Settings.FastDepthCalc=False",
            "-C", "Graphics.Enhancements.DisableCopyFilter=False",
            "-C", "Graphics.Enhancements.ForceTrueColor=False",
            "-C", "Graphics.Hacks.ImmediateXFBEnable=True",
            "-C", "Graphics.Hacks.EFBEmulateFormatChanges=True",
            "-C", "Graphics.Hacks.EFBAccessEnable=True",
            "-C", "Graphics.Hacks.BBoxEnable=True",
            "-C", "Graphics.Hacks.SkipDuplicateXFBs=False",
            "-e", str(dff.resolve()),
        ]
    else:
        cmd = [
            str(dolphin),
            "-u", str(user_dir),
            "-p", "headless",
            "-v", backend,
            "-a", "HLE",
            "-C", "Dolphin.FifoPlayer.LoopReplay=False",
            "-C", "Dolphin.Movie.DumpFrames=True",
            "-C", "Graphics.Settings.DumpFramesAsImages=True",
            "-C", "Graphics.Settings.InternalResolutionFrameDumps=True",
            "-C", "Graphics.Settings.ShaderCompilationMode=0",
            "-C", "Graphics.Settings.WaitForShadersBeforeStarting=True",
            "-C", "Graphics.Settings.EFBScale=2",
            "-C", "Graphics.Settings.AspectRatio=2",
            "-C", "Graphics.Settings.ShowFPS=False",
            "-e", str(dff),
        ]
    # Note: Project+ dolphin-emu-nogui occasionally aborts during exit() cleanup after
    # writing all framedump PNGs; check dumped frames rather than exit code alone.
    subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env)
    frames_dir = user_dir / "Dump" / "Frames"
    if not frames_dir.exists():
        return []
    frames = sorted(frames_dir.glob("framedump_*.png"), key=lambda p: int(p.stem.split("_")[1]))
    if ref_cache_dir is not None and frames:
        tmp_cache = ref_cache_dir.with_name(ref_cache_dir.name + ".tmp")
        if tmp_cache.exists():
            shutil.rmtree(tmp_cache)
        tmp_cache.mkdir(parents=True, exist_ok=True)
        copied: List[Path] = []
        for f in frames:
            dst = tmp_cache / f.name
            shutil.copy2(f, dst)
            copied.append(dst)
        if ref_cache_dir.exists():
            shutil.rmtree(ref_cache_dir)
        tmp_cache.replace(ref_cache_dir)
        return sorted(ref_cache_dir.glob("framedump_*.png"), key=lambda p: int(p.stem.split("_")[1]))
    return frames


def load_rgb(path: Path, size: Optional[Tuple[int, int]] = None) -> np.ndarray:
    im = Image.open(path).convert("RGB")
    if size is not None and im.size != size:
        im = im.resize(size, Image.Resampling.BILINEAR)
    return np.asarray(im, dtype=np.float32)


def pick_best_frame_pair(a_frames: List[Path], d_frames: List[Path], frame_idx: Optional[int]) -> Tuple[Path, Path, int]:
    """Select the target frame index (1-based) or the richest non-black frame shared by both."""
    n = min(len(a_frames), len(d_frames))
    if n == 0:
        raise RuntimeError(f"Missing dumped frames (aurora={len(a_frames)}, dolphin={len(d_frames)})")
    if frame_idx is not None:
        idx = max(1, min(frame_idx, n)) - 1
        return a_frames[idx], d_frames[idx], idx + 1

    # Prefer the last non-blank frame (matching Dolphin FifoCI where multi-frame captures
    # warm up on frame 1 and compare the final rendered frame), while skipping near-black
    # rollback/hitspark-only frames when another frame in the capture has a full scene.
    stats = []
    for i in range(n):
        arr_d = load_rgb(d_frames[i])
        stats.append((float(arr_d.mean()), float(arr_d.std())))
    peak_mean = max(m for m, _ in stats)
    min_mean = max(5.0, peak_mean * 0.25) if peak_mean > 20.0 else 5.0
    for i in range(n - 1, -1, -1):
        m, s = stats[i]
        if m >= min_mean or (peak_mean <= 20.0 and s > 5.0):
            return a_frames[i], d_frames[i], i + 1
    return a_frames[n - 1], d_frames[n - 1], n


def compare_images(a_path: Path, d_path: Path, panel_out: Optional[Path] = None) -> Dict[str, float]:
    a_im = Image.open(a_path).convert("RGB")
    a = np.asarray(a_im, dtype=np.float32)
    d = load_rgb(d_path, size=a_im.size)
    diff = np.abs(a - d)
    mae = float(diff.mean())
    rmse = float(math.sqrt(float((diff * diff).mean())))
    psnr = 99.99 if rmse == 0.0 else float(20.0 * math.log10(255.0 / rmse))
    px_max = diff.max(axis=2)
    pct_gt2 = float((px_max > 2.0).mean() * 100.0)
    pct_gt8 = float((px_max > 8.0).mean() * 100.0)
    pct_gt16 = float((px_max > 16.0).mean() * 100.0)
    max_err = float(diff.max())

    if panel_out is not None:
        panel_out.parent.mkdir(parents=True, exist_ok=True)
        h, w, _ = a.shape
        amp = np.clip(diff * 8.0, 0, 255).astype(np.uint8)
        canvas = np.zeros((h, w * 3, 3), dtype=np.uint8)
        canvas[:, 0:w] = a.astype(np.uint8)
        canvas[:, w : 2 * w] = d.astype(np.uint8)
        canvas[:, 2 * w : 3 * w] = amp
        Image.fromarray(canvas).save(panel_out)

    return {
        "mae": round(mae, 4),
        "rmse": round(rmse, 4),
        "psnr": round(psnr, 2),
        "max_err": round(max_err, 1),
        "pct_gt2": round(pct_gt2, 3),
        "pct_gt8": round(pct_gt8, 3),
        "pct_gt16": round(pct_gt16, 3),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Diff Aurora headless .dff playback against Dolphin.")
    ap.add_argument("inputs", nargs="+", type=Path, help=".dff files or directories containing .dff files")
    ap.add_argument("--runner", type=Path, required=True, help="Path to aurora_dff_runner binary")
    ap.add_argument("--dolphin", type=Path, required=True, help="Path to Dolphin binary (dolphin-emu-nogui or upstream AppRun/dolphin-emu)")
    ap.add_argument("--dolphin-mode", choices=["auto", "modern", "legacy"], default="auto",
                    help="Dolphin CLI/headless mode (default: auto-detect from binary name)")
    ap.add_argument("--out-dir", type=Path, required=True, help="Output directory for renders, panels, and summary.json")
    ap.add_argument("--software", action="store_true", help="Also compare against Dolphin Software Renderer")
    ap.add_argument("--dolphin-cache", type=Path, default=None, help="Cache Dolphin reference PNGs across runs")
    ap.add_argument("--jobs", type=int, default=1, help="Parallel test workers (default: 1)")
    ap.add_argument("--bench-iters", type=int, default=0, help="Aurora microbenchmark iterations per .dff")
    ap.add_argument("--frame", type=int, default=None, help="Force 1-based frame index to compare")
    ap.add_argument("--mae-threshold", type=float, default=2.0, help="Pass threshold for MAE (out of 255)")
    ap.add_argument("--pct-gt8-threshold", type=float, default=1.0, help="Pass threshold for %% pixels with error > 8")
    ap.add_argument("--timeout", type=int, default=60, help="Per-process timeout in seconds")
    args = ap.parse_args()

    dffs: List[Path] = []
    for p in args.inputs:
        if p.is_dir():
            dffs.extend(sorted(p.glob("*.dff")))
        elif p.is_file():
            dffs.append(p)
    if not dffs:
        print("No .dff files found.", file=sys.stderr)
        return 2

    args.out_dir.mkdir(parents=True, exist_ok=True)
    cache_dir = args.out_dir / ".aurora-cache"
    cache_dir.mkdir(parents=True, exist_ok=True)

    header = f"{'Test':<30} {'Fr':>2} {'VK MAE':>7} {'VK PSNR':>8} {'>8px%':>7}"
    if args.software:
        header += f" {'SW MAE':>7} {'SW PSNR':>8}"
    if args.bench_iters > 0:
        header += f" {'ms/fr':>7}"
    header += "  Status"
    print(header, flush=True)
    print("-" * len(header), flush=True)

    def run_one(dff: Path, tmp_path: Path) -> Tuple[Dict[str, object], str, bool]:
        name = dff.stem
        rec: Dict[str, object] = {"name": name, "dff": str(dff)}
        vk_user = tmp_path / f"vk_{name}"
        sw_user = tmp_path / f"sw_{name}"
        a_cache = cache_dir if args.jobs <= 1 else (cache_dir / name)
        a_cache.mkdir(parents=True, exist_ok=True)
        try:
            a_frames, bench_ms, _ = run_aurora(
                args.runner, dff, args.out_dir / "aurora" / name, a_cache, args.bench_iters, args.timeout
            )
            vk_cache = (args.dolphin_cache / "vk" / name) if args.dolphin_cache else None
            vk_frames = run_dolphin(
                args.dolphin, dff, vk_user, "Vulkan", args.timeout,
                ref_cache_dir=vk_cache, dolphin_mode=args.dolphin_mode
            )
            a_img, vk_img, fi = pick_best_frame_pair(a_frames, vk_frames, args.frame)
            vk_metrics = compare_images(a_img, vk_img, args.out_dir / "panels" / f"{name}_vk.png")
            rec["frame"] = fi
            rec["vulkan"] = vk_metrics
            if bench_ms is not None:
                rec["aurora_bench_ms"] = round(bench_ms, 3)

            sw_metrics = None
            if args.software:
                sw_cache = (args.dolphin_cache / "sw" / name) if args.dolphin_cache else None
                sw_frames = run_dolphin(
                    args.dolphin, dff, sw_user, "Software Renderer", args.timeout,
                    ref_cache_dir=sw_cache, dolphin_mode=args.dolphin_mode
                )
                if len(sw_frames) >= fi:
                    sw_metrics = compare_images(
                        a_img, sw_frames[fi - 1], args.out_dir / "panels" / f"{name}_sw.png"
                    )
                    rec["software"] = sw_metrics

            ok = (vk_metrics["mae"] <= args.mae_threshold and vk_metrics["pct_gt8"] <= args.pct_gt8_threshold)
            rec["status"] = "PASS" if ok else "DIFF"

            line = (
                f"{name:<30} {fi:>2} {vk_metrics['mae']:>7.3f} {vk_metrics['psnr']:>7.2f}d "
                f"{vk_metrics['pct_gt8']:>6.2f}%"
            )
            if args.software:
                if sw_metrics is not None:
                    line += f" {sw_metrics['mae']:>7.3f} {sw_metrics['psnr']:>7.2f}d"
                else:
                    line += f" {'N/A':>7} {'N/A':>8}"
            if args.bench_iters > 0:
                line += f" {bench_ms:>7.3f}" if bench_ms is not None else f" {'N/A':>7}"
            line += f"  {rec['status']}"
            return rec, line, ok
        except Exception as exc:
            rec["status"] = "ERROR"
            rec["error"] = str(exc)
            short_err = str(exc).splitlines()[-1] if str(exc) else type(exc).__name__
            return rec, f"{name:<30}  ERROR: {short_err}", False
        finally:
            if vk_user.exists():
                shutil.rmtree(vk_user, ignore_errors=True)
            if sw_user.exists():
                shutil.rmtree(sw_user, ignore_errors=True)

    results: List[Dict[str, object]] = []
    passed = 0
    failed = 0

    with tempfile.TemporaryDirectory(prefix="dff_diff_") as tmp:
        tmp_path = Path(tmp)
        if args.jobs <= 1:
            for dff in dffs:
                rec, line, ok = run_one(dff, tmp_path)
                print(line, flush=True)
                results.append(rec)
                if ok:
                    passed += 1
                else:
                    failed += 1
        else:
            with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
                futs = [pool.submit(run_one, dff, tmp_path) for dff in dffs]
                for fut in concurrent.futures.as_completed(futs):
                    rec, line, ok = fut.result()
                    print(line, flush=True)
                    results.append(rec)
                    if ok:
                        passed += 1
                    else:
                        failed += 1
            results.sort(key=lambda r: str(r["name"]))

    summary = {"passed": passed, "failed": failed, "total": len(dffs), "results": results}
    (args.out_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"\nSummary: {passed}/{len(dffs)} PASS, {failed} DIFF/ERROR  (wrote {args.out_dir / 'summary.json'})")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
