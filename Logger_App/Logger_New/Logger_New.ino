/***********************************************************************
 *  FOOD TRUCK TEMP/MOISTURE LOGGER (ESP32-S3 + DS1307 + SHT31 + WS2812)
 *  Board: ESP32S3 Dev Module
 *  Partition: 16M Flash (2MB APP / 12.5MB FATFS) -> Uses FFat
 *
 *  I2C:  SDA=GPIO8, SCL=GPIO9
 *  LED:  WS2812B on GPIO12
 *
 *  Behavior:
 *    - Logs every 60s to FFat "/log.csv": Time_IST,Temp'C,RH_%  (Time=YYYY-MM-DD-HH-mm)
 *    - AP at boot 60s (open). 192.168.4.1 dashboard (AJAX /status 2s, /tail 10s)
 *      * No client in 60s -> AP off
 *      * Client idle 60s (no /status polls) -> AP off
 *    - Logging independent of WiFi; with AP off: log -> light sleep -> log …
 *    - LED indications (simple, non-overlapping):
 *        start        : 2 pink blinks
 *        system check : 2 violet blinks
 *        log saved    : single green blink
 *        AP active    : smooth blue breathing (fade in/out)
 *        errors       : red
 *        reset button : 2 reddish-orange blinks
 *        download btn : sky-blue fade in then off
 *      * Default during light sleep: OFF
 *  Debug: Serial prints for init/AP/log/FS/sleep.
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

/* --------------------------- CONFIG --------------------------- */
#define I2C_SDA         8
#define I2C_SCL         9
#define LED_PIN         12

static const char* AP_SSID = "TruckLogger";
#define AP_BOOT_WINDOW_MS   60000UL
#define AP_IDLE_TIMEOUT_MS  60000UL

#define LOG_INTERVAL_MS     60000UL
static const char* LOG_FILE = "/log.csv";
#define DASH_LAST_LINES     20

#define LED_PIXELS          1
#define LED_BASE_BRIGHTNESS 80   // vivid but not harsh

#define SHT31_ADDR          0x44
#define DNS_PORT            53

#define DBG(fmt, ...)  Serial.printf("[DBG] " fmt, ##__VA_ARGS__)
#define ERR(fmt, ...)  Serial.printf("[ERR] " fmt, ##__VA_ARGS__)
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* --------------------------- GLOBALS --------------------------- */
Adafruit_SHT31 sht31 = Adafruit_SHT31();
RTC_DS1307 rtc;
Adafruit_NeoPixel led(LED_PIXELS, LED_PIN, NEO_GRB + NEO_KHZ800);

WebServer server(80);
DNSServer dnsServer;

bool apOn = false;
unsigned long apStartMillis = 0;
unsigned long lastHttpActivityMillis = 0;
unsigned long nextLogMillis = 0;

/* ====================== LED ENGINE (SIMPLE) ====================== */
/* No overlaps: if an event effect is running, new ones are ignored
   (except AP breathing which is a base state shown only when idle). */

enum LedBase : uint8_t { BASE_OFF=0, BASE_AP_BREATH };
enum LedEff  : uint8_t { EFF_NONE=0, EFF_BLINK, EFF_FADE };

static LedBase baseMode = BASE_OFF;

/* Active effect state */
static LedEff  effType = EFF_NONE;
static uint32_t effStart = 0, effDur = 0;
static uint8_t effR=0, effG=0, effB=0;
static uint8_t effBlinkRepeat = 0, effBlinkTotal = 0;
static uint16_t effOnMs = 0, effOffMs = 0;

/* Helpers */
static inline float easeIO(float t) { return 0.5f * (1.0f - cosf(t * (float)M_PI)); }
static inline void ledWrite(uint8_t r, uint8_t g, uint8_t b) {
  led.setPixelColor(0, led.Color(r, g, b));
  led.show();
}
static inline void ledOff() { led.clear(); led.show(); }

/* API: start a blink (color, repeats, timings) */
static void ledStartBlink(uint8_t r, uint8_t g, uint8_t b, uint8_t repeats, uint16_t onMs=140, uint16_t offMs=140) {
  if (effType != EFF_NONE) return;  // do not overlap
  effType = EFF_BLINK;
  effStart = millis();
  effDur = (uint32_t)(repeats) * (onMs + offMs);
  effR=r; effG=g; effB=b;
  effBlinkRepeat = 0; effBlinkTotal = repeats;
  effOnMs = onMs; effOffMs = offMs;
}

/* API: start a fade in → off (color, duration) */
static void ledStartFade(uint8_t r, uint8_t g, uint8_t b, uint16_t durMs=600) {
  if (effType != EFF_NONE) return;  // do not overlap
  effType = EFF_FADE;
  effStart = millis();
  effDur = durMs;
  effR=r; effG=g; effB=b;
}

/* Base state control */
static void ledSetBase(LedBase m) { baseMode = m; }

/* Tick renderer */
static void ledTick() {
  uint32_t now = millis();

  if (effType == EFF_BLINK) {
    uint32_t elapsed = now - effStart;
    if (elapsed >= effDur) {
      effType = EFF_NONE;
      if (baseMode == BASE_OFF) ledOff();
      return;
    }
    uint32_t cycle = effOnMs + effOffMs;
    uint32_t inCycle = elapsed % cycle;
    if (inCycle < effOnMs) ledWrite(effR, effG, effB);
    else ledOff();
    return;
  }

  if (effType == EFF_FADE) {
    uint32_t elapsed = now - effStart;
    if (elapsed >= effDur) {
      effType = EFF_NONE;
      if (baseMode == BASE_OFF) ledOff();
      return;
    }
    float x = easeIO((float)elapsed / (float)effDur);
    uint8_t r = (uint8_t)(effR * x);
    uint8_t g = (uint8_t)(effG * x);
    uint8_t b = (uint8_t)(effB * x);
    ledWrite(r,g,b);
    return;
  }

  /* No active effect -> render base */
  if (baseMode == BASE_AP_BREATH) {
    // Smooth blue breathing (fade in/out)
    const float period = 1600.0f;
    float phase = fmodf((float)(now % (uint32_t)period), period) / period; // 0..1
    float s = 0.10f + 0.90f * easeIO(phase); // deep to bright
    uint8_t r = 0, g = (uint8_t)(30 * s); // hint of cyan to look nicer
    uint8_t b = (uint8_t)(255 * s);
    ledWrite(r,g,b);
  } else {
    ledOff();
  }
}

/* Convenience color constants */
static inline void blink_pink2()    { ledStartBlink(255,  60, 160, 2); }
static inline void blink_violet2()  { ledStartBlink(180,   0, 255, 2); }
static inline void blink_green1()   { ledStartBlink(  0, 255,  40, 1, 130, 120); }
static inline void blink_red1()     { ledStartBlink(255,   0,   0, 1, 200, 120); }
static inline void blink_orange2()  { ledStartBlink(255, 120,   0, 2); }
static inline void fade_sky()       { ledStartFade  ( 60, 200, 255, 600); }

/* ====================== HW / FS / LOGGING ====================== */
static void setupI2C() {
  Wire.begin(I2C_SDA, I2C_SCL);
  DBG("I2C SDA=%d SCL=%d\n", I2C_SDA, I2C_SCL);
}
static bool setupRTC() {
  if (!rtc.begin()) { ERR("RTC begin failed\n"); return false; }
  if (!rtc.isrunning()) ERR("RTC not running (but proceeding)\n");
  DateTime n = rtc.now();
  DBG("RTC IST: %04d-%02d-%02d %02d:%02d:%02d\n", n.year(),n.month(),n.day(),n.hour(),n.minute(),n.second());
  return true;
}
static bool setupSHT31() {
  if (!sht31.begin(SHT31_ADDR)) { ERR("SHT31 not found 0x%02X\n", SHT31_ADDR); return false; }
  sht31.heater(false);
  DBG("SHT31 OK (heater off)\n");
  return true;
}
static void setupLED() {
  led.begin();
  led.setBrightness(LED_BASE_BRIGHTNESS);
  ledOff();
  DBG("LED ready pin=%d brightness=%d\n", LED_PIN, LED_BASE_BRIGHTNESS);
}

/* FFat init + header */
static bool initFS() {
  if (!FFat.begin(true)) { ERR("FFat mount/format failed\n"); return false; }
  DBG("FFat Total=%u KB Used=%u KB\n", (unsigned)(FFat.totalBytes()/1024), (unsigned)(FFat.usedBytes()/1024));
  if (!FFat.exists(LOG_FILE)) {
    File f = FFat.open(LOG_FILE, FILE_WRITE);
    if (!f) { ERR("Create %s failed\n", LOG_FILE); return false; }
    f.println("Time_IST,Temp'C,RH_%"); f.flush(); f.close();
  } else {
    File f = FFat.open(LOG_FILE, FILE_READ);
    if (!f) { ERR("Open %s failed\n", LOG_FILE); return false; }
    if (f.size()==0) {
      f.close();
      File w = FFat.open(LOG_FILE, FILE_WRITE);
      if (!w) { ERR("Recreate %s failed\n", LOG_FILE); return false; }
      w.println("Time_IST,Temp'C,RH_%"); w.flush(); w.close();
    } else f.close();
  }
  return true;
}

/* CSV stamp: YYYY-MM-DD-HH-mm (IST already on RTC) */
static String nowISTStampMinute() {
  DateTime now = rtc.now();
  char buf[24];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d-%02d-%02d",
           now.year(), now.month(), now.day(), now.hour(), now.minute());
  return String(buf);
}
static bool readSensors(float &t, float &h) {
  t = sht31.readTemperature(); h = sht31.readHumidity();
  return !(isnan(t) || isnan(h));
}
static bool appendLogLine(const String& line) {
  File f = FFat.open(LOG_FILE, FILE_APPEND);
  if (!f) { ERR("Open %s append failed\n", LOG_FILE); return false; }
  size_t n = f.println(line); f.flush(); f.close();
  DBG("Wrote %u bytes\n", (unsigned)n);
  return (n>0);
}
static bool doSampleAndLog() {
  float t=NAN,h=NAN; bool ok = readSensors(t,h);
  String csv = nowISTStampMinute() + "," + (ok?String(t,2):"nan") + "," + (ok?String(h,2):"nan");
  bool wrote = appendLogLine(csv);
  if (ok && wrote) DBG("LOG OK: %s\n", csv.c_str());
  else ERR("LOG WARN/FAIL: %s\n", csv.c_str());
  return ok && wrote;
}
static String readLastLines(const char* path, size_t linesWanted) {
  if (!FFat.exists(path)) return String("");
  File f = FFat.open(path, FILE_READ); if (!f) return String("");
  const size_t maxTail = 4096; size_t size = f.size();
  size_t readFrom = (size>maxTail)? size-maxTail : 0; f.seek(readFrom);
  String data; while (f.available()) data += (char)f.read(); f.close();
  int count=0; for (int i=data.length()-1; i>=0; --i) {
    if (data[i]=='\n') { count++; if (count>(int)linesWanted) { data.remove(0,i+1); break; } }
  }
  return data;
}

/* Flash usage in percent */
static float fsUsedPct() {
  size_t total = FFat.totalBytes(), used = FFat.usedBytes();
  if (total == 0) return 0.0f;
  return 100.0f * (float)used / (float)total;
}

/* ====================== WIFI / DASHBOARD ====================== */
static inline void markHttpActivity() { lastHttpActivityMillis = millis(); }

static String htmlPage() {
  String s;
  s += "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1'>";
  s += "<title>Food Truck Logger</title>";
  s += "<style>body{font-family:system-ui,-apple-system,Segoe UI,Roboto,Arial;margin:16px;line-height:1.5}";
  s += ".card{border:1px solid #ddd;border-radius:12px;padding:16px;margin-bottom:16px;box-shadow:0 1px 3px rgba(0,0,0,.06)}";
  s += "button,a.btn{display:inline-block;padding:10px 14px;border-radius:10px;border:1px solid #222;text-decoration:none;color:#222;background:#f7f7f7;margin-right:8px}";
  s += "pre{white-space:pre-wrap;font-family:ui-monospace,Consolas,monospace;background:#fafafa;border-radius:10px;padding:10px;border:1px solid #eee}";
  s += ".muted{color:#666;font-size:.9em}</style></head><body>";
  s += "<div class='card'><h2>Food Truck Logger</h2>";
  s += "<div><strong>RTC (IST):</strong> <span id='rtc'>--</span></div>";
  s += "<div><strong>Temperature:</strong> <span id='temp'>--</span> &deg;C</div>";
  s += "<div><strong>Humidity:</strong> <span id='rh'>--</span> %RH</div>";
  s += "<div><strong>Flash used:</strong> <span id='flash'>--</span> %</div>";  // changed
  s += "<p><a class='btn' href='/download'>Download CSV</a>";
  s += "<a class='btn' href='/reset' onclick='return confirm(\"Erase all logs?\")'>Erase Logs</a></p></div>";
  s += "<div class='card'><h3>Recent log lines (last " + String(DASH_LAST_LINES) + ")</h3><pre id='tail'>Loading…</pre></div>";
  s += "<div class='muted'>AP turns off after 60s without dashboard activity. Device keeps logging.</div>";
  s += "<script>";
  s += "async function fetchStatus(){try{const r=await fetch('/status');if(r.ok){const j=await r.json();";
  s += "document.getElementById('rtc').textContent=j.rtc;";
  s += "document.getElementById('temp').textContent=j.temp;";
  s += "document.getElementById('rh').textContent=j.rh;";
  s += "document.getElementById('flash').textContent=j.fs_used_pct;";  // changed
  s += "}}catch(e){}}";
  s += "async function fetchTail(){try{const r=await fetch('/tail');if(r.ok){document.getElementById('tail').textContent=await r.text();}}catch(e){}}";
  s += "fetchStatus(); fetchTail(); setInterval(fetchStatus,2000); setInterval(fetchTail,10000);";
  s += "</script></body></html>";
  return s;
}

/* Routes */
static void handleRoot()    { markHttpActivity(); server.send(200, "text/html", htmlPage()); }
static void handleStatus()  {
  markHttpActivity();
  float tC, rh; bool ok = readSensors(tC, rh);
  DateTime now = rtc.now();
  float pct = fsUsedPct();

  char buf[220];
  snprintf(buf, sizeof(buf),
    "{\"rtc\":\"%04d-%02d-%02d %02d:%02d:%02d\",\"temp\":\"%s\",\"rh\":\"%s\",\"fs_used_pct\":\"%.1f\"}",
    now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second(),
    ok ? String(tC,2).c_str() : "nan",
    ok ? String(rh,2).c_str() : "nan",
    pct
  );
  server.send(200, "application/json", buf);
}
static void handleTail()    { String last = readLastLines(LOG_FILE, DASH_LAST_LINES);
                              server.send(200, "text/plain", last.length()? last : String("No data yet…")); }
static void handleDownload(){
  if (!FFat.exists(LOG_FILE)) { server.send(404, "text/plain", "No log file."); return; }
  File f = FFat.open(LOG_FILE, FILE_READ);
  if (!f) { server.send(500, "text/plain", "Failed to open file."); return; }
  fade_sky(); // download: fade in then off
  server.sendHeader("Content-Type", "text/csv");
  server.sendHeader("Content-Disposition", "attachment; filename=log.csv");
  server.streamFile(f, "text/csv"); f.close();
}
static void handleReset()   {
  bool ok = true;
  if (FFat.exists(LOG_FILE)) ok = FFat.remove(LOG_FILE);
  if (ok) { File f = FFat.open(LOG_FILE, FILE_WRITE);
            if (f) { f.println("Time_IST,Temp'C,RH_%"); f.flush(); f.close(); } else ok=false; }
  blink_orange2(); // reset: 2 reddish-orange blinks
  server.sendHeader("Location", "/", true); server.send(302, "text/plain", "");
}
static void handleProbe()   { handleRoot(); }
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
  server.on("/status",   HTTP_GET, handleStatus);
  server.on("/tail",     HTTP_GET, handleTail);
  server.on("/download", HTTP_GET, handleDownload);
  server.on("/reset",    HTTP_GET, handleReset);
  server.on("/generate_204", handleProbe);
  server.on("/hotspot-detect.html", handleProbe);
  server.on("/ncsi.txt", handleProbe);
  server.onNotFound(handleNotFound);
  server.begin();

  apOn = true; apStartMillis = millis(); lastHttpActivityMillis = apStartMillis;
  ledSetBase(BASE_AP_BREATH); // AP: blue breathing
}
static void stopAP() {
  if (!apOn) return;
  server.stop(); dnsServer.stop(); WiFi.softAPdisconnect(true); WiFi.mode(WIFI_OFF);
  apOn = false; ledSetBase(BASE_OFF); // back to OFF as default
}

/* ====================== SLEEP & SCHEDULING ====================== */
static void goLightSleepMS(uint32_t ms) {
  if (ms < 50) { delay(ms); return; }
  // ensure LED is off during sleep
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

/* ====================== AP SERVICE LOOP ====================== */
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
    else ledSetBase(BASE_AP_BREATH); // same breathing style for any AP active state
  }
}

/* ============================ SETUP/LOOP ============================ */
void setup() {
  Serial.begin(115200);
  delay(200);
  DBG("\nBOOT ----\n");

  setupLED();

  // START: 2 pink blinks
  blink_pink2();
  // allow it to complete (~560ms) without complex scheduling
  uint32_t t0 = millis(); while (millis() - t0 < 700) { ledTick(); delay(5); }

  setupI2C();
  bool rtcOK = setupRTC();
  bool shtOK = setupSHT31();
  bool fsOK  = initFS();

  // SYSTEM CHECK: if OK -> 2 violet blinks; else -> red
  if (rtcOK && shtOK && fsOK) { blink_violet2(); }
  else                         { blink_red1(); }
  t0 = millis(); while (millis() - t0 < 700) { ledTick(); delay(5); }

  startAP();
  nextLogMillis = scheduleFirstLog();
}

void loop() {
  serviceAP();

  // LED update (render base or active effect)
  ledTick();

  // Logging scheduler
  unsigned long now = millis();
  if ((long)(now - nextLogMillis) >= 0) {
    bool ok = doSampleAndLog();
    if (ok) blink_green1(); else blink_red1();   // log: green blink; error: red
    nextLogMillis = now + LOG_INTERVAL_MS;
  }

  // Power management (AP off -> sleep between logs; LED off during sleep)
  if (!apOn) {
    now = millis();
    if ((long)(nextLogMillis - now) > 0) {
      // small window to let any short blink finish (<= ~300ms)
      uint32_t guard = 300;
      if ((long)(nextLogMillis - now) > (long)guard && effType == EFF_NONE) {
        uint32_t sleepMs = (uint32_t)(nextLogMillis - now - 5); // tiny guard
        goLightSleepMS(sleepMs);
      } else {
        // stay awake a bit to finish the indication
        delay(5);
      }
    }
  } else {
    delay(1); // keep web server responsive
  }
}
