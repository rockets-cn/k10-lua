-- Camera demo: capture one GC2145 frame to PPM and show it on the panel.
-- Pins come from ESP-Claw's tested K10 board config (DVP 8-bit).
k10.display.init()
k10.display.fill(0x000000)
k10.display.text(8, 8, "camera demo", 0xFFFFFF, 0x000000, 2)

local ok, why = k10.camera.init()
if not ok then
  k10.display.text(8, 40, tostring(why), 0xFF0000, 0x000000, 1)
  print("camera init failed:", why)
  return
end
local w, h, name = k10.camera.info()
k10.display.text(8, 40, string.format("%s %dx%d", name, w, h), 0x80CBC4, 0x000000, 1)

local bytes = k10.camera.capture("/storage/shot.ppm")
k10.display.text(8, 56, string.format("captured %s bytes", tostring(bytes)), 0xFFD54F, 0x000000, 1)
k10.display.image("/storage/shot.ppm", 0, 80)
print("camera demo finished", bytes)
