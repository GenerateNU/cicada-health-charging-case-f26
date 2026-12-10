# Cicada charging-case firmware

Zephyr firmware for the CHG_CASE board: STM32G030F6P6, 32 KB flash and 8 KB RAM. The case supplies protected 5 V to the retainer, receives its status over UART, and controls the lid's RGB LEDs and UV-driver enable. This is a research prototype.

This README describes the integration snapshot reviewed on **December 10, 2026**. Check the mode switches before reproducing a test.

## Results and current configuration

Dennis confirmed retainer charging, actual UART battery levels received and displayed on the status LEDs, and USB-C source-current detection. The UV driver switched ordinary LED substitute loads on and off, and opening the lid turned them off. The UV-C LEDs did not arrive in time, so UV-C operation and cleaning performance remain untested.

The companion iOS app also received, displayed and saved real retainer measurements over BLE. That link runs between the retainer and phone; this case firmware has no BLE radio.

The case now runs the normal UART-driven state machine. The simulated charging sequence and its demo-only LED pattern have been removed; battery and BLE indications use the retainer status frames.

| Switch | Current value | Effect |
|---|---:|---|
| `LISTEN_ONLY` | `0` | When enabled, logs RX with charging and UV off; takes priority over other modes |
| `CHG_PULSE` / `CHG_HOLD` | `0` / `0` | Bench-only power cycling or held power with IMON logs; bypass normal guards |
| `IDLE_VIN_ON` | `1` | In the normal state machine, holds 5 V on in IDLE instead of probing; normal guards still apply |
| `SKIP_IDLE_GATE` | `0` | Normal USB-C source gate remains enabled |
| `SKIP_CLEAN` | `1` | Skips CLEAN and proceeds to DONE; lid initialization failure only warns |
| [`UV_HW_ENABLED`](app/src/hw.c) | `0` | Leaves PA11 low; `uv_set()` records the requested state without driving the UV output |

Keep `LISTEN_ONLY`, `CHG_PULSE` and `CHG_HOLD` disabled for normal operation. Set `IDLE_VIN_ON=0` for periodic presence probes. Restoring UV output requires both `UV_HW_ENABLED=1` and `SKIP_CLEAN=0`, plus the interrupted-cycle work described under [Remaining work](#remaining-work).

## Build, flash and monitor

The [west manifest](west.yml) selects Zephyr **v4.3.0**. Install the Zephyr SDK, OpenOCD, and a serial terminal such as `tio`. Connect an ST-Link to J6 and a 3.3 V UART adapter to J8.

```sh
west init -m https://github.com/GenerateNU/cicada-health-charging-case-f26 cicada-ws
cd cicada-ws
west update
west zephyr-export
pip install -r zephyr/scripts/requirements.txt
export APP="$PWD/cicada-health-charging-case-f26/app"
west build -p -b chg_case -d build "$APP" -- -DBOARD_ROOT="$APP"
west flash -d build --runner openocd
tio -b 115200 /dev/cu.usbserial-XXXX
```

A fresh build on December 10 passed with the installed Zephyr 4.3.2 and SDK 0.17.4: 28,940 B flash (88.32%) and 5,192 B RAM (63.38%). This checks compilation, not hardware behavior; the manifest-pinned 4.3.0 environment was not re-tested.

Repeat a pristine build after changing board definitions or configuration. `west flash -d build --runner openocd` rebuilds and flashes subsequent edits. Use `west debug -d build --runner openocd` for GDB.

Always build for `chg_case` with `BOARD_ROOT`. A `weact_stm32g030_core` build drives different board nets. Specify OpenOCD explicitly: [`board.cmake`](app/boards/chg_case/board.cmake) currently defaults to STM32CubeProgrammer, and its J-Link device string still names another MCU.

## Code map

[`main.c`](app/src/main.c) initializes UV, lid sensing, charge output/current sensing, USB-C ADC channels, LEDs and UART, then calls `sm_run()`. The main thread consumes the event queue at priority 5, the UART thread parses frames at priority 4, and the LED thread draws patterns at priority 6.

| File | Responsibility |
|---|---|
| [`states.c`](app/src/states/states.c), [`states.h`](app/src/states/states.h) | State machine, timers, source/current guards, bench/demo switches |
| [`events.h`](app/src/events.h) | Queue event types; UART, lid and timer producers post to one consumer |
| [`uart.c`](app/src/uart/uart.c), [`uart.h`](app/src/uart/uart.h) | RX buffering, seven-byte status-frame parser, checksum and field definitions |
| [`chg_pins.c`](app/src/chg_pins/chg_pins.c), [`chg_pins.h`](app/src/chg_pins/chg_pins.h) | J5 power enable, ADC sampling and current calibration |
| [`led_fx.c`](app/src/led_fx/led_fx.c), [`led_fx.h`](app/src/led_fx/led_fx.h) | Four-LED patterns, battery gauge and animation thread |
| [`lid_sense.c`](app/src/lid_sense/lid_sense.c), [`lid_sense.h`](app/src/lid_sense/lid_sense.h) | PA0 edge interrupt, immediate UV-off request, 5 ms debounce and lid events |
| [`usbc_sense.c`](app/src/usbc_sense/usbc_sense.c), [`usbc_sense.h`](app/src/usbc_sense/usbc_sense.h) | CC1/CC2 ADC readings and advertised source-current classification |
| [`hw.c`](app/src/hw.c), [`hw.h`](app/src/hw.h) | PA11 UV-enable abstraction and lid check; output currently stubbed off |
| [`chg_case.dts`](app/boards/chg_case/chg_case.dts) | Pin mapping, ADC channels, clocks, UARTs and SPI LED configuration |
| [`prj.conf`](app/prj.conf), [`CMakeLists.txt`](app/CMakeLists.txt) | Enabled Zephyr features and compiled modules |

## Hardware interfaces

| Interface | MCU pin | Connection / behavior |
|---|---|---|
| Debug console | PA2 / PA3 | USART2, J8, 115200 baud |
| Retainer status | PB7 | USART1 RX only, J5 pin 1, 115200 baud |
| Charge enable | PB0 | `EFUSE_CHG_EN`, active high; U6 TPS259631 supplies J5 pin 3 |
| Charge current | PA12 | ADC1 IN16, `CHG_IMON`, U6 ILM via R18 3.83 kΩ |
| Lid Hall | PA0 | `LID_HALL_N`, active low; logical `1` means closed |
| USB-C CC | PA5 / PA6 | ADC1 IN5 / IN6 through the USB-C breakout on J9 |
| UV enable | PA11 | `UV_PWM` net; current code uses GPIO on/off, not PWM |
| Status LEDs | PA7 | SPI1 MOSI → level shifter → J1 → four WS2812 LEDs |
| Hardware fault lines | PA4 / PB3 | `USB_FLT_N` / `CHG_FLT_N`; declared in devicetree but not handled by firmware |
| Device Hall | PA1 | Present on the PCB but unused; firmware detects presence from valid UART frames |

The schematic includes **R16, a 100 kΩ charge-enable pull-down**. A comment in `chg_pins.c` says there is no external pull-down; that conflicts with the schematic. Trust the schematic, then inspect the assembled board before making a startup-state claim. Early initialization also drives PB0 and PA11 low before `main()`.

Some TSSOP20 pads share port names: pad 1 is PB7/PB8, pad 15 is PB0/PB1/PB2/PA8, and pad 20 is PB3–PB6. Configure only one port per shared pad. LSE is disabled in devicetree because nothing uses it and waiting for a cold-starting crystal could hang boot; the MCU uses HSI through the PLL at 64 MHz.

## Normal state machine

The normal path is `IDLE → DOCKED → SYNC → CHARGE → CLEAN → DONE`, with ERROR handling faults. DOCKED can go directly to CHARGE when BLE stays off for 30 s and recent frames confirm presence. SYNC also leaves for CHARGE after transfer completion, a BLE error, or a 300 s timeout.

With `IDLE_VIN_ON=0`, IDLE applies 5 V for 1 s every 5 s so a retainer can power up and report. A valid frame enters DOCKED. Charging power stays on through DONE; removal comes from missing frames, not the unused Hall input. The link timeout is 30 s in DOCKED/SYNC/CHARGE and 15 s in CLEAN/DONE. Only a UART `CHG_FULL` status indicates full charge; low current alone never does.

Main-thread polling reads CC and IMON every second; it serializes access to the shared ADC. Normal guards trip after three no-source/ADC-error polls or two overcurrent polls. The configured current threshold is 30 mA, capped at 80% of the advertised source rating. These software checks do not replace the eFuse protection. ERROR cuts charge power for case power faults but keeps it on for wearable/link/lid faults when it was already on.

CLEAN contains a 120 s timer, although `SKIP_CLEAN=1` currently bypasses it. The lid ISR requests UV off before the debounce or event queue; the hardware Q1 lid gate provides a separate power cutoff. With the UV stub enabled, an `ON` log describes a request, not light output.

## Retainer UART

[`uart.h`](app/src/uart/uart.h) defines the seven-byte retainer-to-case frame:

| Byte | Meaning |
|---:|---|
| 0 | Sync `0xA5` |
| 1 | Version; checksum-covered but not currently rejected by version |
| 2 | Battery enum `0..4`, representing 0/25/50/75/100% |
| 3 | Charge enum: not charging, charging, full, error |
| 4 | BLE enum: off, init, advertising, connected, transferring, transfer complete |
| 5 | Error bitmask: AFE, flash, PMIC, BLE, watchdog reset |
| 6 | Low byte of `crc16_ccitt(0xFF, &frame[1], 5)` |

The interrupt copies bytes to a 32-byte ring buffer; the UART thread validates frames and posts `EVT_FRAME`. It checks battery and charge ranges, resynchronizes after bad frames, and maps a PMIC error bit to `CHG_ERROR`. Unknown BLE values use the slow-blue pattern. `UART_DEBUG` logs raw bytes and decoded frames for protocol debugging.

## Status LEDs

Call `led_set(pattern)` to change the state indication without blocking the state machine. The LED thread runs the animation; a new pattern can wait until the running cycle ends, up to about 3 s. `bounce()` and `battery_charging()` still block their own caller.

| Pattern / API | Behavior |
|---|---|
| IDLE | White bounce |
| BLE init / advertising / connected / transferring | Slow blue blink / fast blue blink / solid blue / blue bounce |
| CHARGE | Orange battery gauge using the received battery enum in normal mode |
| CLEAN / DONE / ERROR | Cleaning pattern / ready pattern / red error pattern; colors and timing live in `led_fx.c` |
| `battery_show(pct, color)` | Static gauge; 0% off, then one LED per 25% band |
| `battery_charging(pct, color)` | Fill, hold and fade cycle of about 3 s |
| `update_color(colors)` / `bounce(...)` | Raw colors or a traveling glow |

`LED_HEX(0xRRGGBB)` creates a color. `battery_show(0, LED_HEX(0))` turns the strip off. WS2812s retain their last color through MCU reset, so turn them off explicitly. SPI1 must remain half-duplex; full-duplex waits for RX that this wiring does not provide.

## Charge current and USB-C sensing

U6 switches and protects the 5 V rail; it does not regulate the output voltage. `chg_init()` starts the charge output off, `chg_set(on)` controls it, and `chg_is_on()` reports the requested state. `chg_imon_raw100()` averages 1000 ADC samples and returns hundredths of a count. Convert that value with `chg_imon_mv()` or `chg_imon_ua()`.

IMON only works while the output is enabled. Disabled readings sit near 1–2 counts regardless of the load, and `chg_imon_ua()` returns zero while off or below its offset floor.

### Recorded calibration, November 30, 2026

A meter in series with a resistive J5 load supplied these readings. The LED state was not recorded for each point.

| Condition | Meter current | Raw ADC counts |
|---|---|---|
| Output disabled | n/a | 1–2 |
| Enabled, J5 floating | 0 mA | 9–10 |
| Enabled, load | 5.00 mA | 11 |
| Enabled, load | 7.25–7.5 mA | 14–15 |
| Enabled, load | 96–100 mA | 291–302 |

The fit uses 5 mA at raw 11 and 98 mA at raw 297, about 0.33 mA/count, with values below raw 11 clamped to zero. It reads about 1.2 mA low near 7.4 mA. Edit `CAL_*` in [`chg_pins.c`](app/src/chg_pins/chg_pins.c) to recalibrate.

The existing bench notes record about 25 mV of LED-related shift on CHG_IMON, equivalent to roughly 10 mA with this calibration. Repeat calibration with LEDs off and check the effect at the retainer's actual load. The datasheet-specified IMON range recorded in these notes is 0.125–2 A; all listed calibration loads fall below it. Below about 5 mA, the offset prevents a useful distinction between a small load and no load.

[`usbc_max_ma()`](app/src/usbc_sense/usbc_sense.c) uses the higher CC reading and returns `0`, `500`, `1500` or `3000` mA, or a negative ADC error. Its thresholds are 200, 660 and 1230 mV. The 500 mA result is the firmware's conservative default-USB category, not a measurement of source capacity. This reads Type-C current advertisement; it does not negotiate USB-PD.

## Remaining work

Before enabling CLEAN, track interruptions explicitly so its timer cannot mark an interrupted UV cycle complete, and give the waiting-for-lid state a distinct indication. Test the actual UV-C load when available; substitute LEDs do not establish UV-C current, temperature or cleaning performance.

Handle the active-low PA4/PB3 hardware fault inputs; their current devicetree flags say active high. Add a 30–50 mA calibration point and repeat the low-current measurements with LEDs off. Review the bench flags for the intended operating mode, then test the full normal sequence and failure paths.

Build cleanup remains: add `BOARD_ROOT` in CMake, rename `project(blinky)`, make the intended flash runner the default, and correct the J-Link device string. Keep J3/J7 disconnected during unrelated bring-up; enabling charging also energizes the exposed J5 contacts.
