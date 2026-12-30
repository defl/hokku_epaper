# Bigme F13 — documented and observed hardware

These observations describe **one factory F13 on 2.2.8**, not a claim that all
revisions are interchangeable. See [open questions](hardware_guesses.md) for
what has not been measured.

## Published specifications

- [Bigme](https://store.bigme.vip/products/bigme-f13-13-3-smart-epaper-digital-picture-frame-spectra-6-color-display): 13.3-inch Spectra 6, 1200 × 1600, 2.4 GHz Wi-Fi, USB-C.
- [FCC internal photographs](https://fccid.io/2A8EM-F13/Internal-Photos/Internal-Photos-9671614), pp. 2–3: the photographed board is marked XRZ-F13-E179-V1.2 with an XR872AT. The battery label shows 3.85 V nominal, 4.4 V limit. The [manual](https://fccid.io/2A8EM-F13/User-Manual/User-Manual-9671623) describes double-press off and an eight-second forced restart.

## USB and storage

- The [F13 quick-start guide](https://fccid.io/2A8EMF13/User-Manual/User-Manual-9671623),
  “Product Appearance description”, marks both small openings (②) as
  microphones. The one next to the TF card slot is not a reset button.
  Do not insert a tool into either opening.

- CH340 `1a86:7523`, 115200 8N1. The F7 uses the same bridge. The stock
  application answered the `AC 5A` identity request (command `23` hex,
  payload `SN`), and reported battery millivolts in response to `25` hex,
  payload `VL`. Neither request needs Bigme cloud access. Never publish the
  raw reply: it contains per-device information.
- With the frame awake, a blank line followed by `upgrade` and LF entered the
  boot ROM. A `55` hex sync returned `OK`. GetFlashId returned a 12-byte
  acknowledgement **then** `0b 40 17 00`. The flash is 8 MiB. Two complete
  independent reads matched byte for byte and by SHA-256.
- Two long USB reads ended early. After one, the stock application answered
  again without a manual restart. A long press also disconnected the CH340.
  Neither a long press nor a USB replug followed by a short press has
  demonstrated app-independent ROM entry on this unit.
- With the same frame on Linux at 115200, 4,702,208 bytes across 76 reads
  (including repeated ranges) matched the original backups. The ROM still
  answered after 415 seconds. With a fresh stock boot, neither replug nor a
  button-only off/on attempt on Linux produced a verified ROM handshake.
  The stock app answered after both.
- A further replug test began with a fresh stock 2.2.8 identity. Linux
  observed the bridge disappear and reopen. During a 23-second sync
  window with a short power press, the bridge returned no bytes; stock
  answered afterward. This is not proof that ROM entry is impossible.
- A ROM `sys_reboot` acknowledgement did **not** prove an application
  restart: ROM sync, JEDEC and a matching loader read still worked afterward.
  Disconnecting USB, holding power for nine seconds on battery, releasing,
  waiting twelve seconds and reconnecting brought up the already selected
  guarded 1.2.5 console with factory slot 0 verified again. This is an
  observed exit from download mode, not an independent way in.
- The removable 16 GB FAT32 card is separate from the boot flash. The frame
  started with a copy of the card. Neither the host flasher nor the Hokku
  application needs to modify the card.

## Factory flash map

Offsets are bytes; ends are exclusive. The board has uncompressed A/B images.
The factory boot header is AWIH version 4. Its payload matches `boot_40M.bin`
from the [pinned XR872 SDK](https://github.com/divadiow/xr872_sdk/tree/73ca68a513316fd0dee6a5f5c68870b3c52049d1) byte for byte.

| Range | Observed contents |
|---|---|
| `000000–008000` | Loader region, including its header. Never a target. |
| `008000–17f000` | Factory slot 0. SRAM app at `008000`, XIP at `028000`, PSRAM at `0e1000`, then WLAN sections. |
| `180000–181000` | FDCM boot journal, slot 0 VERIFIED. |
| `181000–300000` | Erased. Slot 1 starts at `181000`; this is not a second bootloader. |
| `300000–301000` | Factory sysinfo with a 240-byte record, not the SDK's 236-byte record. |
| `301000–500000` | Vendor records and picture storage. The first packed picture starts at `303000`; a second bank begins at `401000`. |
| `500000–505000` | Erased in both original reads. Reserved for guarded credentials and migration progress, two state sectors, production sysinfo and production config respectively. |

The [SDK loader](https://github.com/divadiow/xr872_sdk/blob/73ca68a513316fd0dee6a5f5c68870b3c52049d1/project/bootloader/main.c#L511-L577)
selects a valid VERIFIED record. It tries slot 0 first for an invalid record
and tries the other image on *load* failure. It does not wait for a healthy-app
signal after the jump. There is no native one-shot trial in that code.

## Panel data

One factory frame contains 960,000 packed bytes using ink nibbles
`0/1/2/3/5/6`. The stock transfer code sends two 480,000-byte payloads.
[Bigme Studio's format notes](https://github.com/devmcage/bigmef13/blob/44a516806c87810e109e1ddeaa61209d7e92e9a3/FRAME_PROTOCOL.md#L53-L56)
describe 300-byte left row blocks followed by 300-byte right row blocks,
high nibble first. The renderer tests pin that layout independently of the
shared Huessen packer. A correct byte count is not proof of glass orientation.

## Supervised trials

One F13, originally on stock 2.2.8. Firmware went into inactive slot 1,
preserving the loader and factory slot 0. Boot selection used the existing
journal. The guarded installation also used the first two private sectors.
The following are observations, not instructions to flash a second unit.

- **Serial 1.2.2:** the pre-XIP rescue request produced `hokku:rescue:ok`,
  ROM sync, the expected JEDEC ID and matching loader bytes. On a separate
  boot the trial reported slot 1 and read back VERIFIED slot 0 before XIP.
  Console `upgrade` worked. The entire selector sector matched an appended
  factory-slot entry. The stock application answered after a power cycle.
- **Watchdog 1.2.3:** after selecting and rechecking stock, the trial printed
  its stall marker and stopped progressing without a software reboot. Boot
  traffic resumed 8.93 seconds after the marker, without USB re-enumeration.
  The factory application then answered as 2.2.8. The configured 16-second
  watchdog started before the five-second rescue window, not at the marker.
- **USB panel 1.2.3:** both controllers returned `01 05 05` to `F2`, and the
  primary returned `1e 80` to `40`. A 960,000-byte six-ink portrait card
  received 235 chunk acknowledgements, matching CRC32 `be95e841` and
  `REFRESHED`. Transfer took 91.60 s from READY; refresh and shutdown took
  another 27.85 s. The observer confirmed upright text, all six labelled
  swatches and continuous diagonals across the seam. Stock 2.2.8 answered
  after the next startup.
- **Wi-Fi 1.2.4:** after verifying stock selection, the trial accepted an
  in-memory station configuration and obtained a DHCP lease. A panel-off
  HTTP probe took 0.52 s. A separate `show` took 8.76 s to fetch and stream
  to the controllers, then 27.73 s to refresh and shut down. Each request
  returned HTTP 200 with 960,000 bytes and CRC32 `9d6cc0a0`, matching an
  independent client. The observer confirmed the new portrait card, its six
  labelled colours and the seam. Two identity queries after restart returned
  stock 2.2.8. The server had one image and the screen was set to portrait;
  a first request before rendering finished returned 503.
- The USB bridge disconnected about 298 seconds after enumeration on the
  panel run. A dark LED alone did not indicate failure: the trial had the
  indicators disabled. Check the port and query `status`.

### Guarded installation

The same unit ran the `-guarded` build from `3ae11f0` (1.2.5). A fresh
console query confirmed slot 1 running, slot 0 VERIFIED, OTA off. Private
provisioning read back the new record. A first pair failed authentication;
a working pair was tested in RAM, saved and verified by reconnecting.

With USB attached, an initial probe and two 45-second hibernations gave
three HTTP 200 replies with the same 960,000-byte payload and CRC32
`9d6cc0a0`. Both subsequent boots reported timer wake and a verified stock
selector. The two check-ins were about 57 s apart, including startup and
network association. No panel power was requested during these checks.

The owner observed the installation refresh. For that request the server
asked for 180 s; the firmware has a 300 s floor. After USB disconnection
the server saw the next 1.2.5 request 348 s after the previous one and
served the same card with the normal schedule. This verifies an unplugged
wake and request, **not** a second visually observed refresh. The unchanged
picture alone cannot prove that. The guarded build was left installed.

No case opening, app-independent recovery, OTA, sleep-current measurement
or installation of the ordinary A/B build was part of these tests.
