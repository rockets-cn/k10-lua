-- Tilt lamp: the accelerometer picks the LED colour, screen shows a bubble level.
-- Flat = dim; the further you lean, the brighter it gets. A tares, B re-zeroes.
k10.display.init()
local W, H = k10.display.rotate(1)
k10.rgb.init(3)

local LED_MAX = 96
local ALPHA = 0.25

local off_x, off_y, off_z = 0, 0, 0
local sx, sy, sz = 0, 0, 1

local function clamp(v, lo, hi)
  if v < lo then return lo end
  if v > hi then return hi end
  return v
end

-- hue 0..1 -> rgb 0..1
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

-- Direction of the lean picks the hue, its size picks the brightness:
-- lean right = red, forward = green, left = cyan, back = violet, flat = dim.
local function colour_for(x, y)
  local mag = clamp(math.sqrt(x * x + y * y), 0, 1)
  if mag < 0.08 then
    return 4, 4, 4            -- sitting flat: a dim neutral, so it looks idle
  end
  local hue = (math.atan(y, x) / (2 * math.pi)) % 1
  local r, g, b = hue_rgb(hue)
  local level = 8 + math.floor(mag * (LED_MAX - 8))
  return math.floor(r * level), math.floor(g * level), math.floor(b * level)
end

local function draw_level()
  k10.display.fill(0x101820)
  k10.display.text(6, 6, "TILT LAMP", 0xFFFFFF, 0x101820, 2)
  k10.display.text(6, 34, string.format("x %+.2f  y %+.2f  z %+.2f", sx, sy, sz), 0x90A4AE, 0x101820, 1)
  local cx, cy, rad = W // 2, 160, 86
  k10.display.frame(cx - rad, cy - rad, rad * 2, rad * 2, 0x546E7A)
  k10.display.line(cx - rad, cy, cx + rad, cy, 0x37474F)
  k10.display.line(cx, cy - rad, cx, cy + rad, 0x37474F)
  local bx = clamp(cx + math.floor(sx * rad), cx - rad + 4, cx + rad - 4)
  local by = clamp(cy + math.floor(sy * rad), cy - rad + 4, cy + rad - 4)
  k10.display.rect(bx - 7, by - 7, 14, 14, 0xFFD54F)
  local r, g, b = colour_for(sx, sy)
  k10.display.rect(16, 268, W - 32, 16, 0x263238)
  k10.display.rect(16, 268, math.floor((W - 32) * math.min((r + g + b) / 288, 1)), 16, 0x42A5F5)
  k10.display.text(16, 292, string.format("rgb %d,%d,%d", r, g, b), 0x90A4AE, 0x101820, 1)
  k10.display.text(16, H - 18, "A tare   B reset", 0x78909C, 0x101820, 1)
end

draw_level()
local last_print = 0

while true do
  local ax, ay, az = k10.sensor.accel()
  if ax then
    local tx, ty = ax - off_x, ay - off_y
    sx = sx + (tx - sx) * ALPHA
    sy = sy + (ty - sy) * ALPHA
    sz = (az or 1) - off_z

    local r, g, b = colour_for(sx, sy)
    k10.rgb.fill(r, g, b)
    k10.rgb.refresh()
    draw_level()

    local now = k10.millis()
    if now - last_print > 5000 then
      last_print = now
      print(string.format("tilt x=%+.2f y=%+.2f  rgb=%d,%d,%d", sx, sy, r, g, b))
    end
  end

  if k10.button.pressed("A") then
    off_x, off_y, off_z = ax or 0, ay or 0, az or 0
    k10.audio.tone(1400, 50)
  elseif k10.button.pressed("B") then
    off_x, off_y, off_z = 0, 0, 0
    k10.audio.tone(700, 50)
  end

  k10.delay(60)
end
