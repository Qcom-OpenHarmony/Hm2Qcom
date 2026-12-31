#!/usr/bin/env python3
"""
Patch stock OnePlus Pad 3 Pro (OPD2513 / SM8850) NT36536 (PID=0x5F9A, 0x2XN251CN00) firmware:
  1. First-frame DOWN (ILM 0x1c94c & 0x1c95a, bin 0x1cb9c & 0x1cbaa):
       swi r18, [r1+0x24] (state 3 candidate) -> swi r10, [r1+0x24] (state 1 DOWN; r10==1)
  2. Active-scan timeout extension (DLM 0x114e78, bin 0x36e78):
       0x0078 (120 frames, ~1s) -> 0x04b0 (1200 frames, ~8.3s @ 144Hz / ~10s @ 120Hz)
  3. Disable coordinate smoothing (DLM 0x114e3b & 0x114e3c, bin 0x36e3b & 0x36e3c):
       0x01, 0x01 -> 0x00, 0x00 (disable moving-avg + IIR; keeps deadzone stage 0x114e3a=0x01)
Updates all NT36536 CRC-32/MPEG-2 region/header CRCs and file-level additive CheckSum.
"""
import argparse, hashlib, struct, sys

EXPECTED_LEN = 258048
EXPECTED_PID = 0x5F9A

def crc32_nvt(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for i in range(0, len(data), 4):
        chunk = data[i:i+4]
        if len(chunk) < 4:
            chunk = chunk + b'\x00' * (4 - len(chunk))
        for b in reversed(chunk):
            crc ^= (b << 24)
            for _ in range(8):
                crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if (crc & 0x80000000) else (crc << 1) & 0xFFFFFFFF
    return crc

def verify_fw(fw: bytes, label: str):
    assert len(fw) == EXPECTED_LEN, f"{label}: unexpected size {len(fw)} != {EXPECTED_LEN}"
    ilm_bin, ilm_sram, ilm_sz = struct.unpack_from("<3I", fw, 0x000)
    dlm_bin, dlm_sram, dlm_sz = struct.unpack_from("<3I", fw, 0x00c)
    assert (ilm_bin, ilm_sram, ilm_sz) == (0x250, 0x0, 0x1e013), f"{label}: ILM desc mismatch"
    assert (dlm_bin, dlm_sram, dlm_sz) == (0x22000, 0x100000, 0x1599f), f"{label}: DLM desc mismatch"
    pid = struct.unpack_from("<H", fw, 0x36a30 + 0x22)[0]
    assert pid == EXPECTED_PID, f"{label}: PID mismatch 0x{pid:04x} != 0x{EXPECTED_PID:04x}"
    fw_ver, fw_ver_bar = fw[0x3d000], fw[0x3d001]
    assert (fw_ver + fw_ver_bar) == 0xFF, f"{label}: FW_VER+BAR != 0xFF ({fw_ver:#x}+{fw_ver_bar:#x})"
    assert fw[0x3dffd:0x3e000] == b"NVT", f"{label}: missing NVT end marker at 0x3dffd"

    ilm_crc = crc32_nvt(fw[ilm_bin : ilm_bin + ilm_sz + 1])
    dlm_crc = crc32_nvt(fw[dlm_bin : dlm_bin + dlm_sz + 1])
    for off in (0x018, 0x118, 0x22c):
        st = struct.unpack_from("<I", fw, off)[0]
        assert st == ilm_crc, f"{label}: ILM CRC mismatch @ 0x{off:x}: stored=0x{st:08x} calc=0x{ilm_crc:08x}"
    for off in (0x01c, 0x11c, 0x23c):
        st = struct.unpack_from("<I", fw, off)[0]
        assert st == dlm_crc, f"{label}: DLM CRC mismatch @ 0x{off:x}: stored=0x{st:08x} calc=0x{dlm_crc:08x}"
    for start, end, coff in [(0x000, 0x0fc, 0x0fc), (0x100, 0x1fc, 0x1fc), (0x200, 0x21c, 0x21c), (0x220, 0x24c, 0x24c)]:
        st = struct.unpack_from("<I", fw, coff)[0]
        ca = crc32_nvt(fw[start:end])
        assert st == ca, f"{label}: hdr CRC mismatch @ 0x{coff:x}: stored=0x{st:08x} calc=0x{ca:08x}"
    st_cs = struct.unpack_from("<I", fw, len(fw) - 4)[0]
    ca_cs = (-(sum(fw[:-4]) + (len(fw) - 5))) & 0xFFFFFFFF
    assert st_cs == ca_cs, f"{label}: CheckSum mismatch: stored=0x{st_cs:08x} calc=0x{ca_cs:08x}"
    print(f"[{label}] OK: PID=0x{pid:04x} fw_ver=0x{fw_ver:02x} ILM_CRC=0x{ilm_crc:08x} DLM_CRC=0x{dlm_crc:08x} CheckSum=0x{ca_cs:08x} sha256={hashlib.sha256(fw).hexdigest()[:16]}")
    return ilm_crc, dlm_crc, ca_cs

def patch_fw(in_path: str, out_path: str, active_scan_frames: int = 1200, disable_smooth: bool = True, first_frame_down: bool = True):
    fw = bytearray(open(in_path, "rb").read())
    verify_fw(bytes(fw), "STOCK")

    if first_frame_down:
        for ilmpc in (0x1c94c, 0x1c95a):
            boff = 0x250 + ilmpc
            old = bytes(fw[boff:boff+4])
            assert old == bytes.fromhex("15208009"), f"Unexpected insn @ ILM 0x{ilmpc:x}: {old.hex()}"
            fw[boff:boff+4] = bytes.fromhex("14a08009")  # swi r10, [r1 + 0x24] (r10 == 1)
        print("  Applied first-frame DOWN patch at ILM 0x1c94c & 0x1c95a (15208009 -> 14a08009)")

    if active_scan_frames is not None:
        boff = 0x22000 + 0x14e78  # DLM 0x114e78
        old = struct.unpack_from("<H", fw, boff)[0]
        assert old == 120, f"Unexpected active-scan timeout @ 0x114e78: {old}"
        assert 120 <= active_scan_frames <= 3000, "Refusing unsafe active_scan_frames (never use 0x7FFF!)"
        struct.pack_into("<H", fw, boff, active_scan_frames)
        print(f"  Applied active-scan timeout patch at DLM 0x114e78 ({old} -> {active_scan_frames} frames)")

    if disable_smooth:
        boff = 0x22000 + 0x14e3b  # DLM 0x114e3b..0x114e3c
        assert fw[boff-1] == 1 and fw[boff] == 1 and fw[boff+1] == 1, f"Unexpected smooth flags @ 0x114e3a: {fw[boff-1:boff+2].hex()}"
        fw[boff] = 0x00      # disable moving average
        fw[boff+1] = 0x00    # disable IIR
        print("  Applied coordinate smoothing disable at DLM 0x114e3b=0x00, 0x114e3c=0x00 (kept deadzone 0x114e3a=0x01)")

    # Recompute ILM & DLM CRCs
    ilm_crc = crc32_nvt(bytes(fw[0x250 : 0x250 + 0x1e013 + 1]))
    dlm_crc = crc32_nvt(bytes(fw[0x22000 : 0x22000 + 0x1599f + 1]))
    for off in (0x018, 0x118, 0x22c):
        struct.pack_into("<I", fw, off, ilm_crc)
    for off in (0x01c, 0x11c, 0x23c):
        struct.pack_into("<I", fw, off, dlm_crc)

    # Recompute 4 header CRCs
    for start, end, coff in [(0x000, 0x0fc, 0x0fc), (0x100, 0x1fc, 0x1fc), (0x200, 0x21c, 0x21c), (0x220, 0x24c, 0x24c)]:
        struct.pack_into("<I", fw, coff, crc32_nvt(bytes(fw[start:end])))

    # Recompute file-level additive CheckSum at 0x3effc
    cs = (-(sum(fw[:-4]) + (len(fw) - 5))) & 0xFFFFFFFF
    struct.pack_into("<I", fw, len(fw) - 4, cs)

    verify_fw(bytes(fw), "PATCHED")
    open(out_path, "wb").write(fw)
    print(f"Wrote patched firmware to {out_path} ({len(fw)} bytes)")

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("output")
    ap.add_argument("--active-scan", type=int, default=1200)
    ap.add_argument("--keep-smooth", action="store_true")
    args = ap.parse_args()
    patch_fw(args.input, args.output, active_scan_frames=args.active_scan, disable_smooth=not args.keep_smooth)
