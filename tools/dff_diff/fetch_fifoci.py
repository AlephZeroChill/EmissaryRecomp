#!/usr/bin/env python3
"""Fetch Dolphin FifoCI .dff captures into a local (gitignored) cache directory.

Tiers:
  smash   - Smash / Brawl / Project M / Melee captures (6 tests)
  core    - Core GX hardware features (16 tests)
  extra   - Additional high-signal Wii/GC captures (12 tests)
  curated - smash + core + extra combined (34 tests)
  full    - Full 141-test FifoCI regression corpus (alias: all)
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import shutil
import sys
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Dict, List, Optional, Tuple

BASE_URL = "https://fifo.ci/media/dff/"
MANIFEST_PATH = Path(__file__).with_name("fifoci_manifest.json")
DFF_MAGIC = b"\xf0\xf1\x01\x0d"


def load_manifest() -> List[Dict[str, str]]:
    return json.loads(MANIFEST_PATH.read_text())


def is_valid_dff(path: Path) -> bool:
    if not path.is_file() or path.stat().st_size < 128:
        return False
    with path.open("rb") as f:
        return f.read(4) == DFF_MAGIC


def download_one(
    entry: Dict[str, str],
    out_dir: Path,
    reuse_dirs: List[Path],
    force: bool = False,
) -> Tuple[str, Path, str]:
    shortname = entry["shortname"]
    filename = entry["filename"]
    dest = out_dir / f"{shortname}.dff"
    if not force and is_valid_dff(dest):
        return shortname, dest, "cached"

    if not force:
        for rdir in reuse_dirs:
            cand = rdir / f"{shortname}.dff"
            if cand.resolve() != dest.resolve() and is_valid_dff(cand):
                try:
                    os.link(cand, dest)
                except OSError:
                    shutil.copy2(cand, dest)
                return shortname, dest, "reused"

    url = BASE_URL + urllib.parse.quote(filename)
    tmp = dest.with_suffix(".dff.part")
    req = urllib.request.Request(url, headers={"User-Agent": "EmissaryRecomp-DFF-Tester/1.0"})
    with urllib.request.urlopen(req, timeout=120) as resp:
        data = resp.read()
    if len(data) < 128 or data[:4] != DFF_MAGIC:
        raise RuntimeError(
            f"{url} did not return a valid DFF binary (got {len(data)} bytes, magic={data[:4]!r})"
        )
    tmp.write_bytes(data)
    tmp.replace(dest)
    return shortname, dest, "fetched"


def main() -> int:
    ap = argparse.ArgumentParser(description="Download FifoCI .dff files for local testing.")
    ap.add_argument("out_dir", type=Path, help="Local directory (gitignored) to store downloaded .dff files")
    ap.add_argument(
        "--tier",
        choices=["smash", "core", "extra", "curated", "full", "all"],
        default="full",
        help="Which tier(s) to download (default: full)",
    )
    ap.add_argument("--names", nargs="*", help="Optional explicit shortnames to download")
    ap.add_argument(
        "--reuse-dir",
        action="append",
        type=Path,
        default=[],
        help="Existing local directory to hardlink/copy already-downloaded .dff files from",
    )
    ap.add_argument("--jobs", type=int, default=6, help="Concurrent downloads (default: 6)")
    ap.add_argument("--force", action="store_true", help="Re-download existing files")
    args = ap.parse_args()

    manifest = load_manifest()
    by_name: Dict[str, Dict[str, str]] = {m["shortname"]: m for m in manifest}

    if args.names:
        missing = [n for n in args.names if n not in by_name]
        if missing:
            print(f"Unknown shortnames: {missing}", file=sys.stderr)
            return 2
        items = [by_name[n] for n in args.names]
    elif args.tier in ("full", "all"):
        items = manifest
    elif args.tier == "curated":
        items = [m for m in manifest if m["tier"] in ("smash", "core", "extra")]
    else:
        items = [m for m in manifest if m["tier"] == args.tier]

    args.out_dir.mkdir(parents=True, exist_ok=True)
    ok = 0
    errors: List[Tuple[str, str]] = []
    total_bytes = 0

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futs = {
            pool.submit(download_one, entry, args.out_dir, args.reuse_dir, args.force): entry
            for entry in items
        }
        for idx, fut in enumerate(concurrent.futures.as_completed(futs), 1):
            entry = futs[fut]
            sn = entry["shortname"]
            try:
                _, dest, status = fut.result()
                sz = dest.stat().st_size
                total_bytes += sz
                mb = sz / (1024 * 1024)
                print(
                    f"[{idx:3d}/{len(items):3d}] [{status:<7}] {sn:<32} ({entry['tier']:<5}, {mb:6.2f} MiB)",
                    flush=True,
                )
                ok += 1
            except Exception as exc:
                errors.append((sn, str(exc)))
                print(f"[{idx:3d}/{len(items):3d}] [ERR    ] {sn:<32}: {exc}", file=sys.stderr, flush=True)

    print(
        f"\nReady: {ok}/{len(items)} DFFs in {args.out_dir} "
        f"({total_bytes / (1024 * 1024):.1f} MiB total)"
    )
    if errors:
        print(f"Failed ({len(errors)}):", file=sys.stderr)
        for sn, msg in errors:
            print(f"  - {sn}: {msg}", file=sys.stderr)
    return 0 if not errors else 1


if __name__ == "__main__":
    raise SystemExit(main())
