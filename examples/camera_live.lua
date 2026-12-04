-- Live camera: keeps the viewfinder running on the panel.
-- A = take a still, B = gallery.
k10.display.init()
local W, H = k10.display.rotate(1)
k10.camera.init()
k10.rgb.init(3)

local FW = W
local VH = 180

local function chrome(msg)
  k10.display.rect(0, VH, W, H - VH, 0x101820)
  k10.display.text(6, VH + 6, "K10 LIVE", 0xFFFFFF, 0x101820, 2)
  k10.display.text(6, VH + 30, "A shoot   B gallery", 0xFFD54F, 0x101820, 1)
  if msg then
    k10.display.text(6, VH + 48, msg, 0x80CBC4, 0x101820, 1)
  end
end

local function shoot()
  local i = 1
  while k10.fs.exists(string.format("/storage/IMG%04d.ppm", i)) do
    i = i + 1
  end
  local path = string.format("/storage/IMG%04d.ppm", i)
  k10.rgb.fill(64, 64, 64)
  k10.rgb.refresh()
  local bytes = k10.camera.capture(path, W)
  chrome(bytes and ("saved " .. path:sub(9)) or "capture failed")
  k10.delay(900)
  chrome()
end

k10.display.fill(0x101820)
chrome("starting...")
local frames, t0 = 0, k10.millis()
while true do
  k10.camera.preview(0, 0, FW)
  frames = frames + 1
  if frames % 20 == 0 then
    local dt = k10.millis() - t0
    if dt > 0 then
      print(string.format("preview %.1f fps", 20000 / dt))
    end
    t0 = k10.millis()
  end
  if k10.button.pressed("A") then
    shoot()
  elseif k10.button.pressed("B") then
    chrome("gallery: see /storage/*.ppm")
    k10.delay(800)
    chrome()
  end
end
