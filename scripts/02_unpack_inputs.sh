#!/usr/bin/env bash
# 02_unpack_inputs.sh - Unpack QXS-W20 HMOS firmware images and Pad 3 Pro OH7 baseline artifacts.
set -euo pipefail

ROOT_DIR="${1:?Usage: $0 <Hm2Qcom_root> <pad3pro_flash_dir> [--force]}"
PAD3PRO_DIR="${2:?Usage: $0 <Hm2Qcom_root> <pad3pro_flash_dir> [--force]}"
FORCE="${3:-}"

WORKSPACE_ROOT="$(dirname "$ROOT_DIR")"
HAUCET="${HAUCET:-${WORKSPACE_ROOT}/haucet}"
DL_DIR="${ROOT_DIR}/downloads/QXS-W20_207.0.0.130"
WORK_DIR="${ROOT_DIR}/work"
BASE_IMGS="${WORK_DIR}/qxs_base/images"
QXS_FS="${WORK_DIR}/qxs_fs"
P3P_DIR="${WORK_DIR}/${WORK_SUBDIR:-pad3pro_baseline}"

if [ ! -x "$HAUCET" ]; then
    echo "[ERROR] haucet binary not found at $HAUCET" >&2
    exit 1
fi

mkdir -p "$WORK_DIR" "$QXS_FS" "$P3P_DIR"

echo "=== [1/4] Checking QXS-W20 base update.bin component extraction ==="
if [ "$FORCE" = "--force" ] || [ ! -f "${BASE_IMGS}/system.img" ] || [ ! -f "${BASE_IMGS}/sys_prod.img" ]; then
    "$HAUCET" unpack -o "${WORK_DIR}/qxs_base" -p system "${DL_DIR}/update_full_base.zip" --force
else
    echo "  [SKIP] QXS base raw images already extracted in ${BASE_IMGS}"
fi

echo "=== [2/4] Checking QXS-W20 EROFS/ext4 filesystem unpack ==="
for part in system vendor cust; do
    if [ "$FORCE" = "--force" ] || [ ! -f "${QXS_FS}/${part}/haucet-erofs.json" ]; then
        echo "  Unpacking ${part}.img (EROFS)..."
        "$HAUCET" erofs unpack -o "${QXS_FS}/${part}" "${BASE_IMGS}/${part}.img" --force
    else
        echo "  [SKIP] ${part} already unpacked"
    fi
done

if [ "$FORCE" = "--force" ] || [ ! -f "${QXS_FS}/sys_prod/config/sys_prod_file_contexts" ]; then
    echo "  Unpacking sys_prod.img (ext4)..."
    "$HAUCET" ext4 unpack -o "${QXS_FS}/sys_prod" "${BASE_IMGS}/sys_prod.img" --force
else
    echo "  [SKIP] sys_prod already unpacked"
fi

if [ "$FORCE" = "--force" ] || [ ! -f "${WORK_DIR}/cust_unpacked/images/version.img" ]; then
    echo "  Unpacking cust package (version.img)..."
    "$HAUCET" unpack -o "${WORK_DIR}/cust_unpacked" "${DL_DIR}/update_full_cust_QXS-W20_all_cn.zip" --force
else
    echo "  [SKIP] cust version.img already unpacked"
fi

if [ "$FORCE" = "--force" ] || [ ! -f "${WORK_DIR}/qxs_preload/partitions/preload/haucet-erofs.json" ]; then
    echo "  Unpacking preload package..."
    "$HAUCET" unpack -o "${WORK_DIR}/qxs_preload" -p preload "${DL_DIR}/update_full_preload_QXS-W20_all_cn_R6.zip" --force
else
    echo "  [SKIP] preload already unpacked"
fi

echo "=== [3/4] Extracting OnePlus Pad 3 Pro OH7 baseline (vendor, chip_prod, vendor_dlkm, ramdisk, HUKS engine) ==="
if [ "$FORCE" = "--force" ] || [ ! -f "${P3P_DIR}/vendor.img" ] || [ ! -f "${P3P_DIR}/ramdisk.lz4" ] || [ ! -f "${P3P_DIR}/libhuks_engine_core_standard.z.so" ]; then
    for req in boot.img init_boot.img super.img; do
        if [ ! -f "${PAD3PRO_DIR}/${req}" ]; then
            echo "[ERROR] Missing Pad 3 Pro baseline image: ${PAD3PRO_DIR}/${req}" >&2
            exit 1
        fi
    done

    python3 - "${PAD3PRO_DIR}" "${P3P_DIR}" << 'PY'
import os, shutil, struct, subprocess, sys

pad_dir, out_dir = sys.argv[1], sys.argv[2]
raw_super = os.path.join(out_dir, "super.raw.tmp")
subprocess.check_call(["simg2img", os.path.join(pad_dir, "super.img"), raw_super])

with open(raw_super, "rb") as f:
    f.seek(4096)
    magic, sz, ck, meta_max, slots, blk = struct.unpack("<II32sIII", f.read(52))
    assert magic == 0x616C4467, f"Bad LP geometry magic: {hex(magic)}"
    hdr_off = 4096 + 8192
    f.seek(hdr_off)
    h = f.read(256)
    hmagic, maj, minv, hsz, _, tsz, _, po, pn, pe, eo, en, ee = struct.unpack("<IHHI32sI32sIIIIII", h[:104])
    assert hmagic == 0x414C5030, f"Bad LP header magic: {hex(hmagic)}"
    f.seek(hdr_off + hsz)
    tables = f.read(tsz)

    for i in range(pn):
        off = po + i * pe
        name, attr, fe, ne, grp = struct.unpack("<36sIIII", tables[off:off+52])
        pname = name.split(b"\x00", 1)[0].decode()
        if ne == 0:
            continue
        eoff = eo + fe * ee
        nsecs, ttype, tdata, tsrc = struct.unpack("<QIQI", tables[eoff:eoff+24])
        base = pname[:-2] if pname.endswith("_a") else pname
        if base in ("vendor", "chip_prod", "vendor_dlkm", "system"):
            outp = os.path.join(out_dir, f"{base}.img" if base != "system" else "system_oh7.tmp.img")
            print(f"  Extracting Pad3Pro {pname} -> {os.path.basename(outp)} ({nsecs*512/1024/1024:.1f} MiB)")
            f.seek(tdata * 512)
            rem = nsecs * 512
            with open(outp, "wb") as out:
                while rem > 0:
                    chunk = f.read(min(rem, 4 * 1024 * 1024))
                    if not chunk:
                        break
                    out.write(chunk)
                    rem -= len(chunk)

os.remove(raw_super)

# Extract pure-SW RKC HUKS core engine from Pad3Pro OH7 system.img
sys_oh7 = os.path.join(out_dir, "system_oh7.tmp.img")
huks_out = os.path.join(out_dir, "libhuks_engine_core_standard.z.so")
if os.path.isfile(sys_oh7):
    subprocess.check_call([
        "debugfs", "-R", f"dump system/lib64/libhuks_engine_core_standard.z.so {huks_out}", sys_oh7
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.remove(sys_oh7)
    assert os.path.isfile(huks_out) and os.path.getsize(huks_out) > 100000, "Failed to extract libhuks_engine_core_standard.z.so"
    print(f"  Extracted {os.path.basename(huks_out)} ({os.path.getsize(huks_out)} B)")

# Extract ramdisk.lz4 from init_boot.img (ANDROID! v4)
with open(os.path.join(pad_dir, "init_boot.img"), "rb") as f:
    hdr = f.read(4096)
    magic, ksz, rsz, osver, hdrsz = struct.unpack("<8sIIII", hdr[:24])
    assert magic == b"ANDROID!", f"Unexpected init_boot magic: {magic}"
    f.seek(4096)
    rd = f.read(rsz)
with open(os.path.join(out_dir, "ramdisk.lz4"), "wb") as out:
    out.write(rd)
print(f"  Extracted ramdisk.lz4 ({len(rd)} B)")

shutil.copy2(os.path.join(pad_dir, "boot.img"), os.path.join(out_dir, "boot.img"))
PY
else
    echo "  [SKIP] Pad 3 Pro OH7 baseline already extracted in ${P3P_DIR}"
fi

echo "=== [4/4] All input artifacts ready ==="
ls -lh "${P3P_DIR}/vendor.img" "${P3P_DIR}/chip_prod.img" "${P3P_DIR}/vendor_dlkm.img" "${P3P_DIR}/ramdisk.lz4" "${P3P_DIR}/libhuks_engine_core_standard.z.so"
