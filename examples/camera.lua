-- K10 camera app: A = shoot + save, B = gallery.
-- Requires the k10-lua firmware (camera, display, fs, buttons, rgb, audio bindings).

local DIR = "/storage"
local photos = {}

k10.display.init()
local W, H = k10.display.rotate(1)

-- Paint something immediately: camera init takes about a second.
k10.display.fill(0x101820)
k10.display.text(8, 8, "K10 CAMERA", 0xFFFFFF, 0x101820, 2)
k10.display.text(8, 40, "starting camera...", 0x80CBC4, 0x101820, 1)

local cam_ok, cam_err = k10.camera.init()
k10.rgb.init(3)
k10.audio.volume(45)

local function rescan()
  photos = {}
  local names = k10.fs.list(DIR) or {}
  for _, n in ipairs(names) do
    if n:match("^IMG%d+%.ppm$") then
      photos[#photos + 1] = DIR .. "/" .. n
    end
  end
  table.sort(photos)
end

local function next_name()
  for i = 1, 9999 do
    local p = string.format("%s/IMG%04d.ppm", DIR, i)
    if not k10.fs.exists(p) then
      return p
    end
  end
  return DIR .. "/IMG9999.ppm"
end

local function header(text, color)
  k10.display.rect(0, 0, W, 22, 0x101820)
  k10.display.text(6, 7, text, color or 0xFFFFFF, 0x101820, 1)
end

local function viewfinder(msg)
  k10.display.fill(0x101820)
  header("K10 CAMERA")
  if not cam_ok then
    k10.display.text(6, 40, tostring(cam_err), 0xFF5252, 0x101820, 1)
    return
  end
  k10.display.text(6, 32, string.format("photos on card: %d", #photos), 0x80CBC4, 0x101820, 1)
  k10.display.text(6, 48, "A = shoot", 0xFFD54F, 0x101820, 1)
  k10.display.text(6, 64, "B = gallery", 0xFFD54F, 0x101820, 1)
  if msg then
    k10.display.text(6, 96, msg, 0xFFFFFF, 0x101820, 1)
  end
  local t, hum = k10.sensor.temp(), k10.sensor.hum()
  if t then
    k10.display.text(6, H - 24, string.format("%.1f C  %.0f %%", t, hum or 0), 0x546E7A, 0x101820, 1)
  end
  k10.rgb.fill(0, 0, 16)
  k10.rgb.refresh()
end

local function shoot()
  local path = next_name()
  k10.rgb.fill(64, 64, 64)
  k10.rgb.refresh()
  k10.audio.tone(1200, 50)
  local bytes = k10.camera.capture(path, W)
  if not bytes then
    viewfinder("capture failed")
    return
  end
  k10.rgb.fill(0, 64, 0)
  k10.rgb.refresh()
  rescan()
  k10.display.fill(0x000000)
  header("saved " .. path:sub(#DIR + 2), 0x80CBC4)
  k10.display.image(path, 0, 22)
  k10.delay(900)
  viewfinder(string.format("%d bytes", bytes))
end

local function gallery()
  rescan()
  if #photos == 0 then
    viewfinder("no photos yet")
    return
  end
  local i = #photos
  while true do
    k10.display.fill(0x000000)
    header(string.format("gallery %.0f/%d", i, #photos))
    k10.display.image(photos[i], 0, 22)
    local t0 = k10.millis()
    local advance = false
    while k10.millis() - t0 < 20000 do
      if k10.button.pressed("A") then
        return
      end
      if k10.button.pressed("B") then
        advance = true
        break
      end
      k10.delay(40)
    end
    if not advance then
      return
    end
    i = i + 1
    if i > #photos then
      i = 1
    end
  end
end

rescan()
viewfinder()
while true do
  if k10.button.pressed("A") then
    shoot()
  elseif k10.button.pressed("B") then
    gallery()
    viewfinder()
  end
  k10.delay(40)
end
