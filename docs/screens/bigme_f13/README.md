# Bigme F13 — experimental

**Do not flash a stock frame without a proven way into boot ROM that works
with both applications broken.** This has not been demonstrated on the test
unit. A backup does not help if neither the loader nor the application lets
you write it back.

This is the 13.3-inch, 1200×1600 XR872 frame in [#78](https://github.com/defl/hokku_epaper/issues/78).
It shares the F7's CH340 USB ID, not its flash layout or display. Never use
the F7 or Huessen flasher.

The server package and appliance include `hokku-bigme_f13-<version>.img`.
The same production image is a release asset. In **Flash a screen**, choose
**Bigme F13 · local USB setup** to download it. Only the local F13 tools on
the computer connected to the frame perform USB writes.

[Hardware and flash map](hardware_facts.md) · [OTA results](hardware_facts.md#wireless-updates-in-both-directions) · [Open questions](hardware_guesses.md)

## Safe first steps

1. Keep the original removable card safe. It is **not** the 8 MiB boot flash.
2. Charge the frame. Use a data cable, a host that will stay awake, and no
   other CH340 devices or serial monitors. Identify the port by unplugging
   and reconnecting this frame. Neither pinhole is a reset button.
3. From the repository root, activate a virtual environment and inspect
   the ports and the local tool's operation list:

   ```sh
   python -m pip install -e 'python[test]'
   python -m serial.tools.list_ports -v
   python tools/f13_setup.py --help
   ```

4. Set `PORT` to that port and `BACKUP` to a **new private directory** outside
   the checkout. Start with the factory application awake:

   ```sh
   python tools/f13_setup.py backup --port "$PORT" --backup "$BACKUP"
   python tools/f13_setup.py inspect --backup "$BACKUP"
   ```

   The tool expects stock 2.2.8 and two identical complete reads of the
   supported layout. Preserve both reads, journal and snapshots together,
   including a second protected copy. Dumps and settings can contain device
   identifiers and unencrypted credentials. Do not upload them or raw logs.
5. Cold-boot and verify stock answers again. An unchanged picture proves
   nothing. **Stop here unless independent recovery is established.**

## Why the boot selector matters

The [factory loader](hardware_facts.md#factory-flash-map) repeatedly boots the
VERIFIED selection. An unverified selection tries slot 0 first; it does not
provide a one-shot trial. A valid image can hang after the jump and before
the watchdog or UART rescue code runs.

| Entry | What it proves |
|---|---|
| `--entry stock` (default) | Factory identity and software `upgrade`. |
| `--entry hokku` | Recognised, idle Hokku console and software `upgrade`. |
| `--entry rescue` | The early Hokku hatch acknowledged and ROM answered. Arm before a cold restart; USB re-enumeration can hide the banner. |
| `--entry brom` | An existing ROM session, not how it was reached. |
| `--entry catch` | Only a fresh stock identity, observed USB disappearance and reappearance, ROM handshake and board match count as evidence. |

For the catch route, `status --entry catch` must succeed twice from separate
fresh stock boots. Replugging while still in ROM on battery does not count.
`--recovery external` is an attestation of two actual independent recovery
tests on this unit, not an override for a failed catch. Neither `upgrade`
nor the hatch qualifies. Keep the same port through re-enumeration.

## Building for the bench

Use a clean sibling SDK checkout on an x86-64 Linux host with Docker. The
SDK and object files are shared with the F7; build one variant at a time.

```sh
git clone https://github.com/divadiow/xr872_sdk ../xr872_sdk
git -C ../xr872_sdk checkout 73ca68a513316fd0dee6a5f5c68870b3c52049d1
git -C ../xr872_sdk apply "$PWD"/firmware/bigme_f7/sdk_patches/*.patch
docker build -t hokku-bigme_f13-builder firmware/bigme_f7
HOKKU_TRIAL=1 bash firmware/bigme_f13/build.sh
bash firmware/bigme_f13/build.sh
```

Production writes `firmware/release/hokku-bigme_f13-<version>.img`. Record
the exact SHA-256: builds include a timestamp. The image includes the loader
for the container format; neither installation nor OTA writes the loader.
Keep diagnostics in `firmware/release/trial/`, never in the firmware library.

`HOKKU_TRIAL=1` selects a separate program. It verifies slot 1 is running,
reselects stock, and checks that selection before mapping XIP. Failure enters
ROM. The linked-code check does not cover the reset vector, C runtime, IRQs,
data pointers or ROM callbacks. No diagnostic accepts OTA.

| `HOKKU_TRIAL_MODE` | Behaviour after stock selection |
|---|---|
| `serial` (default) | `status` and `upgrade` only. |
| `watchdog` | Deliberately stalls with the 16 s watchdog armed. Observe the return to stock without pressing power. This tests **after**, not before, selector readback. |
| `panel` | `frame <crc32>` starts a USB transfer. Supply eight hexadecimal digits for the full packed payload. A short or corrupt transfer must not refresh. |
| `network` | RAM-only Wi-Fi via `tools/f13_join.py --port "$PORT"`. `link` checks DHCP; `probe <url>` fetches with the panel off; `show <crc32> <url>` displays a matching fixed image. |
| `guarded` | Persistent installation with different write permissions. See below. |

## USB qualification and guarded return

Use `--port "$PORT" --backup "$BACKUP"` for device operations. Run without
`--write` first. Image operations also take `--image "$IMAGE" --sha256 "$SHA256"`.
A dry run can enter ROM and save local evidence but
does not program flash. After a lost reply **do not retry blindly**: start
a fresh session, inspect the actual selector and contents, and resume only
the same journalled operation and pinned artifact.

- `stage` writes inactive slot 1, header last. Wait for complete readback.
  `activate` rechecks the loader, stock slot 0 and the candidate in a separate
  session before changing the selector. Test a one-boot trial first.
- For persistent activation, `promote`, `refresh-production` or `demote`,
  run `link-check --fast` from **two fresh factory boots** on the same host
  and port. All four 8 MiB reads at 921600 baud must match. Evidence expires
  after 24 hours. It does not replace the independent recovery checks.
- Start each of those writes from a fresh stock session with `--fast`.
  The whole session, including prompts, is limited to 240 s; the operation
  has its own `--budget`. Persistent activation also requires
  `--production-from-stock`. Power cycling restores 115200 baud.
- `rescue-selector` restores only the original selector after verifying the
  factory app and loader. **It cannot recover an overwritten factory app.**

### Guarded installation (experimental)

The `-guarded.img` build can persist credentials and schedule slot 1. It
requires a blank private store and `activate-guarded` confirmation. A cold
boot leaves stock selected and waits at the console. `guard stock` returns
to factory without erasing credentials.

1. `python tools/f13_join.py --port "$PORT" --save-url "$URL"` sends the
   binary provisioning packet. Use a private terminal; never type credentials
   at the echoing console or resend a packet after a timeout.
2. `guard wakecheck` runs three panel-off probes across two 45 s sleeps.
   Wait for `GUARD two wakes passed`. An unexpected restart invalidates it.
3. `guard install` in the same session needs a successful display refresh
   before scheduling sleep. The guarded interval is 300–60,000 s even with
   USB connected. Missing photos keep the picture; failures retry in 30 min.

`promote` replaces the inactive guarded image with production and snapshots
its settings. Activate separately. To reverse a promotion before pairing,
select verified stock and use `demote` with the original guarded image and
hash. This requires recognised settings and the captured journal. Reactivate
separately, then repeat `guard wakecheck` and `guard install`.

## Production profile and A/B enrollment

Use a trusted LAN and an HTTP `/hokku/screen/` URL with a private IPv4
address or DNS name. The XR872 client does not authenticate the server or
verify signatures. A checksum is not proof of origin.

Production imports guarded settings before WLAN startup. For a new frame,
use `python tools/f13_join.py --port "$PORT" --provision-url "$URL"` while
`status` reports `upgrade=ready`. A pending cold boot allows one minute
before fetching. Confirm a fresh dashboard check-in and actual display:
a 404/503 KEEP cannot confirm the first installation with a stock fallback.

The dashboard identifies the station by MAC. Battery readings are in mV,
not a percentage. AUTO sleeps on battery and waits awake on USB. `poll`
requests an ordinary check-in from an idle confirmed frame on USB.
`interactive on` suspends ordinary USB polling, not the first confirmation
fetch. Use `tools/send_frame.py --model bigme_f13` for direct uploads.
A reset clears interactive mode.

### First wireless update

**The first OTA erases the only factory app on the frame.** Even a failed
download can remove it. As on the [F7](../bigme_f7/ota.md#consequence-for-the-ab-slots),
the previous Hokku build becomes the rollback image. Keep the original
backups, prove independent recovery and verify USB rescue, the panel and a
battery wake before accepting the trade-off.

1. Confirmed slot 1 from 1.2.8 onward can report `ota:1, ota_oem:1`. For a
   stock-backed 1.2.7, select verified factory slot 0, use `refresh-production`
   to replace the known inactive build, then activate separately. `pair-slots`
   is an optional local clone, not required for wireless conversion.
2. Keep power stable, a photo eligible and the reviewed image and library
   selection fixed. In **Config → Firmware**, acknowledge factory replacement
   and schedule the update. An ordinary `ota` command cannot give consent.
   The first replacement checks both slots, a 3800–4500 mV reading, consent
   on this poll and a matching download version.
3. Each request signals once. The first OTA writes slot 0; later updates
   alternate. Wait for the poll **after** trial boot. Check the running slot,
   VERIFIED selector and `confirmed_record` agree and `ota_pending_record=-1`.
   Version alone cannot distinguish rollback after a same-version reflash.
   From 1.2.9, `ota_slot` reports the running slot, not the rollback selector.

API: POST `enabled: true` to `/hokku/api/screens/<name>/update`. First
replacement also requires `replace_factory: true`, the displayed `mac` and
selected `target` version. `enabled: false` cancels future signals only.

### Returning from A/B to factory firmware

1. After wireless conversion, reconcile the original controller journal
   using `adopt-ota --entry hokku --fast` with the exact selected, confirmed
   image and hash. `--write` here changes only the host journal and retires
   the guarded-return snapshots.
2. A quarantined peer is not a fallback. `repair-slot` clones the confirmed
   running image to the inactive slot. Use `select-zero` or `select-one`
   for selector repair only with a verified source. Stop if uncertain.
3. With a tested slot 1 selected, `restore-factory` uses its pinned artifact
   and the original backup to reconstruct inactive slot 0. It does not change
   the selector. Separately run `rescue-selector` and verify a stock 2.2.8
   identity reply before `restore` reclaims journalled slot 1 data and private
   settings. Never erase the full chip.

## Related work

- [F7 bring-up](../bigme_f7/reverse_engineering_overview.md) and the shared XR872 transport.
- [Dmitry Novikov's F7 Pro work](https://github.com/tenRabbits/hokku_epaper/tree/ec2701e74259b9c736f1c78ce8d0492a2d442983) on early UART rescue and boot placement ([#83](https://github.com/defl/hokku_epaper/issues/83)).
- [Bigme Studio](https://github.com/devmcage/bigmef13) for the stock data format.
