#!/usr/bin/env python3
"""
device_profile.py - Load and query Hm2Qcom multi-device profiles.

Supports two HarmonyOS porting paradigms:
  1. compat-shim : Standalone hand-crafted VDI / compatibility shim port (e.g. opd2404)
  2. oh-driver   : OpenHarmony native driver / baseline vendor+chip_prod port (e.g. opd2513)
"""
from __future__ import annotations

import argparse
import json
import shlex
import sys
from pathlib import Path
from typing import Any

VALID_PORT_MODES = ("oh-driver", "compat-shim")
DEFAULT_DEVICE_ID = "opd2513"


def discover_devices(root: Path) -> dict[str, Path]:
    devices_dir = root / "devices"
    found: dict[str, Path] = {}
    if not devices_dir.is_dir():
        return found
    for manifest in sorted(devices_dir.glob("*/device.json")):
        data = json.loads(manifest.read_text(encoding="utf-8"))
        dev_id = data.get("id") or manifest.parent.name
        found[dev_id] = manifest
    return found


def load_device_profile(
    root: Path,
    device_id: str | None = None,
    profile_path: Path | None = None,
    enable_features: list[str] | None = None,
    disable_features: list[str] | None = None,
) -> dict[str, Any]:
    root = root.resolve()
    if profile_path is not None:
        manifest = profile_path.resolve()
        if not manifest.is_file():
            raise FileNotFoundError(f"Device profile not found: {manifest}")
    else:
        dev_id = device_id or DEFAULT_DEVICE_ID
        devices = discover_devices(root)
        if dev_id not in devices:
            avail = ", ".join(sorted(devices)) or "(none)"
            raise KeyError(f"Unknown device '{dev_id}'. Available devices: {avail}")
        manifest = devices[dev_id]

    profile: dict[str, Any] = json.loads(manifest.read_text(encoding="utf-8"))
    port_mode = profile.get("port_mode")
    if port_mode not in VALID_PORT_MODES:
        raise ValueError(
            f"Invalid port_mode '{port_mode}' in {manifest}; expected one of {VALID_PORT_MODES}"
        )

    features = dict(profile.get("features", {}))
    for feat in enable_features or []:
        features[feat] = True
    for feat in disable_features or []:
        features[feat] = False
    profile["features"] = features
    profile["_manifest_path"] = str(manifest)
    return profile


def load_merged_config(root: Path, profile: dict[str, Any], config_override: Path | None = None) -> dict[str, Any]:
    cfg_path = config_override.resolve() if config_override else (root / profile["firmware_config"]).resolve()
    cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
    if "target" in profile:
        merged_target = dict(cfg.get("target", {}))
        merged_target.update(profile["target"])
        cfg["target"] = merged_target
    return cfg


def print_device_table(root: Path) -> None:
    devices = discover_devices(root)
    if not devices:
        print("No devices registered under devices/*/device.json")
        return
    print(f"{'ID':<12} {'PORT MODE':<13} {'MODEL':<10} {'SOC':<32} {'FEATURES'}")
    print("-" * 100)
    for dev_id, manifest in devices.items():
        p = json.loads(manifest.read_text(encoding="utf-8"))
        feats = ", ".join(
            f"{k}={'on' if v else 'off'}"
            for k, v in sorted(p.get("features", {}).items())
        )
        default_mark = "*" if dev_id == DEFAULT_DEVICE_ID else " "
        print(
            f"{dev_id + default_mark:<12} {p.get('port_mode', '?'):<13} "
            f"{p.get('model', '?'):<10} {p.get('soc', '?')[:31]:<32} {feats}"
        )
    print("\n(* = default device; port_mode: oh-driver = OH native drivers, compat-shim = hand-crafted VDI/shims)")


def print_shell_env(root: Path, profile: dict[str, Any]) -> None:
    tgt = profile.get("target", {})
    vals = {
        "DEVICE_ID": profile["id"],
        "DEVICE_NAME": profile.get("name", profile["id"]),
        "DEVICE_MODEL": profile.get("model", tgt.get("model", "")),
        "DEVICE_SOC": profile.get("soc", ""),
        "PORT_MODE": profile["port_mode"],
        "FIRMWARE_CONFIG": str((root / profile["firmware_config"]).resolve()),
        "BUILDER_SCRIPT": str((root / profile["builder_script"]).resolve()) if profile.get("builder_script") else "",
        "DEFAULT_BRAND": profile.get("default_brand", "huawei"),
        "DEFAULT_BASELINE_DIR": profile.get("default_baseline_dir", ""),
        "WORK_SUBDIR": profile.get("work_subdir", f"{profile['id']}_baseline"),
        "SUPER_DEVICE_SIZE": str(tgt.get("super_device_size", 16626221056)),
        "PROFILE_PATH": profile["_manifest_path"],
    }
    for k, v in vals.items():
        print(f"{k}={shlex.quote(v)}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Query Hm2Qcom multi-device profiles")
    ap.add_argument("--root", required=True, help="Hm2Qcom root directory")
    ap.add_argument("--device", default=DEFAULT_DEVICE_ID, help="Device ID")
    ap.add_argument("--list", action="store_true", help="List all registered devices")
    ap.add_argument("--shell-env", action="store_true", help="Emit shell-escaped KEY=VALUE assignments")
    args = ap.parse_args()

    root = Path(args.root).resolve()
    if args.list:
        print_device_table(root)
        return 0
    profile = load_device_profile(root, device_id=args.device)
    if args.shell_env:
        print_shell_env(root, profile)
        return 0
    print(json.dumps(profile, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
