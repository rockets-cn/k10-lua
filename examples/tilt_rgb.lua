-- Tilt lamp: accelerometer picks the LED colour, panel shows a bubble level.
-- The screen is drawn once and only the dirty rectangles are repainted, so it
-- does not flicker the way a full clear + redraw does.
k10.display.init()
local W, H = k10.display.rotate(1)
k10.rgb.init(3)

local BG = 0x101820
local LED_MAX = 96
local ALPHA = 0.25
local CX, CY, RAD = W // 2, 160, 86

local off_x, off_y, off_z = 0, 0, 0
local sx, sy = 0, 0

local function clamp(v, lo, hi)
  if v < lo then return lo end
  if v > hi then return hi end
  return v
end

local function hue_rgb(h)
  local i = math.floor(h * 6) % 6
  local f = h * 6 - math.floor(h * 6)
  local q, t = 1 - f, f
  if i == 0 then return 1, t, 0
  elseif i == 1 then return q, 1, 0
  elseif i == 2 then return 0, 1, t
  elseif i == 3 then return 0, q, 1
  elseif i == 4 then return t, 0, 1
  else return 1, 0, q end
end

local function colour_for(x, y)
  local mag = clamp(math.sqrt(x * x + y * y), 0, 1)
  if mag < 0.08 then return 4, 4, 4 end
  local hue = (math.atan(y, x) / (2 * math.pi)) % 1
  local r, g, b = hue_rgb(hue)
  local level = 8 + math.floor(mag * (LED_MAX - 8))
  return math.floor(r * level), math.floor(g * level), math.floor(b * level)
end

-- static chrome, painted once
local function draw_chrome()
  k10.display.fill(BG)
  k10.display.text(6, 6, "TILT LAMP", 0xFFFFFF, BG, 2)
  k10.display.frame(CX - RAD, CY - RAD, RAD * 2, RAD * 2, 0x546E7A)
  k10.display.line(CX - RAD, CY, CX + RAD, CY, 0x37474F)
  k10.display.line(CX, CY - RAD, CX, CY + RAD, 0x37474F)
  k10.display.rect(16, 268, W - 32, 16, 0x263238)
  k10.display.text(16, H - 18, "A tare   B reset", 0x78909C, BG, 1)
end

local last_dot = { x = nil, y = nil }
local last_axes, last_rgb, last_level = "", "", -1

local function repaint(sx_, sy_, r, g, b)
  -- bubble: erase the previous marker, then draw the new one
  local bx = clamp(CX + math.floor(sx_ * RAD), CX - RAD + 6, CX + RAD - 6)
  local by = clamp(CY + math.floor(sy_ * RAD), CY - RAD + 6, CY + RAD - 6)
  if last_dot.x ~= bx or last_dot.y ~= by then
    if last_dot.x then
      k10.display.rect(last_dot.x - 8, last_dot.y - 8, 16, 16, BG)
      k10.display.line(CX - RAD, CY, CX + RAD, CY, 0x37474F)
      k10.display.line(CX, CY - RAD, CX, CY + RAD, 0x37474F)
    end
    k10.display.rect(bx - 7, by - 7, 14, 14, 0xFFD54F)
    last_dot.x, last_dot.y = bx, by
  end

  local axes = string.format("x %+.2f  y %+.2f", sx_, sy_)
  if axes ~= last_axes then
    last_axes = axes
    k10.display.rect(6, 34, W - 12, 12, BG)
    k10.display.text(6, 34, axes, 0x90A4AE, BG, 1)
  end

  local level = math.floor((r + g + b) / 3)
  if level ~= last_level then
    last_level = level
    k10.display.rect(16, 270, W - 32, 12, 0x263238)
    local fillw = math.floor((W - 32) * math.min(level / LED_MAX, 1))
    if fillw > 0 then
      k10.display.rect(16, 270, fillw, 12, 0x42A5F5)
    end
  end

  local rgb = string.format("rgb %3d,%3d,%3d", r, g, b)
  if rgb ~= last_rgb then
    last_rgb = rgb
    k10.display.rect(16, 292, W - 32, 12, BG)
    k10.display.text(16, 292, rgb, 0x90A4AE, BG, 1)
  end
end

draw_chrome()
local last_print = 0

while true do
  local ax, ay, az = k10.sensor.accel()
  if ax then
    sx = sx + ((ax - off_x) - sx) * ALPHA
    sy = sy + ((ay - off_y) - sy) * ALPHA
    local r, g, b = colour_for(sx, sy)
    k10.rgb.fill(r, g, b)
    k10.rgb.refresh()
    repaint(sx, sy, r, g, b)

    local now = k10.millis()
    if now - last_print > 5000 then
      last_print = now
      print(string.format("tilt x=%+.2f y=%+.2f  rgb=%d,%d,%d", sx, sy, r, g, b))
    end
  end

  if k10.button.pressed("A") then
    off_x, off_y = ax or 0, ay or 0
    k10.audio.tone(1400, 50)
  elseif k10.button.pressed("B") then
    off_x, off_y = 0, 0
    k10.audio.tone(700, 50)
  end

  k10.delay(80)
end
