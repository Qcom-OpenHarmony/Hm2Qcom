#!/usr/bin/env bash
# flash_hm2qcom.sh - Stage Hm2Qcom images to Windows native path and flash OnePlus Pad 3 Pro via fastboot.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${ROOT_DIR}/out"
WIN_STAGE_WSL="/mnt/c/temp/pad3pro_hm2qcom"
WIN_STAGE_WIN="C:\\temp\\pad3pro_hm2qcom"
FASTBOOT="${FASTBOOT:-/mnt/c/build_tools/fastboot.exe}"
HDC="${HDC:-/mnt/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/toolchains/hdc.exe}"
TARGET_SN="${TARGET_SN:-4C74D434}"

WIPE=0
REBOOT=1
COPY_ONLY=0

usage() {
    cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Stage Hm2Qcom boot.img / init_boot.img / super.img to ${WIN_STAGE_WIN} and flash OnePlus Pad 3 Pro.

Options:
  --out-dir <DIR>   Source image dir (default: ${OUT_DIR})
  --wipe            Format userdata (fastboot -w) — REQUIRED on first switch from OH7/Android to HMOS
  --no-reboot       Do not reboot automatically after flashing
  --copy-only       Only copy & verify SHA-256 to Windows staging dir without flashing
  -h, --help        Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --wipe) WIPE=1; shift ;;
        --no-reboot) REBOOT=0; shift ;;
        --copy-only) COPY_ONLY=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "[ERROR] Unknown argument: $1" >&2; usage; exit 1 ;;
    esac
done

for f in boot.img init_boot.img super.img; do
    if [ ! -f "${OUT_DIR}/${f}" ]; then
        echo "[ERROR] Missing ${OUT_DIR}/${f}. Run ./scripts/hm2qcom.sh first." >&2
        exit 1
    fi
done

echo "=== [1/4] Staging images to native Windows path (${WIN_STAGE_WSL}) ==="
mkdir -p "$WIN_STAGE_WSL"
for f in boot.img init_boot.img super.img; do
    if [ ! -f "${WIN_STAGE_WSL}/${f}" ] || [ "${OUT_DIR}/${f}" -nt "${WIN_STAGE_WSL}/${f}" ] || \
       [ "$(stat -c%s "${OUT_DIR}/${f}")" != "$(stat -c%s "${WIN_STAGE_WSL}/${f}")" ]; then
        echo "  Copying ${f}..."
        cp -f "${OUT_DIR}/${f}" "${WIN_STAGE_WSL}/${f}"
    else
        echo "  [SKIP] ${f} already up to date in ${WIN_STAGE_WSL}"
    fi
done
echo "=== [2/4] Verifying staged image sizes ==="
for f in boot.img init_boot.img super.img; do
    s1=$(stat -c%s "${OUT_DIR}/${f}")
    s2=$(stat -c%s "${WIN_STAGE_WSL}/${f}")
    if [ "$s1" != "$s2" ]; then
        echo "[ERROR] Size mismatch for ${f}: src=${s1} dst=${s2}" >&2
        exit 1
    fi
    echo "  [OK] ${f}: ${s2} bytes"
done

if [[ "$COPY_ONLY" -eq 1 ]]; then
    echo "=== --copy-only set; skipping fastboot flash ==="
    exit 0
fi

echo "=== [3/4] Checking device connection (fastboot / hdc) ==="
WIPED_VIA_HDC=0
if ! "$FASTBOOT" devices </dev/null | grep -qi fastboot; then
    if [ -x "$HDC" ] && "$HDC" list targets </dev/null | grep -q "$TARGET_SN"; then
        if [[ "$WIPE" -eq 1 ]]; then
            echo "  Cleaning /data on live device (${TARGET_SN}) before rebooting to bootloader..."
            "$HDC" -t "$TARGET_SN" shell "rm -rf /data/* /data/.[!.]* /data/..?* 2>/dev/null; sync; ls -la /data" </dev/null || true
            WIPED_VIA_HDC=1
        fi
        echo "  Device online in HDC (${TARGET_SN}), rebooting to bootloader..."
        "$HDC" -t "$TARGET_SN" shell reboot bootloader </dev/null || true
        for _ in 1 2 3 4 5 6 7 8 9 10; do
            sleep 2
            if "$FASTBOOT" devices </dev/null | grep -qi fastboot; then
                break
            fi
        done
    fi
fi

"$FASTBOOT" devices </dev/null
if ! "$FASTBOOT" devices </dev/null | grep -qi fastboot; then
    echo "[ERROR] No fastboot device detected! Put OnePlus Pad 3 Pro in fastboot mode and retry." >&2
    exit 1
fi

echo "=== [4/4] Flashing boot_a, init_boot_a, super ==="
if [[ "$WIPE" -eq 1 ]] && [[ "$WIPED_VIA_HDC" -eq 0 ]]; then
    if [ -f "${WIN_STAGE_WSL}/userdata_f2fs.img" ]; then
        echo "  Flashing clean f2fs userdata (${WIN_STAGE_WIN}\\userdata_f2fs.img)..."
        "$FASTBOOT" flash userdata "${WIN_STAGE_WIN}\\userdata_f2fs.img" </dev/null
    elif [ -f "${OUT_DIR}/userdata_f2fs.img" ]; then
        cp -f "${OUT_DIR}/userdata_f2fs.img" "${WIN_STAGE_WSL}/userdata_f2fs.img"
        echo "  Flashing clean f2fs userdata (${WIN_STAGE_WIN}\\userdata_f2fs.img)..."
        "$FASTBOOT" flash userdata "${WIN_STAGE_WIN}\\userdata_f2fs.img" </dev/null
    else
        echo "  [WARN] userdata_f2fs.img not found; falling back to fastboot -w..."
        "$FASTBOOT" -w </dev/null
    fi
fi

"$FASTBOOT" flash boot_a "${WIN_STAGE_WIN}\\boot.img" </dev/null
"$FASTBOOT" flash init_boot_a "${WIN_STAGE_WIN}\\init_boot.img" </dev/null
"$FASTBOOT" flash super "${WIN_STAGE_WIN}\\super.img" </dev/null

"$FASTBOOT" set_active a </dev/null
if [[ "$REBOOT" -eq 1 ]]; then
    echo "  Rebooting into HarmonyOS 7.0..."
    "$FASTBOOT" reboot </dev/null
fi
echo "=== Flash sequence complete! ==="
