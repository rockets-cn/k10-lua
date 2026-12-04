-- hardware + drawing demo for the K10 (portrait 240x320 panel)
local W, H = k10.display.rotate(1)   -- no swap + mirror_y: upright portrait
assert(W == 240 and H == 320, "unexpected panel size")
k10.display.fill(0x101820)
k10.display.frame(2, 2, W - 4, H - 4, 0x2E7D32, 2)
k10.display.text(8, 8, "K10 Lua 5.5", 0xFFFFFF, 0x101820, 2)
k10.display.text(8, 30, "240x320 portrait", 0x80CBC4, 0x101820, 1)
k10.display.rect(8, 46, W - 16, 2, 0x2E7D32)

local t = k10.sensor.temp()
local hum = k10.sensor.hum()
local ax, ay, az = k10.sensor.accel()
k10.display.text(8, 56, string.format("T %.1f C  RH %.1f %%", t or -99, hum or -99), 0xFFD54F, 0x101820, 1)
k10.display.text(8, 70, string.format("accel %.2f %.2f %.2f", ax or 0, ay or 0, az or 0), 0xFFD54F, 0x101820, 1)

k10.display.image("/storage/test.ppm", 8, 90)

k10.rgb.init(3)
local frame = 0
while true do
  frame = frame + 1
  if k10.button.pressed("A") then
    k10.display.text(8, H - 20, "A pressed          ", 0xFFFFFF, 0x101820, 1)
    k10.rgb.fill(0, 48, 0)
  elseif k10.button.pressed("B") then
    k10.display.text(8, H - 20, "B pressed          ", 0xFFFFFF, 0x101820, 1)
    k10.rgb.fill(48, 0, 0)
  else
    k10.display.text(8, H - 20, string.format("frame %-6d      ", frame), 0x546E7A, 0x101820, 1)
    k10.rgb.fill(0, 0, 24)
  end
  k10.rgb.refresh()
  k10.delay(200)
end
