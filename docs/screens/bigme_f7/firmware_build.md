# Bigme F7 Custom Firmware — Build Notes

## Build system

Source lives in `firmware/bigme_f7/` (outside the SDK tree).
SDK: `divadiow/xr872_sdk` cloned alongside at `../xr872_sdk`.

### One-time SDK setup

The firmware selects **lwIP 2.1.2** (SDK default is 1.4.1) via
`__CONFIG_LWIP_VER := 20102` in `firmware/common/xr872/localconfig.mk` — needed for mDNS `.local`
resolution, which only exists in lwIP >= 2.0. That also requires one SDK config
change, kept as a tracked patch. Apply it once to your SDK checkout:

```bash
cd /path/to/xr872_sdk
git apply /path/to/hokku_epaper/firmware/bigme_f7/sdk_patches/*.patch
```

See [`firmware/bigme_f7/sdk_patches/README.md`](../../../firmware/bigme_f7/sdk_patches/README.md).

> **Switching lwIP versions needs a full SDK object clean.** The SDK compiles its
> net stack (e.g. `ethernetif.c`) from source into the mounted checkout, and make's
> `.d` dependency files still point at the *old* lwIP headers — so a plain rebuild
> relinks **stale `.o` files built against the previous lwIP**, and the mismatched
> `pbuf_type` ABI floods `pbuf_alloc: erroneous type` at runtime (networking dead).
> After changing `__CONFIG_LWIP_VER`, force a recompile once:
> `find /xr872_sdk/src -name '*.o' -delete && find /xr872_sdk/src -name '*.d' -delete`.

The normal route is `bash firmware/bigme_f7/build.sh` (builder image from
`firmware/bigme_f7/Dockerfile`), which also copies the image to
`firmware/release/hokku-bigme_f7-<version>.img`. The manual equivalent needs
Docker (ubuntu:18.04 / GCC 6.3.1):

```bash
docker run --rm \
  -v "$(pwd):/hokku_epaper" \
  -v "/path/to/xr872_sdk:/xr872_sdk" \
  ubuntu:18.04 bash -c "
    dpkg --add-architecture i386 &&
    apt-get update -qq &&
    apt-get install -y -q gcc-arm-none-eabi binutils-arm-none-eabi make lib32z1 lib32stdc++6 &&
    chmod +x /xr872_sdk/tools/mkimage &&
    cd /hokku_epaper/firmware/bigme_f7/gcc &&
    make image XR872_SDK=/xr872_sdk CC_DIR=/usr/bin
  "
```

- `make` / `make all` — compile only (produces .axf + .bin + _xip.bin)
- `make image` — compile + assemble flashable `xr_system.img`

Why ubuntu:18.04 / GCC 6.3.1: the SDK redefines `__INT32_TYPE__` as `int`
via `__CONFIG_LIBC_REDEFINE_GCC_INT32_TYPE` to fix `int32_t` vs `int`
conflicts. GCC 10+ stdint.h rejects this with "conflicting types for
int32_t". GCC 6 accepts it.

Why lib32: `xr872_sdk/tools/mkimage` is a 32-bit Linux ELF. Requires
`lib32z1` and `lib32stdc++6` to run in a 64-bit container.

## Output files

After `make image`:

```
firmware/bigme_f7/gcc/hokku_bigme_f7.axf       ~6 MB    ELF
firmware/bigme_f7/gcc/hokku_bigme_f7.bin       29 KB    SRAM portion
firmware/bigme_f7/gcc/hokku_bigme_f7_xip.bin  652 KB    XIP (flash-execute) portion
firmware/bigme_f7/image/xr872/xr_system.img     1 MB    flashable image
```

(Sizes from a 1.2.15 build.)

## Flash layout and why the image is always ~1 MB

The `xr_system.img` spans flash offsets 0 to ~1019 KB regardless of app size:

| Offset  | Section        | Size  | Source          |
|---------|----------------|-------|-----------------|
| 0 K     | boot_40M.bin   | 10 KB | SDK binary      |
| 32 K    | app.bin        | 29 KB | SRAM code       |
| 76 K    | app_xip.bin   | 652 KB | XIP code + libs |
| 728 K   | (gap)          | 252 KB | unused          |
| 980 K   | wlan_bl.bin    | 2 KB  | SDK binary      |
| 984 K   | wlan_fw.bin    | 33 KB | SDK binary      |
| 1018 K  | wlan_sdd_40M   | 1 KB  | SDK binary      |

The image is ~1 MB because the WLAN section is fixed at offset 980 K in
`image/xr872/.image.cfg`. mkimage writes each section at its flash offset,
so the file spans the full range, gap included. On the device everything
after the bootloader lands in one A/B slot ([`custom_firmware.md`](custom_firmware.md#flash-layout-on-device-from-the-oem-bootloader-header)).

## Optimization — already at minimum

The SDK's `gcc.mk` already applies all standard Cortex-M size-reduction
flags:

- `-Os` (optimize for size)
- `-ffunction-sections -fdata-sections` + `-Wl,--gc-sections` (dead code elimination)
- `--specs=nano.specs` (newlib-nano, smallest libc)
- `-fomit-frame-pointer`

The XIP portion is dominated by the precompiled WiFi/TLS/TCP-IP stack
(WPA supplicant, lwIP, mbed TLS, HTTP client). These are pulled in
transitively by `platform_init()` and the HTTP client calls. LTO does
not help because the libraries are precompiled without LTO bytecode.
There is no further size reduction available without removing features.

Debug info is stripped from compilation (`DBG_FLAG :=` in the Makefile)
to speed up builds. DWARF sections are stripped by objcopy when producing
`.bin` files anyway, so this does not affect the flashable output.

## Chip configuration (localconfig.mk)

```makefile
export __CONFIG_CHIP_TYPE := xr872
export __CONFIG_HOSC_TYPE := 40    # 40 MHz crystal (confirmed from hardware)
export __CONFIG_XIP := y           # execute-in-place from flash
```

## Known SDK quirks

- `platform_init.c` `#include "command.h"` — must be provided by each
  project. Our `command.h` declares `void main_cmd_exec(char *cmd)`.
- `UINT32 = unsigned long` in SDK vs `uint32_t = unsigned int` in GCC 6 —
  incompatible pointer types under `-Werror`. All HTTP client length/count
  variables must be declared as `UINT32`, not `uint32_t`.
- `IMAGE_CFG_PATH` and `IMAGE_TOOL` in `project.mk` are built as
  `../$(ROOT_PATH)/...` (relative to the image dir), which breaks when
  `ROOT_PATH` is an absolute path. Both are overridden in the Makefile.
