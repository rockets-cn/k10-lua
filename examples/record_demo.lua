-- Record 3 s from the ES7243E mics, then play it back.
-- k10.audio.level(ms) returns input RMS; k10.audio.record(ms, path) writes a 16-bit stereo WAV.

k10.display.init()
k10.display.fill(0x101820)
k10.display.text(8, 8, "record demo", 0xFFFFFF, 0x101820, 2)

local lvl = k10.audio.level(400)
k10.display.text(8, 40, string.format("mic rms %d", lvl), 0x80CBC4, 0x101820, 1)

k10.display.text(8, 70, "recording 3s...", 0xFFD54F, 0x101820, 1)
local bytes = k10.audio.record(3000, "/storage/rec_demo.wav")
k10.display.text(8, 100, string.format("wrote %d bytes", bytes or 0), 0xFFD54F, 0x101820, 1)

k10.display.text(8, 130, "playing back", 0x80CBC4, 0x101820, 1)
k10.audio.volume(80)
k10.audio.play("/storage/rec_demo.wav")
k10.display.text(8, 160, "done", 0x2E7D32, 0x101820, 1)
print("record demo finished")
