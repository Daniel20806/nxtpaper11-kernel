# TCL NXTPAPER 11 (`9466X` / `eternals_11`) Linux 4.19.191 Clean Base Kernel

Clean baseline kernel source tree for **TCL NXTPAPER 11** (Taiwan / `9466X` / project `eternals_11` / MediaTek **MT8788** / platform `mt6771`, Linux **4.19.191**), reconstructed from TCL's open-source release (`OT_9466_20230605`) without KernelSU or extra patches.

## Target Fingerprint

| Item | Value |
| --- | --- |
| Device / Project | TCL NXTPAPER 11 (`9466X` / `eternals_11`) |
| SoC / Platform | MediaTek MT8788 (`mt6771`, ARM64) |
| Kernel Release (`vermagic`) | `4.19.191-00055-g56543eca947-dirty` |
| Stock Android OS / SPL | Android `12.0.0` / Security Patch `2023-01` |
| Boot Image Header | Android Boot Image Header v2 (`pagesize=2048`, standalone DTB) |

## Restored Components (Clean Base)

- **All 3 Stock LCM Panel Drivers** (reconstructed losslessly from stock binary, default `tct_gamma_level = 2`, 1200×2000 @ 550 MHz 4-lane DSI video mode, ±6.0V bias):
  - `drivers/misc/mediatek/lcm/eternals11_ft8205_xy_inx_fhd_dsi_vdo/` (`esd_check_enable = 0` for clean bring-up baseline)
  - `drivers/misc/mediatek/lcm/eternals11_hx83102j_zs_inx_fhd_dsi_vdo/`
  - `drivers/misc/mediatek/lcm/eternals11_icnl9951r_zs_inx_fhd_dsi_vdo/`
- **Minimal Display Framework Hooks**:
  - `tct_display_bias_set_vol()` in `lcm_pmic.c` (`dsv_pos` / `dsv_neg`)
  - `lcd_iovcc_en0_gpio` / `lcd_iovcc_en1_gpio` pinctrl states in `disp_dts_gpio.{c,h}`
  - `tct_lcm_set_reset_pin()` & `lcd_iovcc_bias_setting()` in `ddp_dsi.c`
  - `post_suspend` callback & `disp_lcm_post_suspend()` in `lcm_drv.h`, `disp_lcm.{c,h}`, `primary_display.c`, `disp_recovery.c`
- **Board Base Device Tree**:
  - `arch/arm64/boot/dts/mediatek/eternals_11.dts` (includes `mt6771.dts` and applies exact board deltas, compiled with `DTC_FLAGS="-@"` so all 233 `/__symbols__` match stock `dtbo.img` `/__fixups__` with zero semantic diff)
- **Clean Standalone Defconfig**:
  - `arch/arm64/configs/eternals_11_defconfig` (preserves all 3 `eternals11_*` LCMs, `CONFIG_CUSTOM_KERNEL_IMGSENSOR=""`, `CONFIG_MTK_CAM_CAL=n`, `CONFIG_LOCALVERSION="-00055-g56543eca947-dirty"`, `CONFIG_LOCALVERSION_AUTO=n`)
- **Minimal Public-Tree Build Fixes**:
  - Restored `CONFIG_ACCDET_EINT` Kconfig entry and `#ifdef` guards in `drivers/misc/mediatek/accdet/`
  - Added `#ifdef CONFIG_MMC_BLOCK_IO_LOG` guard for `mtk_btag_pidlog_add_mmc` in `mtk_blocktag.h`

## Required Toolchain

Matches the stock kernel build toolchain (do not substitute incompatible versions):

- **Clang / LLD**: Android `clang-r383902` (`Android (6443078 based on r383902) clang version 11.0.1`, `LLD 11.0.1`)
- **Cross Binutils**: `aarch64-linux-android-` (GCC 64-bit) and `arm-linux-androideabi-` (GCC 32-bit)
- **Flags**: `LLVM=1 LLVM_IAS=1`
- *(Note for hosts with OpenSSL 3.5+, e.g. Arch Linux)*: pass `HOSTCFLAGS=-DOPENSSL_ENGINE_STUBS` so `scripts/extract-cert` links cleanly.

## Build Instructions

Assuming your toolchains live under `../toolchains/{clang-r383902,gcc64,gcc32}` and out-of-tree build directory is `../out`:

```bash
export PATH="$PWD/../toolchains/clang-r383902/bin:$PWD/../toolchains/gcc64/bin:$PWD/../toolchains/gcc32/bin:$PATH"

MAKE_ARGS=(
  O=../out
  ARCH=arm64
  CC=clang
  LLVM=1
  LLVM_IAS=1
  CLANG_TRIPLE=aarch64-linux-gnu-
  CROSS_COMPILE=aarch64-linux-android-
  CROSS_COMPILE_ARM32=arm-linux-androideabi-
  LD=ld.lld
  AR=llvm-ar
  NM=llvm-nm
  OBJCOPY=llvm-objcopy
  OBJDUMP=llvm-objdump
  STRIP=llvm-strip
  HOSTCFLAGS=-DOPENSSL_ENGINE_STUBS
  LOCALVERSION=
)

# 1. Configure
make "${MAKE_ARGS[@]}" eternals_11_defconfig

# 2. Build compressed ARM64 kernel image & base DTB (with __symbols__)
make "${MAKE_ARGS[@]}" -j"$(nproc)" Image.gz
make "${MAKE_ARGS[@]}" DTC_FLAGS="-@" mediatek/eternals_11.dtb
```

Outputs:
- Kernel image: `../out/arch/arm64/boot/Image.gz`
- Base DTB: `../out/arch/arm64/boot/dts/mediatek/eternals_11.dtb`

## Repacking `boot.img` (Header v2 Reference)

Use **`--base 0x00000000`** with explicit absolute offsets so every Header v2 field—including `second bootloader load address: 0x00000000`—aligns byte-for-byte with stock `boot.img`:

```bash
mkbootimg \
  --header_version 2 \
  --pagesize 2048 \
  --base 0x00000000 \
  --kernel_offset 0x40080000 \
  --ramdisk_offset 0x55000000 \
  --second_offset 0x00000000 \
  --tags_offset 0x54000000 \
  --dtb_offset 0x54000000 \
  --os_version 12.0.0 \
  --os_patch_level 2023-01 \
  --board "" \
  --cmdline "bootopt=64S3,32N2,64N2 buildvariant=user JRD_VERSION_MARK_BJYAJ0J0DM00" \
  --kernel ../out/arch/arm64/boot/Image.gz \
  --ramdisk <path/to/stock_ramdisk> \
  --dtb ../out/arch/arm64/boot/dts/mediatek/eternals_11.dtb \
  -o boot_repacked.img
```

## Notes

- Peripheral drivers stripped from the vendor release (FT8205/HX83102/ICNL9951R touch, AW87XXX PA, AW9610X SAR, FSA4480, RT9471 slave charger, camera sensors, etc.) are intentionally omitted in this clean base and will be ported incrementally in subsequent branches.
