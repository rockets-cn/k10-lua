-- Capability smoke test: prints PASS/FAIL for every documented area.
local fails = 0
local function check(name, ok, extra)
  if ok then
    print(string.format("PASS %-14s %s", name, extra or ""))
  else
    fails = fails + 1
    print(string.format("FAIL %-14s %s", name, extra or ""))
  end
end

local w, h = k10.display.init(), nil
w, h = k10.display.rotate(1)
check("display", w == 240 and h == 320, string.format("%dx%d", w, h))
k10.display.fill(0x101820)
check("fill/text", k10.display.text(6, 6, "SELFTEST", 0xFFFFFF, 0x101820, 2))
check("rect", k10.display.rect(6, 30, 60, 20, 0xF800))
check("line", k10.display.line(6, 60, 200, 60, 0x07E0))
check("frame", k10.display.frame(6, 70, 60, 30, 0x001F))
check("pixel", k10.display.pixel(100, 100, 0xFFFF))

check("rgb", k10.rgb.init(3) ~= nil)
k10.rgb.fill(0, 8, 0)
check("rgb.refresh", k10.rgb.refresh() ~= nil)

local b = k10.button.read("A")
check("buttons", b ~= nil, tostring(b))

local t, hum = k10.sensor.temp(), k10.sensor.hum()
check("aht20", t ~= nil and hum ~= nil, string.format("%.1fC %.0f%%", t or -99, hum or -99))
local ax, ay, az = k10.sensor.accel()
check("sc7a20", ax ~= nil, string.format("%.2f %.2f %.2f", ax or 0, ay or 0, az or 0))

check("tone", k10.audio.tone(880, 80) ~= nil)
local rms = k10.audio.level(120)
check("mic", rms ~= nil, string.format("rms=%s", tostring(rms)))

local f = io.open("/storage/selftest.txt", "w")
if f then f:write("ok\n") f:close() end
local g = io.open("/storage/selftest.txt", "r")
local line = g and g:read("l")
if g then g:close() end
check("fat write", line == "ok", tostring(line))
check("fs.list", (k10.fs.list("/storage") or {})[1] ~= nil)

local ok = k10.camera.init()
local cw, ch = k10.camera.info()
check("camera", ok == true, string.format("%sx%s", tostring(cw), tostring(ch)))
k10.delay(300)
local bytes = k10.camera.capture("/storage/selftest.ppm", 120)
check("capture", bytes ~= nil, tostring(bytes))
check("preview", k10.camera.preview(0, 0, 240) ~= nil)

local sd_ok, sd_err = k10.sd.mount()
check("sd card", sd_ok == true, tostring(sd_err or "mounted"))
if sd_ok then k10.sd.unmount() end

print(string.format("MEM kbytes=%.1f", collectgarbage("count")))
print(string.format("RESULT failures=%d", fails))
