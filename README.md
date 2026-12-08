# k10-lua — a MicroPython-style Lua firmware for the UNIHIKER K10

A minimal ESP-IDF firmware that boots a **Lua 5.5** interpreter, keeps one long-lived
`lua_State`, auto-runs `/storage/main.lua`, and exposes a line-based upload protocol so a
host script can push `.lua` files over USB serial and run them immediately.

Verified on two real UNIHIKER K10 boards (ESP32-S3, 16 MB flash, 8 MB octal PSRAM,
USB-Serial-JTAG): flash OK, boot prints `k10lua ready: Lua 5.5, scripts at /storage`, and
`ls` / `put --run` / `exec` / `cat` / `hex` / `rm` all pass against the FAT script partition.
`1/3` returns `0.333333343` and `2^10` returns `1024.0`, confirming single-precision Lua numbers.
`/storage/main.lua` runs in its own FreeRTOS task with its own `lua_State`, so the serial REPL
stays usable while an app owns the screen and the camera.
Phase 2 hardware bindings are implemented and were exercised on a real K10 (display, RGB strip, AHT20, SC7A20, buttons); the LTR-303 does not answer on the tested unit.

## Build and flash

```bash
. ~/.espressif/v5.5.4/esp-idf/export.sh
export IDF_COMPONENT_CACHE_PATH=$PWD/../.idf-cache     # sandbox-friendly component cache
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor              # hold BOOT while plugging in for download mode
```

Use the 16 MB flash configuration for this firmware. The older 8 MB layout is no longer used.

Flash layout (`partitions.csv`, 16 MB): nvs 24 K, phy 4 K, OTA metadata, two 1,728 KiB application slots,
storage FAT 12.5 MiB @0x380000 (auto-formatted on first boot). A default 240x180 PPM photo uses roughly 127 KiB, so the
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

## Wi-Fi, HTTP, MQTT and OTA

Lua exposes `k10.wifi`, `k10.http`, `k10.mqtt` and `k10.ota`.
See [network API and migration instructions](docs/network.md) and
[the serial demo](examples/network_demo.lua) or [the on-screen dashboard](docs/dashboard.md). The first migration to the two-slot
OTA layout needs a USB flash of the matching build, not an OTA upload.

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

Errors are printed as `ERR <message>`; Lua tracebacks land there verbatim. The
CLI's `put --run` runs only after the board acknowledges the complete upload.
A failed upload or run exits nonzero. Update the firmware and CLI together.

Uploads (maximum 256 KiB) stage data next to the destination, then replace it
only after a successful write and close. The suffixes `.k10part` and `.k10bak`
are reserved. If power drops between renaming the old file and installing the
new one, the next upload of that path recovers the backup first. Boot also
checks the backup for `/storage/main.lua`. These steps do not make FAT immune
to filesystem corruption during a power loss.

## Layout

```
CMakeLists.txt          project
partitions.csv          16 MB layout with the FAT script partition
sdkconfig.defaults      esp32s3, 16 MB flash, USB-Serial-JTAG console, CONFIG_LUA_MAXSTACK=3000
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

- SoC ESP32-S3, 16 MB flash with 8 MB octal PSRAM on the tested boards.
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

GC2145 on DVP, pins taken from the schematic (not just the board yaml): XCLK=7, PCLK=17, VSYNC=4,
HREF=5, data D2..D9 = 8, 10, 11, 9, 18, 16, 15, 6. SCCB shares the I2C bus at 0x3C (port 1,
SDA=47, SCL=48), so `camera.init()` hands esp32-camera the existing bus instead of creating a second
controller on the same two pins.

The driver stack is `espressif/esp32-camera` with the parameters the factory Arduino build uses:
`PIXFORMAT_RGB565`, `FRAMESIZE_QVGA`, `fb_count = 2`, 20 MHz XCLK, `CAMERA_FB_IN_PSRAM`. Two
register writes on top of that, both measured on the device:

- page 1 register `0x13` = `0x30` — the sensor's default exposure blows indoor scenes out to white,
  and the bundled GC2145 driver has no usable exposure API (`set_exposure_ctrl` is a stub),
- page 0 registers `0x07/0x08` = `0x00/0x80` — shorter vertical blanking, which lifts the stream from
  12 to 14 fps. Anything smaller (`0x0020`) stops frame delivery with `cam_hal: Failed to get frame`.

API:

- `k10.camera.init()` — starts the stream, applies the exposure and blanking values above.
- `k10.camera.info()` — width, height, sensor name.
- `k10.camera.capture(path[, out_w])` — newest frame to a PPM scaled to `out_w` (default 240), with
  grey-world white balance; returns the frame byte count plus the written size.
- `k10.camera.preview([x, y, out_w])` — one frame straight to the panel, no file in between.
  `preview(true, x, y, w)` / `preview(false)` start and stop a background task instead.
- `k10.camera.ae(level)` / `exposure(level)` — raw page-1 exposure value; `k10.camera.gain(r, g, b)`
  — per-channel multipliers; `k10.camera.raw(path)` — dump the untouched frame buffer.
- `k10.camera.reg(page, addr, value)` and `k10.camera.frames()` — debug hooks used for the tuning above.

Three hardware behaviours cost the most time here, all confirmed on two different boards:

- **Panel colour format.** The ILI9341 does not take standard RGB565. A six-candidate raw-frame probe
  (`display.raw_rect` writes 16-bit values untouched) showed it wants BGR565 with the two bytes
  reversed: `t = ((b & 0xF8) << 8) | ((g & 0xFC) << 3) | (r >> 3); pixel = (t << 8) | (t >> 8)`.
  Saturated colour bars look plausible under several wrong layouts, so only a labelled probe settles it.
- **DMA source memory.** With the camera streaming into PSRAM, drawing a large area straight from PSRAM
  comes out torn. Areas now go band by band through a 7.7 KB internal-RAM buffer, and each band waits
  for `on_color_trans_done` before the buffer is touched again.
- **White balance.** Full grey-world correction turns a red object cyan, because a scene dominated by
  one colour is not grey. Gains are square-rooted and clamped to 0.85–1.20.

Throughput: a frame costs about 79 ms end to end — roughly 66 ms waiting for the sensor, the rest is
conversion plus six SPI transfers — which is the 12.9 fps the live app reports. 18 fps is out of
reach: GC2145 streams at about 15 fps in this mode.

`examples/camera.lua` is the stills app (A shoots and saves `/storage/IMGxxxx.ppm` with a shutter tone
and LED flash, B walks the gallery via `k10.fs.list`). `examples/camera_live.lua` is the viewfinder:
preview fills the top 180 rows, the chrome below shows the key hints. Copy either to `/storage/main.lua`
to boot straight into it.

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
- Colours are `0xRRGGBB`, and the packing is handled inside the bindings (see "Display colour
  format" below - the panel is BGR565 with the two bytes reversed).
- Do not clear the whole panel in a loop: `k10.display.fill` pushes 153 KB over SPI (~17 ms), so a
  full clear plus redraw every frame flickers. Paint the static chrome once and repaint only the
  rectangles that changed; `examples/tilt_rgb.lua` does that.

`examples/hardware_demo.lua` is the combined demo (frame, text, sensors, image, buttons, RGB).
`examples/selftest.lua` checks every binding on the device and prints PASS/FAIL per area.
`examples/demo_app.lua` is a small climate panel where A shoots a photo through the camera.
`examples/tilt_rgb.lua` turns the accelerometer into an RGB lamp: the lean direction picks the hue,
how far you lean picks the brightness, and the panel draws a bubble level (A tares, B resets).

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
| `k10.camera.preview([x, y, out_w])` | w, h | one frame straight to the panel |
| `k10.camera.preview(true, x, y, w)` / `(false)` | true | background preview task on/off |
| `k10.camera.ae(level)` / `.gain(r, g, b)` | value | exposure and channel gains |
| `k10.camera.raw(path)` | bytes | untouched frame buffer |

Pins: display SPI3 MOSI=21 SCLK=12 CS=14 DC=13; I2C port 1 SDA=47 SCL=48 at 100 kHz;
XL9535 expander at 0x20 (P00 backlight, P01 camera reset, P02 KeyB, P14 KeyA);
AHT20 0x38, SC7A20 0x19, LTR-303 0x29, ES7243E 0x11; WS2812 strip on GPIO46.

Verified on hardware:

| Peripheral | Status |
| --- | --- |
| Display | fill/rect/text/image draw correctly; panel needs BGR565 with reversed bytes |
| RGB strip | 3 LEDs driven through RMT |
| AHT20 | real readings, e.g. 27.4 C / 41.4 %RH |
| SC7A20 | distinct axis values; needs bit7 set on the sub-address to auto-increment |
| Buttons | A and B readable, idle raw stable (0xB807); unused expander pins float |
| LTR-303 | absent on this unit: 0x29 does not ACK even after expander init |
| Camera | GC2145 streams and previews; 12.9 fps, colours and stills verified |

`examples/hardware_demo.lua` exercises all of the above in one loop.

Not implemented yet: text rendering, images, camera, audio, SD card, deep sleep.

## Display colour format

The panel does **not** take standard RGB565. A raw-frame probe on the device
showed it wants BGR565 with the two bytes reversed:

    t = ((b & 0xF8) << 8) | ((g & 0xFC) << 3) | (r >> 3)
    pixel = (t << 8) | (t >> 8)

Both `k10.display.*` and `k10.camera.preview()` use that mapping. Long transfers are
also pushed band by band through a small internal-RAM buffer: with the camera
streaming into PSRAM, DMA reads straight from PSRAM came out corrupted.

## Contributing / 欢迎贡献

This firmware exists because a few hardware details were measured the hard way. Contributions that
save the next person that work are very welcome — 中文、English 都可以。

**最容易上手的贡献**

| 想做的事 | 从哪开始 |
| --- | --- |
| 写一个 Lua 示例（小游戏、仪表盘、拍照工具） | `examples/`，复制一个现有脚本改，保持纯 ASCII |
| 报硬件差异 | 开 issue，附上板号、MAC 前缀、日志与照片 |
| 补一个绑定（ADC、PWM、舵机、深睡…） | `main/k10_modules.c` 加 `l_*` 函数并在 `*_funcs` 注册 |
| 修文档 | `README.md`，尤其是你踩过的坑 |
| 让 agent 更会写 K10 Lua | `skills/k10-lua/SKILL.md`（仓库里已带一份，可装到 `~/.claude/skills/`） |

**提 PR 前请先跑一遍自检**（接上板子）：

```bash
python3 tools/k10lua.py --port /dev/cu.usbmodem11101 put examples/selftest.lua /storage/selftest.lua
python3 tools/k10lua.py --port /dev/cu.usbmodem11101 exec 'dofile("/storage/selftest.lua")'
```

期望看到除 `sd card`（无卡）外全部 `PASS`。改了 C 绑定就贴出这块输出；改的是 Lua 示例，
说明在真机上看到的现象即可。

**已知空白，欢迎认领**

- TF 卡读写尚未在真卡上验证过（代码已就绪，只缺一张 FAT 卡）
- 已加入 Wi-Fi STA、HTTP/HTTPS、MQTT/TLS 和双槽 OTA；已验证局域网升级和回滚，公网下载稳定性待验证。见[联网说明](docs/network.md)和[板载演示](docs/dashboard.md)。
- 没有 ADC、PWM、舵机、电机绑定；屏幕不是触摸屏
- LTR-303 光照传感器在已知两台机器上都不应答
- 没有深睡与电源管理；长时间（小时级）稳定性未测
- Lua 堆起步约 27 KB，大项目需要的内存策略还没人做过

**约定**

- 引脚、寄存器、时序这类结论请写**实测依据**（日志、测量值、照片），不要只写结论
- 保持示例能直接在 `/storage` 上跑，不依赖本机路径
- 提交信息写清楚"为什么"，改动的硬件行为放进 `README.md` 对应小节
