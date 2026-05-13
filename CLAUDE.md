# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

Zephyr / nRF Connect SDK firmware that reads 2-channel EOG from a TI **ADS1292R** AFE over SPI and streams it together with the onboard PDM microphone over BLE Nordic UART Service. Target board is the **Seeed XIAO BLE Sense** (`xiao_ble/nrf52840/sense`). Both streams share one NUS notify channel and are demuxed on the app side by a 1-byte type header at the front of every notification (`0x01` = EOG, `0x02` = audio).

SDK version pinned by the existing build: **nRF Connect SDK v3.0.2** (`/opt/nordic/ncs/v3.0.2`), Zephyr sysbuild enabled.

## Build / Flash

```bash
# Pristine build
west build -b xiao_ble/nrf52840/sense -p

# Incremental rebuild
west build

# Flash (XIAO uses UF2 over USB, or J-Link if connected through a debugger)
west flash
```

`west` is invoked from `/opt/anaconda3/bin/west` and depends on `ZEPHYR_BASE` pointing at the v3.0.2 tree. The merged image lives at `build/merged.hex`.

Serial console / log output: UART on **P0.06 (TX) / P0.08 (RX)** at the DK's default baud.

## Hardware wiring (must match in 3 places)

The pin assignment is duplicated in `boards/xiao_ble_nrf52840_sense.overlay`, `src/ads1292r.h/c`, and the header comment of `src/main.c`. If you change one, change all three.

| Signal | nRF pin | XIAO pad | Notes                                            |
| ------ | ------- | -------- | ------------------------------------------------ |
| SCK    | P1.13   | D8       | `&spi2` (board default Arduino SPI)              |
| MOSI   | P1.15   | D10      | `&spi2`                                          |
| MISO   | P1.14   | D9       | `&spi2`                                          |
| CS     | P0.29   | D3       | **Manual GPIO**, *not* the SPI driver's CS line  |
| DRDY   | P0.03   | D1       | input, pull-up; active-low                       |
| START  | P0.04   | D4       | output                                           |
| PWDN   | P0.28   | D2       | output, active-high = normal                     |
| PDM CLK| P1.00   | internal | onboard MSM261D3526 mic, pinmux from board dts   |
| PDM DIN| P0.16   | internal | onboard mic                                      |
| MIC EN | P1.10   | internal | enable regulator from board dts                  |

The overlay disables `i2c1` because its default pinmux occupies P0.04/P0.05 — that would clash with START on D4. The PDM peripheral is already wired by the board dts; the overlay only adds the `dmic_dev` label and sets `status = "okay"`.

## Architecture notes that aren't obvious from a single file

- **CS is bit-banged, not handed to the SPI controller.** `spi_cfg` in `ads1292r.c` deliberately omits any CS spec; `cs_low()` / `cs_high()` toggle P0.29 with `k_busy_wait()` padding around each transaction to meet tCSS / inter-command delays. If you switch to driver-managed CS, the register-read sequence (which does *two* SPI transactions inside one CS-low window) breaks.
- **The SPI bus is selected via DT alias.** `ads1292r.c` resolves the controller with `DT_ALIAS(ads1292r_spi)`, defined in the board overlay. Move boards by editing the overlay only — do not hardcode `spi1`/`spi2` in C.
- **Register reads are two-stage by design.** `spi_read_reg()` sends the `RREG | n-1` command, waits ~10 µs for the chip to prepare data, then clocks out the result in a second `spi_transceive` with CS held low across both. Treat this pattern as load-bearing.
- **The main loop assumes RDATAC mode.** `ads1292r_start()` sends `RDATAC` and raises START; after that each falling edge of DRDY makes a 9-byte frame available (3 status + 3 ch1 + 3 ch2 in big-endian, 24-bit two's-complement). Sign extension from 24→32 bits is done in `ads1292r_read_data()` — preserve it.
- **DRDY-stall recovery does a full re-init.** If DRDY is quiet for >500 ms, `main.c` re-runs `ads1292r_init` → `read_id` → `configure_eog` → `start`. Long sleeps inside drivers will trip this; if you add work to the main loop, keep it non-blocking or bump the threshold.
- **EOG configuration constants live in `ads1292r_configure_eog`:** 250 SPS (CONFIG1=0x02), internal reference (CONFIG2=0xA0), PGA gain 6× on both channels (CH*SET=0x10), RLD enabled (RLD_SENS=0x23). Sample-rate-dependent constants in `main.c` (e.g. `LOG_EVERY_N = 25`, the `%50` log cadence) must be updated together with CONFIG1.
- **`prj.conf` enables BT peripheral + NUS + bonding + 2 Mbit PHY + 247-byte L2CAP MTU, plus `CONFIG_AUDIO` / `CONFIG_AUDIO_DMIC` for PDM.** `main.c` brings up BLE, kicks off advertising, and starts the DMIC thread; the EOG main loop and the DMIC thread both publish through `nus_send_typed()`.
- **EOG and audio share one NUS channel with a 1-byte type prefix.** Every notification is `[type(1B)] [payload]`: `0x01` = EOG batch (200 B → 25 samples × int32 LE ch1+ch2), `0x02` = audio chunk (≤240 B of int16 LE PCM). The app must demux by the first byte. Audio blocks of 3200 B are chunked into ≤240-byte typed notifies; EOG batches fit in a single notify.
- **EOG is batched to 100 ms / 25 samples before being sent** to keep BLE air-time available for the 16 kHz / 256 kbit-mono audio stream. If you change `CONFIG1` sample rate, update `EOG_BATCH_SAMPLES` in `main.c` so each NUS notification still represents ~100 ms.

## LED conventions (XIAO BLE Sense)

XIAO has 3 onboard LEDs (red/green/blue, all active-low). `main.c` maps:

- DK_LED1 (red)   = SPI handshake OK (chip ID matched)
- DK_LED2 (green) = toggles as EOG batches go out
- DK_LED3 (blue)  = BLE link up

There is no DK_LED4 on this board; fatal errors are logged only.

## Build artifacts and caches

The `build/` directory is checked in alongside source for this snapshot but is regenerable; treat it as derived. Cleaning it forces sysbuild to re-resolve, which can surface stale Kconfig from `prj.conf` edits.
