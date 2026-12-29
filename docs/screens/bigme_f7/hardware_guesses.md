# Bigme F7 — Hardware Guesses

Inferences, estimates, SDK-derived defaults, and unknowns. Nothing here is confirmed on the actual device.
Confirmed findings get moved to [`hardware_facts.md`](hardware_facts.md).

## Platform

- **OS**: Bare-metal RTOS, likely XR Skylark SDK (FreeRTOS-based) — inferred from SoC identity; no Android/Linux on Cortex-M4
- **External flash**: QSPI NOR flash — **confirmed 4 MB Zbit JEDEC 0x5E4016** (moved to facts). Boot partition code also contains drivers for Puya P25QXXH and XTX XT25WXXB flash chips — inferred that the same firmware binary supports multiple hardware variants.
- **USB port**: confirmed present with CH340 USB-to-serial (VID 1A86:7523, COM6); exposes UART0 at 115200 baud — confirmed working for boot log capture.

## GPIO Map

All pin assignments below are XR872AT SDK defaults. The device vendor may use any GPIO for any function. Treat as starting points for probing only.

| GPIO | Expected Function | Basis |
|------|------------------|-------|
| PB0 | UART0_TX | SDK default (primary) |
| PB1 | UART0_RX | SDK default (primary) |
| PA12 | RED LED output | Confirmed — see [`hardware_facts.md`](hardware_facts.md#leds) (colour assignment still inferred) |
| PB3 | GREEN LED output (SWD_SWDCLK repurposed) | Confirmed — see [`hardware_facts.md`](hardware_facts.md#leds) (colour assignment still inferred) |
| PA20 | USB/charge detect input | Polled with compare-to-zero at 0x002CD0; HIGH = USB present (unconfirmed polarity) |
| PB2 | SWD_SWDIO (possibly repurposed) | SDK default (secondary SWD — preferred to avoid UART conflict) |
| PB4 | FLASH_MOSI | XR872AT hardware-fixed |
| PB5 | FLASH_MISO | XR872AT hardware-fixed |
| PB6 | FLASH_CS | XR872AT hardware-fixed |
| PB7 | FLASH_CLK | XR872AT hardware-fixed |

Display SPI pins — confirmed from boot partition disassembly 2026-06-06 (moved to facts):
PA9=BUSY (input), PA19=MOSI/DC, PA21=SCLK, PA22=CS (active low), PA13=RST, PB17=POWER_EN.
Remaining unknown: what PA8/PA15/PA16 (held static by the OEM) actually control.

## UART / Boot Protocol

From XR872AT SDK documentation unless noted:

- UART0 boot log baud: 115200
- **921600 baud NOT supported** on this device hardware — confirmed 2026-06-12; BROM operations work at 115200
- PhoenixMC flash tool claims 921600 — does not apply to this unit
- ~~ROM download mode trigger: send `"upgrade"` + 50×`'U'` over UART0 → `"OKBOOM"`~~ — **DISPROVEN
  2026-06-13.** Flooding `"upgrade"+0x55` at the bootloader during boot gets no response; the only
  working `upgrade` trigger is the firmware *console* command (see BROM/Recovery in
  [`hardware_facts.md`](hardware_facts.md)). Whether a boot-strap pin can force BROM is untested.
- ~~No hardware boot pin required~~ — unverified; with no software BROM entry left on a bricked
  unit, a boot-strap pad may be the only non-SPI-clip recovery. Needs PCB probing.

## Custom-firmware XIP crash (root cause TBD)

> **Worked around.** The `platform_init_level0` override in `firmware/common/xr872/hokku_app.c` now
> sets the bias per slot (`0x13040 + boot_seq * 0x179000`) and the firmware boots from either
> slot ([`custom_firmware.md`](custom_firmware.md)). Why the stock SDK path leaves it 0 is
> still unconfirmed; the notes below are the original investigation.

Our custom firmware crashes in `platform_init_level1` (MemManage IACCVIOL, PC=0x40000000) because
the XIP cache bias (`OPI_MEM_CTRL->BIAS_ADDR0`, see facts) is left at 0 instead of our app_xip
offset `0x13040`, so VMA 0x470534 maps to flash[0x70534] = wrong code. **Why the stock SDK path
leaves it 0 is not yet confirmed** — by static analysis `platform_xip_init` → `HAL_Xip_Init` should
program it correctly for our valid AWIH header chain. Leading hypothesis: we build with the generic
`xr872_evb_ai` board config (flash 96 MHz + EVB read mode) rather than Bigme's, giving a wrong XIP
read mode/clock for the Zbit part; alternatively `image_get_section_addr` fails before the console
UART is up (its error print would be lost — consistent with the silent-then-crash boot capture).
Current fix (`firmware/common/xr872/hokku_app.c`, a `platform_init_level0` override that hardcodes the offset
and force-writes `BIAS_ADDR0`) is **unverified** — needs a SPI-clip flash+observe loop to confirm.

## SWD / JTAG

From XR872AT datasheet — not verified on this device:

- Secondary SWD: PB2 (SWDIO), PB3 (SWDCLK) — preferred over PB0/PB1 which are shared with UART0
- JTAG: PB0(TMS), PB1(TCK), PB2(TDO), PB3(TDI)
- 3.3V logic, standard ARM SWJDP — J-Link / DAPLink / OpenOCD should work

## LED and Charge Detection

Source: disassembly of `01_boot_payload.bin` (SRAM-loaded, OEM app code), 2026-06-12.

### LED pins

**Moved to [`hardware_facts.md`](hardware_facts.md#leds)** (2026-07-28): PA12 and
PB3, both active HIGH, and the OEM's resume/suspend/set functions.

Still inferred, not measured:
- the **colour assignment**. PB3 carries the ready/connected role and PA12 the
  busy/OTA role in the OEM call sites, which is where green/red comes from.
  Swapping is a one-line change in `led.c`.
- **what actually lights the green LED.** The stock board config's flash pinmux
  leaves PB3 driven HIGH, which looked like the cause; claiming the pin back in
  firmware 1.2.9 changed nothing observable (lit while awake, dark in hibernation,
  before and after). See the facts entry for the full reasoning.

PB3 is also the SDK-default SWD_SWDCLK pin (PB3 = SWDCLK). The OEM repurposes it as LED; SWD is presumably non-functional in production firmware.

### Charge detection

- **PA20** (GPIOA pin 20) — USB/charge detect input, polled at 0x002CD0 in a loop
- Logic: `HAL_GPIO_ReadPin(PORT_A, PIN_20)` result compared to zero; non-zero (HIGH) branches to a different code path — interpreted as USB present
- **Polarity unconfirmed**; if green/off is inverted after first flash, flip `GPIO_PIN_HIGH` → `GPIO_PIN_LOW` in `led_usb_present()` in `firmware/bigme_f7/led.c`
- The boot log shows `HAL_ADC_Init success!!` — ADC is likely used for battery voltage measurement, not for USB detect (USB detect appears to be a simple GPIO)
- ~~The OEM firmware uses wakeup IO 2 for charge-triggered wakeup from deep sleep; this likely maps to PA20 via `WakeIo_To_Gpio()`~~ — **superseded 2026-07-27.** The OEM arms **wakeup IO 6**, and on this chip (arch v2) `WakeIo_To_Gpio(6)` *is* PA20, so the charge-wake conclusion was right but the IO index was wrong. Moved to facts (→ `hardware_facts.md` "Wakeup IOs")

## Power button

**Resolved 2026-07-28 — moved to [`hardware_facts.md`](hardware_facts.md) ("Power button").**
Measured with a throwaway GPIO-probe firmware: no free GPIOA pin moves when the button is
pressed, in either polarity. It is a hardware power latch the SoC cannot see. The hypothesis that lived here
(latch, press-on/hold-off in hardware) was correct.

## Secure Boot

Almost certainly disabled. Consumer picture frame, no public evidence of signed firmware requirement. eFuse state unknown until device is accessed.

## Display

Controller, image format, and SPI pins are now fully confirmed — see [`hardware_facts.md`](hardware_facts.md) and [`display_driver.md`](display_driver.md).

Remaining unknowns:
- **Panel part number**: Likely GDEP073E01 or equivalent 7.3" Spectra 6 module — not confirmed
- **Image transfer**: Confirmed from disassembly (2026-06-06). `pictureUrl` HTTP response is raw 4bpp (192000 bytes, no header). The device streams HTTP body bytes directly to EPD via SPI with no intermediate decode step. No JPEG decoder exists.
