# Bigme F13 — experimental, not ready to install

**Do not flash either image on a stock frame.** There is no demonstrated
app-independent recovery route on the test unit. A valid image that hangs
before early recovery can leave the frame unable to start either application.
A second slot and a good backup are not sufficient to get back in.

One unit returned to stock after four temporary builds, then ran the guarded
installation. It displayed correct six-ink portrait cards over USB and Wi-Fi,
passed two timer checks and contacted the server on battery. These were
supervised operations with explicit acceptance of the pre-guard risk, **not** a successful
independent recovery or a field test of the public installer. See the
[measurements](hardware_facts.md#supervised-trials).

This port tracks [#78](https://github.com/defl/hokku_epaper/issues/78).
It targets the 13.3-inch XR872 frame, not the F7, F7 Pro or a Huessen.
See [measured facts](hardware_facts.md) and [the remaining bench checks](hardware_guesses.md).
The web UI asks which Bigme model is attached; scanning does not send an
identity query. A requested F7 flash checks for a stock reply and refuses an
F13. CI compiles this target but does not ship it in the appliance.

## Safe first steps

1. Back up the removable card with the power off. Use a working copy and
   store the original safely. The card is **not** the boot-flash backup.
2. Use a data cable, a charged battery and a computer that will not sleep.
   Disconnect other CH340 devices and close serial monitors. In an activated
   Python environment with `pip install -e 'python[test]'`, run from repo root:

   ```sh
   python -m serial.tools.list_ports -v
   python tools/f13_setup.py --help
   ```

3. Identify the port by unplugging and replugging this frame. With stock
   firmware awake, use a **new** private folder outside the checkout:

   ```sh
   python tools/f13_setup.py backup --port "$PORT" --backup "$BACKUP"
   python tools/f13_setup.py inspect --backup "$BACKUP"
   ```

   Stock entry requests download mode; the image on the panel may not change.
   The backup is two complete reads of the 8 MiB NOR. Keep both protected.
   Raw flash, console output and photos can contain private data. Do not post
   them. If a session ends early, a partial read is not a backup. Reconfirm
   the device and its mode before doing anything else.
4. Return to stock and verify a fresh identity reply. A stale picture is not
   proof. Stop here until recovery independent of **both** applications is
   proven. Never substitute F7 tools or a full-chip erase.

## Building for the bench

Use Docker and a fresh, sibling SDK checkout on a supported x86-64 Linux
builder. The SDK and its object files are shared across builds. Do not run
builds in parallel in one checkout.

```sh
git clone https://github.com/divadiow/xr872_sdk ../xr872_sdk
git -C ../xr872_sdk checkout 73ca68a513316fd0dee6a5f5c68870b3c52049d1
git -C ../xr872_sdk apply "$PWD"/firmware/bigme_f7/sdk_patches/*.patch
docker build -t hokku-bigme_f13-builder firmware/bigme_f7
HOKKU_TRIAL=1 bash firmware/bigme_f13/build.sh
bash firmware/bigme_f13/build.sh
```

All trial images go under `firmware/release/trial/`, not in the OTA library.
The default exposes only `status` and `upgrade`. Its five-second UART hatch precedes
flash initialisation. It requests ROM on reset, starts a watchdog and checks
that it was selected as VERIFIED slot 1. It must read back VERIFIED slot 0
before clearing the reset request and mapping XIP. A guard failure requests
ROM rather than continuing to the application. A timeout after verified
stock selection returned to stock. Persistence of the ROM request during
a timeout **before** stock reselection has not been demonstrated.
The linked-code check walks the main task through early init, not the reset
vector, C runtime, IRQs, data pointers or ROM callbacks.

With `HOKKU_TRIAL=1` three additional, separate diagnostic builds are available:

- `HOKKU_TRIAL_MODE=watchdog` leaves the existing 16-second guard running
  after verifying that the selector reads stock again. It deliberately stops
  making progress. Capture the UART from cold boot, do not press the button,
  and verify that the OEM identity returns. This tests timeout **after** the
  selector write, not recovery from a fault before that write.
- `HOKKU_TRIAL_MODE=panel` stays idle until an explicit USB `frame <crc32>`
  command. The argument is eight hexadecimal digits, the IEEE CRC32 of the
  entire packed payload. The command checks the fallback again, then powers
  the panel. Use the `READY` / `K` / `DONE` / `REFRESHED` protocol. A short
  upload or mismatched CRC must not refresh. This diagnostic expects the
  CRC in the first command, without the production negotiation below.

- `HOKKU_TRIAL_MODE=network` enables the radio with RAM-only settings. No
  automatic poll or display. Send only `join` followed by LF. After `JOIN READY`
  send one 102-byte binary packet immediately: one byte each for SSID and
  passphrase length, SSID (1–32 bytes) padded with zeros to 32, passphrase
  (8–63 bytes) padded to 64, then little-endian IEEE CRC32 of the first 98
  bytes. Use a private, non-logging serial connection. Never type credentials
  at the console or resend after a timeout; normal console input echoes.
  `link` reports DHCP readiness. `probe <url>` checks a full LAN response
  without powering the display. `show <crc32> <url>` streams a second
  response to the controllers, but refreshes only if the exact byte count and
  CRC match. Use a single fixed image, not a rotating selection. CRC checks
  transfer integrity, not server identity. Use a trusted LAN only.

No trial enables OTA. Obtain separate approval before powering the panel.

### Guarded installation (experimental)

`HOKKU_TRIAL=1 HOKKU_TRIAL_MODE=guarded` builds a separate `-guarded.img`.
It retains the trial's early stock selection and OTA exclusion, but **can
write settings and schedule another slot 1 boot**. Activation requires the
production gate, `activate-guarded` confirmation and a blank private store.
This is not a substitute for independent recovery. Do not use an older
installer that reports it as a one-boot trial.

On a cold boot it waits for USB commands with stock already selected.
`guard stock` restarts into the factory app without deleting settings. A
power cycle during a scheduled sleep boots the guarded console; another
power cycle after stock selection returns to the factory app. Neither
operation erases credentials.

1. Run `python tools/f13_join.py --port "$PORT" --save-url "$URL"` on
   a private terminal. Omit `--save-url` for a RAM-only join. The persistent
   command `guard save <url>` accepts the same binary handshake as `join`,
   but stores the WLAN credentials and server URL **unencrypted** in the
   sector at `0x500000` after checking the packet. A readback checks the
   write. Use only a trusted LAN, a trusted serial host and a network whose
   credentials may remain on the frame. A torn write can require reprovisioning.
2. `guard wakecheck` uses the saved settings for three panel-off probes:
   now and after each of two 45-second sleeps. Only verified timer boots
   advance the test. The sector at `0x501000` records progress. A successful
   check ends at the console with stock selected. Check for `GUARD two wakes
   passed` before continuing. An unexpected cold restart requires a fresh check.
3. `guard install` in that same session requests a real display update. Only a
   successful refresh and verified settings write permit the first scheduled
   sleep. Automatic timer wakes use the server interval, bounded to 300–60,000 s.
   Missing images and conversion delays keep the picture; failures retry in
   30 minutes. A timer setup or suspend failure leaves stock selected or enters
   recovery if that cannot be verified. Recheck `status` after an interruption.
   Daily mode has no USB-awake override: a connected cable does not prevent sleep.

The guarded path never writes the factory application or stock sysinfo. Its
installer journal permits cleanup only of its own two settings sectors and
journalled slot 1 data. Restore only after confirming a factory boot.

The production build is `firmware/release/hokku-bigme_f13-<version>.img`.
Keep all images out of deployed servers during bring-up. Record the exact image
hash, not just the filename: builds include a timestamp. The factory loader
in the `.img` is part of the container format and is **not** written.

Host tests (no board, SDK or serial port required):

```sh
for dir in common/all/test common/xr872/test bigme_f7/test/host bigme_f13/test/host; do
    cmake -S "firmware/$dir" -B "firmware/$dir/build" &&
    cmake --build "firmware/$dir/build" &&
    ctest --test-dir "firmware/$dir/build" --output-on-failure || exit 1
done
pytest python/tests/test_{bigme_f13_display,bigme_f13_firmware,f13_bootstrap,xr872_identity,xr872_transport}.py
pytest tools/tests/test_send_frame.py
```

## Production profile and A/B enrollment

The production application uses the shared F7 polling, scheduling, status,
error display, USB interactive mode and confirmation logic. This is not the
one-boot diagnostic or the 1.2.5 guarded profile. Its Wi-Fi station identity
allows the dashboard to rename the screen. Battery readings are millivolts;
the F7 percentage curve is not calibrated for this cell.

- Use a trusted network and an HTTP `/hokku/screen/` endpoint, either a
  private IPv4 address or a DNS name. The client does not authenticate the
  server or sign updates. A valid image marker or checksum is **not** proof
  of origin. Do not expose this service to untrusted clients.
- For an unprovisioned unit, use `python tools/f13_join.py --port "$PORT"
  --provision-url "$URL"` at the production console. The binary handshake
  avoids UART echo. Success means both records were read back, not that the
  station connected. Confirm a new dashboard check-in, not a retained image.
  Settings are not encrypted. An explicit replacement retires old guarded
  credential fields, but historical SDK records may remain until erased.
- An existing guarded installation must first restart into verified factory
  firmware. `promote` requires its original backup pair, journal, exact
  staged guarded image and intact v1 settings. It replaces only slot 1;
  use a separate `activate --production-from-stock` session afterward.
  Production imports the guarded record without typing credentials again.
  The first boot may update the private settings, perform network requests,
  power the panel and change the boot journal. Do not activate unattended.
- A pending image keeps the other slot selected until a complete successful
  refresh or a scheduled 404/503 KEEP. Failed first contact gets three
  attempts five seconds apart. Check `status` for the selected and running
  slot, confirmation and OTA eligibility. Reboot and exercise early rescue
  before treating the image as a fallback. A cold boot resumes service;
  it no longer holds at the guarded console. `interactive on` pauses normal
  polling on USB. Change network or power settings with `cfg` and `cfg save`.
- Production gives a pending cold boot one minute for setup before its first
  fetch. A busy console refuses `upgrade`; retry `status` until it reports
  `upgrade=ready`. The early rescue hatch is separate. For direct USB display,
  `tools/send_frame.py --model bigme_f13` answers `FRAME CRC32 REQUIRED`
  with `frame <crc32>`. Invalid ink, short uploads and bad CRCs never refresh.

**Converting to A/B removes the onboard factory copy.** Before this step
prove independent recovery on the actual unit, keep two matching full stock
reads and an off-device copy, and verify the exact production image on USB
and battery. Use `pair-slots` only after the boot and recovery tests, not
as an installation shortcut. It compares the selected slot 1 to the pinned
image, checks the confirmation record, then replaces the factory application
with the same image, header last. The loader and selector are not written.
Only after both slots contain production images can the firmware accept a
manual or server update. The first poll of an update reports a trial. Wait
for a second, confirmed check-in before considering it installed.

A failed write or rollback can quarantine the peer. `status` then reports
degraded operation: OTA is disabled, even if that peer still has a valid
checksum. With a paired journal and a verified confirmed source, use
`repair-slot` with the **running** image to clone it into the inactive slot.
This is a separate destructive operation, not an automatic retry. If the
selector is torn, first use `select-zero` or `select-one` for the confirmed
image. Never select a rejected image. If confirmation cannot be established,
stop and preserve both slots and the original backup.

For all local transitions supply `--backup`, `--port`, `--image` and its
`--sha256`. Start without `--write`; use the exact same inputs to resume
an interrupted operation. Use `--fast` only after proving an error-free
read at 921600 baud. A changed baud rate resets on a power cycle.

### Returning from A/B to factory firmware

Use the exact current **slot 1** artifact. With two known good images,
`select-one` can reselect a verified slot 1 before `restore-factory`.
The latter validates the original backup and rewrites only the inactive
slot 0, not the selector. Run `rescue-selector` separately, verify that
stock 2.2.8 actually replies, then `restore` for journalled slot 1 data
and the private settings. Unexpected or partial images are not proof of
ownership: stop on any discrepancy. No full-chip erase or bootloader write.

## Why the boot selector matters

The SDK loader is not an A/B boot manager with a one-shot flag. On this
layout selecting an unverified slot 1 starts slot 0. Selecting VERIFIED slot 1
can start slot 1 **on every reset**. The trial's first job is to put stock
back in charge before proceeding. No application code, watchdog or UART hatch
can guarantee recovery from a fault before that code runs.

Treat data transfer, activation, rescue and cleanup as separate operations.
An interrupted write has an **unknown** outcome even when the host received
no acknowledgement. Re-establish the transport read-only and inspect the
actual flash. Never erase a slot just because a previous command returned an
error. Verify the factory app running before reclaiming any trial sectors.
After A/B enrollment, reconstruct slot 0 before using `rescue-selector`.

### Host operations and recovery

Use `python tools/f13_setup.py <operation> --backup "$BACKUP"` from this
checkout. Only `inspect` is offline. All other operations need `--port "$PORT"`.
Without `--write`, the tool may enter download mode, read flash and save local
evidence, but will not erase or program the device. Use a dedicated, private
backup directory per unit. Keep the host journal and staged image with the
original pair; don't reuse them with another frame.

| Operation | Scope and stop conditions |
|---|---|
| `inspect` | Verify the two copies and the factory layout. Supply `--image` with `--sha256` to check an exact build offline and see the staging range. |
| `status` | Compare identifiers, read the live selector, slot 1 header and private store. Does not establish the integrity of the whole running image. |
| `stage` | Slot 1 only. Journal the sectors before programming, read each back, leave the SRAM header block until last. A time-budget stop is **not** a completed stage. Check status in a new session before resuming the identical image. |
| `activate` | Separate decision and session. Recheck all of stock slot 0, the loader, the candidate and the selector. Only then replace the 4 KiB selector at `0x180000`. Production requires an additional gate; do not enable it for initial bring-up. |
| `rescue-selector` | With an intact matching factory loader and slot 0, restore only the selector from the backup if it is blank, torn or points to slot 1. No effect if already pointing to stock. |
| `restore` | **After observing a stock boot**, remove only journalled candidate sectors. A production activation can also require clearing the separate 20 KiB Hokku store. Never restores a replaced slot 0. |

The default `--entry stock` requires the OEM identity before requesting
`upgrade`. `--entry brom` expects an existing ROM session. Neither counts as
independent recovery. To evaluate `status --entry catch`, **start from a fresh
awake stock boot each time**. The tool must see the stock reply, lose the
port, regain it, and verify ROM communication and the backed-up board data.
An already-running ROM on battery can survive a USB replug. Never count that
as a catch. Repeat on two separate starts before considering staging. An
external recovery declaration is an operator attestation, not a test; it
requires a working independent route demonstrated twice on this exact unit.
Neither a software `upgrade` nor the early hatch qualifies.

`--entry rescue` listens for the early Hokku acknowledgement across port
re-enumeration and then verifies the ROM handshake. `--entry hokku` checks a
running Hokku console's model before requesting `upgrade`. Neither is
independent of Hokku. Keep the same OS port name during a catch. If the port
changes, the connection drops, or the evidence conflicts, **stop**, reconnect
read-only and determine the actual selector before deciding what to do.

## Related work

- [F7 bring-up](../bigme_f7/reverse_engineering_overview.md) and the shared XR872 transport.
- [Dmitry Novikov's F7 Pro port](https://github.com/tenRabbits/hokku_epaper/tree/ec2701e74259b9c736f1c78ce8d0492a2d442983) and [#83](https://github.com/defl/hokku_epaper/issues/83): early UART rescue, linked boot-path checking and an example of why USB entry varies by model.
- [Bigme Studio](https://github.com/devmcage/bigmef13) for the stock F13 data format. The Hokku application uses the shared server protocol, not Bigme's cloud or transfer service.
