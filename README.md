# TCL NXTPAPER 11 (MT8788 / `eternals_11`) Kernel

Production Linux **4.19.325** LTS kernel source tree and automated stock `boot.img` build pipeline for **TCL NXTPAPER 11** (`9466X` / `eternals_11` / MediaTek MT8788 / `mt6771`, ARM64). Includes built-in **Re:Kernel** (async Netlink notifier for NoActive) and `CONFIG_KALLSYMS_ALL=y` for full APatch / KernelPatch compatibility.

## Device Fingerprint

| Item | Value |
| --- | --- |
| Device / Project | TCL NXTPAPER 11 (`9466X` / `eternals_11`) |
| SoC / Platform | MediaTek MT8788 (`mt6771`, ARM64) |
| Kernel Version | Linux `4.19.325` LTS (`eternals_11_defconfig`) |
| Base Device Tree | `arch/arm64/boot/dts/mediatek/eternals_11.dts` (compiled with `DTC_FLAGS="-@"`, compatible with stock `dtbo.img`) |
| Boot Image Format | Android Boot Image Header v2 (`pagesize=2048`, standalone DTB) |

## Verified Hardware Status (v1.0)

- **Display & 12-bit Backlight**: All 3 stock LCM panel drivers (`FT8205` / `HX83102J` / `ICNL9951R`, 1200×2000 DSI video mode, ±6.0V bias, `IOVCC` & `post_suspend` hooks) and stock 12-bit 5-segment PWM backlight mapping (`CONFIG_BACKLIGHT_4095LEVEL_TO_1024PWM_MAPPING`).
- **Touchscreen & T-Pen Stylus**: `FT8205` TDDI touch and active stylus (T-Pen) with stock interrupt/reset sequencing and protocol calibration.
- **Stock Vendor `.ko` Modules (Wi-Fi / BT / GPS / FM / WMT / FPSGO)**: Full ABI layout compatibility (`struct mutex`, `struct rw_semaphore`, `struct module == 0x3c0`) enforced by 23 compile-time `BUILD_BUG_ON` checks in `kernel/tcl_vendor_abi.c`, cleanly loading all 9 stock `/vendor/lib/modules/*.ko` modules.
- **Accelerometer (Auto-Rotation)**: `SC7A20` (`reg[0x70] == 0x26` detection, stock init registers, axis remapping, and gravity scaling).
- **Ambient Light Sensor (Auto-Brightness)**: `STK33562` (`PID=0x5e` / `0x53`, stock 8-register init sequence, and calibrated lux conversion).
- **Battery & Fuel Gauge**: Stock `GM30` / `MT6358` fuel gauge and charger stack intact (accurate SOC reporting and charging).
- **Front & Rear Cameras + AF**: Dual `GC08A3` (`eternals_main_gc08a3` & `eternals_sub_gc08a3`) with stock register tables, stream on/off control, crop windows, `AW8601xAF` VCM autofocus, `CAM_CAL` OTP readout, and stock `vcama`/`vcama_sub` AVDD regulator mapping.

---

## GitHub Actions: One-Click `boot.img` Build

This repository includes a self-contained workflow at `.github/workflows/build-boot-img.yml` with pinned Android Clang `11.0.1` (`r383902`) + GCC 4.9 binutils, automated safety gates (`ci/verify_kernel.py`), and pure-Python Header v2 packing (`ci/pack_boot_v2.py`).

### Manual Trigger Steps
1. Open the repository on GitHub and click the **Actions** tab.
2. Select **Build TCL NXTPAPER 11 boot.img** from the left sidebar.
3. Click **Run workflow** → choose branch `main` → optionally enter a `version_tag` (e.g., `v1.2`; defaults to `<latest_tag>-<short_sha>`).
4. Click **Run workflow** and wait for the single stock build & safety gate job to complete.
5. Download the `nxtpaper11-boot-<tag>` artifact, which contains:
   - `nxtpaper11-boot-<tag>-stock.img`
   - `eternals_11.dtb`, `verify_kernel.log`, and `SHA256SUMS.txt`

> Pushing a `v*` tag (e.g. `v1.2`) automatically publishes a GitHub Release with `nxtpaper11-boot-<tag>-stock.img`, `eternals_11.dtb`, `verify_kernel.log`, and `SHA256SUMS.txt`.
>
> **Root / APatch**: CI intentionally builds pure `stock.img` only (no SuperKey stored in CI). Because the kernel already includes built-in **Re:Kernel** and `CONFIG_KALLSYMS_ALL=y`, simply download `nxtpaper11-boot-<tag>-stock.img` from Releases and patch it locally in the **APatch** manager app on your device.

---

## Flashing Instructions (`fastboot`)

> Ensure the bootloader is unlocked and back up your stock `boot` partition before flashing.

```bash
adb reboot bootloader
fastboot flash boot nxtpaper11-boot-v1.0.img
fastboot reboot
```

---

## Local Build & Packaging Summary

Toolchains required (matching stock & CI):
- Android Clang `11.0.1` (`r383902`, `LLVM=1 LLVM_IAS=1`)
- `aarch64-linux-android-4.9` & `arm-linux-androideabi-4.9` binutils

```bash
export PATH="$TC_DIR/clang-r383902/bin:$TC_DIR/gcc64/bin:$TC_DIR/gcc32/bin:$PATH"

MAKE_ARGS=(
  O=../out ARCH=arm64 CC=clang LLVM=1 LLVM_IAS=1
  CLANG_TRIPLE=aarch64-linux-gnu-
  CROSS_COMPILE=aarch64-linux-android-
  CROSS_COMPILE_ARM32=arm-linux-androideabi-
  LD=ld.lld AR=llvm-ar NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip
  LOCALVERSION=
)

make "${MAKE_ARGS[@]}" eternals_11_defconfig
make "${MAKE_ARGS[@]}" kernel/tcl_vendor_abi.o
make "${MAKE_ARGS[@]}" -j"$(nproc)" Image.gz modules
make "${MAKE_ARGS[@]}" DTC_FLAGS="-@" mediatek/eternals_11.dtb

python3 ci/verify_kernel.py --out-dir ../out --strict-vermagic
python3 ci/pack_boot_v2.py \
  --kernel ../out/arch/arm64/boot/Image.gz \
  --dtb ../out/arch/arm64/boot/dts/mediatek/eternals_11.dtb \
  -o ../out/nxtpaper11-boot-v1.0.img
```
