#!/usr/bin/env python3
"""
mksuper_sparse.py - Fast single-pass Android LP v10.2 Sparse super.img builder.
Streams partition images directly as Android Sparse RAW chunks (max 64 MiB per chunk)
with DONT_CARE chunks for alignment gaps — zero intermediate raw image, zero img2simg scan.
"""
import argparse
import hashlib
import os
import struct
import sys

LP_METADATA_GEOMETRY_MAGIC = 0x616C4467
LP_METADATA_GEOMETRY_SIZE = 4096
LP_PARTITION_RESERVED_BYTES = 4096
LP_METADATA_HEADER_MAGIC = 0x414C5030
LP_METADATA_MAJOR_VERSION = 10
LP_METADATA_MINOR_VERSION = 2
LP_SECTOR_SIZE = 512
LP_PARTITION_ATTR_READONLY = 1 << 0
LP_TARGET_TYPE_LINEAR = 0

SPARSE_MAGIC = 0xED26FF3A
SPARSE_BLK_SZ = 4096
CHUNK_TYPE_RAW = 0xCAC1
CHUNK_TYPE_DONT_CARE = 0xCAC3
# 64 MiB max raw chunk (16384 blocks) so fastboot splits cleanly at any max-download-size
MAX_RAW_BLOCKS = 16384


def align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def build_geometry(metadata_max_size: int, metadata_slot_count: int, logical_block_size: int) -> bytes:
    raw = struct.pack("<II32sIII", LP_METADATA_GEOMETRY_MAGIC, 52, b"\x00" * 32,
                      metadata_max_size, metadata_slot_count, logical_block_size)
    ck = hashlib.sha256(raw).digest()
    return struct.pack("<II32sIII", LP_METADATA_GEOMETRY_MAGIC, 52, ck,
                       metadata_max_size, metadata_slot_count, logical_block_size).ljust(LP_METADATA_GEOMETRY_SIZE, b"\x00")


def pack_desc(offset: int, num: int, esz: int) -> bytes:
    return struct.pack("<III", offset, num, esz)


def build_metadata_slot(super_size: int, alignment: int, group_name: str,
                        group_max_size: int, partitions: list, first_logical_sector: int) -> bytes:
    part_entries = bytearray()
    extent_entries = bytearray()
    cur_sector = first_logical_sector
    align_sectors = alignment // LP_SECTOR_SIZE

    for idx, (pname, img_path, img_size) in enumerate(partitions):
        sectors = align_up(img_size, LP_SECTOR_SIZE) // LP_SECTOR_SIZE
        cur_sector = align_up(cur_sector, align_sectors)
        part_entries += struct.pack("<36sIIII", pname.encode("ascii").ljust(36, b"\x00"),
                                    LP_PARTITION_ATTR_READONLY, idx, 1, 1)
        extent_entries += struct.pack("<QIQI", sectors, LP_TARGET_TYPE_LINEAR, cur_sector, 0)
        partitions[idx] = (pname, img_path, img_size, cur_sector)
        cur_sector += sectors

    group_entries = (
        struct.pack("<36sIQ", b"default".ljust(36, b"\x00"), 0, 0)
        + struct.pack("<36sIQ", group_name.encode("ascii").ljust(36, b"\x00"), 0, group_max_size)
    )
    bdev_entries = struct.pack("<QIIQ36sI", first_logical_sector, alignment, 0,
                               super_size, b"super".ljust(36, b"\x00"), 0)

    off_p = 0
    off_e = len(part_entries)
    off_g = off_e + len(extent_entries)
    off_b = off_g + len(group_entries)
    tables = bytes(part_entries + extent_entries + group_entries + bdev_entries)
    tsha = hashlib.sha256(tables).digest()
    descs = (
        pack_desc(off_p, len(partitions), 52)
        + pack_desc(off_e, len(partitions), 24)
        + pack_desc(off_g, 2, 48)
        + pack_desc(off_b, 1, 64)
    )
    ext = b"\x00" * 128
    raw_hdr = struct.pack("<IHHI32sI32s48s128s", LP_METADATA_HEADER_MAGIC,
                          LP_METADATA_MAJOR_VERSION, LP_METADATA_MINOR_VERSION,
                          256, b"\x00" * 32, len(tables), tsha, descs, ext)
    hsha = hashlib.sha256(raw_hdr).digest()
    hdr = struct.pack("<IHHI32sI32s48s128s", LP_METADATA_HEADER_MAGIC,
                      LP_METADATA_MAJOR_VERSION, LP_METADATA_MINOR_VERSION,
                      256, hsha, len(tables), tsha, descs, ext)
    return hdr + tables


def main() -> int:
    ap = argparse.ArgumentParser(description="Single-pass Android LP Sparse super.img builder")
    ap.add_argument("--device-size", type=int, default=16626221056)
    ap.add_argument("--metadata-size", type=int, default=65536)
    ap.add_argument("--metadata-slots", type=int, default=2)
    ap.add_argument("--alignment", type=int, default=1048576)
    ap.add_argument("--group", default="ohos_dynamic_partitions")
    ap.add_argument("--slot-suffix", default="_a")
    ap.add_argument("--partition", action="append", required=True)
    ap.add_argument("--output", required=True)
    args = ap.parse_args()

    partitions = []
    total_img_bytes = 0
    for spec in args.partition:
        name, path = spec.split("=", 1)
        sz = os.path.getsize(path)
        partitions.append((f"{name}{args.slot_suffix}", path, sz))
        total_img_bytes += align_up(sz, args.alignment)

    meta_end = (LP_PARTITION_RESERVED_BYTES + 2 * LP_METADATA_GEOMETRY_SIZE
                + 2 * args.metadata_slots * args.metadata_size)
    first_logical_byte = align_up(meta_end, args.alignment)
    first_logical_sector = first_logical_byte // LP_SECTOR_SIZE
    usable_end_byte = args.device_size - align_up(meta_end, args.alignment)
    if first_logical_byte + total_img_bytes > usable_end_byte:
        raise ValueError("Logical images exceed usable physical super partition size!")

    geom = build_geometry(args.metadata_size, args.metadata_slots, 4096)
    slot = build_metadata_slot(args.device_size, args.alignment, args.group,
                               usable_end_byte - first_logical_byte, partitions, first_logical_sector)
    if len(slot) > args.metadata_size:
        raise ValueError("LP metadata exceeds metadata_size")
    slot_padded = slot.ljust(args.metadata_size, b"\x00")

    head_blob = bytearray(LP_PARTITION_RESERVED_BYTES)
    head_blob += geom + geom
    for _ in range(args.metadata_slots * 2):
        head_blob += slot_padded
    assert len(head_blob) % SPARSE_BLK_SZ == 0

    last_end = first_logical_byte
    for _, _, sz, start_sec in partitions:
        end_b = start_sec * LP_SECTOR_SIZE + align_up(sz, SPARSE_BLK_SZ)
        if end_b > last_end:
            last_end = end_b
    total_blks = align_up(last_end, SPARSE_BLK_SZ) // SPARSE_BLK_SZ

    print(f"Streaming sparse {args.output}: physical_super={args.device_size} B, "
          f"logical_used={total_blks * SPARSE_BLK_SZ / 1024 / 1024:.1f} MiB")

    total_chunks = 0
    cur_blk = 0

    def emit_raw_bytes(out, data: bytes):
        nonlocal total_chunks, cur_blk
        rem_pad = (-len(data)) % SPARSE_BLK_SZ
        if rem_pad:
            data = data + b"\x00" * rem_pad
        blks = len(data) // SPARSE_BLK_SZ
        out.write(struct.pack("<HHII", CHUNK_TYPE_RAW, 0, blks, 12 + len(data)))
        out.write(data)
        total_chunks += 1
        cur_blk += blks

    def emit_dont_care(out, blks: int):
        nonlocal total_chunks, cur_blk
        if blks <= 0:
            return
        out.write(struct.pack("<HHII", CHUNK_TYPE_DONT_CARE, 0, blks, 12))
        total_chunks += 1
        cur_blk += blks

    with open(args.output, "wb") as out:
        # Placeholder 28-byte sparse header
        out.write(b"\x00" * 28)

        # 1. Head LP geometry + metadata slots
        emit_raw_bytes(out, bytes(head_blob))

        # 2. Stream each partition directly in 64 MiB RAW chunks
        for pname, img_path, img_size, start_sec in partitions:
            start_byte = start_sec * LP_SECTOR_SIZE
            assert start_byte % SPARSE_BLK_SZ == 0
            target_blk = start_byte // SPARSE_BLK_SZ
            emit_dont_care(out, target_blk - cur_blk)

            padded_sz = align_up(img_size, SPARSE_BLK_SZ)
            part_blks = padded_sz // SPARSE_BLK_SZ
            print(f"  + {pname:<20s} offset=0x{start_byte:x} size={img_size/1024/1024:.1f} MiB", flush=True)

            with open(img_path, "rb") as src:
                rem_blks = part_blks
                while rem_blks > 0:
                    take_blks = min(rem_blks, MAX_RAW_BLOCKS)
                    want_bytes = take_blks * SPARSE_BLK_SZ
                    out.write(struct.pack("<HHII", CHUNK_TYPE_RAW, 0, take_blks, 12 + want_bytes))
                    written = 0
                    while written < want_bytes:
                        buf = src.read(min(8 * 1024 * 1024, want_bytes - written))
                        if not buf:
                            out.write(b"\x00" * (want_bytes - written))
                            written = want_bytes
                            break
                        out.write(buf)
                        written += len(buf)
                    total_chunks += 1
                    cur_blk += take_blks
                    rem_blks -= take_blks

        assert cur_blk == total_blks, f"Block count mismatch: {cur_blk} != {total_blks}"
        # Write final Android Sparse header
        out.seek(0)
        out.write(struct.pack("<IHHHHIIII",
                              SPARSE_MAGIC, 1, 0, 28, 12,
                              SPARSE_BLK_SZ, total_blks, total_chunks, 0))

    print(f"Done ({os.path.getsize(args.output)/1024/1024:.1f} MiB, {total_chunks} sparse chunks).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
