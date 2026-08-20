/***********************************************************************
 *  FOOD TRUCK TEMP/MOISTURE LOGGER  — Dashboard fix (values now show)
 *  ESP32-S3 + DS1307 + SHT31 + WS2812 (GPIO12)
 *  Flash: 16MB (FFat for /log.csv) | I2C: SDA=8, SCL=9
 *
 *  LOG FORMAT:   YYYY-MM-DD-HH-mm,TempC,RH%
 *  INTERVAL:     60s (independent of WiFi)
 *  AP:           Boot 60s; with client, turns off 60s after last /status.
 *
 *  LED (simple, non-overlapping):
 *    start 2× pink, system check 2× violet, log green, AP blue breathing,
 *    error red, reset 2× orange, download sky-blue fade; sleep default OFF.
 ***********************************************************************/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <FFat.h>
#include <Adafruit_NeoPixel.h>
#include <Adafruit_SHT31.h>
#include <RTClib.h>
#include "esp_sleep.h"
#include <math.h>

/* ---------------- Pins / HW ---------------- */
#define I2C_SDA         8
#define I2C_SCL         9
#define LED_PIN         12

/* ---------------- WiFi / AP ---------------- */
static const char* AP_SSID = "TruckLogger";   // open AP
#define AP_BOOT_WINDOW_MS   60000UL
#define AP_IDLE_TIMEOUT_MS  60000UL
#define DNS_PORT            53

/* ---------------- Logging ------------------ */
#define LOG_INTERVAL_MS     60000UL
static const char* LOG_FILE = "/log.csv";
#define DASH_LAST_LINES     20

/* ---------------- LED --------------------- */
#define LED_PIXELS          1
#define LED_BASE_BRIGHTNESS 80

/* ---------------- Devices ----------------- */
#define SHT31_ADDR          0x44

/* ---------------- Debug ------------------- */
#define DBG(fmt, ...)  Serial.printf("[DBG] " fmt, ##__VA_ARGS__)
#define ERR(fmt, ...)  Serial.printf("[ERR] " fmt, ##__VA_ARGS__)
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---------------- Globals ----------------- */
Adafruit_SHT31 sht31 = Adafruit_SHT31();
RTC_DS1307 rtc;
Adafruit_NeoPixel led(LED_PIXELS, LED_PIN, NEO_GRB + NEO_KHZ800);

WebServer server(80);
DNSServer dnsServer;

bool apOn = false;
unsigned long apStartMillis = 0;
unsigned long lastHttpActivityMillis = 0;
unsigned long nextLogMillis = 0;
unsigned long bootMillis = 0;

bool gRTCok=false, gSHTok=false, gFSok=false;

/* ====================== LED ENGINE (simple, no overlap) ====================== */
enum LedBase : uint8_t { BASE_OFF=0, BASE_AP_BREATH };
enum LedEff  : uint8_t { EFF_NONE=0, EFF_BLINK, EFF_FADE };
static LedBase baseMode = BASE_OFF;

static LedEff  effType = EFF_NONE;
static uint32_t effStart = 0, effDur = 0;
static uint8_t effR=0, effG=0, effB=0;
static uint16_t effOnMs = 0, effOffMs = 0;

static inline float easeIO(float t) { return 0.5f * (1.0f - cosf(t * (float)M_PI)); }
static inline void ledWrite(uint8_t r, uint8_t g, uint8_t b) { led.setPixelColor(0, led.Color(r,g,b)); led.show(); }
static inline void ledOff() { led.clear(); led.show(); }

static void ledStartBlink(uint8_t r, uint8_t g, uint8_t b, uint8_t repeats=1, uint16_t onMs=140, uint16_t offMs=140) {
  if (effType != EFF_NONE) return;
  effType = EFF_BLINK; effStart = millis(); effDur = (uint32_t)repeats*(onMs+offMs);
  effR=r; effG=g; effB=b; effOnMs=onMs; effOffMs=offMs;
}
static void ledStartFade(uint8_t r, uint8_t g, uint8_t b, uint16_t durMs=600) {
  if (effType != EFF_NONE) return;
  effType = EFF_FADE; effStart = millis(); effDur = durMs; effR=r; effG=g; effB=b;
}
static void ledSetBase(LedBase m) { baseMode = m; }

static void ledTick() {
  uint32_t now = millis();
  if (effType == EFF_BLINK) {
    uint32_t elapsed = now - effStart;
    if (elapsed >= effDur) { effType = EFF_NONE; if (baseMode==BASE_OFF) ledOff(); return; }
    uint32_t cycle = effOnMs + effOffMs;
    uint32_t inCycle = elapsed % cycle;
    if (inCycle < effOnMs) ledWrite(effR, effG, effB); else ledOff();
    return;
  }
  if (effType == EFF_FADE) {
    uint32_t elapsed = now - effStart;
    if (elapsed >= effDur) { effType = EFF_NONE; if (baseMode==BASE_OFF) ledOff(); return; }
    float x = easeIO((float)elapsed / (float)effDur);
    ledWrite((uint8_t)(effR*x),(uint8_t)(effG*x),(uint8_t)(effB*x));
    return;
  }
  if (baseMode == BASE_AP_BREATH) {
    const float period = 1600.0f;
    float phase = fmodf((float)(now % (uint32_t)period), period) / period;
    float s = 0.10f + 0.90f * easeIO(phase);
    uint8_t r=0, g=(uint8_t)(30*s), b=(uint8_t)(255*s);
    ledWrite(r,g,b);
  } else {
    ledOff();
  }
}

/* Convenience LED triggers */
static inline void blink_pink2()    { ledStartBlink(255,  60, 160, 2); }
static inline void blink_violet2()  { ledStartBlink(180,   0, 255, 2); }
static inline void blink_green1()   { ledStartBlink(  0, 255,  40, 1, 130, 120); }
static inline void blink_red1()     { ledStartBlink(255,   0,   0, 1, 200, 120); }
static inline void blink_orange2()  { ledStartBlink(255, 120,   0, 2); }
static inline void fade_sky()       { ledStartFade  ( 60, 200, 255, 600); }

/* ====================== HW / FS / LOGGING ====================== */
static void setupI2C() { Wire.begin(I2C_SDA, I2C_SCL); DBG("I2C SDA=%d SCL=%d\n", I2C_SDA, I2C_SCL); }
static bool setupRTC() {
  if (!rtc.begin()) { ERR("RTC begin failed\n"); return false; }
  DateTime n = rtc.now();
  DBG("RTC IST: %04d-%02d-%02d %02d:%02d:%02d\n", n.year(),n.month(),n.day(),n.hour(),n.minute(),n.second());
  return true;
}
static bool setupSHT31() {
  if (!sht31.begin(SHT31_ADDR)) { ERR("SHT31 not found 0x%02X\n", SHT31_ADDR); return false; }
  sht31.heater(false); return true;
}
static void setupLED() { led.begin(); led.setBrightness(LED_BASE_BRIGHTNESS); ledOff(); }

static bool initFS() {
  if (!FFat.begin(true)) { ERR("FFat mount/format failed\n"); return false; }
  if (!FFat.exists(LOG_FILE)) {
    File f = FFat.open(LOG_FILE, FILE_WRITE);
    if (!f) { ERR("Create %s failed\n", LOG_FILE); return false; }
    f.println("Time_IST,Temp'C,RH_%"); f.flush(); f.close();
  } else {
    File f = FFat.open(LOG_FILE, FILE_READ);
    if (!f) { ERR("Open %s failed\n", LOG_FILE); return false; }
    if (f.size()==0) { f.close(); File w=FFat.open(LOG_FILE, FILE_WRITE); if (!w) return false;
      w.println("Time_IST,Temp'C,RH_%"); w.flush(); w.close();
    } else f.close();
  }
  return true;
}

/* Helpers */
static String nowISTStampMinute() {
  DateTime now = rtc.now();
  char buf[24];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d-%02d-%02d",
           now.year(), now.month(), now.day(), now.hour(), now.minute());
  return String(buf);
}
static String nowISTWithSec() {
  DateTime now = rtc.now();
  char buf[24];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
           now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
  return String(buf);
}
static String nowISTISO() { // RFC-ish for JS Date.parse
  DateTime now = rtc.now();
  char buf[32];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d+05:30",
           now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());
  return String(buf);
}
static bool readSensors(float &t, float &h) {
  t=sht31.readTemperature(); h=sht31.readHumidity(); return !(isnan(t)||isnan(h));
}
static bool appendLogLine(const String& line) {
  File f = FFat.open(LOG_FILE, FILE_APPEND);
  if (!f) return false;
  size_t n = f.println(line); f.flush(); f.close(); return (n>0);
}
static bool doSampleAndLog() {
  float t=NAN, h=NAN; bool ok = readSensors(t,h);
  String csv = nowISTStampMinute() + "," + (ok?String(t,2):"nan") + "," + (ok?String(h,2):"nan");
  bool wrote = appendLogLine(csv);
  if (ok && wrote) DBG("LOG OK: %s\n", csv.c_str()); else ERR("LOG WARN/FAIL: %s\n", csv.c_str());
  return ok && wrote;
}
static String readLastLines(const char* path, size_t linesWanted) {
  if (!FFat.exists(path)) return String("");
  File f = FFat.open(path, FILE_READ); if (!f) return String("");
  const size_t chunk=2048;
  size_t fileSize=f.size(); long pos=(long)fileSize;
  String acc=""; int lines=0;
  while (pos>0 && lines<= (int)linesWanted) {
    size_t toRead = (pos>= (long)chunk)? chunk : (size_t)pos;
    pos -= toRead; f.seek(pos);
    std::unique_ptr<char[]> buf(new char[toRead]);
    f.readBytes(buf.get(), toRead);
    for (int i=(int)toRead-1; i>=0; --i) { if (buf[i]=='\n') lines++; }
    acc = String((const char*)buf.get(), toRead) + acc;
  }
  f.close();
  int count=0; for (int i=acc.length()-1; i>=0; --i) { if (acc[i]=='\n') { count++; if (count>(int)linesWanted){ acc.remove(0,i+1); break; } } }
  return acc;
}
static float fsUsedPct() {
  size_t total=FFat.totalBytes(), used=FFat.usedBytes();
  if (total==0) return 0; return 100.0f * ((float)used/(float)total);
}
static void getLastNLines(size_t want, std::vector<String>& out) {
  out.clear(); if (!FFat.exists(LOG_FILE) || want==0) return;
  File f = FFat.open(LOG_FILE, FILE_READ); if (!f) return;
  const size_t chunk=4096; size_t fileSize=f.size(); long pos=(long)fileSize;
  String acc=""; size_t found=0;
  while (pos>0 && found<=want+1) {
    size_t toRead = (pos>= (long)chunk)? chunk : (size_t)pos;
    pos -= toRead; f.seek(pos);
    std::unique_ptr<char[]> buf(new char[toRead]);
    f.readBytes(buf.get(), toRead);
    acc = String((const char*)buf.get(), toRead) + acc;
    for (size_t i=0;i<toRead;i++) if (buf[i]=='\n') found++;
  }
  f.close();
  int start=0; while (start < acc.length()) {
    int nl = acc.indexOf('\n', start);
    String line = (nl<0)? acc.substring(start) : acc.substring(start, nl);
    start = (nl<0)? acc.length() : nl+1;
    if (line.length()==0) continue;
    out.push_back(line);
  }
  if (!out.empty() && out[0].startsWith("Time_IST")) out.erase(out.begin());
  if (out.size() > want) out.erase(out.begin(), out.end()-want);
}

/* ====================== WiFi / Dashboard ====================== */
static inline void markHttpActivity() { lastHttpActivityMillis = millis(); }

/* HTML PAGE (unchanged layout; JS fixed) */
static String htmlPage() {
  const char* page =
"<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>Food Truck Logger</title>"
"<style>"
":root{--bg:#0b0b10;--card:#121226;--card2:#151532;--ink:#ededed;--muted:#9aa0a6;--violet:#9866a9;--indigo:#6f66a9;--accent:#44d6ff;--accent2:#b6ff5a;--warn:#ffcc66;--danger:#ff5a65;--grid:rgba(255,255,255,.09);}*{box-sizing:border-box}"
"body{margin:0;background:radial-gradient(1200px 700px at 20% 0%,#1b1b30 0%,#0b0b10 50%),var(--bg);color:var(--ink);font-family:system-ui,-apple-system,Segoe UI,Roboto,Arial;}"
"header{padding:18px 20px;border-bottom:1px solid #222;background:#0e0e18;} h1{margin:0;font-size:20px;font-weight:700;letter-spacing:.2px;color:#fff}"
".container{padding:16px;display:grid;grid-template-columns:1.6fr .9fr;gap:16px} @media(max-width:900px){.container{grid-template-columns:1fr}}"
".card{background:linear-gradient(180deg,var(--card),var(--card2));border:1px solid #1f1f36;border-radius:14px;box-shadow:0 6px 18px rgba(0,0,0,.25);padding:16px}"
".row{display:flex;gap:12px;flex-wrap:wrap}.pill{display:inline-flex;align-items:center;gap:8px;padding:8px 10px;border-radius:10px;background:rgba(255,255,255,.04);border:1px solid #242444;font-variant-numeric:tabular-nums}"
".pill strong{color:#fff}.muted{color:var(--muted)}"
"button,.btn{display:inline-flex;align-items:center;gap:8px;padding:10px 14px;border-radius:10px;border:1px solid #2a2a44;background:#151534;color:#fff;text-decoration:none}"
"button:hover,.btn:hover{background:#1b1b3d} label{user-select:none}"
"input[type=date]{background:#141428;color:#fff;border:1px solid #2a2a44;border-radius:8px;padding:8px}"
".section-title{margin:0 0 10px 0;font-size:16px;color:#fff;border-left:4px solid var(--violet);padding-left:8px}"
"#chartWrap{padding:8px;border-radius:12px;background:#101024;border:1px solid #1c1c36} #chart{width:100%;height:260px;display:block}"
".legend{display:flex;gap:16px;margin:8px 0}.lg{display:flex;align-items:center;gap:8px}.dot{width:12px;height:12px;border-radius:3px}.dot.temp{background:#ff6e6e}.dot.rh{background:#44d6ff}"
".grid{display:grid;grid-template-columns:1fr 1fr;gap:12px}.health-row{display:grid;grid-template-columns:1fr 1fr;gap:8px}.ok{color:#72ff9b}.bad{color:var(--danger)}"
"</style></head><body>"
"<header><h1>Food Truck Logger</h1></header>"
"<div class='container'>"
  "<div class='left'>"
    "<div class='card'><h3 class='section-title'>Live metrics</h3>"
      "<div class='row'>"
        "<div class='pill'><span>RTC (IST):</span> <strong id='rtc'>--</strong></div>"
        "<div class='pill'><span>Temp:</span> <strong id='temp'>--</strong><span class='muted'>°C</span></div>"
        "<div class='pill'><span>Humidity:</span> <strong id='rh'>--</strong><span class='muted'>%</span></div>"
        "<div class='pill'><span>Log size:</span> <strong id='size'>--</strong><span class='muted'> bytes</span></div>"
      "</div>"
    "</div>"
    "<div class='card'><h3 class='section-title'>Data</h3>"
      "<div class='row' style='align-items:center'>"
        "<a class='btn' href='/download' id='dlAll'>Download All</a>"
        "<div class='grid'><div><label class='muted'>From</label><br><input type='date' id='fromDate'></div>"
        "<div><label class='muted'>To</label><br><input type='date' id='toDate'></div></div>"
        "<button id='dlRange'>Download Range</button>"
        "<a class='btn' id='reset' href='/reset' onclick='return confirm(\"Erase all logs?\")'>Reset Logs</a>"
      "</div>"
      "<div style='margin-top:10px' class='muted'>Range uses CSV timestamps (YYYY-MM-DD-HH-mm). Dates are inclusive.</div>"
    "</div>"
    "<div class='card'><h3 class='section-title'>Plot</h3>"
      "<div class='legend'>"
        "<label class='lg'><input type='checkbox' id='showTemp' checked> <span class='dot temp'></span>Temp</label>"
        "<label class='lg'><input type='checkbox' id='showRH' checked> <span class='dot rh'></span>RH</label>"
      "</div>"
      "<div id='chartWrap'><canvas id='chart' width='900' height='260'></canvas></div>"
      "<div class='muted' id='hover'>Hover for values…</div>"
    "</div>"
    "<div class='card'><h3 class='section-title'>Recent log lines (last 20)</h3>"
      "<pre id='tail' style='white-space:pre-wrap;background:#0e0e20;border:1px solid #1b1b33;border-radius:10px;padding:10px;max-height:200px;overflow:auto'>Loading…</pre>"
    "</div>"
  "</div>"
  "<div class='right'>"
    "<div class='card'><h3 class='section-title'>Health</h3>"
      "<div class='health-row'>"
        "<div>Sensor:</div><div id='sensorOK'>--</div>"
        "<div>RTC:</div><div id='rtcOK'>--</div>"
        "<div>Flash used:</div><div id='flashPct'>--</div>"
        "<div>Connectivity:</div><div id='conn'>--</div>"
        "<div>Time sync:</div><div id='sync'>--</div>"
        "<div>Uptime:</div><div id='uptime'>--</div>"
        "<div>AP state:</div><div id='apstate'>--</div>"
      "</div>"
    "</div>"
  "</div>"
"</div>"

"<script>"
"function fmtMins(m){const h=Math.floor(m/60),mm=(m%60);return h? (h+\"h \"+mm+\"m\"): (mm+\"m\");}"
"function todayISO(){let d=new Date();const z=n=>('0'+n).slice(-2);return d.getFullYear()+\"-\"+z(d.getMonth()+1)+\"-\"+z(d.getDate());}"

"async function fetchStatus(){try{const r=await fetch('/status');if(!r.ok)return;const j=await r.json();"
"document.getElementById('rtc').textContent=j.rtc;"
"document.getElementById('temp').textContent=j.temp;"
"document.getElementById('rh').textContent=j.rh;"
"document.getElementById('size').textContent=j.size;"
"document.getElementById('sensorOK').textContent=j.sens_ok?'OK':'FAIL';"
"document.getElementById('sensorOK').className=j.sens_ok?'ok':'bad';"
"document.getElementById('rtcOK').textContent=j.rtc_ok?'OK':'FAIL';"
"document.getElementById('rtcOK').className=j.rtc_ok?'ok':'bad';"
"document.getElementById('flashPct').textContent=j.fs_used_pct+'%';"
"document.getElementById('conn').textContent=(j.sta>0? (j.sta+' client'+(j.sta>1?'s':'')):'No clients');"
"document.getElementById('uptime').textContent=fmtMins(Math.floor(j.uptime_s/60));"
"document.getElementById('apstate').textContent=j.ap_on?'AP ON':'AP OFF';"
"const rtcMs = Date.parse(j.rtc_iso); const diffMin = Math.abs(Date.now()-rtcMs)/60000.0;"
"const syncOK = diffMin <= 5.0; const sEl=document.getElementById('sync');"
"sEl.textContent=(syncOK?'OK ':'OUT OF SYNC ')+ '('+diffMin.toFixed(1)+' min)'; sEl.className=syncOK?'ok':'bad';"
"}catch(e){}}"

"async function fetchTail(){try{const r=await fetch('/tail'); if(r.ok){document.getElementById('tail').textContent=await r.text();}}catch(e){}}"

"document.addEventListener('DOMContentLoaded',()=>{"
"const fd=document.getElementById('fromDate'); const td=document.getElementById('toDate'); const iso=todayISO();"
"if(fd) fd.value=iso; if(td) td.value=iso;"
"document.getElementById('dlRange').addEventListener('click',()=>{const f=fd.value,t=td.value; if(!f||!t){alert('Pick both dates');return;} window.location='/download_range?from='+f+'&to='+t;});"
"});"

"let pts=[]; let showTemp=true, showRH=true;"
"document.getElementById('showTemp').onchange=(e)=>{showTemp=e.target.checked; draw();};"
"document.getElementById('showRH').onchange=(e)=>{showRH=e.target.checked; draw();};"

"async function fetchSeries(){try{const r=await fetch('/series?last=720'); if(!r.ok)return; pts=await r.json(); draw(); }catch(e){}}"

"const cv=document.getElementById('chart'); const ctx=cv.getContext('2d');"
"function draw(){const W=cv.width, H=cv.height; ctx.clearRect(0,0,W,H); ctx.fillStyle='#0b0b18'; ctx.fillRect(0,0,W,H);"
"ctx.strokeStyle='rgba(255,255,255,.08)'; ctx.lineWidth=1; for(let i=0;i<=6;i++){let y=10+i*((H-20)/6); ctx.beginPath(); ctx.moveTo(40,y); ctx.lineTo(W-10,y); ctx.stroke();} ctx.beginPath(); ctx.moveTo(40,10); ctx.lineTo(40,H-20); ctx.stroke();"
"if(!pts||pts.length==0){ctx.fillStyle='#9aa0a6'; ctx.fillText('No data', W/2-20, H/2); return;}"
"let xmin=0, xmax=pts.length-1; let tmin=1e9, tmax=-1e9, hmin=1e9, hmax=-1e9;"
"for(let i=0;i<pts.length;i++){const p=pts[i]; if(p.c!='nan'){tmin=Math.min(tmin,p.c); tmax=Math.max(tmax,p.c);} if(p.h!='nan'){hmin=Math.min(hmin,p.h); hmax=Math.max(hmax,p.h);} }"
"if(!isFinite(tmin)) {tmin=0; tmax=1;} if(!isFinite(hmin)) {hmin=0; hmax=1;}"
"const ymin=Math.min(showTemp?tmin:1e9, showRH?hmin:1e9); const ymax=Math.max(showTemp?tmax:-1e9, showRH?hmax:-1e9);"
"const y0=(isFinite(ymin)&&isFinite(ymax)&&ymax>ymin)?ymin:0; const y1=(isFinite(ymin)&&isFinite(ymax)&&ymax>ymin)?ymax:1;"
"function X(i){return 40 + (i-xmin)/(xmax-xmin||1)*(W-50);} function Y(v){return 10 + (1-(v-y0)/(y1-y0||1))*(H-30);} "
"ctx.fillStyle='#9aa0a6'; ctx.fillText(y1.toFixed(1), 5, Y(y1)+4); ctx.fillText(y0.toFixed(1), 5, Y(y0)+4);"
"if(showTemp){ctx.strokeStyle='#ff6e6e'; ctx.beginPath(); let first=true; for(let i=0;i<pts.length;i++){const p=pts[i]; if(p.c=='nan') continue; const x=X(i), y=Y(p.c); if(first){ctx.moveTo(x,y); first=false;} else ctx.lineTo(x,y);} ctx.stroke();}"
"if(showRH){ctx.strokeStyle='#44d6ff'; ctx.beginPath(); let first=true; for(let i=0;i<pts.length;i++){const p=pts[i]; if(p.h=='nan') continue; const x=X(i), y=Y(p.h); if(first){ctx.moveTo(x,y); first=false;} else ctx.lineTo(x,y);} ctx.stroke();}"
"cv.onmousemove=(ev)=>{const rect=cv.getBoundingClientRect(); const mx=ev.clientX-rect.left; const ix=Math.round((mx-40)/((W-50)/(xmax-xmin||1))); const i=Math.max(0,Math.min(pts.length-1,ix)); const p=pts[i]; const x=X(i);"
"ctx.clearRect(0,0,W,H); ctx.fillStyle='#0b0b18'; ctx.fillRect(0,0,W,H);"
"ctx.strokeStyle='rgba(255,255,255,.08)'; for(let k=0;k<=6;k++){let y=10+k*((H-20)/6); ctx.beginPath(); ctx.moveTo(40,y); ctx.lineTo(W-10,y); ctx.stroke();} ctx.beginPath(); ctx.moveTo(40,10); ctx.lineTo(40,H-20); ctx.stroke();"
"if(showTemp){ctx.strokeStyle='#ff6e6e'; ctx.beginPath(); let f=true; for(let j=0;j<pts.length;j++){const q=pts[j]; if(q.c=='nan') continue; const xx=X(j), yy=Y(q.c); if(f){ctx.moveTo(xx,yy); f=false;} else ctx.lineTo(xx,yy);} ctx.stroke();}"
"if(showRH){ctx.strokeStyle='#44d6ff'; ctx.beginPath(); let f=true; for(let j=0;j<pts.length;j++){const q=pts[j]; if(q.h=='nan') continue; const xx=X(j), yy=Y(q.h); if(f){ctx.moveTo(xx,yy); f=false;} else ctx.lineTo(xx,yy);} ctx.stroke();}"
"ctx.strokeStyle='rgba(255,255,255,.3)'; ctx.beginPath(); ctx.moveTo(x,10); ctx.lineTo(x,H-20); ctx.stroke();"
"document.getElementById('hover').textContent=p.t+'  '+(showTemp?('T:'+p.c+'°C  '):'')+(showRH?('RH:'+p.h+'%'):'');};"
"}"
"function kick(){fetchStatus(); fetchTail(); fetchSeries();} kick(); setInterval(fetchStatus,2000); setInterval(fetchTail,10000); setInterval(fetchSeries,10000);"
"</script>"
"</body></html>";
  return String(page);
}

/* Routes */
static void handleRoot()    { markHttpActivity(); server.send(200, "text/html", htmlPage()); }

static void handleStatus() {
  markHttpActivity();

  float tC, rh; bool sensOK = readSensors(tC, rh);
  size_t bytes = 0; { File f = FFat.open(LOG_FILE, FILE_READ); if (f) { bytes=f.size(); f.close(); } }
  float usedPct = fsUsedPct();
  uint16_t sta = WiFi.softAPgetStationNum();
  unsigned long up = (millis()-bootMillis)/1000UL;

  // Build strict JSON safely (no fixed buffer)
  String j = "{";
  j += "\"rtc\":\"" + nowISTWithSec() + "\",";
  j += "\"rtc_iso\":\"" + nowISTISO() + "\",";
  j += "\"temp\":\"" + String(sensOK ? String(tC,2) : "nan") + "\",";
  j += "\"rh\":\""   + String(sensOK ? String(rh,2) : "nan") + "\",";
  j += "\"size\":\"" + String((unsigned)bytes) + "\",";
  j += "\"sens_ok\":"; j += (sensOK ? "true" : "false"); j += ",";
  j += "\"rtc_ok\":";  j += (gRTCok ? "true"  : "false"); j += ",";
  j += "\"fs_used_pct\":\"" + String(usedPct,1) + "\",";
  j += "\"sta\":" + String(sta) + ",";
  j += "\"ap_on\":"; j += (apOn ? "true" : "false"); j += ",";
  j += "\"uptime_s\":" + String(up);
  j += "}";

  server.send(200, "application/json", j);
}

static void handleTail() {
  String last = readLastLines(LOG_FILE, DASH_LAST_LINES);
  server.send(200, "text/plain", last.length()? last : String("No data yet…"));
}

static void handleDownload() {
  if (!FFat.exists(LOG_FILE)) { server.send(404, "text/plain", "No log file."); return; }
  File f = FFat.open(LOG_FILE, FILE_READ); if (!f) { server.send(500, "text/plain", "Open failed"); return; }
  fade_sky();
  server.sendHeader("Content-Type", "text/csv");
  server.sendHeader("Content-Disposition", "attachment; filename=log.csv");
  server.streamFile(f, "text/csv"); f.close();
}

static void handleDownloadRange() {
  String from = server.hasArg("from")? server.arg("from") : "";
  String to   = server.hasArg("to")?   server.arg("to")   : "";
  if (from.length()!=10 || to.length()!=10) { server.send(400,"text/plain","Bad date"); return; }
  if (!FFat.exists(LOG_FILE)) { server.send(404,"text/plain","No log file"); return; }
  File f = FFat.open(LOG_FILE, FILE_READ); if (!f) { server.send(500,"text/plain","Open failed"); return; }

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "text/csv", "");
  server.sendContent("Time_IST,Temp'C,RH_%\n");

  String line; line.reserve(96);
  while (f.available()) {
    char c = (char)f.read();
    if (c=='\r') continue;
    if (c!='\n') { line += c; continue; }
    if (line.startsWith("Time_IST")) { line=""; continue; }
    if (line.length()>=16) {
      String d = line.substring(0,10);
      if (d >= from && d <= to) server.sendContent(line + "\n");
    }
    line = "";
  }
  if (line.length()>=16) {
    String d = line.substring(0,10);
    if (d >= from && d <= to) server.sendContent(line + "\n");
  }
  f.close();
}

static void handleSeries() {
  int last = server.hasArg("last") ? server.arg("last").toInt() : 720;
  if (last <= 0) last = 300; if (last > 1440) last = 1440;
  std::vector<String> lines; getLastNLines((size_t)last, lines);

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", ""); server.sendContent("[");
  bool first=true;
  for (size_t i=0;i<lines.size();++i) {
    String &L = lines[i];
    int c1=L.indexOf(','); if (c1<0) continue;
    int c2=L.indexOf(',',c1+1); if (c2<0) continue;
    String t=L.substring(0,c1), c=L.substring(c1+1,c2), h=L.substring(c2+1);
    if (!first) server.sendContent(","); first=false;
    String obj=String("{\"t\":\"")+t+"\",\"c\":"+(c.length()?c:"\"nan\"")+",\"h\":"+(h.length()?h:"\"nan\"")+"}";
    server.sendContent(obj);
  }
  server.sendContent("]");
}

/* Captive portal helpers */
static void handleProbe() { handleRoot(); }
static void handleNotFound(){
  server.sendHeader("Location", String("http://")+WiFi.softAPIP().toString(), true);
  server.send(302, "text/plain", "");
}

/* AP control */
static void startAP() {
  if (apOn) return;
  WiFi.persistent(false); WiFi.setSleep(true); WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(AP_SSID)) { ERR("softAP start failed\n"); return; }
  IPAddress apIP = WiFi.softAPIP();
  DBG("AP SSID=%s IP=%s\n", AP_SSID, apIP.toString().c_str());

  dnsServer.start(DNS_PORT, "*", apIP);
  server.on("/", handleRoot);
  server.on("/status",       HTTP_GET, handleStatus);   // counts as activity
  server.on("/tail",         HTTP_GET, handleTail);
  server.on("/download",     HTTP_GET, handleDownload);
  server.on("/download_range",HTTP_GET, handleDownloadRange);
  server.on("/series",       HTTP_GET, handleSeries);
  server.on("/generate_204", handleProbe);
  server.on("/hotspot-detect.html", handleProbe);
  server.on("/ncsi.txt", handleProbe);
  server.onNotFound(handleNotFound);
  server.begin();

  apOn = true; apStartMillis = millis(); lastHttpActivityMillis = apStartMillis;
  ledSetBase(BASE_AP_BREATH); // blue breathing while AP is up
}
static void stopAP() {
  if (!apOn) return;
  server.stop(); dnsServer.stop(); WiFi.softAPdisconnect(true); WiFi.mode(WIFI_OFF);
  apOn = false; ledSetBase(BASE_OFF);
}

/* ====================== Sleep & Scheduling ====================== */
static void goLightSleepMS(uint32_t ms) {
  if (ms < 50) { delay(ms); return; }
  ledSetBase(BASE_OFF); effType = EFF_NONE; ledOff();
  WiFi.mode(WIFI_OFF);
  DBG("Light sleep %u ms\n", (unsigned)ms);
  esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000ULL);
  esp_light_sleep_start();
}
static unsigned long scheduleFirstLog() {
  DateTime now = rtc.now(); uint8_t sec = now.second();
  uint16_t waitMs = (uint16_t)((60 - (sec % 60)) * 1000);
  if (waitMs < 500) waitMs = 500;
  DBG("First log in ~%u ms (sec=%u)\n", waitMs, sec);
  return millis() + waitMs;
}

/* ====================== AP Service ====================== */
static void serviceAP() {
  if (!apOn) return;
  dnsServer.processNextRequest();
  server.handleClient();

  uint32_t now = millis();
  uint16_t staCount = WiFi.softAPgetStationNum();

  if (staCount == 0) {
    if (now - apStartMillis >= AP_BOOT_WINDOW_MS) { DBG("AP off: no clients in boot window\n"); stopAP(); }
    else ledSetBase(BASE_AP_BREATH);
  } else {
    if (now - lastHttpActivityMillis >= AP_IDLE_TIMEOUT_MS) { DBG("AP off: idle 60s\n"); stopAP(); }
    else ledSetBase(BASE_AP_BREATH);
  }
}

/* ============================ SETUP/LOOP ============================ */
void setup() {
  Serial.begin(115200);
  delay(200);
  DBG("\nBOOT ----\n");
  bootMillis = millis();

  setupLED();
  blink_pink2(); uint32_t t0=millis(); while (millis()-t0<700){ ledTick(); delay(5); }

  setupI2C();
  gRTCok = setupRTC();
  gSHTok = setupSHT31();
  gFSok  = initFS();

  if (gRTCok && gSHTok && gFSok) blink_violet2(); else blink_red1();
  t0 = millis(); while (millis()-t0<700){ ledTick(); delay(5); }

  startAP();
  nextLogMillis = scheduleFirstLog();
}

void loop() {
  serviceAP();
  ledTick();

  unsigned long now = millis();
  if ((long)(now - nextLogMillis) >= 0) {
    bool ok = doSampleAndLog();
    if (ok) blink_green1(); else blink_red1();
    nextLogMillis = now + LOG_INTERVAL_MS;
  }

  if (!apOn) {
    now = millis();
    if ((long)(nextLogMillis - now) > 0) {
      if (effType==EFF_NONE || (nextLogMillis - now) > 350) {
        uint32_t sleepMs = (uint32_t)(nextLogMillis - now - 5);
        goLightSleepMS(sleepMs);
      } else {
        delay(5);
      }
    }
  } else {
    delay(1);
  }
}
