# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

Zephyr / nRF Connect SDK firmware that reads 2-channel EOG from a TI **ADS1292R** AFE over SPI on an **nRF52840 DK** and (per `prj.conf`) is configured to stream over BLE via Nordic UART Service. The BLE transport is wired in Kconfig but not yet driven from `main.c` — the main loop currently only logs samples over UART.

SDK version pinned by the existing build: **nRF Connect SDK v3.0.2** (`/opt/nordic/ncs/v3.0.2`), Zephyr sysbuild enabled.

## Build / Flash

The project is built via west with sysbuild. From `build_info.yml`:

```bash
# Pristine build
west build -b nrf52840dk/nrf52840 -p

# Incremental rebuild
west build

# Flash to attached DK (pre-approved in .claude/settings.local.json)
west flash
```

`west` is invoked from `/opt/anaconda3/bin/west` and depends on `ZEPHYR_BASE` pointing at the v3.0.2 tree. The merged image lives at `build/merged.hex`.

Serial console / log output: UART on **P0.06 (TX) / P0.08 (RX)** at the DK's default baud.

## Hardware wiring (must match in 3 places)

The pin assignment is duplicated in `nrf52840dk_nrf52840.overlay`, `src/ads1292r.h`, and the header comment of `src/main.c`. If you change one, change all three.

| Signal | nRF pin   | Notes                                           |
| ------ | --------- | ----------------------------------------------- |
| SCK    | P0.27     | `&spi1` via pinctrl                             |
| MOSI   | P0.26     | `&spi1` via pinctrl                             |
| MISO   | P1.08     | `&spi1` via pinctrl                             |
| CS     | P0.31     | **Manual GPIO**, *not* the SPI driver's CS line |
| DRDY   | P0.03     | input, pull-up; active-low                      |
| START  | P0.04     | output                                          |
| PWDN   | P0.28     | output, active-high = normal                    |

Pins were chosen specifically to avoid the DK's onboard Buttons (P0.11/12), LEDs (P0.13–P0.16), and UART (P0.06/08).

## Architecture notes that aren't obvious from a single file

- **CS is bit-banged, not handed to the SPI controller.** `spi_cfg` in `ads1292r.c` deliberately omits any CS spec; `cs_low()` / `cs_high()` toggle P0.31 with `k_busy_wait()` padding around each transaction to meet tCSS / inter-command delays. If you switch to driver-managed CS, the register-read sequence (which does *two* SPI transactions inside one CS-low window) breaks.
- **Register reads are two-stage by design.** `spi_read_reg()` sends the `RREG | n-1` command, waits ~10 µs for the chip to prepare data, then clocks out the result in a second `spi_transceive` with CS held low across both. Treat this pattern as load-bearing.
- **The main loop assumes RDATAC mode.** `ads1292r_start()` sends `RDATAC` and raises START; after that each falling edge of DRDY makes a 9-byte frame available (3 status + 3 ch1 + 3 ch2 in big-endian, 24-bit two's-complement). Sign extension from 24→32 bits is done in `ads1292r_read_data()` — preserve it.
- **DRDY-stall recovery does a full re-init.** If DRDY is quiet for >500 ms, `main.c` re-runs `ads1292r_init` → `read_id` → `configure_eog` → `start`. Long sleeps inside drivers will trip this; if you add work to the main loop, keep it non-blocking or bump the threshold.
- **EOG configuration constants live in `ads1292r_configure_eog`:** 250 SPS (CONFIG1=0x02), internal reference (CONFIG2=0xA0), PGA gain 6× on both channels (CH*SET=0x10), RLD enabled (RLD_SENS=0x23). Sample-rate-dependent constants in `main.c` (e.g. `LOG_EVERY_N = 25`, the `%50` log cadence) must be updated together with CONFIG1.
- **`prj.conf` already enables BT peripheral + NUS + bonding + 2 Mbit PHY + 247-byte L2CAP MTU.** Adding BLE streaming should reuse this config; the gap is application code in `main.c`, not Kconfig.

## LED conventions (DK)

`main.c` assigns `dk_leds`:

- LED1 = SPI handshake OK (chip ID matched)
- LED2 = toggles as samples flow
- LED3 = BLE connected (reserved — not driven yet)
- LED4 = fatal error

## Build artifacts and caches

The `build/` directory is checked in alongside source for this snapshot but is regenerable; treat it as derived. Cleaning it forces sysbuild to re-resolve, which can surface stale Kconfig from `prj.conf` edits.
