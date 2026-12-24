#!/usr/bin/env python3
"""
01_fetch_hmos.py - Fetch and verify QXS-W20 HarmonyOS 7.0.0.130 firmware packages.
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            b = f.read(4 * 1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description="Fetch HarmonyOS firmware packages defined in config JSON")
    ap.add_argument("--config", required=True, help="Path to firmware config JSON")
    ap.add_argument("--root", required=True, help="Hm2Qcom root directory")
    ap.add_argument("--verify-only", action="store_true", help="Only verify already downloaded files")
    args = ap.parse_args()

    root = Path(args.root).resolve()
    cfg = json.loads(Path(args.config).read_text(encoding="utf-8"))
    dl_dir = root / cfg["download_dir"]
    dl_dir.mkdir(parents=True, exist_ok=True)

    missing = []
    for pkg in cfg["packages"]:
        fp = dl_dir / pkg["filename"]
        aria_marker = dl_dir / (pkg["filename"] + ".aria2")
        if fp.is_file() and not aria_marker.exists():
            print(f"[check] {pkg['filename']} ({fp.stat().st_size / (1024*1024):.1f} MiB)...", flush=True)
            actual = sha256_file(fp)
            if actual.lower() == pkg["sha256"].lower():
                print(f"  [OK] SHA-256 verified: {actual[:16]}...")
                continue
            print(f"  [WARN] SHA-256 mismatch (got {actual}, want {pkg['sha256']}), will re-download")
            fp.unlink()
        missing.append(pkg)

    if not missing:
        print("=== All firmware packages present and SHA-256 verified ===")
        return 0

    if args.verify_only:
        print(f"[ERROR] Missing {len(missing)} package(s): {[p['filename'] for p in missing]}", file=sys.stderr)
        return 1

    urls_file = dl_dir / "urls.txt"
    lines = []
    for pkg in missing:
        lines.append(pkg["url"])
        lines.append(f"  out={pkg['filename']}")
        lines.append(f"  checksum=sha-256={pkg['sha256'].lower()}")
    urls_file.write_text("\n".join(lines) + "\n", encoding="utf-8")

    cmd = [
        "aria2c",
        "-i", str(urls_file),
        "-d", str(dl_dir),
        "-x", "16", "-s", "16", "-j", "2", "-c",
        "--summary-interval=15",
        "--file-allocation=none",
        "--auto-file-renaming=false",
    ]
    print(f"=== Downloading {len(missing)} missing package(s) via aria2c ===")
    subprocess.check_call(cmd)
    return 0


if __name__ == "__main__":
    sys.exit(main())
