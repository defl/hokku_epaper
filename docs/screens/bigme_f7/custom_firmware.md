# Bigme F7 — Custom Hokku Firmware

Custom firmware that turns the Bigme F7 (XRADIO XR872AT) into a first-class Hokku
screen, at feature parity with the production ESP32 firmware: rich reporting,
runtime configuration, USB-aware deep sleep + battery, and A/B over-the-air
updates. Source lives in [`firmware/bigme_f7/`](../../../firmware/bigme_f7);
build notes in [`firmware_build.md`](firmware_build.md); the first working bring-up
is in the git history (`3f21de6`, `2d4f701` … onward on branch `defl/v4`).

Related docs: [`hardware_facts.md`](hardware_facts.md) (pins, battery, display),
[`display_driver.md`](display_driver.md) (EK79655 / Spectra-6),
[`firmware_build.md`](firmware_build.md) (Docker/GCC build),
[`ota.md`](ota.md) (the A/B OTA design + safety),
[`restore_to_stock.md`](restore_to_stock.md) (surgical OEM restore).

## Feature parity with the ESP32 firmware

| Capability | How it works on the F7 |
|---|---|
| **Reporting** | `POST /hokku/screen/` with the activity-log ring as the body, a rich `X-Frame-State` JSON (`fw`, `uptime_s`, `heap_kb`, `rssi`, `regime`, `wake`, `cfg_ver`, `clk_now`, `bat_mv`, `ota`), `X-Screen-Mac` (the server's durable key for the screen), `X-Firmware-Version` / `X-Firmware-Build`, and a software wall-clock anchored to `X-Server-Time-Epoch`. The server sends its name for the screen back as `X-Screen-Name` (changed in the web UI); the screen saves it to the config blob when it differs. |
| **Configuration** | FDCM-backed `hokku_config` (`hokku_config.c`) at flash `0x340000`: server URL, screen name, DHCP (default) or static IP, `power_mode`. Provisioned over the UART console (`cfg` command group), versioned (`cfg_ver`), forward-migrating. WiFi creds live separately in **sysinfo** (fdcm) via the `wifi` command. |
| **Power / battery** | USB-aware hibernation: stay awake on USB, deep-sleep on battery (`power_mode` = auto/sleep/awake). `pm_enter_mode(PM_MODE_HIBERNATION)` + `HAL_Wakeup_SetTimer_Sec`; requires `PRJCONF_PM_EN=1` **and** `PRJCONF_NET_PM_EN=1` (WiFi is powered off before hibernate — without this it reset-loops). Battery via ADC ch4/PA14 (see [`hardware_facts.md`](hardware_facts.md#voltage-sensing-confirmed-2026-07-06-reverse-engineered-from-oem-firmware)). |
| **Schedule + drift** | Wakes at the server's next fetch time, its hibernation timer corrected by a drift calibration learned against the server clock, seeded from the server's `X-Sleep-Cal-*` headers; same shared code as the ESP32 boards ([`common/all/schedule.h`](../../../firmware/common/all/schedule.h)). The schedule, calibration, outage streak and boot count persist across hibernation in a state record at flash `0x341000` (written only when it changes). |
| **Messages** | The same on-glass messages as the other models (outage, missing WiFi, OTA), rendered row by row straight into the panel since there is no RAM for a framebuffer. |
| **OTA** | A/B slot update over HTTP; a new image confirms itself on its first fetch that reaches the server, else rolls back — see [`ota.md`](ota.md). |

## Power button

A short press wakes the screen from hibernation and fetches the next picture:
`button_arm_wake()` arms wakeup IO 6 (PA20) next to the wake timer. While the
screen is awake a press does nothing. A long-press cuts the power in hardware.

One unit was seen to read PA20 LOW with USB plugged in instead (see
[`hardware_facts.md`](hardware_facts.md#power-button)). So before deciding whether
to sleep, the firmware waits up to 3 s for PA20 to go HIGH: a press ends, and only
a line that stays LOW counts as USB. In that case the button is not armed either,
because the SDK resets instead of sleeping while an armed input is active.

## Boot + A/B rollback safety net

Every boot is protected by a **try-boot rollback** so a bad image (ours or an
OTA'd one) can never brick the unit:

- `platform_init_level0()` is a **strong override** (runs from SRAM, before XIP is
  up). It captures the booted slot, points the OTA-cfg at the *other* slot, arms a
  16 s `WDG_EVT_RESET` watchdog, then brings up XIP. If the image faults before
  reaching a healthy milestone, the watchdog resets → the bootloader boots the
  other slot.
- At the boot milestone early in `main()` the watchdog stops and a normally
  booted image points the cfg back at its own slot (`hokku_rollback_commit()`).
  An image an OTA just installed leaves the cfg on the previous slot until its
  first fetch reaches the server, then confirms; see [`ota.md`](ota.md#confirming-the-new-image).
- The rollback only arms if the fallback slot passes `image_check_sections()` — an
  OTA erases its target slot up front, so a failed OTA can leave it blank; we never
  arm the watchdog into a blank slot.

**XIP is per-slot.** `OPI_MEM_CTRL->BIAS_ADDR0` (`0x4000B088`) must point at the
booted slot's `app_xip`: `0x13040 + boot_seq * 0x179000` (slot0 `0x13040`, slot1
`0x18C040`). A fixed slot-0 offset would fault any image running from slot 1 — this
was the near-brick the adversarial review caught (see [`ota.md`](ota.md#adversarial-review)).

## Flash layout (on-device, from the OEM bootloader header)

| Region | Range | Contents |
|---|---|---|
| Bootloader | `0x0 – 0x8000` | OEM bootloader (`bl_size=0x8000`) — **never written** by our tools |
| slot0 (app) | `0x8000 – 0x180000` | app-chain (app.bin + app_xip + wlan blobs) |
| OTA cfg | `0x180000 – 0x181000` | fdcm A/B config (which slot is active) |
| slot1 | `0x181000 – 0x300000` | the other A/B slot |
| sysinfo | `0x300000 – …` | WiFi creds (fdcm) — `PRJCONF_SYSINFO_ADDR=0x300000` |
| hokku_config | `0x340000 – 0x341000` | our app-config fdcm store |
| hokku_state | `0x341000 – 0x343000` | runtime state fdcm store (schedule, drift calibration, boot count, OTA marker) |

`sysinfo` was relocated to `0x300000` (the SDK default `0xFF000` overlaps slot 0).

## Versions

`FIRMWARE_VERSION` in `main.c`. Bring-up/test iterations ran `1.0.0` → `1.1.4`;
`1.2.0` was the first clean release, `1.2.1` the first fully user-driven web-GUI
OTA; current is `1.2.18` (changes per release in the [CHANGELOG](../../../CHANGELOG.md)).
The version is reported in `X-Firmware-Version` and the frame-state `fw`.

## Console commands (UART @115200)

- `wifi <ssid> <password>` — persist WiFi creds to sysinfo + connect. Works on a
  running unit: the station is disabled and its address dropped first, so a switch
  takes effect without a reboot.
- `cfg show | server <url> | name <n> | ip <ip> <gw> <nm> | dhcp | static | power <auto|sleep|awake> | save`
- `ota` — trigger an OTA from the configured server right now (test hook).
- `frame` — upload one ready-made 192000-byte panel buffer over this console and
  display it. No server, no WiFi, no render pipeline: the host sends exact bytes,
  the device shows them. For bring-up and colour measurement, where the picture
  on the glass has to be known precisely (see [`../../color_calibration.md`](../../color_calibration.md)).
  Wire exchange is in [`firmware/common/all/frame_proto.h`](../../../firmware/common/all/frame_proto.h);
  drive it with `tools/send_frame.py`. Takes the same OTA/refresh mutex as
  `ota`, so it refuses rather than racing a refresh.

  The device holds no patterns and no list — the host decides what to display
  and uploads it, so new test images never need a rebuild or a reflash.

  While a frame is in flight the console's UART RX callback is detached
  (`console_disable()`), because the transfer needs the raw byte stream. Every
  exit path restores it — success, CRC mismatch, and the bounded per-chunk
  timeout alike — so a host that dies mid-transfer costs ~5 s, not the console.
  `console_disable()` state is pure RAM, so a reboot restores it regardless, and
  the mask-BROM replug+press catch is unaffected either way.
- `interactive on|off` — hand the screen to a USB host: no fetching, no
  hibernation, so the console stays up between `frame` uploads. Not persisted, and
  inert off USB.
- `upgrade` — SDK command that drops to the mask-BROM (used by the flashers).
  **Only our firmware answers `upgrade`; stock OEM does not.**

## Build & flash

Build: `firmware_build.md`. First-time flash of a unit (bootstrap) is USB-only —
stock firmware has no OTA client — via the A/B slot flasher
(`python/hokku/common/xr872/{slots,catch}.py`); see [`bootstrap.md`](bootstrap.md).
After that, updates go over the air. See [`ota.md`](ota.md) and
[`restore_to_stock.md`](restore_to_stock.md).
