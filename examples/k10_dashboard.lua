-- K10 Lua multi-page dashboard. A: page, B: action, hold A+B: quit.
-- Set K10_DASHBOARD in RAM, or supply /storage/k10_dashboard_config.lua.
local cfg = rawget(_G, "K10_DASHBOARD")
if not cfg then
  local file = io.open("/storage/k10_dashboard_config.lua", "r")
  if file then
    file:close()
    local ok, result = pcall(dofile, "/storage/k10_dashboard_config.lua")
    if ok and type(result) == "table" then cfg = result end
  end
end
cfg = type(cfg) == "table" and cfg or {}
local function text_value(v)
  if v == nil then return "--" end
  return tostring(v):gsub("[^ -~]", "?")
end
local function number(v, fmt)
  return type(v) == "number" and fmt:format(v) or "--"
end

local d, a, cam = k10.display, k10.audio, k10.camera
local has_network = k10.wifi and k10.http and k10.mqtt and k10.ota
local palette = {bg=0x101820, card=0x1A2732, text=0xF4F7FA, dim=0xACB9C5,
                 cyan=0x53DBEC, ok=0x72E2A2, caution=0xFFD176, muted=0x62717E}
local pages = {
  {"NETWORK","Check Wi-Fi / HTTP / MQTT"},
  {"SENSORS","Sample + cycle RGB"},
  {"CAMERA","Preview / capture test"},
  {"AUDIO","Mic + speaker test"},
  {"STORAGE","Test flash and TF card"},
  {"OTA / SYSTEM","Refresh slot and memory"},
}
local page, led = 1, 0
local W,H,dirty,live = 240,320,true,false
local rows = {}
local network = {http="Not configured", mqtt="Not configured", note="B: run network checks"}
local sense, photo, sound, storage = {}, {}, {}, {}
local function label(x,y,s,col,bg,scale)
  local n = math.max(0, math.floor((W-x-4)/(6*scale)))
  d.text(x,y,text_value(s):sub(1,n),col,bg,scale)
end
local function line(slot,key,value,col)
  if live and page==3 then return end -- camera preview owns the LCD until it stops
  local v=text_value(value)
  local stamp=key..":"..v..":"..tostring(col)
  if rows[slot]==stamp then return end
  rows[slot]=stamp
  local y=48+(slot-1)*45
  d.rect(8,y,W-16,39,palette.card)
  label(15,y+4,key,palette.dim,palette.card,1)
  label(15,y+17,v,col or palette.text,palette.card,#v>17 and 1 or 2)
end
local function chrome()
  rows={}
  d.fill(palette.bg)
  d.rect(0,0,W,39,palette.card)
  label(10,9,pages[page][1],palette.cyan,palette.card,2)
  label(W-39,13,page.."/"..#pages,palette.dim,palette.card,1)
  d.rect(0,H-36,W,36,palette.card)
  label(9,H-31,"A Page   B Test   A+B Exit",palette.text,palette.card,1)
  label(9,H-16,pages[page][2],palette.dim,palette.card,1)
  dirty=false
end
local function idle(ms) k10.delay(ms) end

local function read_sensors()
  local s=k10.sensor
  sense.t,sense.h = s.temp(),s.hum()
  sense.x,sense.y,sense.z = s.accel()
  sense.lux = s.light()
end
local function cycle_rgb()
  led=led%3+1
  local c=({{30,4,4,"Red"},{4,30,4,"Green"},{4,6,30,"Blue"}})[led]
  if k10.rgb.init(3) then
    k10.rgb.fill(c[1],c[2],c[3])
    k10.rgb.refresh()
    sense.rgb=c[4]
  else sense.rgb="Unavailable" end
end

local function wifi_state()
  if not has_network then return {} end
  return k10.wifi.status() or {}
end
local function network_test()
  if not has_network then network.note="Network firmware required"; return false end
  local st=wifi_state()
  if not st.connected and cfg.ssid then
    network.note="Joining Wi-Fi"
    line(5,"STATUS",network.note,palette.caution)
    local ok,e=k10.wifi.connect(cfg.ssid,cfg.password,12000)
    if not ok then network.note=text_value(e); return false end
    st=wifi_state()
  end
  if not st.connected then network.note="Set Wi-Fi config first"; return false end
  local tls=(cfg.http_url or ""):match("^https://") or (cfg.mqtt_uri or ""):match("^mqtts://")
  local clock_ok=true
  if tls then
    network.note="Syncing clock"
    line(5,"STATUS",network.note,palette.caution)
    clock_ok=select(1,k10.wifi.sync_time(cfg.ntp,6500))
  end
  local success=true
  if cfg.http_url then
    network.http="Checking"
    line(3,"HTTP / HTTPS",network.http,palette.caution)
    if clock_ok or not cfg.http_url:match("^https://") then
      local code,body=k10.http.request(cfg.http_url,{ca=cfg.ca})
      network.http=code and (code.." / "..#body.." B") or text_value(body)
      success=success and type(code)=="number" and code>=200 and code<300
    else network.http="Time sync failed";success=false end
  end
  if cfg.mqtt_uri then
    network.mqtt="Connecting"
    line(4,"MQTT",network.mqtt,palette.caution)
    local msg="TLS time not synced"
    if clock_ok or not cfg.mqtt_uri:match("^mqtts://") then
      local cid="k10dash-"..math.random(0x100000,0xffffff).."-"..k10.millis()
      local client,err=k10.mqtt.connect(cfg.mqtt_uri,{
        username=cfg.mqtt_user,password=cfg.mqtt_password,client_id=cid,ca=cfg.ca,
      })
      msg=text_value(err)
      if client then
        local ok,res=pcall(function()
          local deadline=k10.millis()+6000
          while not client:connected() and k10.millis()<deadline do idle(100) end
          if not client:connected() then return "Broker timeout" end
          local topic=(cfg.topic_prefix or "lab/k10/dashboard").."/"..cid
          if not client:subscribe(topic,1) then return "Subscribe failed" end
          idle(250)
          if not client:publish(topic,"demo",1,false) then return "Publish failed" end
          local t,b=client:poll(3000)
          if t==topic and b=="demo" then return "Loopback OK" end
          return "No loopback"
        end)
        client:close()
        msg=ok and res or "MQTT error"
      end
    end
    network.mqtt=msg
    success=success and msg=="Loopback OK"
  end
  network.note=success and "Checks done" or "Check a failed service"
  return success
end

local token=("%06x"):format(math.random(0xffffff))
local function track_file(root,suffix)
  local p=root.."/d"..token..suffix
  local existing=io.open(p,"rb")
  if existing then existing:close();return nil end
  return p
end
local function read_write(root)
  local p=track_file(root,".tmp")
  if not p then return false,"Test name in use" end
  local f,e=io.open(p,"wb")
  if not f then return false,text_value(e) end
  local data="K10 dashboard\0test"
  local ok=f:write(data)
  local closed=f:close()
  local b=io.open(p,"rb")
  local read=b and b:read("*a")
  if b then b:close() end
  local removed=os.remove(p)
  local pass=ok and closed and read==data and removed
  return not not pass,pass and "Write/read OK" or "File check failed"
end
local function storage_test()
  local flash,msg=read_write("/storage")
  storage.flash=msg
  local was_mounted=k10.sd.info()~=nil
  local now=was_mounted or k10.sd.mount(10000)
  if not now then storage.tf="Card unavailable";return flash,false end
  local total,free=k10.sd.info()
  local tf,res=read_write("/sdcard")
  storage.tf=res
  storage.space=free and ("Free "..math.floor(free/1024).." MiB") or "--"
  if not was_mounted then
    local unmounted=k10.sd.unmount()
    if not unmounted then storage.tf="Unmount failed"; tf=false end
  end
  return flash,tf
end

local function stop_camera()
  if not live then return end
  pcall(cam.preview,false)
  idle(400) -- background LCD transfer must finish before drawing another page
  live=false
  dirty=true
end
local function camera_test()
  if live then stop_camera() end
  local ok,e=cam.init()
  if not ok then photo.note=text_value(e);return false end
  local sw,sh=cam.info()
  photo.sensor=sw.."x"..sh
  idle(350)
  local p=track_file("/storage",".ppm")
  if not p then photo.note="Test name in use";return false end
  local rw,fw,fh=cam.capture(p,160)
  local f=io.open(p,"rb")
  local n=f and f:seek("end")
  if f then f:close() end
  local removed=(not f) or os.remove(p)
  if not rw or not n or n<160*120*3 or not removed then
    photo.note="Capture check failed";return false
  end
  photo.snap=fw.."x"..fh.." / "..n.." B"
  photo.note="Capture checked, deleted"
  return true
end
local function camera_button()
  if live then camera_test();return end
  local ok,e=cam.init()
  if not ok then photo.note=text_value(e);return end
  local sw,sh=cam.info()
  photo.sensor=sw.."x"..sh
  chrome()
  label(10,250,"B stops and checks a photo",palette.text,palette.bg,1)
  live=not not cam.preview(true,8,48,W-16)
  if not live then photo.note="Preview failed";dirty=true end
end

local function audio_test()
  collectgarbage("collect")
  local rms,samples=a.level(180)
  if not rms then print("DASH_MIC_ERROR",samples) end
  sound.mic=rms and (rms.." RMS / "..samples) or "Mic unavailable"
  local old=a.volume()
  a.volume(40)
  local ok,why=a.tone(660,220)
  if not ok then print("DASH_SPEAKER_ERROR",why) end
  a.stop()
  a.volume(old)
  sound.speaker=ok and "Tone sent (listen)" or "Tone failed"
  return type(rms)=="number" and samples>0 and not not ok
end

local function draw()
  if dirty then chrome() end
  if page==1 then
    local st=wifi_state()
    line(1,"WI-FI / SSID",st.connected and st.ssid or "Offline",st.connected and palette.ok or palette.caution)
    line(2,"IPv4 / RSSI",st.connected and (st.ip.." "..st.rssi.."dBm") or "No address")
    line(3,"HTTP / HTTPS",network.http)
    line(4,"MQTT",network.mqtt)
    line(5,"STATUS",network.note,palette.cyan)
  elseif page==2 then
    line(1,"TEMPERATURE",number(sense.t,"%.1f C"))
    line(2,"HUMIDITY",number(sense.h,"%.1f %%"))
    line(3,"ACCEL X Y Z (g)",number(sense.x,"%+.2f").." "..number(sense.y,"%+.2f").." "..number(sense.z,"%+.2f"))
    line(4,"LIGHT",type(sense.lux)=="number" and number(sense.lux,"%.1f lux") or "Unavailable")
    line(5,"RGB",sense.rgb or "B: cycle color")
  elseif page==3 and not live then
    line(1,"SENSOR",photo.sensor or "GC2145")
    line(2,"PREVIEW","B: start preview")
    line(3,"LAST PHOTO",photo.snap or "No capture yet")
    line(4,"STATUS",photo.note or "Images stay on K10")
  elseif page==4 then
    line(1,"MIC LEVEL",sound.mic or "B: sample microphone")
    line(2,"SPEAKER",sound.speaker or "B: play test tone")
    line(3,"AUDIO","24 kHz PCM")
    line(4,"PRIVACY","No recording saved")
  elseif page==5 then
    line(1,"ONBOARD FAT",storage.flash or "B: read/write test")
    line(2,"TF CARD",storage.tf or "Not tested")
    line(3,"TF SPACE",storage.space or "--")
    line(4,"SAFETY","No format or erase")
  elseif page==6 then
    local o=has_network and k10.ota.info() or {}
    line(1,"FIRMWARE",o.version)
    line(2,"ACTIVE / NEXT",(o.running or "--").." / "..(o.next or "--"))
    line(3,"PENDING VERIFY",o.pending_verify==nil and "--" or (o.pending_verify and "Yes" or "No"))
    line(4,"LUA HEAP",("%.0f KiB"):format(collectgarbage("count")))
    line(5,"OTA MODE","Status only")
  end
end

local action={network_test,function() read_sensors();cycle_rgb() end,
              camera_button,audio_test,storage_test,function() dirty=true end}
assert(d.init())
W,H=d.rotate(1)
assert(W>=224 and H>=300,"dashboard requires portrait display")
draw()
print("K10_DASHBOARD_READY",W,H)
local function run()
  local net_ok=true
  if cfg.auto_network then net_ok=network_test() end
  if cfg.selftest then
    print("DASH_WIFI",wifi_state().connected,network.http,network.mqtt)
    page=2;dirty=true;read_sensors();cycle_rgb();draw()
    print("DASH_SENSORS",sense.t,sense.h,sense.x,sense.lux,sense.rgb)
    page=3;dirty=true;draw()
    local cap=camera_test()
    camera_button();idle(700)
    local frames=live and cam.frames() or 0
    stop_camera()
    print("DASH_CAMERA",cap,frames,photo.note,photo.snap)
    page=4;dirty=true;draw();local aud=audio_test();print("DASH_AUDIO",aud,sound.mic)
    page=5;dirty=true;draw();local flash,tf=storage_test();print("DASH_STORAGE",flash,tf)
    page=6;dirty=true;draw();local o=has_network and k10.ota.info() or {}
    print("DASH_OTA",o.version,o.running,o.next,o.pending_verify)
    assert(cap and frames>0,"camera check failed")
    assert(aud,"audio check failed")
    assert(flash,"internal flash check failed")
    assert(net_ok,"configured network service check failed")
    page=1;dirty=true;draw()
    print("K10_DASHBOARD_SMOKE_COMPLETE")
    return
  end
  local started,last= k10.millis(),0
  local held,prevA,prevB=nil,false,false
  local maxms=math.max(0,tonumber(cfg.duration_ms) or 0)
  while maxms==0 or k10.millis()-started<maxms do
    local ba,bb=k10.button.pressed("A"),k10.button.pressed("B")
    local now=k10.millis()
    if ba and bb then
      held=held or now
      if now-held>=900 then break end
    else
      held=nil
      if ba and not prevA then
        stop_camera()
        page=page%#pages+1
        if page==2 then read_sensors() end
        dirty=true
      elseif bb and not prevB then
        draw()
        action[page]()
      end
    end
    prevA,prevB=ba,bb
    if dirty or now-last>=450 then
      if page==2 then read_sensors() end
      draw()
      last=now
    end
    idle(60)
  end
end
local ok,e=pcall(run)
stop_camera()
if k10.rgb.clear() then k10.rgb.refresh() end
if not ok then
  print("K10_DASHBOARD_ERROR",e)
  d.fill(palette.bg)
  label(10,18,"Demo stopped",palette.caution,palette.bg,2)
  label(10,48,e,palette.text,palette.bg,1)
  error(e)
end
print("K10_DASHBOARD_DONE")
