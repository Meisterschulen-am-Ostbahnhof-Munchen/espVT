# espVT — ESP32-S3 ISOBUS Virtual Terminal

[Polski](README.md) | **English**

> **Status:** experimental, unofficial and not ISO 11783 certified. Do not use
> it as the sole control or safety device for agricultural machinery.

An ISOBUS/UT access terminal for the Waveshare ESP32-S3-Touch-LCD-7B board,
built on AgIsoStack++. The Guition JC8012P4A1C_I_W_Y board with an ESP32-P4 and a
10.1" display is supported experimentally.

The repository also contains firmware for a separate AUX-N button panel for the
ESP32U in the `auxn_buttons_esp32` directory.

![espVT terminal in its enclosure](docs/images/espvt-hardware.jpg)

## Goal

The application is intended to work as an ISO 11783-6 Virtual Terminal Server:

- receive ISOBUS data over CAN/TWAI,
- handle address claim through AgIsoStack++,
- accept and buffer IOP object pools from ECUs,
- AUX-N Type 2: detect input devices and send function assignments,
- render the active working set on the 1024x600 LCD,
- send touch/button events to the ECU as VT messages,
- store object pool versions in flash/NVS.

## Hardware

The ESP32-S3-Touch-LCD-7B board has:

- 7-inch RGB LCD, 1024x600,
- touch over I2C, IRQ on GPIO4,
- CAN/TWAI: TX GPIO20, RX GPIO19,
- I2C: SDA GPIO8, SCL GPIO9,
- a USB/CAN switch through the CH32V003 I/O controller at I2C `0x24`: EXIO5 must be set high for CAN.

Note: the USB port and CAN share the GPIO19/20 lines. Use the board's UART/USB
port for programming, or switch EXIO5 to USB mode as described in the Waveshare
documentation.

### Waveshare ESP32-S3-Touch-LCD-5 (1024x600)

- 5-inch RGB LCD, 1024x600 (target `Waveshare5`; the 800x480 panel sold in this board family is not supported),
- GT911 touch over I2C (SDA GPIO8, SCL GPIO9, IRQ GPIO4),
- CAN/TWAI on its own pins: TX GPIO15, RX GPIO16,
- CH422G I/O expander: EXIO1 touch reset, EXIO2 backlight, EXIO3 LCD reset.

CAN does not share pins with USB on this board, so the native USB port stays
available for flashing and logs. The boot log prints the resolution stored in
the GT911, which shows which panel is fitted.

### Guition JC8012P4A1C_I_W_Y (ESP32-P4, experimental)

- 10.1" MIPI-DSI LCD, 800x1280 panel (JD9365, "new panel", SKU 10153001-V3),
  used in landscape as 1280x800; the PPA does the rotation in hardware,
- GSL3680 touch over I2C (SDA GPIO7, SCL GPIO8, RST GPIO22, INT GPIO21),
- backlight GPIO23, LCD reset GPIO27,
- no CAN transceiver on the board. Use an external transceiver with 5 V VCC
  and a 3.3 V VIO pin, e.g. TCAN1044AV-Q1 (TI) or TJA1051T/3 / TJA1462 (NXP);
  its bus pins should withstand a short to the 12/24 V supply. VCC 5 V comes
  from your own 12/24 V to 5 V converter (FPC3/FPC4 only provide 3.3 V), VIO
  3.3 V from the board. The CAN board v3 sits on FPC4 "EXTEND2": TXD on GPIO29
  (pin 7), RXD on GPIO28 (pin 6), the transceiver's NEN on GPIO30 (pin 8, low =
  normal mode).

The terminal menu and the waiting screen (1024x600 layout) are scaled by 5/4 to
1280x750; the VT area uses the full 800-pixel height. The front camera is at the
top edge. Sound (ES8311) and GNSS are
not ported to this board yet.

Screenshots (long press on MENU, the button under Information, or the ISO
11783-6 Screen Capture command) go as `IMG#####.BMP` either onto a FAT USB
stick in the High-Speed USB port or onto a network share. The operator picks
the storage under Information > Storage location and enters the Wi-Fi network,
the share address and its login there. The share is a WebDAV folder, e.g. the
"Network Storage" of a GL.iNet router, a NAS or Nextcloud
(`http://192.168.8.1/webdav/espVT`); each screenshot is one HTTP PUT. Wi-Fi
runs on the on-board ESP32-C6 (ESP-Hosted over SDIO), which must run
ESP-Hosted slave 2.11 or later; the factory firmware 2.3.2 has to be updated
first. If the chosen storage is not available, the screenshot fails; there is
no fallback to the other one. The app partition is now 6 MB: flash the full
image at 0x0 once. This clears the settings and the stored object pools. To keep
the settings, flash `partition_table/partition-table.bin` at 0x8000 and
`esp_isobus_vt.bin` at 0x10000 from `build_<target>/` instead. The first start
takes longer, because the pool storage is formatted.

## 3D-printed enclosure

The current enclosure model is in
`ESP32-S3-Touch-LCD-7B_V42_VESA_RAM_M5_SY8205_RS232_43MM_PETG.stl`.
It is designed for the variant with a VESA/RAM mount, M5 screws, an SY8205
power supply and an RS-232 connector; the intended material is PETG.

## Structure

- `main/board_pins.hpp` - hardware constants for the ESP32-S3-Touch-LCD-7B.
- `main/app_main.cpp` - application entry point.
- `main/board_support*` - I2C, IO expander and CAN mode initialization.
- `main/can_monitor.*` - TWAI startup through AgIsoStack++.
- `main/lcd_panel.*` - RGB565 driver for the 1024x600 panel with two framebuffers in PSRAM.
- `main/touch_gt911.*` - GT911 touch initialization and diagnostics.
- `main/isobus_terminal_server.*` - AgIsoStack++ VT server, including AUX-N objects.
- `main/vt_scene_renderer.*` - renderer for the basic VT objects and the touch area map.
- `main/lvgl_terminal_view.*` - diagnostic screen shown before a working set is loaded.
- `main/logo_image.*` - shows the scaled VTISOBUS/FarmNavi logo on the boot and waiting screens.
- `main/object_pool_store.*` - stores and loads object pools in flash.
- `tools/bmp_to_rgb565.py` - crops `logo.png` and converts it to RGB565 during the build.
- `main/gnss_um982.*` - optional NMEA input from a UM982 or an RS-232 port, plus NTRIP/RTCM for the RTK variant.

## AgIsoStack++

A modified version of AgIsoStack++ is included in
`third_party/AgIsoStack-plus-plus` to keep builds reproducible. The upstream base
commit and the scope of the local changes are recorded in
`third_party/AgIsoStack-plus-plus/ESPVT_UPSTREAM.md`. The library's original MIT
license is kept.

The adapter is enabled by default. Before connecting to a real bus, set your
assigned manufacturer code and a unique terminal number:

```sh
./make_espVT.sh menuconfig Waveshare7B_RS232
```

and set `ISOVT_MANUFACTURER_CODE` and `ISOVT_IDENTITY_NUMBER`. Each target has
its own configuration in `build_<target>/sdkconfig`, so set these values for every
target you use.

## Building

ESP-IDF 6.1 with ESP32-S3 and ESP32-P4 support is required. If `idf.py` is not available,
`make_espVT.sh` loads the environment from
the newest `~/.espressif/tools/activate_idf_v6.1*.sh` (for example
`activate_idf_v6.1.1.sh`); point the `IDF_ACTIVATE` variable at a
different installation if needed.

The project uses `CONFIG_APP_NO_BLOBS=y` by default so that the binary Wi-Fi and
Bluetooth libraries are not linked. The terminal uses CAN/TWAI, I2C and SPIFFS,
so this keeps platform dependencies to what is needed.

```sh
./make_espVT.sh                                 # all targets
./make_espVT.sh Waveshare7B_RS232               # one target
./make_espVT.sh JC8012P4 force                  # rebuild from scratch
./make_espVT.sh flash Waveshare7B_RS232 /dev/ttyACM0  # flash and monitor
./make_espVT.sh clean                           # remove the build directories
```

| Target | Chip | Additional configuration |
|---|---|---|
| `Waveshare7B` | ESP32-S3 | `sdkconfig.defaults.Waveshare7B.esp32s3` |
| `Waveshare7B_RS232` | ESP32-S3 | + `sdkconfig.defaults.rs232` |
| `Waveshare7B_NTRIP` | ESP32-S3 | + `sdkconfig.defaults.ntrip` |
| `Waveshare5` | ESP32-S3 | `sdkconfig.defaults.Waveshare5.esp32s3` (1024x600) |
| `JC8012P4` | ESP32-P4 | `sdkconfig.defaults.JC8012P4.esp32p4` |
| `JC8012P4_AEF` | ESP32-P4 | + `sdkconfig.defaults.aef` (AEF test bench: FD42 certification) |

The configuration is layered: `sdkconfig.defaults` (shared),
`sdkconfig.defaults.<chip>` (chip settings), `sdkconfig.defaults.<board>.<chip>`
(board) and optional `sdkconfig.defaults.<feature>` files. Each target builds in
`build_<target>/` with its own `sdkconfig`. The old names `default`, `rs232` and
`ntrip` still work as aliases, and `p4` means `JC8012P4`.

## Single firmware file for releases

Every build creates a complete image containing the bootloader, partition table
and application in `delivery/`, e.g. `delivery/espVT-v0.1.0-Waveshare7B_RS232.bin` (the
version comes from `git describe`). Flash the image at address `0x0`:

```sh
esptool.py --chip esp32s3 --port PORT write_flash 0x0 espVT-v0.1.0-Waveshare7B_RS232.bin
```

Attach this single `Waveshare7B_RS232` file to the GitHub Release. The image is meant
for 16 MB flash; the firmware runs it in QIO mode at 120 MHz (the image header
uses DIO/80 MHz, as is usual for ESP-IDF, and the bootloader switches over).

The AUX-N panel build automatically creates a second complete image,
`releases/espVT-AUX-N-ESP32U.bin`. It is meant for a classic ESP32U with 4 MB
flash and is also flashed at address `0x0`.

The build is checked with ESP-IDF 6.1 for the ESP32-S3. The firmware initializes
the 1024x600 RGB panel with the Waveshare parameters, shows the boot logo and a
screen that waits for the machine's working set, and checks the GT911 touch
controller over I2C. Once an IOP is loaded, the renderer supports
DataMask/AlarmMask, Container, SoftKeyMask and Key, Button, Input Boolean/String/Number,
Output String/Number, Output Rectangle and Output Line. Touch sends button and
soft key activations, or sets the focus of an input field. An Input Boolean field
toggles its `ON/OFF` state locally and sends the new value to the ECU.

## VT area size

The terminal menu lets you choose a logical working area of `480x480` or `600x600`,
and on the JC8012P4A1C (1280x800 LCD) also `800x800`. Every mode uses the full
height of the display:

- `480x480` is the default and is scaled to the height of the LCD, which keeps
  pools designed for the standard 480-pixel area compatible,
- `600x600` is drawn 1:1 on a 1024x600 LCD,
- `800x800` is drawn 1:1 on the 1280x800 LCD; the Waveshare boards do not offer it.

The soft key (designator) size is chosen next to it:

| Area | small | with a 4 pixel border | whole key |
|---|---|---|---|
| `480x480` | 60x60 (default) | 72x72 | 80x80 |
| `600x600` | 75x75 | 92x92 | 100x100 |
| `800x800` | 100x100 | 125x125 | 133x133 |

Both sizes are reported to the ECU in the Get Hardware and Get Number of Soft Keys responses.

If the area is smaller than the LCD is high, the button in the bottom left corner
switches the mask between full screen and 1:1 in the top right corner. The
reported size does not change, so machines do not load their pool again.

Changing the size deletes the stored object pools and requires a terminal
restart. An AgIsoStack++ ECU whose pool is designed for `480x480` should enable
scaling after calling `set_object_pool(...)`:

```cpp
virtualTerminalClient.set_object_pool_scaling(0, 480, 60);
```

Without ECU-side scaling, an old 480 pool may only fill part of the logical 600
area. 480 therefore remains the safe setting for unknown machines.

## Diagnostics panel

`MENU -> Terminal -> Diagnostics panel` turns on a panel left of the machine
screen. The setting survives a restart. The panel refreshes once a second:
CPU0/CPU1 is the current core load, CAN the estimated bus load, RAM/PSR the free
memory in KiB, RXQ/TXQ the CAN queues and ERR the transmit/receive error counters.
The first CPU reading appears after one full measuring interval. If CPU stays at
`--`, an existing `build_<target>/sdkconfig` has run-time statistics disabled:
rebuild the target with `./make_espVT.sh <target> force`.

## GNSS variants

The `RTK` variant with a UM982 receives NMEA `GGA` and `RMC` over UART, shows the
fix quality on the waiting screen and forwards RTCM from NTRIP to the receiver.
The `Serial` variant receives the same NMEA data through a MAX3232 and an RS-232
port. Both variants provide a position-quality gate for future section
automation when the receiver reports a fresh RTK fix.

The `Waveshare7B` target has no external GNSS (`ISOVT_GNSS_SOURCE_NONE`), which
disables GPS input and the speed sent over ISOBUS. The `Waveshare7B_RS232` target
enables RS-232 (UART1, RX GPIO11, 57600 bit/s). The `Waveshare7B_NTRIP` target
enables the UM982 with NTRIP; set the Wi-Fi and NTRIP credentials with
`./make_espVT.sh menuconfig Waveshare7B_NTRIP` and do not publish
`build_Waveshare7B_NTRIP/sdkconfig`.

```sh
./make_espVT.sh Waveshare7B_RS232
./make_espVT.sh flash Waveshare7B_RS232 PORT
```

Default wiring: `GPIO11 <- RXD` on the TTL side of the MAX3232 converter, plus a
common ground. On this module the pin labelled `RXD` is the output for data
received from the DB9; its `TXD` is not an output to the ESP. In the variant with
sound the port is receive-only. Never connect RS-232 levels directly to the
ESP32. The navigation profile uses 57600 bit/s (8N1).

## VT sounds

The terminal supports the sound priorities of Alarm Mask objects and the Control
Audio Signal and Set Audio Volume commands. The board has no built-in amplifier.
The default module is the mono I2S amplifier `MAX98357A`: `BCLK=GPIO6`,
`LRC=GPIO12`, `DIN=GPIO13`, `VIN=5V`, common ground. Connect a 4 ohm speaker only
between the module's `SPK+` and `SPK-` terminals. Never connect either speaker
terminal to ground. GPIO12/13 are shared with the SD card, so the SD card is not
available in this variant. Pins and volume levels are configurable in `menuconfig`.

Before using section automation, select the minimum GNSS quality in
`menuconfig`. The default is `RTK FIX`; allow `RTK FLOAT` only after field
validation for the specific machine and acceptable overlap. Wiring and
configuration details are in `GNSS_NTRIP.md` (Polish).

## Next technical steps

1. Confirm that EXIO5 switches the board into CAN mode.
2. Change the default manufacturer code and terminal number before the first address claim.
3. Add the missing renderer objects: PictureGraphic, GraphicsContext, Line/Ellipse/Polygon,
   Input List, and full number and text editing.
4. Test the AUX-N assignment screen with a real AUX controller and machine ECU.
5. Test with an ECU that sends a simple IOP, and only then with a real machine.

## References

- Waveshare ESP32-S3-Touch-LCD-7B: https://docs.waveshare.com/ESP32-S3-Touch-LCD-7B
- AgIsoStack++: https://agisostack.com
- AgIsoStack++ installation: https://agisostack-plus-plus.readthedocs.io/en/latest/Installation.html
- AgIsoStack++ VT API: https://agisostack-plus-plus.readthedocs.io/en/latest/api/virtual%20terminal/index.html

## Running on the board

The first-test sequence and the expected messages are described in `BRINGUP.md` (Polish).

## License

espVT is distributed under the GNU GPL version 3 or (at your option) any later
version, see `LICENSE`. Earlier espVT code was published under the MIT license;
its text and copyright notice are kept in `LICENSES/MIT-espVT.txt`. The change
follows from including the GSL3680 touch driver (`components/esp_lcd_touch_gsl3680`),
whose Silead algorithm is licensed GPL-2.0-or-later. AgIsoStack++ in
`third_party/` keeps its own MIT license, and ESP-IDF is Apache-2.0.
