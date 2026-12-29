# Bigme F13 — hardware still to verify

Read [hardware facts](hardware_facts.md) first. The following are working
interpretations of the stock code and SDK, not measurements at the pins.

## Recovery and power

- A healthy stock app entering the boot ROM does **not** establish a route
  back there after a fault before UART setup. Do not assume the [F7 replug
  sequence](../bigme_f7/hardware_facts.md) works. Establish repeatable
  application-independent recovery on the particular board first.
- USB session loss could be a host, bridge, power-management or watchdog
  event. Compare idle and continuous sessions with monotonic times, record
  enumeration events and distinguish a partial read from a reset. A long
  successful read does not establish a minimum connection lifetime.
- A verified stock selector followed by a watchdog timeout worked. This says
  nothing about a crash before the selector change. The [XR872 boot-mode
  table](https://github.com/XradioTech/xradiotech.github.io/blob/0e8191eb4b09c4528eb1540c9c5e75cb00723be4/docs/zh_CN/get-started/index.md#L199-L205)
  identifies PB02 and PB03 sampled at reset. The F13 filing shows two
  internal switches, but neither function is established. The
  [F7 Pro button report](https://github.com/shermozle/bigme-f7-pro-firmware/blob/5671d7ebe4ef3eeebdd6368f96878055239a3eaa/docs/hardware.md#L86-L104)
  describes a different board. Do not assume those switch assignments.
- Factory voltage conversion appears to use PA14/ADC4 and a multiplier of
  `295000/110592` mV per count. Compare with the stock voltage reply and a
  meter; do not infer a percentage from the F7's charge curve. Check VBUS,
  charge status and hibernation current with and without the cable.

## Inferred GPIO roles

| Signal | Candidate pin or level |
|---|---|
| Panel enable / reset | PA8 high / PA13 low |
| Clock / MOSI / MISO | PA21 / PA19 / PA20, MSB first |
| Select / select | PA22 / PA7, active low |
| BUSY | PA9 high means ready |
| VBUS / charge state | PA6 / PB2, inputs |
| Red / green indicators | PA12 / PB3, active low |

The SDK evaluation board can assign PB2/PB3 to flash WP/HOLD. Verify the
actual flash routing before driving either. PA20 is **not** F7 USB sense.
Check for a floating MISO: bit 0 set on an all-ones status reply alone cannot
prove the controller answered. Verify both controllers, the different power
offsets, BUSY timing, temperature read, refresh and shutdown against stock.
Simulated GPIO tests establish the driver sequence, not safe voltages.

## Glass and sleep

1. Repeat the successful portrait test across multiple refreshes and cold
   boots. Check both halves and shutdown. Never use a production library for
   colour calibration.
2. Validate portrait and landscape separately. Hokku rotates the landscape
   canvas clockwise. A stock application using the opposite rotation is not
   evidence that portrait needs flipping. No F13 colour correction LUT or
   measured dynamic-range anchors are installed.
3. The guarded profile completed two timer checks and an unplugged request.
   Check distinct consecutive images on battery, KEEP vs DISPLAY, outage
   recovery, long-term drift and actual sleep current. Before any OTA,
   restore and boot stock, recheck protected bytes and reinstall from the
   documented checkout. A first OTA from slot 1 would overwrite stock slot 0.
