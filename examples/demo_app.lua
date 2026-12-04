-- Demo app: climate + tilt viewfinder, A shoots a photo, B shows sensors.
k10.display.init()
local W, H = k10.display.rotate(1)
local ok_cam = k10.camera.init()
k10.rgb.init(3)

local function bar(label, value, max, y, colour)
  k10.display.text(6, y, label, 0xFFFFFF, 0x101820, 1)
  local w = math.floor((W - 20) * math.min(value / max, 1))
  k10.display.rect(6, y + 12, W - 20, 8, 0x263238)
  if w > 0 then k10.display.rect(6, y + 12, w, 8, colour) end
end

local function panel(msg)
  k10.display.fill(0x101820)
  k10.display.text(6, 6, "K10 LUA", 0xFFFFFF, 0x101820, 2)
  local t, hum = k10.sensor.temp(), k10.sensor.hum()
  local ax, ay, az = k10.sensor.accel()
  bar(string.format("TEMP %.1f C", t or 0), (t or 0) + 10, 60, 44, 0xEF5350)
  bar(string.format("HUMID %.0f %%", hum or 0), hum or 0, 100, 74, 0x42A5F5)
  bar(string.format("TILT %.1f", math.abs(ay or 0)), math.abs(ay or 0), 2, 104, 0x66BB6A)
  k10.display.text(6, 140, string.format("accel %.2f %.2f %.2f", ax or 0, ay or 0, az or 0), 0x90A4AE, 0x101820, 1)
  k10.display.text(6, 158, msg or "A shoot   B refresh", 0xFFD54F, 0x101820, 1)
end

panel("starting...")
while true do
  local btn = k10.button.read()
  if btn.A and ok_cam then
    k10.rgb.fill(64, 64, 64)
    k10.rgb.refresh()
    k10.audio.tone(1200, 60)
    local i = 1
    while k10.fs.exists(string.format("/storage/PIC%04d.ppm", i)) do i = i + 1 end
    local path = string.format("/storage/PIC%04d.ppm", i)
    local bytes = k10.camera.capture(path, W)
    if bytes then
      k10.display.image(path, 0, 0)
      k10.display.text(6, H - 20, path:sub(9), 0xFFFFFF, 0x101820, 1)
      k10.delay(800)
    end
    panel("saved")
  elseif btn.B then
    k10.audio.tone(600, 60)
    panel("refreshed")
  end
  local lux = 0
  k10.rgb.fill(4, 12, 20)
  k10.rgb.refresh()
  k10.delay(200)
end
