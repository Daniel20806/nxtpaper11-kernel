#!/usr/bin/env python3
"""Pure-Python Android Boot Image Header v2 packer for TCL NXTPAPER 11 (eternals_11).

Packs Image.gz + stock ramdisk + eternals_11.dtb using the verified 1660-byte
Header v2 template (ci/boot_hdr_v2.bin), computes the Android v2 SHA-1 ID,
validates all Header v2 fields, and enforces the boot partition size limit.
"""

import argparse
import hashlib
import pathlib
import struct
import sys

BOOT_MAGIC = b"ANDROID!"
EXPECTED_HEADER_VERSION = 2
EXPECTED_HEADER_SIZE = 1660
EXPECTED_PAGE_SIZE = 2048
EXPECTED_KERNEL_ADDR = 0x40080000
EXPECTED_RAMDISK_ADDR = 0x55000000
EXPECTED_SECOND_ADDR = 0x00000000
EXPECTED_TAGS_ADDR = 0x54000000
EXPECTED_DTB_ADDR = 0x54000000
FDT_MAGIC = b"\xd0\x0d\xfe\xed"
GZIP_MAGIC = b"\x1f\x8b"
# Default TCL NXTPAPER 11 boot partition size limit (32 MiB)
DEFAULT_MAX_BOOT_SIZE = 32 * 1024 * 1024


def page_align(size: int, page_size: int) -> int:
    return ((size + page_size - 1) // page_size) * page_size


def pad_to_page(blob: bytes, page_size: int) -> bytes:
    aligned = page_align(len(blob), page_size)
    if aligned == len(blob):
        return blob
    return blob + b"\x00" * (aligned - len(blob))


def pack_boot_v2(
    hdr_path: pathlib.Path,
    kernel_path: pathlib.Path,
    ramdisk_path: pathlib.Path,
    dtb_path: pathlib.Path,
    output_path: pathlib.Path,
    max_size: int,
) -> dict:
    hdr_raw = bytearray(hdr_path.read_bytes())
    if len(hdr_raw) != EXPECTED_HEADER_SIZE:
        raise ValueError(
            f"Header template must be {EXPECTED_HEADER_SIZE} bytes, got {len(hdr_raw)}"
        )

    magic = bytes(hdr_raw[:8])
    (
        _orig_ksz,
        kernel_addr,
        _orig_rsz,
        ramdisk_addr,
        second_size,
        second_addr,
        tags_addr,
        page_size,
        header_version,
        os_version,
    ) = struct.unpack("<10I", hdr_raw[8:48])
    rec_dtbo_size, rec_dtbo_offset, header_size = struct.unpack("<IQI", hdr_raw[1632:1648])
    _orig_dsz, dtb_addr = struct.unpack("<IQ", hdr_raw[1648:1660])

    # Validate Header v2 contract strictly against stock LK expectations
    checks = [
        (magic == BOOT_MAGIC, f"magic={magic!r} != {BOOT_MAGIC!r}"),
        (header_version == EXPECTED_HEADER_VERSION, f"header_version={header_version} != 2"),
        (header_size == EXPECTED_HEADER_SIZE, f"header_size={header_size} != 1660"),
        (page_size == EXPECTED_PAGE_SIZE, f"page_size={page_size} != 2048"),
        (kernel_addr == EXPECTED_KERNEL_ADDR, f"kernel_addr={hex(kernel_addr)} != 0x40080000"),
        (ramdisk_addr == EXPECTED_RAMDISK_ADDR, f"ramdisk_addr={hex(ramdisk_addr)} != 0x55000000"),
        (second_size == 0 and second_addr == EXPECTED_SECOND_ADDR, f"second={second_size}@{hex(second_addr)}"),
        (tags_addr == EXPECTED_TAGS_ADDR, f"tags_addr={hex(tags_addr)} != 0x54000000"),
        (rec_dtbo_size == 0 and rec_dtbo_offset == 0, f"recovery_dtbo={rec_dtbo_size}@{rec_dtbo_offset}"),
        (dtb_addr == EXPECTED_DTB_ADDR, f"dtb_addr={hex(dtb_addr)} != 0x54000000"),
    ]
    for ok, msg in checks:
        if not ok:
            raise ValueError(f"Header template validation failed: {msg}")

    kernel = kernel_path.read_bytes()
    ramdisk = ramdisk_path.read_bytes()
    dtb = dtb_path.read_bytes()

    if not kernel.startswith(GZIP_MAGIC):
        raise ValueError(f"Kernel {kernel_path} is not gzip-compressed (Image.gz required)")
    if not ramdisk.startswith(GZIP_MAGIC):
        raise ValueError(f"Ramdisk {ramdisk_path} is not gzip-compressed")
    if not dtb.startswith(FDT_MAGIC):
        raise ValueError(f"DTB {dtb_path} lacks valid FDT magic 0xd00dfeed")

    # Compute Android Boot Image Header v2 SHA-1 digest (20 bytes + 12 zero bytes)
    sha1 = hashlib.sha1()
    sha1.update(kernel)
    sha1.update(struct.pack("<I", len(kernel)))
    sha1.update(ramdisk)
    sha1.update(struct.pack("<I", len(ramdisk)))
    sha1.update(b"")
    sha1.update(struct.pack("<I", 0))  # second_size
    sha1.update(b"")
    sha1.update(struct.pack("<I", 0))  # recovery_dtbo_size
    sha1.update(dtb)
    sha1.update(struct.pack("<I", len(dtb)))
    id_field = sha1.digest() + b"\x00" * 12

    # Patch size fields & SHA-1 ID in header
    struct.pack_into("<I", hdr_raw, 8, len(kernel))
    struct.pack_into("<I", hdr_raw, 16, len(ramdisk))
    hdr_raw[576:608] = id_field
    struct.pack_into("<I", hdr_raw, 1648, len(dtb))

    boot_blob = (
        pad_to_page(bytes(hdr_raw), page_size)
        + pad_to_page(kernel, page_size)
        + pad_to_page(ramdisk, page_size)
        + pad_to_page(dtb, page_size)
    )

    if len(boot_blob) > max_size:
        raise ValueError(
            f"Packed boot image ({len(boot_blob)} bytes) exceeds max partition size ({max_size} bytes)"
        )

    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(boot_blob)

    return {
        "output": str(output_path),
        "total_size": len(boot_blob),
        "max_size": max_size,
        "kernel_size": len(kernel),
        "ramdisk_size": len(ramdisk),
        "dtb_size": len(dtb),
        "os_version": os_version,
        "id_sha1": sha1.hexdigest(),
        "sha256": hashlib.sha256(boot_blob).hexdigest(),
    }


def main() -> int:
    script_dir = pathlib.Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description="Pack Android Boot Image Header v2 for TCL NXTPAPER 11")
    parser.add_argument("--hdr", type=pathlib.Path, default=script_dir / "boot_hdr_v2.bin",
                        help="Path to 1660-byte Header v2 template")
    parser.add_argument("--kernel", type=pathlib.Path, required=True,
                        help="Path to compiled Image.gz")
    parser.add_argument("--ramdisk", type=pathlib.Path, default=script_dir / "ramdisk.bin",
                        help="Path to stock ramdisk.bin")
    parser.add_argument("--dtb", type=pathlib.Path, required=True,
                        help="Path to compiled mediatek/eternals_11.dtb")
    parser.add_argument("-o", "--output", type=pathlib.Path, required=True,
                        help="Output boot.img path")
    parser.add_argument("--max-size", type=int, default=DEFAULT_MAX_BOOT_SIZE,
                        help=f"Maximum allowed boot.img size in bytes (default: {DEFAULT_MAX_BOOT_SIZE})")
    args = parser.parse_args()

    info = pack_boot_v2(
        hdr_path=args.hdr,
        kernel_path=args.kernel,
        ramdisk_path=args.ramdisk,
        dtb_path=args.dtb,
        output_path=args.output,
        max_size=args.max_size,
    )
    print(
        f"[OK] Packed {info['output']}\n"
        f"     total_size   = {info['total_size']} bytes (limit {info['max_size']})\n"
        f"     kernel_size  = {info['kernel_size']} bytes (0x{info['kernel_size']:x})\n"
        f"     ramdisk_size = {info['ramdisk_size']} bytes (0x{info['ramdisk_size']:x})\n"
        f"     dtb_size     = {info['dtb_size']} bytes (0x{info['dtb_size']:x})\n"
        f"     header_id    = {info['id_sha1']}\n"
        f"     sha256       = {info['sha256']}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
