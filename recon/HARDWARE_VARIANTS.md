# Hardware & build variants

Two different things decide which pins the firmware drives. Don't conflate them:

1. **Build-time variant** — which `.uf2` you flash (prod / debug / devboard). The only
   pin that changes at build time is the **SD chip-select**, plus whether the serial
   console is rerouted.
2. **Run-time layout** — sensed at every boot from **GPIO15** (pulled up, read once in
   `p2m_board_init()`): grounded = ALTERNATE ("flipped") layout, floating/high =
   STANDARD. Production Microsap units (USB-A and USB-C) ground GPIO15, so they run the
   alternate layout; one prod `.uf2` serves both.

## Build variants (what ships on a release)

| Variant | File suffix | CMake flags on top of defaults | Use |
|---|---|---|---|
| Production | *(none)* | — | All Microsap/pico2maple hardware. SD CS = GPIO13. |
| Debug | `-debug` | `-DDEBUG_UART_OLED=ON -DSD_DEBUG=ON` | Prod pinout, but the serial console moves to UART1 on the OLED header pads (GPIO4 = TX, GPIO5 = RX, 115200) and the **OLED is disabled** (shared pins). Verbose SD driver logging. For troubleshooting units in the field. |
| Devboard | `-devboard` | `-DSD_CS_GPIO=15 -DSD_DEBUG=ON` | The **TAP TAP RP2350 dev board** (our bench): its onboard microSD slot wires CS/D3 to **GPIO15** instead of 13. On that board GPIO15 idles high through the slot, so the layout sense still reads "standard" — correct for the bench. |

Configure examples:

```sh
cmake -S recon -B recon/build-prod  -DFW_VERSION=1.03
cmake -S recon -B recon/build-debug -DFW_VERSION=1.03 -DDEBUG_UART_OLED=ON -DSD_DEBUG=ON
cmake -S recon -B recon/build-dev   -DFW_VERSION=1.03 -DSD_CS_GPIO=15 -DSD_DEBUG=ON
```

> **The CS13/CS15 trap:** a devboard build on a production unit (or vice versa) has a
> dead SD slot — no VMU storage and, since v1.03, **no SD firmware-update pickup**. If a
> unit ignores `firmware.uf2` on a known-good card, check which variant it's running
> before debugging anything else. `SD_CS_GPIO` is sticky in a build directory's CMake
> cache; keep separate build dirs per variant (as above) rather than flipping one dir.

## Run-time pin layouts (GPIO15 sense)

Shared by every variant and layout: SD on SPI1 — SCK = GPIO10, MOSI = GPIO11,
MISO = GPIO12 (CS per build variant above); OLED I²C0 — SDA = GPIO4, SCL = GPIO5;
layout sense = GPIO15; cfg straps GPIO8/9.

| Function | STANDARD (GPIO15 high — TAP TAP bench) | ALTERNATE (GPIO15 grounded — production units) |
|---|---|---|
| Maple bus A/B | GPIO16 / GPIO17 | GPIO6 / GPIO7 |
| CYW43 BT data (DI) | GPIO24 | GPIO2 |
| CYW43 BT CS | GPIO25 | GPIO3 |
| CYW43 BT ON | GPIO23 | GPIO14 |
| CYW43 SCLK | GPIO29 | GPIO29 |
| Buzzer | GPIO3 | GPIO26 |

(Source of truth: `recon/src/board.c` — the standard table is baked into `.data`, the
alternate values are written over it when GPIO15 reads grounded. SD/OLED wiring:
`recon/src/hw_config.c`.)

## SD firmware update (since v1.03)

Drop a production `.uf2` named **`firmware.uf2`** into `/Microsap/` on the card and
power the unit on. The OLED shows FIRMWARE / progress bar / UPDATING, the unit
self-resets into the new firmware, and the card afterwards holds `firmware.flashed`
(the consumed file, renamed before the flash is touched — so a power cut can never
cause an update loop) and `update.log` (result + reject reasons). Rejected files are
renamed `firmware.bad` and won't be retried. Only images that validate (RP2350-arm-s
UF2, contiguous from flash 0, within the app region below the VMU banks) are applied;
BOOTSEL remains the recovery path of last resort.
