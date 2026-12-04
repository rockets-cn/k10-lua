-- hardware demo: screen, RGB strip, sensors, buttons
assert(k10.display.init(), "display init failed")
local w, h = k10.display.size()
k10.display.fill(0x101820)
k10.display.rect(0, 0, w, 28, 0x206040)
k10.rgb.init(3)

while true do
  local t, hum = k10.sensor.temp(), k10.sensor.hum()
  local ax, ay, az = k10.sensor.accel()
  print(string.format("t=%.1fC rh=%.1f%% accel=%.2f,%.2f,%.2f",
    t or -99, hum or -99, ax or 0, ay or 0, az or 0))

  if k10.button.pressed("A") then
    k10.display.fill(0x004020)
    k10.rgb.fill(0, 64, 0)
    k10.rgb.refresh()
  end
  if k10.button.pressed("B") then
    k10.display.fill(0x400020)
    k10.rgb.fill(64, 0, 0)
    k10.rgb.refresh()
  end
  k10.delay(300)
end
