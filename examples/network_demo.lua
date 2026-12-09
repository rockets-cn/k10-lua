-- Put a private config in /storage/net_config.lua (do not commit it).
-- Return {ssid=..., password=..., http_url=..., mqtt_uri=..., topic=...}
-- Optional fields: ntp, ca, mqtt_username, mqtt_password. Nothing is auto-updated.
local config = dofile("/storage/net_config.lua")
assert(k10.wifi.connect(config.ssid, config.password))
local wifi = assert(k10.wifi.status())
print("IPv4:", wifi.ip, "RSSI:", wifi.rssi)

local function is_tls(uri)
  return uri and (uri:match("^https://") or uri:match("^mqtts://"))
end
if is_tls(config.http_url) or is_tls(config.mqtt_uri) then
  assert(k10.wifi.sync_time(config.ntp))
end

if config.http_url then
  local code, body = k10.http.request(config.http_url, {ca=config.ca})
  assert(code, body)
  print("HTTP:", code, #body, "bytes")
end

if config.mqtt_uri then
  local c = assert(k10.mqtt.connect(config.mqtt_uri, {
    username=config.mqtt_username, password=config.mqtt_password, ca=config.ca
  }))
  local ok, err = pcall(function()
    local limit = k10.millis() + 8000
    while not c:connected() and k10.millis() < limit do k10.delay(100) end
    assert(c:connected(), "MQTT connection timed out")
    local topic = assert(config.topic, "set a test topic in net_config.lua")
    assert(c:subscribe(topic, 1))
    assert(c:publish(topic, "k10 network demo", 1, false))
    local received, body = c:poll(5000)
    assert(received == topic and body == "k10 network demo", "MQTT loopback not received")
    print("MQTT loopback passed:", received)
  end)
  c:close()
  assert(ok, err)
end

local ota = k10.ota.info()
print("Firmware:", ota.version, "slot:", ota.running, "next:", ota.next)
