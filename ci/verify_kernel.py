#!/usr/bin/env python3
"""Automated CI safety gate for TCL NXTPAPER 11 (eternals_11 / MT8788 / Linux 4.19.325 LTS).

Verifies:
1. arch/arm64/boot/Image has ZERO [TPIDR_EL0, #40] TLS stack canary accesses
   (prevents early HWT boot hang in kaslr_early_init).
2. kernel/tcl_vendor_abi.o compiled cleanly (all 23 struct ABI BUILD_BUG_ONs).
3. Module.symvers is intact and exports all critical core symbols.
4. Every built .ko module matches the compiled include/config/kernel.release
   vermagic (no hardcoded commit SHA) and has __this_module == 0x3c0 (960 B).
5. mediatek/eternals_11.dtb has valid FDT magic and /__symbols__ for stock DTBO.
"""

import argparse
import pathlib
import struct
import sys

EXPECTED_KERNEL_PREFIX = "4.19.325"
EXPECTED_VERMAGIC_SUFFIX = " SMP preempt mod_unload modversions aarch64"
EXPECTED_THIS_MODULE_SIZE = 0x3C0  # 960 bytes (stock 4.19.191 struct module)
MIN_SYMVERS_COUNT = 12000
REQUIRED_SYMS = (
    "module_layout",
    "__mutex_init",
    "mutex_lock",
    "down_read",
    "up_read",
    "platform_driver_unregister",
    "del_timer_sync",
)
FDT_MAGIC = b"\xd0\x0d\xfe\xed"


def check_image_tpidr_canary(image_path: pathlib.Path) -> tuple[int, int]:
    """Scan all AArch64 instructions in Image for mrs Xt, tpidr_el0 + ldr Xd, [Xt, #40]."""
    data = image_path.read_bytes()
    if len(data) < 64 or data[56:60] != b"ARM\x64":
        raise RuntimeError(f"{image_path} is not a valid ARM64 Linux Image")

    n_words = len(data) // 4
    words = struct.unpack(f"<{n_words}I", data[: n_words * 4])

    tpidr_total = 0
    canary_hits = 0
    for i, w in enumerate(words):
        # mrs Xt, tpidr_el0 => 0xd53bd040 | Rt
        if (w & 0xFFFFFFE0) == 0xD53BD040:
            tpidr_total += 1
            rt = w & 0x1F
            for j in range(i + 1, min(n_words, i + 8)):
                wj = words[j]
                # ldr Xd, [Xn, #40] => 0xf9401400 | (Rn << 5) | Rd
                if (wj & 0xFFFFFC00) == 0xF9401400 and ((wj >> 5) & 0x1F) == rt:
                    canary_hits += 1
                    break

    if canary_hits != 0:
        raise RuntimeError(
            f"FAIL: Found {canary_hits} [TPIDR_EL0, #40] TLS stack canary hits in {image_path}! "
            "(Clang target triple regressed to aarch64-linux-android)"
        )
    return len(data), tpidr_total


def parse_elf64_ko(ko_path: pathlib.Path) -> tuple[str, int]:
    """Pure-Python ELF64 parser extracting .modinfo vermagic and __this_module st_size."""
    data = ko_path.read_bytes()
    if data[:5] != b"\x7fELF\x02":
        raise RuntimeError(f"{ko_path} is not a valid ELF64 file")

    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)

    sections = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_name, sh_type, _flags, _addr, sh_offset, sh_size, sh_link, _info, _align, sh_entsize = (
            struct.unpack_from("<IIQQQQIIQQ", data, off)
        )
        sections.append((sh_name, sh_type, sh_offset, sh_size, sh_link, sh_entsize))

    shstr_off = sections[e_shstrndx][2]
    shstr_end = shstr_off + sections[e_shstrndx][3]
    shstr = data[shstr_off:shstr_end]

    def get_name(table: bytes, idx: int) -> str:
        end = table.find(b"\x00", idx)
        return table[idx:end].decode("ascii", errors="replace")

    vermagic = None
    this_module_size = None

    for sh_name, sh_type, sh_offset, sh_size, sh_link, sh_entsize in sections:
        name = get_name(shstr, sh_name)
        if name == ".modinfo":
            modinfo = data[sh_offset : sh_offset + sh_size]
            for entry in modinfo.split(b"\x00"):
                if entry.startswith(b"vermagic="):
                    vermagic = entry[len(b"vermagic=") :].decode("ascii", errors="replace")
        elif sh_type == 2:  # SHT_SYMTAB
            str_off = sections[sh_link][2]
            str_sz = sections[sh_link][3]
            strtab = data[str_off : str_off + str_sz]
            entsize = sh_entsize or 24
            for off in range(sh_offset, sh_offset + sh_size, entsize):
                st_name, _st_info, _st_other, _st_shndx, _st_value, st_size = struct.unpack_from(
                    "<IBBHQQ", data, off
                )
                if get_name(strtab, st_name) == "__this_module":
                    this_module_size = st_size

    if vermagic is None:
        raise RuntimeError(f"{ko_path}: missing vermagic in .modinfo")
    if this_module_size is None:
        raise RuntimeError(f"{ko_path}: missing __this_module symbol")
    return vermagic, this_module_size


def read_kernel_release(release_path: pathlib.Path, strict: bool) -> str:
    if not release_path.is_file():
        raise RuntimeError(f"Missing {release_path}")
    release = release_path.read_text(encoding="ascii", errors="strict").strip()
    if not release.startswith(EXPECTED_KERNEL_PREFIX):
        raise RuntimeError(
            f"{release_path}: unexpected kernel release {release!r} "
            f"(expected prefix {EXPECTED_KERNEL_PREFIX!r})"
        )
    if strict and release.endswith("+"):
        raise RuntimeError(
            f"{release_path}: unexpected trailing '+' in {release!r} "
            "(pass LOCALVERSION= to make in CI builds)"
        )
    return release


def check_symvers(symvers_path: pathlib.Path) -> int:
    if not symvers_path.is_file():
        raise RuntimeError(f"Missing {symvers_path}")
    syms = {}
    for line in symvers_path.read_text(errors="replace").splitlines():
        parts = line.strip().split("\t")
        if len(parts) >= 2:
            syms[parts[1]] = parts[0]
    if len(syms) < MIN_SYMVERS_COUNT:
        raise RuntimeError(f"Module.symvers has only {len(syms)} symbols (expected >= {MIN_SYMVERS_COUNT})")
    missing = [s for s in REQUIRED_SYMS if s not in syms]
    if missing:
        raise RuntimeError(f"Module.symvers missing critical symbols: {missing}")
    return len(syms)


def check_dtb(dtb_path: pathlib.Path) -> int:
    data = dtb_path.read_bytes()
    if not data.startswith(FDT_MAGIC):
        raise RuntimeError(f"{dtb_path}: invalid FDT magic")
    if b"__symbols__\x00" not in data:
        raise RuntimeError(f"{dtb_path}: missing /__symbols__ node (must compile with DTC_FLAGS=-@)")
    return len(data)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify built TCL NXTPAPER 11 kernel artifacts")
    parser.add_argument("--out-dir", type=pathlib.Path, required=True, help="Kernel build output directory")
    parser.add_argument(
        "--strict-vermagic",
        action="store_true",
        help="Reject trailing '+' in include/config/kernel.release and require exact vermagic match across all .ko modules",
    )
    parser.add_argument(
        "--min-ko",
        type=int,
        default=7,
        help="Minimum number of built .ko modules expected (default: 7)",
    )
    args = parser.parse_args()

    out = args.out_dir
    image_path = out / "arch/arm64/boot/Image"
    abi_obj = out / "kernel/tcl_vendor_abi.o"
    release_path = out / "include/config/kernel.release"
    symvers_path = out / "Module.symvers"
    dtb_path = out / "arch/arm64/boot/dts/mediatek/eternals_11.dtb"

    # 1. Check Image [TPIDR_EL0, #40] == 0
    img_size, tpidr_cnt = check_image_tpidr_canary(image_path)
    print(f"[PASS] Image ({img_size} B): mrs tpidr_el0={tpidr_cnt}, [TPIDR_EL0, #40]=0")

    # 2. Check tcl_vendor_abi.o
    if not abi_obj.is_file() or abi_obj.stat().st_size == 0:
        raise RuntimeError(f"Missing or empty {abi_obj} (BUILD_BUG_ON ABI guard not compiled)")
    print(f"[PASS] {abi_obj.name} present ({abi_obj.stat().st_size} B, all BUILD_BUG_ON passed)")

    # 3. Check Module.symvers
    sym_cnt = check_symvers(symvers_path)
    print(f"[PASS] Module.symvers valid ({sym_cnt} exported symbols)")

    # 4. Read built kernel.release and verify all .ko vermagic & __this_module == 0x3c0
    kernel_release = read_kernel_release(release_path, strict=args.strict_vermagic)
    expected_vermagic = kernel_release + EXPECTED_VERMAGIC_SUFFIX

    kos = sorted(out.rglob("*.ko"))
    if len(kos) < args.min_ko:
        raise RuntimeError(f"Expected >= {args.min_ko} built .ko modules, found {len(kos)}")

    for ko in kos:
        vm, tm_sz = parse_elf64_ko(ko)
        if vm != expected_vermagic:
            raise RuntimeError(
                f"{ko}: vermagic mismatch: got {vm!r}, expected {expected_vermagic!r} "
                f"(from {release_path})"
            )
        if tm_sz != EXPECTED_THIS_MODULE_SIZE:
            raise RuntimeError(
                f"{ko}: __this_module size is {hex(tm_sz)}, expected {hex(EXPECTED_THIS_MODULE_SIZE)}"
            )
    print(
        f"[PASS] Verified {len(kos)} built .ko modules "
        f"(this_module={hex(EXPECTED_THIS_MODULE_SIZE)}, vermagic matches kernel.release: {expected_vermagic!r})"
    )

    # 5. Check DTB
    dtb_sz = check_dtb(dtb_path)
    print(f"[PASS] {dtb_path.name} valid ({dtb_sz} B, /__symbols__ present)")

    print("[ALL CHECKS PASSED]")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"[FAIL] {exc}", file=sys.stderr)
        sys.exit(1)
