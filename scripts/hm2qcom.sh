#!/usr/bin/env bash
# hm2qcom.sh - All-in-one HarmonyOS 7.0 (QXS-W20) -> OnePlus Pad 3 Pro (SM8850) porting tool.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
CONFIG_JSON="${ROOT_DIR}/config/qxs_w20_7.0.0.130.json"

PAD3PRO_DIR="${PAD3PRO_DIR:-/mnt/c/temp/pad3pro_flash}"
OUT_DIR="${ROOT_DIR}/out"
BRAND="oneplus"
STRIP_AI_MODEL=0
KEEP_PRELOAD=0
SKIP_FETCH=0
SKIP_UNPACK=0
FORCE_UNPACK=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Port Huawei QXS-W20 HarmonyOS 7.0.0.130 onto OnePlus Pad 3 Pro (Qualcomm SM8850).

Options:
  --pad3pro-dir <DIR>   Pad 3 Pro OH7 baseline image dir (default: ${PAD3PRO_DIR})
  --out-dir <DIR>       Output directory for boot.img/init_boot.img/super.img (default: ${OUT_DIR})
  --brand <MODE>        Device branding: oneplus (default) | huawei
  --strip-ai-model      Remove 4.6 GiB Kirin NPU ai_model from sys_prod (default: keep all sys_prod)
  --keep-preload        Keep 2.84 GiB preload 3rd-party APPs (default: empty preload stub)
  --skip-fetch          Skip download/SHA-256 verification step
  --skip-unpack         Skip firmware unpack step
  --force-unpack        Re-unpack all inputs even if cached
  -h, --help            Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --pad3pro-dir) PAD3PRO_DIR="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --brand) BRAND="$2"; shift 2 ;;
        --strip-ai-model) STRIP_AI_MODEL=1; shift ;;
        --keep-preload) KEEP_PRELOAD=1; shift ;;
        --skip-fetch) SKIP_FETCH=1; shift ;;
        --skip-unpack) SKIP_UNPACK=1; shift ;;
        --force-unpack) FORCE_UNPACK="--force"; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "[ERROR] Unknown argument: $1" >&2; usage; exit 1 ;;
    esac
done

echo "================================================================"
echo "  Hm2Qcom: QXS-W20 HarmonyOS 7.0.0.130 -> OnePlus Pad 3 Pro"
echo "  Brand: ${BRAND} | Keep all sys_prod: $((1 - STRIP_AI_MODEL)) | Keep preload APPs: ${KEEP_PRELOAD}"
echo "  Pad3Pro baseline: ${PAD3PRO_DIR}"
echo "  Output dir: ${OUT_DIR}"
echo "================================================================"

if [[ "$SKIP_FETCH" -eq 0 ]]; then
    python3 "${SCRIPT_DIR}/01_fetch_hmos.py" --config "$CONFIG_JSON" --root "$ROOT_DIR"
fi

if [[ "$SKIP_UNPACK" -eq 0 ]]; then
    bash "${SCRIPT_DIR}/02_unpack_inputs.sh" "$ROOT_DIR" "$PAD3PRO_DIR" "$FORCE_UNPACK"
fi

PATCH_ARGS=(--root "$ROOT_DIR" --config "$CONFIG_JSON" --brand "$BRAND")
[[ "$STRIP_AI_MODEL" -eq 1 ]] && PATCH_ARGS+=(--strip-ai-model)
[[ "$KEEP_PRELOAD" -eq 1 ]] && PATCH_ARGS+=(--keep-preload)
python3 "${SCRIPT_DIR}/03_patch_partitions.py" "${PATCH_ARGS[@]}"

bash "${SCRIPT_DIR}/04_repack_images.sh" "$ROOT_DIR" "$OUT_DIR"
