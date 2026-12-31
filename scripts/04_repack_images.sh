#!/usr/bin/env bash
# 04_repack_images.sh - Repack staged HMOS 7.0.0.130 + Pad 3 Pro partitions into flashable
# boot.img, init_boot.img, and super.img (Android LP v10.2 sparse).
set -euo pipefail

ROOT_DIR="$(cd "${1:?Usage: $0 <Hm2Qcom_root> <out_dir>}" && pwd)"
mkdir -p "${2:?Usage: $0 <Hm2Qcom_root> <out_dir>}"
OUT_DIR="$(cd "$2" && pwd)"

WORKSPACE_ROOT="$(dirname "$ROOT_DIR")"
HAUCET="${HAUCET:-${WORKSPACE_ROOT}/haucet}"
MKSUPER="${ROOT_DIR}/scripts/mksuper_sparse.py"
STAGING="${ROOT_DIR}/staging"
WORK="${ROOT_DIR}/work"
WORK_SUBDIR="${WORK_SUBDIR:-pad3pro_baseline}"
SUPER_DEVICE_SIZE="${SUPER_DEVICE_SIZE:-16626221056}"
VERIFY_SHA="${VERIFY_SHA:-0}"

mkdir -p "$OUT_DIR" "${STAGING}/imgs"

echo "=== [1/6] Repacking system.img (EROFS LZ4HC via haucet) ==="
if [ "${REUSE_SYSTEM:-0}" = "1" ] && [ -f "${STAGING}/imgs/system.img" ]; then
    echo "  [REUSE] Keeping existing ${STAGING}/imgs/system.img"
else
    rm -f "${STAGING}/imgs/system.img"
    "$HAUCET" erofs repack --allow-grow -o "${STAGING}/imgs/system.img" "${STAGING}/system"
fi

echo "=== [2/6] Repacking sys_prod.img (EROFS LZ4, full content preserved) ==="
if [ "${REUSE_SYS_PROD:-0}" = "1" ] && [ -f "${STAGING}/imgs/sys_prod.img" ]; then
    echo "  [REUSE] Keeping existing ${STAGING}/imgs/sys_prod.img"
else
    rm -f "${STAGING}/imgs/sys_prod.img"
    mkfs.erofs --quiet -zlz4 -b 4096 --all-root -T 1717632000 \
        --mount-point=/sys_prod \
        --file-contexts="${STAGING}/sys_prod/config/sys_prod_erofs_file_contexts" \
        "${STAGING}/imgs/sys_prod.img" "${STAGING}/sys_prod/sys_prod"
fi

echo "=== [3/6] Repacking preload.img (compact EROFS LZ4 without 3GiB HVB padding) ==="
rm -f "${STAGING}/imgs/preload.img"
mkfs.erofs --quiet -zlz4 -b 4096 --all-root -T 1717632000 \
    --mount-point=/preload \
    "${STAGING}/imgs/preload.img" "${STAGING}/preload/preload"

echo "=== [4/6] Packing init_boot.img (ANDROID! v4 + LZ4-legacy Pad3Pro super_lp_init ramdisk) ==="
(
    cd "${STAGING}/ramdisk_tree"
    find . | LC_ALL=C sort | cpio -o -H newc --owner=0:0 --quiet | lz4 -l -12 -c > "${STAGING}/imgs/ramdisk.lz4"
)
python3 - "${STAGING}/imgs/ramdisk.lz4" "${OUT_DIR}/init_boot.img" << 'PY'
import struct, sys

rd_path, out_path = sys.argv[1], sys.argv[2]
rd = open(rd_path, "rb").read()
# ANDROID! boot image header v4 (4096-byte page aligned, header_size=1584)
hdr = bytearray(4096)
struct.pack_into("<8sIIII", hdr, 0, b"ANDROID!", 0, len(rd), 0, 1584)
struct.pack_into("<I", hdr, 40, 4)  # header_version = 4
pad = (-len(rd)) % 4096
with open(out_path, "wb") as f:
    f.write(hdr)
    f.write(rd)
    if pad:
        f.write(b"\x00" * pad)
print(f"  Wrote {out_path} ({len(hdr)+len(rd)+pad} bytes, ramdisk={len(rd)} bytes)")
PY

echo "=== [5/6] Copying boot.img (ensuring arm64.nopauth) and assembling super.img (Android LP v10.2) ==="
BOOT_SRC="${WORK}/${WORK_SUBDIR}/boot.img"
if [ ! -f "$BOOT_SRC" ] && [ -f "/mnt/c/temp/pad3pro_flash/boot.img" ]; then
    cp -f "/mnt/c/temp/pad3pro_flash/boot.img" "$BOOT_SRC"
fi
cp -f "$BOOT_SRC" "${OUT_DIR}/boot.img"
python3 - "${OUT_DIR}/boot.img" << 'PY'
import struct, sys
p = sys.argv[1]
b = bytearray(open(p, "rb").read())
if len(b) >= 4096 and b[:8] == b"ANDROID!" and struct.unpack_from("<I", b, 40)[0] in (3, 4):
    cmd = b[44:44+1536].split(b"\x00", 1)[0].decode("ascii", "replace")
    if "arm64.nopauth" not in cmd.split():
        new_cmd = (cmd + " arm64.nopauth").strip().encode("ascii")
        assert len(new_cmd) < 1536, "boot cmdline overflow"
        b[44:44+1536] = new_cmd + b"\x00" * (1536 - len(new_cmd))
        open(p, "wb").write(b)
        print("  [boot] Appended arm64.nopauth to boot.img cmdline (fixes VA_BITS=39 Cangjie PAC crash)")
PY

SYS_IMG="${STAGING}/imgs/system.img"
VND_IMG="${STAGING}/vendor/vendor_hm.img"
SP_IMG="${STAGING}/imgs/sys_prod.img"
CP_IMG="${STAGING}/chip_prod/chip_prod_hm.img"
if [ ! -f "$CP_IMG" ]; then
    CP_IMG="${WORK}/${WORK_SUBDIR}/chip_prod.img"
fi
CUST_IMG="${WORK}/qxs_base/images/cust.img"
VER_IMG="${WORK}/cust_unpacked/images/version.img"
PRE_IMG="${STAGING}/imgs/preload.img"
PATCH_IMG="${WORK}/qxs_base/images/patch.img"
ANCO_IMG="${WORK}/qxs_base/images/anco_hmos.img"
DLKM_IMG="${WORK}/${WORK_SUBDIR}/vendor_dlkm.img"

echo "--- Super partition image size budget ---"
python3 - "$SUPER_DEVICE_SIZE" \
    "system=$SYS_IMG" "vendor=$VND_IMG" "sys_prod=$SP_IMG" "chip_prod=$CP_IMG" \
    "cust=$CUST_IMG" "version=$VER_IMG" "preload=$PRE_IMG" "patch_hw=$PATCH_IMG" \
    "anco_hmos=$ANCO_IMG" "vendor_dlkm=$DLKM_IMG" << 'PY'
import os, sys
limit = int(sys.argv[1])
total = 0
for spec in sys.argv[2:]:
    name, p = spec.split("=", 1)
    sz = os.path.getsize(p)
    aligned = (sz + 1048575) & ~1048575
    total += aligned
    print(f"  {name:<14s}: {sz/1024/1024:8.2f} MiB ({sz} B)")
print(f"  {'TOTAL':<14s}: {total/1024/1024:8.2f} MiB / {limit/1024/1024:.2f} MiB (free: {(limit-total)/1024/1024:.2f} MiB)")
if total >= limit - 2 * 1048576:
    print("[ERROR] Total partitions exceed physical super size!", file=sys.stderr)
    sys.exit(1)
PY

python3 "$MKSUPER" \
    --device-size "$SUPER_DEVICE_SIZE" \
    --metadata-size 65536 \
    --metadata-slots 2 \
    --group ohos_dynamic_partitions \
    --slot-suffix _a \
    --partition "system=${SYS_IMG}" \
    --partition "vendor=${VND_IMG}" \
    --partition "sys_prod=${SP_IMG}" \
    --partition "chip_prod=${CP_IMG}" \
    --partition "cust=${CUST_IMG}" \
    --partition "version=${VER_IMG}" \
    --partition "preload=${PRE_IMG}" \
    --partition "patch_hw=${PATCH_IMG}" \
    --partition "anco_hmos=${ANCO_IMG}" \
    --partition "vendor_dlkm=${DLKM_IMG}" \
    --output "${OUT_DIR}/super.img"

echo "=== [6/6] Running fast offline sanity checks ==="
fsck.erofs "${SYS_IMG}" >/dev/null
fsck.erofs "${SP_IMG}" >/dev/null
fsck.erofs "${PRE_IMG}" >/dev/null
echo "  [OK] fsck.erofs passed for system.img, sys_prod.img, preload.img"

if [ "$VERIFY_SHA" = "1" ]; then
    (cd "$OUT_DIR" && sha256sum boot.img init_boot.img super.img > SHA256SUMS)
    cat "${OUT_DIR}/SHA256SUMS"
fi
ls -lh "${OUT_DIR}/boot.img" "${OUT_DIR}/init_boot.img" "${OUT_DIR}/super.img"
echo "=== Build complete! Flashable images are in ${OUT_DIR} ==="
