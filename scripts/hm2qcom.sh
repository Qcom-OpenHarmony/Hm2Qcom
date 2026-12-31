#!/usr/bin/env bash
# hm2qcom.sh - Unified multi-device HarmonyOS 7.0 (QXS-W20) -> Qualcomm porting entrypoint.
#
# Supports two HarmonyOS porting paradigms via devices/<id>/device.json:
#   1. oh-driver   : OpenHarmony native driver / baseline vendor+chip_prod port (e.g. opd2513)
#   2. compat-shim : Standalone hand-crafted VDI / compatibility shim port (e.g. opd2404)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"

DEVICE="opd2513"
LIST_DEVICES=0
BASELINE_DIR="${PAD3PRO_DIR:-}"
OUT_DIR=""
BRAND=""
STRIP_AI_MODEL=0
KEEP_PRELOAD=0
SKIP_FETCH=0
SKIP_UNPACK=0
FORCE_UNPACK=""
PRIVATE_PATCHES_DIR="${PRIVATE_PATCHES_DIR:-}"
NO_PRIVATE_PATCHES=0
ENABLE_FEATURES=()
DISABLE_FEATURES=()
EXTRA_ARGS=()

usage() {
    cat <<EOF
Usage: $(basename "$0") [OPTIONS] [-- EXTRA_BUILDER_ARGS...]

Unified HarmonyOS 7.0.0.130 (QXS-W20) -> Qualcomm porting toolkit.

Device Selection:
  --device <ID>            Target device ID from devices/<ID>/device.json (default: opd2513)
  --list-devices           List all registered devices, porting modes, and feature flags

Common Options:
  --out-dir <DIR>          Output directory (default: out/ for opd2513, out/<ID>/ for others)
  --brand <MODE>           Device branding: huawei | oneplus (default from device.json)
  --enable-feature <NAME>  Enable an optional per-device feature (e.g. mesa_rgb10; repeatable)
  --disable-feature <NAME> Disable an optional per-device feature (repeatable)
  --skip-fetch             Skip download/SHA-256 verification step
  --skip-unpack            Skip firmware unpack step (oh-driver mode)
  --force-unpack           Re-unpack all inputs even if cached (oh-driver mode)
  --private-patches-dir <D> Path to Hm2Qcom_private_patches (default: ../Hm2Qcom_private_patches)
  --no-private-patches     Skip private overlays even if Hm2Qcom_private_patches is present

oh-driver Mode Options (e.g. opd2513):
  --baseline-dir <DIR>     OH baseline image dir (alias: --pad3pro-dir)
  --strip-ai-model         Remove 4.6 GiB Kirin NPU ai_model from sys_prod
  --keep-preload           Keep 2.84 GiB preload 3rd-party APPs

compat-shim Mode Options (e.g. opd2404):
  -- <ARGS...>             Forward extra arguments directly to the device's builder_script
                           (e.g. -- --assets-root ... --qxs-dir ... system vendor)

  -h, --help               Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --device) DEVICE="$2"; shift 2 ;;
        --list-devices) LIST_DEVICES=1; shift ;;
        --baseline-dir|--pad3pro-dir) BASELINE_DIR="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --brand) BRAND="$2"; shift 2 ;;
        --enable-feature) ENABLE_FEATURES+=("$2"); shift 2 ;;
        --disable-feature) DISABLE_FEATURES+=("$2"); shift 2 ;;
        --strip-ai-model) STRIP_AI_MODEL=1; shift ;;
        --keep-preload) KEEP_PRELOAD=1; shift ;;
        --skip-fetch) SKIP_FETCH=1; shift ;;
        --skip-unpack) SKIP_UNPACK=1; shift ;;
        --force-unpack) FORCE_UNPACK="--force"; shift ;;
        --private-patches-dir) PRIVATE_PATCHES_DIR="$2"; shift 2 ;;
        --no-private-patches) NO_PRIVATE_PATCHES=1; shift ;;
        --) shift; EXTRA_ARGS=("$@"); break ;;
        -h|--help) usage; exit 0 ;;
        *) echo "[ERROR] Unknown argument: $1" >&2; usage; exit 1 ;;
    esac
done

if [[ "$LIST_DEVICES" -eq 1 ]]; then
    python3 "${SCRIPT_DIR}/device_profile.py" --root "$ROOT_DIR" --list
    exit 0
fi

# Load resolved device profile variables
eval "$(python3 "${SCRIPT_DIR}/device_profile.py" --root "$ROOT_DIR" --device "$DEVICE" --shell-env)"

[[ -z "$BRAND" ]] && BRAND="$DEFAULT_BRAND"
[[ -z "$BASELINE_DIR" ]] && BASELINE_DIR="${DEFAULT_BASELINE_DIR:-/mnt/c/temp/pad3pro_flash}"
if [[ -z "$OUT_DIR" ]]; then
    if [[ "$DEVICE_ID" == "opd2513" ]]; then
        OUT_DIR="${ROOT_DIR}/out"
    else
        OUT_DIR="${ROOT_DIR}/out/${DEVICE_ID}"
    fi
fi

echo "================================================================"
echo "  Hm2Qcom: QXS-W20 HarmonyOS 7.0.0.130 -> ${DEVICE_NAME} (${DEVICE_MODEL})"
echo "  Device ID: ${DEVICE_ID} | Port Mode: ${PORT_MODE} | Brand: ${BRAND}"
echo "  SoC: ${DEVICE_SOC}"
echo "  Output dir: ${OUT_DIR}"
echo "================================================================"

if [[ "$SKIP_FETCH" -eq 0 ]]; then
    python3 "${SCRIPT_DIR}/01_fetch_hmos.py" --config "$FIRMWARE_CONFIG" --root "$ROOT_DIR"
fi

case "$PORT_MODE" in
    oh-driver)
        if [[ "$SKIP_UNPACK" -eq 0 ]]; then
            WORK_SUBDIR="$WORK_SUBDIR" bash "${SCRIPT_DIR}/02_unpack_inputs.sh" "$ROOT_DIR" "$BASELINE_DIR" "$FORCE_UNPACK"
        fi

        PATCH_ARGS=(--root "$ROOT_DIR" --device "$DEVICE_ID" --config "$FIRMWARE_CONFIG" --brand "$BRAND")
        [[ "$STRIP_AI_MODEL" -eq 1 ]] && PATCH_ARGS+=(--strip-ai-model)
        [[ "$KEEP_PRELOAD" -eq 1 ]] && PATCH_ARGS+=(--keep-preload)
        if [[ "$NO_PRIVATE_PATCHES" -eq 1 ]]; then
            PATCH_ARGS+=(--no-private-patches)
        elif [[ -n "$PRIVATE_PATCHES_DIR" ]]; then
            PATCH_ARGS+=(--private-patches-dir "$PRIVATE_PATCHES_DIR")
        fi
        for feat in "${ENABLE_FEATURES[@]+"${ENABLE_FEATURES[@]}"}"; do
            PATCH_ARGS+=(--enable-feature "$feat")
        done
        for feat in "${DISABLE_FEATURES[@]+"${DISABLE_FEATURES[@]}"}"; do
            PATCH_ARGS+=(--disable-feature "$feat")
        done
        python3 "${SCRIPT_DIR}/03_patch_partitions.py" "${PATCH_ARGS[@]}"

        WORK_SUBDIR="$WORK_SUBDIR" SUPER_DEVICE_SIZE="$SUPER_DEVICE_SIZE" \
            bash "${SCRIPT_DIR}/04_repack_images.sh" "$ROOT_DIR" "$OUT_DIR"
        ;;
    compat-shim)
        if [[ -z "$BUILDER_SCRIPT" || ! -f "$BUILDER_SCRIPT" ]]; then
            echo "[ERROR] compat-shim device '${DEVICE_ID}' is missing builder_script: ${BUILDER_SCRIPT}" >&2
            exit 1
        fi
        echo "=== Dispatching compat-shim builder: ${BUILDER_SCRIPT} ==="
        python3 "$BUILDER_SCRIPT" --out-dir "$OUT_DIR" "${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}"
        echo "=== compat-shim build finished (super_device_size=${SUPER_DEVICE_SIZE}; pack super.img with scripts/mksuper_sparse.py) ==="
        ;;
    *)
        echo "[ERROR] Unsupported port_mode: ${PORT_MODE}" >&2
        exit 1
        ;;
esac
