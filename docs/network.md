# Lua networking on UNIHIKER K10

This feature set is in development. It does not start a Wi-Fi access point,
web listener, MQTT broker, or automatic updater. Use a trusted 2.4 GHz network.
The C APIs usually return `nil, message` on operational errors; invalid arguments
can raise Lua errors. Long calls block the calling Lua task. Put long workflows
in an app task if you need the serial REPL to stay responsive.

## Wi-Fi station

```lua
assert(k10.wifi.connect("2.4 GHz SSID", "passphrase", 15000))
local st = assert(k10.wifi.status())
print(st.connected, st.ip, st.rssi)
assert(k10.wifi.sync_time("pool.ntp.org", 10000)) -- before TLS
-- k10.wifi.disconnect()
```

Connect waits for IPv4 DHCP. Passwords passed to the driver are stored in RAM.
Do not hard-code them in a tracked project or paste them into an archived REPL
log. Avoid storing them in the script partition unless you understand that it
is readable from serial. The script decides whether to reconnect.

## HTTP and HTTPS

```lua
local code, body = k10.http.request("https://example.com/")
assert(code, body)
print(code, #body)
local code2, response = k10.http.request("http://lab-server.local/echo", {
  method = "POST", body = '{"ok":true}', content_type = "application/json"
})
assert(code2, response)
```

`request(url[, opts])` supports GET, POST, PUT and DELETE. Both request and
response bodies are limited to 64 KiB. The function returns the HTTP status and
the response body, including for HTTP errors. Redirects are not followed.
HTTPS verifies the server name and certificate using the built-in CA bundle
or a custom PEM root passed as `opts.ca`. Sync the clock before TLS. Use plain
HTTP only with services you trust on an isolated LAN, not for credentials.

## MQTT

```lua
local m = assert(k10.mqtt.connect("mqtts://broker.example.com:8883", {
  client_id = "my-k10", username = "device", password = "secret",
}))
local deadline = k10.millis() + 8000
while not m:connected() and k10.millis() < deadline do k10.delay(100) end
assert(m:connected(), "broker not connected")
assert(m:subscribe("lab/k10/command", 1))
assert(m:publish("lab/k10/state", "ready", 1, false))
local topic, payload = m:poll(3000)
if topic then print(topic, #payload) end
print("Dropped incoming messages:", m:dropped())
m:close()
```

Connect starts a client in the background. The board reconnects through
ESP-MQTT when the broker link drops; for a fresh broker session the script
should wait for reconnection and subscribe again. Check `connected()` before
sending, and do not interpret a returned message ID as delivery confirmation.
The incoming queue holds four messages; each topic may be up to 256 bytes and
each payload up to 2,048 bytes. Oversized or excess inbound messages are counted
by `dropped()`. `poll` returns `nil` when idle. `mqtts://` uses the verified
CA bundle or `ca` from the options; `mqtt://` is for a trusted local broker.

## OTA migration and update

**First install is via USB**, not OTA from the previous single-factory layout.
Back up the entire board if converting from factory firmware, and back up your
Lua files. On a K10 already using this project's 16 MiB layout, the Wi-Fi
build keeps the NVS, PHY and FAT storage locations the same. It replaces the
factory application area with two 1,728 KiB slots and adds OTA metadata, so
the initial migration must flash the matching bootloader, partition table,
and application as one USB build. Do not erase the chip just to migrate the table.
Use a spare board for the first validation.

Serve the **application** image `build/k10-lua.bin` from a trusted HTTPS origin
with a direct HTTP 200 response and a reliable content length. This is not a
combined firmware image. For a local TLS test, pass your private CA PEM as the
second argument. TLS does not replace signed apps/secure boot in production.

```lua
assert(k10.wifi.sync_time())
local info = k10.ota.info()
print(info.version, info.running, info.next, info.pending_verify)
assert(k10.ota.update("https://updates.example.com/k10-lua.bin"))
k10.ota.reboot() -- explicit; update() does not reboot
```

After the first boot of the candidate app, verify that it works before calling
`k10.ota.confirm()`. With the matching rollback bootloader, restarting an
unconfirmed candidate lets the bootloader fall back to the prior valid slot.
Do not call `confirm()` unconditionally at the top of an untested script.
Only a complete, validated image with the same project name is selected; an
HTTP redirect or a failed download cannot select the candidate. Supported
target is this K10 project, not arbitrary firmware.
