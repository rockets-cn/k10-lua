# K10 Lua dashboard

`examples/k10_dashboard.lua` is a portrait, six-page demo for the K10.
It starts on a Wi-Fi status page and prints a readiness marker to serial.

| Page | What it shows | B action |
| --- | --- | --- |
| Network | SSID, IP, RSSI, last HTTP response and MQTT result | Connect if needed and run configured checks |
| Sensors | Temperature, humidity, 3-axis acceleration, light if available | Refresh and cycle the RGB LEDs |
| Camera | Sensor size, preview and last capture result | Start preview; press again to stop and verify a temporary photo |
| Audio | Mic RMS/sample count and speaker command result | Sample the mic and play a short tone; does not save a recording |
| Storage | Onboard FAT and optional TF card | Write and read back a small temporary file; never format |
| OTA / system | Firmware version, running and next slot, pending verification, Lua heap | Refresh; never downloads, confirms, or restarts firmware |

Tap **A** to change page. Hold **A+B** for about one second to stop the script.
The on-screen font is ASCII. The demo never changes `main.lua`.
It removes its temporary photos and file checks instead of keeping captured data.
An unavailable light sensor or TF card is displayed separately from other results.

## Start

```sh
python3 tools/k10lua.py --port /dev/cu.usbmodemXXXX put examples/k10_dashboard.lua /storage/k10_dashboard.lua --run
```

Without a config, the dashboard still works: it reads current Wi-Fi/OTA
status and runs the hardware pages. HTTP and MQTT are shown as not configured.
Use the networking firmware to see all network fields.

For network checks, pass a Lua table named `K10_DASHBOARD` from the serial
REPL if you want credentials in RAM only. The optional
`/storage/k10_dashboard_config.lua` should return the same table.
Do not commit a real password, token or private CA key, and do not store secrets
on the script partition unless you understand that it is readable from serial.
Use test accounts and private services for a public demonstration.

```lua
-- Template: replace endpoints locally; no public destinations are hard-coded.
K10_DASHBOARD = {
  ssid = "your 2.4 GHz network", password = "your lab password",
  ntp = "pool.ntp.org",
  http_url = "https://your-lab.example/status",
  mqtt_uri = "mqtts://your-lab.example:8883",
  topic_prefix = "lab/k10/dashboard",
  auto_network = true,           -- omit for manual B-trigger only
  duration_ms = 120000,          -- omit or set 0 to run until A+B
}
dofile("/storage/k10_dashboard.lua")
```

HTTP is a small GET. MQTT uses a per-run topic and publishes only the text
`demo` (not retained), then checks whether it receives that text back. No
images, audio, Wi-Fi credentials or sensor readings are transmitted.
A custom trusted root may be provided as `ca` in the config; TLS still
validates the name and certificate. For a secure firmware update use the
separate [OTA instructions](network.md#ota-migration-and-update).

The script accepts `selftest = true` for a serial smoke pass that draws all
six pages and reports to the host; it briefly operates the camera and speaker
and skips TF if unavailable. It does not simulate a physical button press or
validate the LCD image visually.
