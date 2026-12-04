# k10-lua — a MicroPython-style Lua firmware for the UNIHIKER K10

A minimal ESP-IDF firmware that boots a **Lua 5.5** interpreter, keeps one long-lived
`lua_State`, auto-runs `/storage/main.lua`, and exposes a line-based upload protocol so a
host script can push `.lua` files over USB serial and run them immediately.

Verified on a real UNIHIKER K10 (ESP32-S3, MAC 68:b6:b3:22:05:f4, USB-Serial-JTAG):
flash OK, boot prints `k10lua ready: Lua 5.5, scripts at /storage`, and
`ls` / `put --run` / `exec` / `cat` / `rm` all pass against the FAT script partition.
`1/3` returns `0.333333343` and `2^10` returns `1024.0`, confirming single-precision Lua numbers.
`/storage/main.lua` auto-run at boot is verified on hardware too: after "k10lua ready" the
board prints `-- running /storage/main.lua` and the script's output.
Phase 2 hardware bindings are implemented and were exercised on a real K10 (display, RGB strip, AHT20, SC7A20, buttons); the LTR-303 does not answer on the tested unit.

## Build and flash

```bash
. ~/.espressif/v5.5.4/esp-idf/export.sh
export IDF_COMPONENT_CACHE_PATH=$PWD/../.idf-cache     # sandbox-friendly component cache
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor              # hold BOOT while plugging in for download mode
```

The chip reports 16 MB of flash, but the image header and partition table are built for 8 MB;
the bootloader logs a harmless "Detected size(16384k) larger than the size in the binary image
header(8192k)" warning. Extending the script partition into the upper 8 MB is a later step.

Flash layout (`partitions.csv`, 16 MB): nvs 24 K, phy 4 K, factory app 3.5 MB @0x20000,
storage FAT 12.5 MB @0x380000 (auto-formatted on first boot). A 640x480 photo costs 128 KB, so the
old 1.6 MB partition filled up after ~12 shots and captures then wrote truncated or zero-byte files
without complaining; `capture()` now reports a failed write instead.

## Upload and run

```bash
python3 tools/k10lua.py put blink.lua --run   # upload to /storage/blink.lua and run
python3 tools/k10lua.py ls
python3 tools/k10lua.py cat /storage/blink.lua
python3 tools/k10lua.py exec 'print(1+1)'
python3 tools/k10lua.py repl                  # interactive prompt
```

`pyserial` is required: `pip install pyserial` (or point `PY` at an interpreter that has it).

The CLI opens the port with **DTR and RTS deasserted**: asserting them keeps the chip in USB
download mode, and after `idf.py flash` the board may stay there until it is power-cycled
(unplug and replug without touching BOOT). Each port open also resets the chip, so `sync()`
polls until the `> ` prompt or the boot banner appears.

## Writing scripts

- `/storage/main.lua` is started at boot **in its own FreeRTOS task with its own Lua state**, so an
app can loop forever while the `> ` REPL stays usable over USB. When the app returns, its task exits.
- `package.path` starts with `/storage`, so modules load normally: `local foo = require("foo")`
  loads `/storage/foo.lua`. `dofile("/storage/bar.lua")` runs a file in place.
- Files are flat: the protocol has no `mkdir`, keep every script at `/storage/<name>.lua`.
- Numbers are single precision: `1/3` prints `0.333333343`, `2^31` prints `2.14748365e+09`,
  and `//` is integer division.

## Serial protocol

Line based, 115200 8N1, on the USB-Serial-JTAG console (`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG`).
A line starting with `#` is a firmware command; anything else is executed as Lua.

| Line | Firmware response |
| --- | --- |
| `#put <path> <size>` | `READY`, then expects exactly `size` raw bytes, then `OK put <path> <size>` |
| `#ls [dir]` | one `<size>  <path>` line per file |
| `#cat <path>` | `<<<FILE path` … `>>>EOF` |
| `#rm <path>` | `OK rm` / `ERR rm <path>` |
| `#run <path>` | runs the chunk, printed results and errors go to the console |
| `#reset` | closes and recreates the Lua state |
| anything else | `return <line>` if it parses, else the line as a chunk; `> ` prompt |

Errors are printed as `ERR <message>`; Lua tracebacks land there verbatim.

## Layout

```
CMakeLists.txt          project
partitions.csv          8 MB layout with the FAT script partition
sdkconfig.defaults      esp32s3, 8 MB flash, USB-Serial-JTAG console, CONFIG_LUA_MAXSTACK=3000
main/lua_app.c          FAT mount, Lua state, print override, REPL, protocol commands
main/idf_component.yml  espressif/lua ^5.5.1
tools/k10lua.py         host CLI (put / run / ls / cat / rm / exec / repl)
tools/repl.txt          esp32sim script used for the emulator smoke test
```

## Lua on ESP32-S3 constraints (from the espressif/lua component)

- `lua_Integer` is 32-bit, `lua_Number` is `float` — about 7 significant digits, no doubles.
- `CONFIG_LUA_MAXSTACK` caps Lua value growth, not bytes; size it with the FreeRTOS task stack.
- `CONFIG_LUA_USE_PSRAM` is off by default and allocates 4 KiB+ objects in PSRAM when enabled.
- No ESP-specific wrapper API: expose board hardware yourself as `require`-able C modules.

## K10 hardware notes used by phase 2 bindings

- SoC ESP32-S3, 8 MB flash (partition table above mirrors the 8 MB layout ESP-Claw uses).
- Display 320×240 on SPI3: MOSI=GPIO21, SCLK=GPIO12, MISO unused (`max_transfer_sz = 320*240*2`).
- I2C master (port 1): SDA=GPIO47, SCL=GPIO48 — AHT20 0x38, LTR-303 0x29, SC7A20 0x19, ES7243E 0x11-ish, XL9535 expander 0x20 (buttons live there).
- RGB LED strip: 3× WS2812 on GPIO46 (RMT TX).

Phase 2 = bind these as Lua modules (`k10.display`, `k10.button`, `k10.sensor`, `k10.rgb`)
with `esp_lcd` + `esp_io_expander`, so scripts look like:

```lua
local d = require("k10.display")
local b = require("k10.button")
d.text(10, 10, "hello", 0xFF0000)
while true do
  if b.pressed("A") then d.fill(0x00FF00) end
  k10.delay(20)
end
```

## Alternative: ESP-Claw

If the goal is "Lua with a full GUI/sensor stack today" and an AI-agent runtime is acceptable,
Espressif's ESP-Claw already ships a `cap_lua` capability (Lua 5.5) with ~37 registered
`lua_module_*` / `lua_driver_*` modules and a web DevMode file upload to `/fatfs/scripts/`.
It is heavier, exposes Lua to an agent rather than a REPL, and flashing it replaces the
factory Mind+/MicroPython firmware.

## Camera

- GC2145 on DVP, pins from ESP-Claw's K10 board config: XCLK=7, PCLK=17, VSYNC=4, DE=5,
  data D0..D7 = 8, 10, 11, 9, 18, 16, 15, 6; SCCB shares the I2C bus at 0x3C (port 1, SDA=47, SCL=48).
- `k10.camera.init()` brings up the DVP controller first (it drives XCLK, so the sensor probe fails
  without it), then detects the sensor and selects the 640x480 RGB565 big-endian format.
- `k10.camera.info()` returns width, height, sensor name.
- The controller streams continuously after `init()` (two PSRAM frame buffers ping-pong through the
  DVP callbacks). A stopped controller never delivers a second frame, which is why earlier one-shot code
  only worked once per boot.
- `k10.camera.capture(path[, out_w])` waits for the newest finished frame, invalidates the PSRAM cache and
  writes a PPM scaled to `out_w` (default 240 so it fits the panel); returns the frame byte count plus the
  written width and height.
- `k10.camera.gain(r, g, b)` sets per-channel multipliers (0.1-4.0) applied while converting, for when the
  sensor's own white balance drifts on a one-shot frame.
- Frame buffers come from octal PSRAM, so `CONFIG_SPIRAM*` must stay enabled and `CONFIG_CAMERA_GC2145`
  plus the 640x480 DVP format have to be selected in sdkconfig.

Two colour/timing facts cost the most time here:

- XCLK must match the selected format (`DVP_8bit_20Minput...` wants 20 MHz). At the board default of
  6 MHz the frame comes back 98% white, because the sensor never drives valid data.
- The DVP path stores RGB565 with red in the **low** 5 bits, so a straight `(msb<<8)|lsb` read gives a
  blue cast; red and blue have to be swapped in the RGB888 conversion.

Verified on hardware: `PID=0x2145`, format `DVP_8bit_20Minput_RGB565_BE_640x480_15fps`, every grab
reports 614400 bytes, the PPM measures a mean of 223/245/230 with max 249, and
`examples/camera_demo.lua` captures and shows the frame on the panel.

`examples/camera.lua` is a small camera app built on these bindings: A shoots and saves
`/storage/IMGxxxx.ppm` (shutter tone, LED flash, the shot stays on screen), B walks the gallery with
`k10.fs.list`. Copy it to `/storage/main.lua` to boot straight into the app.

Camera status (2026-12): ported to `espressif/esp32-camera` (the stack the K10 Arduino build uses).
`esp_camera_init()` succeeds, the sensor answers as `PID=0x2145`, and captures return a full buffer — but
every frame is noisy/incomplete: `cam_hal` reports `FB-SIZE: n != expected` (about 90% of the frame
arrives) at both 640x480 and 320x240, with 10 MHz and 20 MHz XCLK. The same pattern appeared earlier with
the esp_cam_sensor and esp_video stacks, so it looks physical (camera FPC seating or a pin map that does
not match this unit) rather than a software-stack problem.

History: **unreliable**. Pulling a 640x480 capture off the board shows the buffer is
only about half filled (content in the top ~40%, black below) and the colours are wrong, even though
`received_size` reports the full 614400 bytes. The frame the sensor sends does not match the
RGB565 640x480 assumption the driver's format name suggests - roughly half the expected bytes arrive,
which looks like an 8-bit-per-pixel (YUV422) stream being read as 16-bit RGB565. Switching to the
driver's `DVP_YUV422_320X240_13FPS` (UYVY, 10 MHz XCLK) produced no frames at all (timeout), so that
path still needs work. Diagnostics kept: `camera.raw()` (dumps the raw buffer), `camera.gain()`,
`camera.ae()`, `camera.test_pattern()`; the host-side analysis scripts live outside the repo.

Known limits: one-shot grabs only (the DVP pipeline stalls when start/stop is cycled quickly, so
continuous preview and auto-exposure convergence are not implemented yet), and the display and camera
share PSRAM/DMA bandwidth.

## microSD card

- The TF slot shares SPI3 with the LCD: CS=40, MISO=41, MOSI=21, SCLK=12 (Arduino variant `SS=40`,
  `MISO=41`, `MOSI=21`, `SCK=12`; ESP-Claw's K10 config has no SD entry, so the variant file is the
  tested source).
- `k10.sd.mount([freq_khz])` mounts the card read/write at `/sdcard` (default 20 MHz),
  `k10.sd.unmount()`, and `k10.sd.info()` returns total/free KiB.
- The LCD and the card share one bus: `k10_spi_bus_ready()` owns `spi_bus_initialize` and the display
  driver reuses it, with MISO=41 on the bus so the card can answer.

Status: implemented, not yet verified on hardware. On the bench unit the card probe returns
`ESP_ERR_INVALID_RESPONSE` (`send_if_cond` no answer), which is what an empty slot or an unseated card
looks like. Insert a FAT-formatted microSD and re-run `k10.sd.mount()`.

## Audio

- Output: I2S0 standard mode, 16-bit stereo, 24 kHz, MCLK=3, BCLK=0, WS=38, DOUT=45 to the NS4168 amp.
  These are the pins from ESP-Claw's tested K10 board config, not guesses.
- `k10.audio.volume(0-100)` scales samples in software (default 30).
- `k10.audio.tone(hz, ms)` streams a sine wave; notes can be sequenced for simple melodies.
- `k10.audio.play(path)` streams a 16-bit PCM WAV (mono or stereo) from the FAT partition and
  follows the file's own sample rate.
- `k10.audio.stop()` pushes silence.

- `k10.audio.record(ms, path)` records from the ES7243E mics as a 16-bit stereo 24 kHz WAV and returns
  the number of bytes written.
- `k10.audio.level(ms)` returns the input RMS over `ms` plus the sample count, which is how the mic
  path is checked without a speaker.

Codec notes: ES7243E sits at 7-bit I2C address 0x11 and is brought up with the register sequence from
`esp_codec_dev`'s `es7243e.c`. The enable step resets the PGA to its lowest gain, so the driver re-applies
`0x20/0x21 = 0x1A` (+30 dB) afterwards; without that the mic reads near-silence (RMS 4 instead of 60+).

Verified by ear on hardware: 440 Hz / 660 Hz beeps, an eight-note scale and the first phrase of
Ode to Joy all played, and `examples/audio_demo.lua` drives the screen while it plays.

Not implemented: TTS, audio effects.

## Drawing and orientation

- Panel: ILI9341, 240x320 portrait, **not touch**, SPI3 (MOSI=21, SCLK=12, CS=14, DC=13).
- `k10.display.rotate(mode)` is a bitmask: `4` = swap_xy, `2` = mirror_x, `1` = mirror_y.
  The default is mode `1` (no swap + mirror_y), which is the upright 240x320 framing on a K10.
  Modes that set swap_xy report 320x240.
- `k10.display.text(x, y, text, fg[, bg[, scale]])` renders the built-in 5x7 ASCII font
  (Adafruit public-domain table) into one DMA buffer and blits it. `bg` defaults to black;
  there is no transparency, each call paints its own rectangle.
- `k10.display.line(x0, y0, x1, y1, rgb)` is Bresenham over single-pixel windows.
- `k10.display.frame(x, y, w, h[, rgb[, thickness]])` draws a rectangle outline.
- `k10.display.image(path[, x, y])` blits a binary PPM (`P6`) file from `/storage`; it must fit
  the panel and stay under 1 MB. Convert with `magick in.png -resize 240x320 out.ppm`.
- Colours are `0xRRGGBB`. The panel runs in RGB element order; BGR swapped red and blue.

`examples/hardware_demo.lua` is the combined demo (frame, text, sensors, image, buttons, RGB).

## Hardware bindings

`k10` is a global table registered before `main.lua` runs.

| Call | Returns | Notes |
| --- | --- | --- |
| `k10.delay(ms)` | - | FreeRTOS delay |
| `k10.millis()` | number | milliseconds since boot |
| `k10.i2c_scan()` | table of addresses | probes 0x08-0x77 |
| `k10.display.init()` | true, or nil + err | ILI9341 over SPI3 |
| `k10.display.size()` | w, h | 320, 240 |
| `k10.display.fill(rgb)` | true | fills the whole panel |
| `k10.display.rect(x, y, w, h, rgb)` | true | top-left origin |
| `k10.display.pixel(x, y, rgb)` | true | single pixel |
| `k10.display.backlight(on)` | true | expander P00 |
| `k10.display.text(x, y, s, fg[, bg[, scale]])` | true | built-in 5x7 font, scale 1-4 |
| `k10.display.line(x0, y0, x1, y1, rgb)` | true | Bresenham |
| `k10.display.frame(x, y, w, h[, rgb[, t]])` | true | rectangle outline |
| `k10.display.image(path[, x, y])` | true, w, h, or nil + err | binary PPM (P6) |
| `k10.display.rotate(mode)` | w, h | bitmask: 4 swap, 2 mirror_x, 1 mirror_y |
| `k10.button.pressed("A"/"B")` | boolean | 5x5 ms debounce, like the K10 library |
| `k10.button.read()` | {A=, B=, raw=} | raw is the 16-bit expander input |
| `k10.sensor.temp()` / `.hum()` | number, or nil + err | AHT20, C / %RH |
| `k10.sensor.accel()` | gx, gy, gz | SC7A20, in g |
| `k10.sensor.light()` | lux, ch0, ch1, or nil + err | LTR-303 |
| `k10.rgb.init(count)` | true | WS2812 on GPIO46 |
| `k10.rgb.set(i, r, g, b)` | true | 0-based index |
| `k10.rgb.fill(r, g, b)` / `.refresh()` / `.clear()` | true | buffer, then push |
| `k10.audio.tone(hz, ms)` | true | sine through I2S0 |
| `k10.audio.play(path)` | true, or nil + err | 16-bit PCM WAV |
| `k10.audio.stop()` | true | silence |
| `k10.audio.volume(0-100)` | number | software gain |
| `k10.audio.record(ms, path)` | bytes | ES7243E mics to WAV |
| `k10.audio.level(ms)` | rms, samples | mic check without a speaker |
| `k10.sd.mount([freq_khz])` | true, or nil + err | mounts FAT at /sdcard |
| `k10.sd.unmount()` | true | unmount |
| `k10.sd.info()` | total_kb, free_kb | filesystem stats |
| `k10.camera.init()` | true, or nil + err | GC2145 over DVP |
| `k10.camera.info()` | w, h, name | sensor info |
| `k10.camera.capture(path[, out_w])` | bytes, w, h | writes a PPM frame |

Pins: display SPI3 MOSI=21 SCLK=12 CS=14 DC=13; I2C port 1 SDA=47 SCL=48 at 100 kHz;
XL9535 expander at 0x20 (P00 backlight, P01 camera reset, P02 KeyB, P14 KeyA);
AHT20 0x38, SC7A20 0x19, LTR-303 0x29, ES7243E 0x11; WS2812 strip on GPIO46.

Verified on hardware:

| Peripheral | Status |
| --- | --- |
| Display | fill/rect/pixel draw correctly; colours and orientation confirmed on screen |
| RGB strip | 3 LEDs driven through RMT |
| AHT20 | real readings, e.g. 27.4 C / 41.4 %RH |
| SC7A20 | distinct axis values; needs bit7 set on the sub-address to auto-increment |
| Buttons | A and B readable, idle raw stable (0xB807); unused expander pins float |
| LTR-303 | absent on this unit: 0x29 does not ACK even after expander init |

`examples/hardware_demo.lua` exercises all of the above in one loop.

Not implemented yet: text rendering, images, camera, audio, SD card, deep sleep.

## Display colour format

The panel does **not** take standard RGB565. A raw-frame probe on the device
showed it wants BGR565 with the two bytes reversed:

    t = ((b & 0xF8) << 8) | ((g & 0xFC) << 3) | (r >> 3)
    pixel = (t << 8) | (t >> 8)

Both  and  use that mapping. Long transfers are
also pushed band by band through a small internal-RAM buffer: with the camera
streaming into PSRAM, DMA reads straight from PSRAM came out corrupted.

