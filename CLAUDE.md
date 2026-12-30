# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

espVT is an experimental (not ISO 11783 certified) ISOBUS Virtual Terminal server (ISO 11783-6). Boards: the Waveshare ESP32-S3-Touch-LCD-7B (1024x600 RGB LCD, GT911 touch, TWAI CAN), the Waveshare ESP32-S3-Touch-LCD-5 in its 1024x600 version (GT911, CH422G IO expander, CAN on GPIO15/16) and, experimentally, the Guition JC8012P4A1C_I_W_Y (ESP32-P4, 800x1280 MIPI-DSI JD9365 used as 1280x800 landscape, GSL3680 touch, external CAN transceiver). It is built on ESP-IDF 6.1 with AgIsoStack++ as a git submodule (see below). User-facing docs (README.md with an English translation in README.en.md, BRINGUP.md, GNSS_NTRIP.md, auxn_buttons_esp32/README.md) are written in Polish. Code and comments are in English.

The project is GPL-3.0-or-later (earlier MIT notice kept in `LICENSES/MIT-espVT.txt`); the switch came with the GPL-2.0-or-later Silead code in `components/esp_lcd_touch_gsl3680`.

The repo has two firmware projects:
- Root: the VT terminal (ESP-IDF, component in `main/`).
- `auxn_buttons_esp32/`: a separate PlatformIO (Arduino + ESP-IDF) AUX-N Type 2 button panel for a classic ESP32-WROOM-32U. It links the same `third_party/AgIsoStack-plus-plus` through a symlink.

## Build

`./make_espVT.sh` is the build entry point. It imports the ESP-IDF environment from `IDF_ACTIVATE` (default: the newest `~/.espressif/tools/activate_idf_v6.1*.sh`) when `idf.py` is not on PATH:

```sh
./make_espVT.sh                          # all targets -> delivery/espVT-<git describe>-<target>.bin (merged, flash at 0x0)
./make_espVT.sh JC8012P4 [force]         # one target; force deletes build_<target>/ first
./make_espVT.sh flash JC8012P4 /dev/ttyACM5
./make_espVT.sh menuconfig Waveshare7B_NTRIP   # "ESP ISOBUS VT" menu: Kconfig in main/Kconfig.projbuild
```

After an ESP-IDF update, idf.py refuses a build directory configured with the older version, so it needs one `force` build. That also deletes its `sdkconfig`: values set in menuconfig (`ISOVT_MANUFACTURER_CODE`, `ISOVT_IDENTITY_NUMBER`, Wi-Fi/NTRIP credentials) have to be set again, so note them first.

Targets: `Waveshare7B`, `Waveshare7B_RS232` (release), `Waveshare7B_NTRIP`, `Waveshare5` (esp32s3) and `JC8012P4` plus `JC8012P4_AEF` (esp32p4, AEF test bench: adds `sdkconfig.defaults.aef` with the FD42 certification values); `default`/`rs232`/`ntrip`/`p4`/`aef` are aliases. Configuration is layered like in logiBUS: `sdkconfig.defaults` (shared) + `sdkconfig.defaults.<chip>` + `sdkconfig.defaults.<Board>.<chip>` + optional `sdkconfig.defaults.rs232`/`.ntrip`. The top-level `CMakeLists.txt` puts each `sdkconfig` into its `build_<target>/` directory and uses `dependencies.lock.<chip>` (committed).

ESP-IDF 6.x specifics: `sdkconfig.defaults.esp32s3` sets the S3 flash HPM choices explicitly; `sdkconfig.defaults` suppresses the deprecation warning for the legacy TWAI driver (`driver/twai.h`), which `can_monitor.cpp` and the AgIsoStack++ `twai_plugin.cpp` still use. `sdkconfig.defaults.esp32p4` lowers the bootloader log level so the P4 bootloader fits below the partition table at 0x8000.

`main/CMakeLists.txt` picks board sources from Kconfig, but component `REQUIRES` must depend on `IDF_TARGET`: requirements are expanded before sdkconfig is loaded. Registry components (`esp_lcd_jd9365`, `esp_lcd_touch`) are P4-only via `rules` in the manifests, and the top-level `CMakeLists.txt` excludes `esp_lcd_touch_gsl3680` for other chips.

The boot logo is generated at build time: `tools/bmp_to_rgb565.py` reads the PNG chosen by the Kconfig choice `ISOVT_BOOT_LOGO` (default `assets/logos/meisterschulen_am_ostbahnhof.png`, which keeps its corporate-design protection zone; alternative `logo.png`), scales it with an area average and writes `logo_rgb565.hpp` into the build dir.

`sdkconfig.defaults.ntrip` selects the UM982 RTK + NTRIP variant. It turns blobs back on (`CONFIG_APP_NO_BLOBS=n`) because it needs Wi-Fi, while the default config uses `CONFIG_APP_NO_BLOBS=y`. Wi-Fi/NTRIP credentials go into menuconfig only. Never commit a configured `sdkconfig`.

Text is rendered at runtime: `assets/fonts/RobotoMono-Regular.ttf` is embedded through `EMBED_FILES` and rasterized by `main/vt_font.cpp` with `third_party/stb/stb_truetype.h` (implementation in `main/stb_truetype_impl.c`) at the exact physical cell size, cached in PSRAM (2 MB budget). Cells are stretched to the requested width, so all ISO 11783-6 font sizes including the square ones render natively. Glyph cells span 0.92 em above and 0.23 em below the baseline, so accents and descenders are never clipped. `lcd_panel::draw_text(x, y, scale, …)` (UTF-8) uses cells 6 px wide and (23*scale+1)/2 px tall, positioned so the capitals cover the old 5x7 box. Proportional fonts (Font Attributes style bit 7) use `assets/fonts/Roboto-Regular.ttf` (Apache-2.0, `LICENSE-Roboto.txt`; subset to the code points of Roboto Mono with `pyftsubset`) with its own advance per character: `lcd_panel::draw_text_proportional()`, and `draw_textual_object()` wraps, clips and justifies in VT pixels for them. Italic fixed fonts use `assets/fonts/RobotoMono-Italic.ttf` (OFL, unmodified); proportional italic is the Roboto glyph sheared. Graphics Context Draw Text and Draw VT Object are drawn into the VT-resolution canvas and also kept as a `CanvasOverlay` that the viewport draws again at LCD resolution while its canvas pixels are unchanged (object overlays also while the object still renders the same; checked before every frame). UI texts live in `main/ui_text.hpp` (one column per language, English fallback); the language follows the terminal language setting.

AUX-N panel: `cd auxn_buttons_esp32 && pio run -t upload`. Button count and pins come only from `config/buttons.json`. The pre-build script `tools/generate_config.py` regenerates `src/generated/*`, which includes the AUX-N object pool.

## Host tests (no hardware)

The tests in `tools/` compile against a host `c++` (C++17):

```sh
python3 tools/test_rectangle_suppression.py   # draw_outline() from vt_scene_renderer.cpp
python3 tools/test_screen_capture_names.py      # parse_image_number() from screen_capture.cpp
python3 tools/test_disabled_hatch.py            # lcd_panel::hatch_rect() from lcd_panel.cpp
python3 tools/test_alpha_render.py             # blending of non-opaque colours: lcd_panel.cpp layer + draw_blended()
python3 tools/test_render_lock_order.py        # render_working_set() deadlock regression from isobus_terminal_server.cpp, object tree locks (main/object_tree_lock.hpp)
python3 tools/test_text_edit.py                # editor cursor, UTF-8, tap zones, scrolling, WideString (main/text_edit_model.hpp)
python3 tools/test_text_keyboard.py            # keyboard Shift/Caps Lock, pages, keys per field encoding (main/text_keyboard_model.hpp + decode_character() from lcd_panel.cpp)
python3 tools/test_input_validation.py         # Input String validation by Input Attributes / Extended Input Attributes (main/input_validation_model.hpp + decode_character() from lcd_panel.cpp)
python3 tools/test_list_editor_refresh.py      # update_input_editor_list() from vt_scene_renderer.cpp (Change List Item while the list editor is open)
python3 tools/test_user_layout.py              # User-Layout model (main/user_layout_model.hpp): cells, mapping, Table 7, NVS, H.20
python3 tools/test_render_geometry.py          # scaled line ends (lcd_panel.cpp), container-clipped touch targets and leading zeros (vt_scene_renderer.cpp)
python3 tools/test_object_clipping.py          # objects clipped to their own width x height, zero size draws nothing (render_object(), draw_polygon(), draw_ellipse() from vt_scene_renderer.cpp)
python3 tools/test_external_objects.py        # objects of another working set (External Object Pointer): owner context, Keys, default object, partial redraw (vt_scene_renderer.cpp)
python3 tools/test_key_press.py               # end of a Button/Key press: released, aborted by sliding off, erased (isobus_terminal_server.cpp, vt_scene_renderer.cpp)
python3 tools/test_keypad.py                  # keypad V3: key numbers, debouncing, one press at a time with the touch, LED colours and frame (keypad_matrix.hpp, keypad_lights.hpp, isobus_terminal_server.cpp)
python3 tools/test_button_border.py           # draw_button_border() from vt_scene_renderer.cpp: same pixels as the Pool Maker preview
python3 tools/test_rcteensy_hydraulic_hold.py <path/to/RCteensy source>   # tests code from an external RCteensy project
c++ -std=c++17 -pthread -Ithird_party/AgIsoStack-plus-plus/utility/include \
  tools/test_can_queue_producers.cpp -o /tmp/q && /tmp/q   # multi-producer MPSCQueue
c++ -std=c++17 -Imain tools/test_gc_canvas.cpp main/gc_canvas.cpp -o /tmp/gc && /tmp/gc   # Graphics Context raster routines
c++ -std=c++17 -Imain tools/test_vt_flash.cpp -o /tmp/flash && /tmp/flash   # flash phase and inverted/hidden looks (main/vt_flash.hpp)
c++ -std=c++17 -Imain tools/test_scaled_graphic.cpp -o /tmp/sg && /tmp/sg   # Scaled Graphic placement, scaling and alpha (main/scaled_graphic_model.hpp)
c++ -std=c++17 -Imain tools/test_alpha_layer.cpp -o /tmp/al && /tmp/al   # blending of non-opaque colours (main/alpha_layer_model.hpp)
```

The Python tests don't link the firmware. They **extract function bodies from the real source by string anchors** and compile them with stubs. For example, `test_render_lock_order.py` slices from `bool render_working_set(` to `std::uint32_t terminal_identity_number()`, `test_rectangle_suppression.py` slices from `void draw_outline(` to `std::string clipped_text(`, `test_render_geometry.py` slices `map_line_ends_to_pixels(` to the Bresenham comment in lcd_panel.cpp and `format_number(` / the second `add_target(` up to `draw_picture(` in vt_scene_renderer.cpp, `test_object_clipping.py` slices from the `// ISO 11783-6 4.6.15: the VT clips` comment to `// Button Face (ISO 11783-6 B.7`, `render_object(` to `render_children(` and `draw_polygon(` to `// Graphics Context object`, `test_list_editor_refresh.py` slices from `void update_input_editor_list(` to `bool is_input_editor_open()`, and `test_text_keyboard.py` and `test_input_validation.py` slice `lcd_panel.cpp` from `std::uint16_t decode_character(` to `int transform_x(`. If you rename, move or reorder those functions or their neighbours, update the anchors in the tests.

`tools/inspect_vt_pool.cpp` is a host utility that dumps the object types in an IOP file through AgIsoStack++'s working-set parser.

## Architecture

Board selection is the Kconfig choice `ISOVT_BOARD_*`. Board-specific code sits behind small interfaces: `board_support.hpp` (`board_support_waveshare7b.cpp` / `board_support_jc8012p4.cpp`), `touch.hpp` (`touch_gt911.cpp` / `touch_gsl3680.cpp`) and `lcd_backend.hpp` (`lcd_backend_rgb.cpp` / `lcd_backend_dsi.cpp`). `board_pins.hpp` holds the constants per board; CAN pins come from Kconfig.

Startup (`main/app_main.cpp`) runs in this order, and the order matters:
1. NVS
2. I2C and, on the Waveshare board, the CH32V003 IO expander (`board_support`), with EXIO5 high to select CAN instead of USB
3. TWAI/CAN start: this must claim GPIO19/20 before native USB keeps them
4. SPIFFS mount for `object_pool_store`: this must finish before RGB LCD scanout starts reading PSRAM, because SPIFFS disables cache
5. LCD/status view, touch, local VT menu/render task, audio, GNSS and the section-control gate

The VT server itself starts in a `vt_start` task right after CAN is up and claims its address at power-up (ISO 11783-5); it does not wait for traffic from other nodes. AgIsoStack++ uses `std::thread` (pthreads). `app_main` sets the pthread defaults to a 24 KB stack pinned to core 1.

Main modules:
- `isobus_terminal_server.cpp` is the core. It subclasses the AgIsoStack++ VT server, handles object-pool store/load callbacks into `object_pool_store` (SPIFFS, keyed by client NAME + version label), and dispatches events to the view. It also runs the `vt_scene` render task (core 0) and maps touch to VT messages (`on_touch_pressed/released`), including the local terminal menu actions. Render requests come from CAN threads and from touch. Lock ordering between `render_request_mutex` and the server's working-set list lock has caused deadlocks before (see the lock-order test).
- `vt_scene_renderer.cpp` software-renders VT objects (masks, containers, soft keys, buttons, inputs, output string/number/line/rectangle, …) into `lcd_panel` primitives. It builds the touch hit map, and owns the local terminal menu, input editors and persisted `TerminalSettings`. The text keyboard greys out and rejects characters that the field's code page cannot hold or that the Input String's Input Attributes / Extended Input Attributes forbid (`input_validation_model.hpp`; rules built by `input_validation_rules()` in `isobus_terminal_server.cpp`). Invalid characters already in the value are kept: ISO 11783-6 only restricts operator entry, and the operator can delete them. The logical VT area is 480x480 or 600x600 and is scaled to the full LCD height (`current_layout()`); the working-set bar narrows so the 83 px MENU strip still fits. The data mask size is reported in VT Get Hardware, and changing it erases stored pools.
- `lcd_panel.cpp` draws RGB565 with clipping, view transforms and the embedded font (ISO 8859 encodings) into the buffer `lcd_backend` provides. Menu and status screens are laid out for 1024x600: they call `lcd_panel::use_ui_area()`, which offsets all coordinates into a centered `board::UI_WIDTH x UI_HEIGHT` window on larger LCDs. Touch targets are stored in LCD coordinates, so code that adds targets in UI-area coordinates adds `lcd_panel::area_x()/area_y()`. `begin_offscreen()`/`end_offscreen()` redirect all drawing into an RGB565 buffer (Graphics Context drawing).
- `vt_graphics_context.cpp` keeps the Graphics Context canvases (one palette index per pixel, PSRAM, budget `ISOVT_GC_CANVAS_MEMORY_KB`; reserved all-or-nothing per pool in the stack's `reserve_object_pool_memory()` hook before the End of Object Pool / Load Version response, which reports a pool that doesn't fit as out of memory and deletes it; Get Memory counts the free budget) and queues the server's 0xB8 drawing events with a copy of the drawing state; the render task applies them at the start of `vt_scene_renderer::render()` (Draw Text and Draw VT Object through `lcd_panel` offscreen). It also tells Background Colour attribute writes (erase the canvas) from the Set Background Colour sub-command. The raster routines are in the plain C++ `gc_canvas.cpp`.
- `lcd_backend_rgb.cpp` (S3): RGB panel with two PSRAM framebuffers and bounce buffers. `lcd_backend_dsi.cpp` (P4): one landscape draw buffer, rotated by the PPA into one of two portrait DPI framebuffers on `present()`. The JD9365 init sequence (`jc8012_lcd_init.c`) and the DSI timing (2 lanes, 1500 Mbps, 70 MHz DPI) come from the vendor demo verified on the board. `touch_gsl3680.cpp` maps the portrait touch coordinates to match the PPA rotation.
- `keypad.cpp` (JC8012, `ISOVT_KEYPAD`) scans the 12 key matrix of keypad V3 on FPC3. Key Fn acts like a finger in the middle of soft key place n (F1-F6 outer column, F7-F12 inner column), so holding, paging and macros take the same path as the touch. Touch and keypad share one press: the source that began it ends it. `keypad_leds.cpp` drives its LEDs over RMT (GPIO2, or 45 on the new board): each key LED shows the background colour of its soft key (white, grey and black stay dark), the centre strip is a white backlight, and the "Keypad" page of the menu sets both brightnesses and runs the LED test. Colours and frame bytes are in `keypad_lights.hpp`; 100 % keeps the brightness limit of the keypad V3 test app.
- `vt_graphic_cache.cpp` decodes the PNG of Graphic Data objects once into PSRAM with `third_party/lodepng` (unmodified, zlib licence, decoder only, allocators in this file). `draw_scaled_graphic()` in the renderer places it with `scaled_graphic_model.hpp` and `lcd_panel::draw_rgba()` blends it at LCD resolution. A pool whose images don't fit is refused in `reserve_object_pool_memory()`.
- `lvgl_terminal_view.cpp` (`vt_view::`) is the status/diagnostic and waiting screen shown before a working set is active. Despite the name, it is not LVGL-based.
- `aux_n_manager.cpp` handles AUX-N Type 2 (and legacy Type 1): it discovers input devices, keeps the function catalog, and does learning/assignment.
- `can_monitor.cpp` sets up the TWAI hardware interface and monitors bus/machine status.
- `gnss_um982.cpp` reads NMEA GGA/RMC from a UM982 UART or an RS-232 (MAX3232) port, plus an NTRIP client that feeds RTCM to the UM982. `section_control.cpp` gates section automation on fresh GNSS fix quality (RTK FIX by default).
- `screen_capture.cpp` writes screenshots as BMP onto a USB stick (P4 High-Speed USB host) or, through `network_share.cpp`, onto a WebDAV share over Wi-Fi (ESP32-C6 via ESP-Hosted over SDIO; the C6 needs slave firmware 2.11+). The operator picks the storage in the menu (Information > Storage location); settings live in NVS namespace `capture`.
- `vt_audio.cpp` plays alarm-mask/Control Audio Signal sounds. Waveshare: an I2S MAX98357A amp that shares GPIO12/13 with the SD card. JC8012: the on-board ES8311 codec + NS4150 amp through `esp_codec_dev` on the shared I2C bus (PA on GPIO20), fixed codec volume, amplitude capped at 0.3 of full scale.

Most AgIsoStack-dependent code is wrapped in `#if ISOVT_ENABLE_AGISOSTACK` (Kconfig `ISOVT_ENABLE_AGISOSTACK`). Keep the `#else` stubs compiling.

## AgIsoStack++ submodule

`third_party/AgIsoStack-plus-plus` is a git submodule (`git clone --recurse-submodules` or `git submodule update --init`). It points at the branch `integration/espvt` of the Meisterschulen-am-Ostbahnhof-Munchen fork: upstream Open-Agriculture main plus the upstream PRs espVT still waits for (the merge commits name them). When they are merged upstream, the pointer moves to upstream main. Changes to the stack are never made here: each one is a PR against Open-Agriculture/AgIsoStack-plus-plus, merged into `integration/espvt` until upstream takes it.

The stack has no lock for the working set list: commands are processed only in `update()`. `EspVirtualTerminalServer` holds its own `working_set_list_mutex` around `update()` and in every reader of the list outside it. `update_server()` also sets the pthread configuration of the update thread, so the object pool parsing thread that `update()` starts gets a 24 KB stack in PSRAM. `main/CMakeLists.txt` builds the VT server source at `-Os`, because at -O2 one command handler frame is 7 KB and nested macros run it again on the CAN thread's stack.

The server adds, replaces and removes the objects of a working set's object tree only in `update()` and `join_parsing_thread()` (pool deleted, failed, replaced, parsed), under the working set's `lock_object_tree()`. The CAN thread reads object trees without a lock. Every other thread uses `main/object_tree_lock.hpp`: the render task holds a `Guard` over the trees of all working sets it was given for the whole frame (Graphics Context operations add their own working set), the AUX catalog scan locks one tree at a time, and the touch task looks objects up with `object_tree_lock::find()` / `working_set_object()`. Operator input runs macros with `process_operator_macro()`, which holds `working_set_list_mutex`, because macros run server commands. Lock order:

1. `working_set_list_mutex` (CAN thread around `update()`, readers of the list, operator macros)
2. object tree locks; nothing waits for `working_set_list_mutex` while holding one, since `update()` waits for a tree lock while it holds that mutex
3. every other mutex (`scene_mutex`, `hit_targets_mutex`, `render_request_mutex`, `touch_mutex`, `canvas_mutex`, `catalog_mutex`, ...)

Only the render task takes a tree lock while it holds another lock (further tree locks, `scene_mutex` for the Graphics Context operations); every other thread holds a single tree lock only for a lookup and takes nothing meanwhile. A `Guard` skips trees its thread already holds, as `std::mutex` is not recursive. The locks cover the map, not the attributes of objects, which commands still change in `update()` while a frame is drawn.

## Hardware cautions from docs

- Set `ISOVT_MANUFACTURER_CODE` and `ISOVT_IDENTITY_NUMBER` in menuconfig before connecting to a real bus. The defaults are placeholders.
- Waveshare 7B: USB and CAN share GPIO19/20. Flash through the board's UART/USB port or switch EXIO5.
- Waveshare 5: CAN has its own pins (TX GPIO15, RX GPIO16), so native USB stays available.
- JC8012: no CAN transceiver on the board; the external CAN board v3 sits on FPC4: TX GPIO29 / RX GPIO28 / NEN GPIO30, driven low (FPC4 pins 7/6/8). GPIO4/5 are keypad v3 matrix inputs. The older CAN boards on FPC3 (GPIO4/5) are no longer supported. Use a transceiver with 5 V VCC and 3.3 V VIO (TCAN1044AV-Q1, TJA1051T/3, TJA1462) whose bus pins survive a short to 12/24 V; never suggest the SN65HVD230. Serial port on the development machine: `/dev/ttyACM5` (ttyACM0–4 are other devices).
- The CAN bus runs at 250 kbit/s.
