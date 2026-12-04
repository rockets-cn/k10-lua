---
name: k10-lua
description: Use when writing, running, flashing or debugging Lua programs for the UNIHIKER K10 with the k10-lua firmware (github.com/rockets-cn/k10-lua) — drawing on the ILI9341 panel, reading the AHT20/SC7A20/XL9535 buttons, driving the RGB strip and I2S audio, capturing or previewing the GC2145 camera, uploading .lua over USB serial, or diagnosing colour, tearing, timeout and storage problems on that board.
---

# UNIHIKER K10 — Lua firmware

<objective>
Write and run Lua 5.5 programs on a UNIHIKER K10 whose firmware is
https://github.com/rockets-cn/k10-lua (ESP-IDF + espressif/lua). The board boots
`/storage/main.lua` from a FAT partition and exposes a serial REPL plus a small line
protocol, so a host script can push files and run them immediately.
</objective>

<ground_truth>
* Firmware repo: `github.com/rockets-cn/k10-lua` — build with ESP-IDF v5.5.x, flash with `idf.py -p <port> flash`.
* Board: ESP32-S3, 16 MB flash, 8 MB octal PSRAM, USB-Serial-JTAG console (`/dev/cu.usbmodem*` on macOS).
* Host tool: `tools/k10lua.py` (pyserial). Commands: `put <local> <remote>`, `exec '<lua>'`, `run <remote>`, `ls`, `cat`, `rm`.
* Everything a program needs is in the `main/*.c` bindings and documented in the repo README; the API tables there are the source of truth. `examples/selftest.lua` exercises every binding and prints PASS/FAIL.
</ground_truth>

<runtime_model>
* `/storage/main.lua` runs in its **own FreeRTOS task with its own `lua_State`**, so the serial REPL keeps working while the app owns the screen and camera. Do not try to start a program synchronously from the REPL and expect the prompt back.
* A program that loops forever must call `k10.delay(ms)`; a tight busy loop starves the display and the REPL.
* The camera is a single resource: an app that keeps previewing must stop it (or simply not capture) before asking the REPL to capture, otherwise the second consumer times out.
* Numbers are single precision (`1/3` → `0.333333343`), integers are 32-bit. Use `//` or `math.floor` — there is no implicit float→int truncation in the C bindings.
</runtime_model>

<api_essentials>
```lua
k10.display.init()                       -- idempotent; also called by every draw
k10.display.rotate(mode)                 -- bitmask 4=swap, 2=mirror_x, 1=mirror_y; returns w, h
                                          -- mode 1 (default) = 240x320 portrait
k10.display.fill(rgb)                    -- 0xRRGGBB
k10.display.rect(x, y, w, h, rgb)
k10.display.text(x, y, s[, fg[, bg[, scale]]])
k10.display.line(x0, y0, x1, y1, rgb)
k10.display.frame(x, y, w, h[, rgb[, thickness]])
k10.display.image(path[, x, y])          -- binary PPM (P6) only
k10.display.backlight(on)                -- through the XL9535 expander

k10.button.pressed("A"|"B")              -- debounced boolean
k10.button.read()                        -- { A = bool, B = bool, raw = 16-bit expander value }

k10.sensor.temp() / .hum()               -- AHT20, °C / %RH
k10.sensor.accel()                       -- gx, gy, gz in g (SC7A20)

k10.rgb.init(n) / .set(i, r, g, b) / .fill(r, g, b) / .refresh()

k10.audio.tone(hz, ms) / .play(path) / .stop() / .volume(0-100)
k10.audio.record(ms, path)               -- ES7243E mics to WAV
k10.audio.level(ms)                      -- rms of the mic input

k10.fs.list(dir) / .exists(path) / .remove(path)
io.open / io.lines work on /storage

k10.camera.init()                        -- GC2145 via esp32-camera
k10.camera.info()                        -- w, h, sensor name
k10.camera.capture(path[, out_w])        -- PPM still, returns bytes, w, h
k10.camera.preview([x, y, out_w])        -- one frame straight to the panel
k10.camera.preview(true, x, y, w) / (false)  -- background preview task on/off
k10.camera.ae(level) / .gain(r, g, b)    -- exposure (raw page-1 value) and channel gains
k10.camera.raw(path)                     -- untouched frame buffer

k10.sd.mount([freq_khz]) / .unmount() / .info()
k10.delay(ms) / k10.millis()
```
</api_essentials>

<rules_that_cost_time>
These are measured on hardware, not preferences. Breaking them produces exactly the failure named.

1. **Never hand-roll panel colour conversion.** The ILI9341 wants BGR565 with the two bytes reversed: `t = ((b & 0xF8) << 8) | ((g & 0xFC) << 3) | (r >> 3); pixel = (t << 8) | (t >> 8)`. Use `k10.display.*`; only reach for `k10.display.raw_rect(x, y, w, h, value)` (raw 16-bit) when probing. Wrong packing looks like "everything is purple/cyan" while saturated test bars still look plausible.
2. **Do not draw big areas from PSRAM while the camera streams.** The display driver copies band by band through internal RAM and waits for the SPI transfer to finish; a program that writes its own buffers must keep them valid until `on_color_trans_done` (the built-in calls already do).
3. **Camera exposure default is 0x30.** The sensor's stock exposure burns indoor scenes white and the bundled driver has no working AE API. Adjust with `k10.camera.ae(v)` (bigger = brighter; 0x04…0x40 measured sane range).
4. **White balance is deliberately weak.** Full grey-world correction turns a red object cyan; gains are square-rooted and clamped. Do not "fix" that by making it stronger.
5. **Never clear the whole panel in a loop.** A full-screen `display.fill` pushes 153 KB over SPI
   (~17 ms); doing it every frame at 12 fps reads as flicker. Paint the static chrome once, then erase and
   redraw only the rectangles that changed (a dot, a text line, a bar). `examples/tilt_rgb.lua` is the
   reference implementation.
6. **Preview runs at ~12.9 fps** (≈79 ms per frame: ~66 ms waiting for the sensor, the rest conversion plus six SPI transfers). The sensor caps near 15 fps, so 18+ is not reachable in this mode. Design UIs around ~12 fps, not 30.
7. **Storage is 12.5 MB** at `/storage` (16 MB layout). A write that fails must be treated as an error — a silent full filesystem once produced 0-byte and truncated PPMs.
8. **Binary files do not survive `cat`.** Newline translation corrupts them. Pull with the firmware's `#hex <path>` command and decode host-side.
9. **No network stack** in this firmware: no WiFi, HTTP or MQTT. Do not emit code that assumes it.
</rules_that_cost_time>

<workflow_new_program>
1. Write the script locally (keep it ASCII, no `require` of missing modules).
2. `python3 tools/k10lua.py --port <port> put app.lua /storage/main.lua`
3. Reset the board (`python -m esptool --port <port> --after hard_reset run`, or replug) — only boot runs `main.lua`.
4. Watch the log for `-- starting /storage/main.lua` and the `ili9341` init line; then confirm the REPL still answers `exec 'print(k10.millis())'`.
5. Iterate small pieces with `exec '...'` instead of rebooting: `k10.display.*` and `k10.sensor.*` are safe to poke while an app runs, the camera is not.
6. Before declaring done: run `examples/selftest.lua` (or the subset you touched) and read the PASS/FAIL lines.
</workflow_new_program>

<symptom_table>
| Symptom | Cause and fix |
| --- | --- |
| Screen black, no prompt | `/storage/main.lua` missing after `erase-flash`; upload it again. A single boot banner + working blind `exec` means the board is alive, not crashed. |
| Prompt invisible right after connecting | The first `> ` is printed during the USB reset window; send a newline and it returns. |
| Everything purple/cyan | Wrong pixel packing (rule 1) or grey-world WB over-correcting (rule 4). |
| Torn streaks on big images | Buffer reused while the SPI transfer was still reading it (rule 2). |
| `cam_hal: FB-SIZE: n != expected` | Frames arriving short; check `frame_size`/`xclk` match the sensor mode (RGB565 + QVGA + 20 MHz works). |
| `cam_hal: Failed to get frame` | Sensor registers were pushed too far (e.g. vertical blanking below 0x0080); reset the board to restore defaults. |
| `EV-VSYNC-OVF` in the log | Harmless occasional vsync overflow while previewing. |
| Photo file empty or truncated | Filesystem full (rule 6). |
| App runs but REPL looks dead | App is busy-looping without `k10.delay`; or it holds the camera while the REPL tries to use it. |
</symptom_table>

<limits>
* No ADC, PWM, servo or motor bindings; the panel is not a touchscreen.
* TF card code exists but has not been verified against a real card.
* The light sensor (LTR-303) does not answer on the known units.
* Lua heap at rest is ~27 KB used; big tables and long strings need care.
* Deep sleep and power management are not implemented.
</limits>

<success_criteria>
* The program boots from `/storage/main.lua`, keeps its UI responsive at ~12 fps or better for camera work, and leaves the serial REPL usable.
* Colours are correct without custom packing code; no torn regions; no silent write failures.
* `examples/selftest.lua` reports PASS for every area the program depends on.
</success_criteria>
