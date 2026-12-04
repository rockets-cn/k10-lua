-- Audio demo: K10 speaker through I2S0 + NS4168 (pins from the ESP-Claw board config).
-- k10.audio.volume(0-100), k10.audio.tone(hz, ms), k10.audio.play(path.wav), k10.audio.stop()

k10.audio.volume(60)
k10.display.init()
k10.display.fill(0x101820)
k10.display.text(8, 8, "audio demo", 0xFFFFFF, 0x101820, 2)

local scale = { 262, 294, 330, 349, 392, 440, 494, 523 }
local names = { "C4", "D4", "E4", "F4", "G4", "A4", "B4", "C5" }
for i = 1, #scale do
  k10.display.text(8, 40 + (i - 1) * 16, names[i], 0x80CBC4, 0x101820, 1)
  k10.audio.tone(scale[i], 280)
  k10.delay(40)
end

-- Ode to Joy (first phrase), quarter notes at 300 ms
local tune = { 330, 330, 349, 392, 392, 349, 330, 294, 262, 262, 294, 330, 330, 294, 294 }
for i = 1, #tune do
  k10.audio.tone(tune[i], 300)
  k10.delay(40)
end
k10.display.text(8, 200, "done", 0xFFD54F, 0x101820, 1)
print("audio demo finished")