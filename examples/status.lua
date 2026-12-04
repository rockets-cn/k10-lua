-- Status screen: proves the board is alive and shows the sensors.
k10.display.init()
local W, H = k10.display.rotate(1)
k10.rgb.init(3)

local function frame()
  k10.display.fill(0x101820)
  k10.display.rect(0, 0, W, 26, 0x1B5E20)
  k10.display.text(8, 8, "K10 LUA", 0xFFFFFF, 0x1B5E20, 2)
  local t, hum = k10.sensor.temp(), k10.sensor.hum()
  local ax, ay, az = k10.sensor.accel()
  k10.display.text(8, 40, string.format("temp  %.1f C", t or -99), 0xFFD54F, 0x101820, 1)
  k10.display.text(8, 56, string.format("humid %.0f %%", hum or -99), 0xFFD54F, 0x101820, 1)
  k10.display.text(8, 72, string.format("accel %.2f %.2f %.2f", ax or 0, ay or 0, az or 0), 0x80CBC4, 0x101820, 1)
  k10.display.text(8, 100, "A = red LED", 0xFFFFFF, 0x101820, 1)
  k10.display.text(8, 116, "B = green LED", 0xFFFFFF, 0x101820, 1)
  k10.display.text(8, H - 20, "serial REPL is live", 0x546E7A, 0x101820, 1)
end

local n = 0
while true do
  frame()
  n = n + 1
  k10.display.text(W - 40, H - 20, string.format("%04d", n % 10000), 0x546E7A, 0x101820, 1)
  if k10.button.pressed("A") then
    k10.rgb.fill(64, 0, 0)
  elseif k10.button.pressed("B") then
    k10.rgb.fill(0, 64, 0)
  else
    k10.rgb.fill(0, 0, 12)
  end
  k10.rgb.refresh()
  k10.delay(1000)
end
