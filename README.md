# Cicada charging-case firmware

Zephyr firmware for the Cicada charging-case main board (CHG_CASE, STM32G030F6P6, 32 KB flash / 8 KB RAM). This is bench bring-up code for a research prototype.

## Status

| Feature | Pin | State |
|---|---|---|
| Console (USART2 → J8, 115200) | PA2/PA3 | ✅ |
| Status LEDs, 4× WS2812B (`led_fx`) | PA7 (SPI1 MOSI) | ✅ |
| Charge enable (5 V on J5, `chg_pins`) | PB0 | ✅ |
| Charge current (CHG_IMON, ADC, `chg_pins`) | PA12 | ✅ rough, see [Charge pins](#charge-pins-chg_pins) |
| Lid Hall, faults | PA0, PB3, PA4 | in devicetree, not used yet |
| Device sense (DEV_SENSE_N) | PA1 | removed from firmware: presence comes from retainer UART frames |
| UV-C PWM, retainer UART, USB-C CC | PA11, PB7, PA5/PA6 | not started |

## Setup

This repo is a west manifest (Zephyr **v4.3.0**, see `west.yml`). Get the Zephyr SDK first, then:

```bash
west init -m https://github.com/GenerateNU/cicada-health-charging-case-f26 cicada-ws
```

```bash
cd cicada-ws && west update && west zephyr-export && pip install -r zephyr/scripts/requirements.txt
```

You also need OpenOCD (`brew install openocd`), an ST-Link on J6, and a serial adapter on J8.

## Build, flash, monitor

Run these from the workspace (`cicada-ws`). `APP` is this repo's `app/` folder.

```bash
export APP=$PWD/cicada-health-charging-case-f26/app
```

First build. Repeat it after changing the board, Kconfig or source file list:

```bash
west build -p -b chg_case -d build $APP -- -DBOARD_ROOT=$APP
```

Flash. This also rebuilds, so it's all you need after editing code:

```bash
west flash -d build --runner openocd
```

Serial console:

```bash
tio -b 115200 /dev/cu.usbserial-XXXX
```

Debug with GDB (`break`, `continue`, `finish`, `bt`):

```bash
west debug -d build --runner openocd
```

## Bench tests (`main.c`)

`main()` runs one of two test functions. Uncomment the one you want in `main()`, then flash.

| Test | What it does | Flash used |
|---|---|---|
| `test_charge()` | Turns the LEDs off, then switches the charge output on and off every second, printing CHG_IMON each time. Off should read about raw 1–2 and 0 mA; on should read the load current. | ~24.8 KB (76%) |
| `test_leds()` | Charge output stays off. Runs `bounce()` (default, then spring), `battery_show()` at 0–100%, then `battery_charging()` at 10/30/60/90%, and repeats. Prints the name of each step. | ~30.0 KB (92%) |

The spring easing in `test_leds()` costs about 5 KB of soft-float code. Drop that line first if flash runs out.

## Status LEDs (`led_fx`)

`src/led_fx/` drives the 4 WS2812Bs on the UV_LID board (D1–D4). Colors are `struct led_rgb`. To write one as hex, use `LED_HEX(0xRRGGBB)`.

| Function | What it does |
|---|---|
| `led_fx_init()` | Checks the strip is ready. Returns 0 on success. |
| `update_color(colors)` | Sends one color per LED |
| `bounce(...)` | A glow travels to the far end and back. Blocks for 2 × `.ms`. Options: `.color`, `.ease` (`ease_linear`, `ease_in_out`, `ease_spring`), `.ms`. |
| `battery_show(pct, color)` | Static battery gauge: 0% = no LEDs, 1–25% = 1, 26–50% = 2, 51–75% = 3, 76–100% = 4 |
| `battery_charging(pct, color)` | One charging cycle, about 3 s, blocking: the current level stays solid, the rest fill in with an eased front, hold at full, then fade back. Call it in a loop. At 76% or more, all four LEDs stay on. |

```c
battery_show(60, LED_HEX(0x00FF00));
while (1) {
	battery_charging(pct, LED_HEX(0xFF7800));
}
```

Charging animation timing is set by `CHG_FILL_MS`, `CHG_HOLD_MS` and `CHG_FADE_MS` in `led_fx.c`. Brightness is squared so fades look even. To turn all LEDs off, call `battery_show(0, LED_HEX(0))`.

## Charge pins (`chg_pins`)

`src/chg_pins/` drives the 5 V charge output to the retainer pogo pins (J5 pin 3) and reads its current. The output goes through **U6 TPS259631**, an eFuse. It switches and protects the output, but doesn't regulate it, so the charge pins sit at the 5 V rail minus a small drop.

### API (`chg_pins.h`)

| Function | What it does |
|---|---|
| `chg_init()` | Sets up `EFUSE_CHG_EN` and the ADC. Returns 0 on success. The output starts **off**. |
| `chg_set(on)` / `chg_is_on()` | Turns the 5 V on J5 pin 3 on or off, and reports the current state |
| `chg_imon_raw100()` | Averages 1000 ADC reads of CHG_IMON. Returns hundredths of a count, or <0 on error. Blocks for tens of ms. |
| `chg_imon_mv(raw100)` | Converts the reading to mV at PA12 |
| `chg_imon_ua(raw100)` | Converts the reading to calibrated µA. Returns 0 while the output is off or below the offset floor. |

```c
chg_init();
chg_set(true);
int32_t raw100 = chg_imon_raw100();
int32_t ua = chg_imon_ua(raw100);
```

### Current sense only works while charging is enabled

U6's current monitor is only powered while `EFUSE_CHG_EN` is high. With the output off, CHG_IMON reads about 1–2 counts no matter what is connected, so the reading means nothing. Check `chg_is_on()` before trusting it.

### Specifications

| Item | Value |
|---|---|
| Enable pin | PB0 `EFUSE_CHG_EN`, active high. Goes through R14 1 kΩ. R16 100 kΩ pulls it down, so the output stays off during reset and before `chg_init()`. |
| Fault pin | PB3 `CHG_FLT_N`, low = fault. In devicetree, not handled in code yet. |
| Current-sense pin | PA12 = ADC1 IN16, 12-bit, 3.3 V reference. One count ≈ 0.81 mV. |
| Sense resistor | R18 3.83 kΩ on U6's ILM pin. It sets both the current limit and the CHG_IMON voltage. |
| IMON specified range (TPS259631 datasheet) | 0.125–2 A. Everything this board has been tested at so far is below that. |
| Averaging | 1000 ADC reads per `chg_imon_raw100()` call |
| Resolution | ≈0.33 mA per count |
| Zero floor | Below 11 counts reads as 0 mA. Enabled with J5 floating, the offset alone reads 9–10 counts. |

### Calibration (bench, 2026-11-30)

Measured with a meter in series with a resistive load on J5. LED state during each point was not recorded, so re-check with LEDs off.

| Condition | Meter | Raw counts |
|---|---|---|
| Output disabled | n/a | 1–2 |
| Enabled, J5 floating | 0 mA | 9–10 |
| Enabled, load | 5.00 mA | 11 |
| Enabled, load | 7.25–7.5 mA | 14–15 |
| Enabled, load | 96–100 mA | 291–302 |

`chg_imon_ua()` uses a straight line through 5 mA (raw 11) and 98 mA (raw 297). That reads about 1.2 mA low at 7.4 mA, because the response bends near zero where the offset dominates. An earlier fit through only the two low points read about 2× high at 98 mA. To recalibrate, edit `CAL_*` in `chg_pins.c`.

### Measurement notes

- **LEDs shift the reading.** WS2812 current returns through the shared `CHG_GND`, moving CHG_IMON by about 25 mV (about 31 counts, or about 10 mA on this calibration). Turn the LEDs off while sampling.
- **LEDs also change the real load current slightly.** The LEDs and the charge output share the 5 V rail after U7, so turning LEDs on sags the rail. On a resistive bench load that changed the meter reading by about 0.2 mA. A constant-current charger like the retainer's nPM1304 is barely affected.
- **Below about 5 mA, IMON can't tell a small load from no load.** Treat it as a presence/overload indicator there, not a meter.

## Pitfalls

- **Use the `chg_case` board, with `BOARD_ROOT`.** It lives in `app/boards/chg_case/`. Never flash a `weact_stm32g030_core` build onto this board: it drives PA11 (UV_PWM) and other CHG_CASE nets.
- **SPI1 must stay half-duplex** (`duplex = <SPI_HALF_DUPLEX>` in `chg_case.dts`). In full-duplex it hangs waiting for RX, because there is no SCK pin.
- **CHG_IMON only works while charging is enabled, and is rough below 125 mA.** See [Charge pins](#charge-pins-chg_pins).
- **WS2812s keep their last color through resets and reflashes.** Turn them off explicitly.
- **Some package pins are shared** (pin 15 = PB0/PB1/PB2/PA8, pin 20 = PB3–PB6, pin 1 = PB7/PB8). Configure only one port per pin.
- **Keep the UV strings (J3/J7) unplugged during bring-up.** `chg_set(true)` puts 5 V on the exposed pogo pins.

## To-do

- [ ] Lid Hall interlock (PA0) plus UV-C PWM (PA11, TIM1_CH4) with a cleaning timer
- [x] Detect the retainer from its UART frames: IDLE pulses VIN every 5 s (DEV_SENSE_N on PA1 is not used)
- [ ] Handle CHG_FLT_N (PB3) and USB_FLT_N (PA4) faults
- [ ] Retainer status over CHG_RX (USART1 RX, PB7), for "charge complete"
- [ ] USB-C CC1/CC2 sense on the ADC (PA5/PA6)
- [ ] Add a ~30–50 mA point to the `CAL_*` calibration in `chg_pins.c`, ideally at the retainer's real charge current
- [ ] Run LED effects in their own thread (`bounce()` and `battery_charging()` block)
- [ ] Add `BOARD_ROOT` to `app/CMakeLists.txt` so `-DBOARD_ROOT` isn't needed, and rename `project(blinky)`
- [ ] `board.cmake`: make OpenOCD the default runner and set the J-Link device to `STM32G030F6`

## Layout

```
west.yml                 manifest (Zephyr v4.3.0 + hal_stm32)
app/
├── CMakeLists.txt       list every .c file here
├── prj.conf             GPIO, LED_STRIP, ADC
├── boards/chg_case/     custom board: devicetree, Kconfig, flash runners
└── src/
    ├── main.c           bench tests: test_charge(), test_leds()
    ├── chg_pins/        charge output (J5) enable + CHG_IMON current sense
    └── led_fx/          WS2812 effects: bounce(), update_color(), battery_show(), battery_charging()
```
