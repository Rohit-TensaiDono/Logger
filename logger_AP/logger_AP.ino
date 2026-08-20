#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Adafruit_SHT31.h>
#include <Adafruit_NeoPixel.h>
#include <RTClib.h>
#include <time.h>
#include <FFat.h>
#include <Preferences.h>

// -------- Pins --------
#define PIN_I2C_SDA       8
#define PIN_I2C_SCL       9
#define PIN_NEOPIXEL      12
#define NEOPIXEL_COUNT    1

// Optional battery ADC (UI only). Set to -1 to disable.
#define BAT_ADC_PIN       -1
#define BAT_ADC_ATTEN     ADC_11db
const float BAT_R1_K = 200.0f;    // kΩ
const float BAT_R2_K = 100.0f;    // kΩ
const int   BAT_SAMPLES = 12;

// -------- Wi-Fi AP --------
const char* AP_SSID = "AmiSense-Logger";
const char* AP_PASS = ""; // open
IPAddress AP_IP(192,168,4,1), AP_GW(192,168,4,1), AP_MASK(255,255,255,0);
DNSServer dnsServer; const byte DNS_PORT = 53;
WebServer server(80);

// -------- Devices --------
Adafruit_SHT31 sht31;
RTC_DS1307 rtc;
uint8_t shtAddr = 0x44;
bool shtReady = false, rtcReady = false;

// -------- Time / logging --------
static const unsigned long SAMPLE_PERIOD_MS = 60UL * 1000UL;
unsigned long lastSampleMs = 0;
bool fsReady = false;
String curDateStr = "";

bool     timeSynced = false;          // software clock (UTC base) for fallback
uint32_t baseEpoch  = 1735689600UL;   // 2025-01-01 00:00:00 UTC
uint32_t baseMillis = 0;
static const int32_t IST_OFFSET = 19800; // +05:30

// Background NTP
Preferences prefs;
String savedSSID, savedPASS;
unsigned long lastNtpTryMs = 0;
const unsigned long NTP_TRY_INTERVAL_MS = 6UL * 60UL * 60UL * 1000UL; // every 6 hours
const unsigned long WIFI_JOIN_TIMEOUT_MS = 9000;   // 9s join window
const unsigned long NTP_GET_TIMEOUT_MS   = 8000;   // 8s NTP wait

// -------- LED (WS2812) --------
Adafruit_NeoPixel led(NEOPIXEL_COUNT, PIN_NEOPIXEL, NEO_GRB + NEO_KHZ800);
struct RGB { uint8_t r,g,b; };
const RGB C_WHITE   = {255,255,255};
const RGB C_BLUE    = {  0,  0,255};
const RGB C_GREEN   = {  0,255,  0};
const RGB C_RED     = {255,  0,  0};
const RGB C_MAGENTA = {255,  0,255};
enum LedState : uint8_t { LS_AP_IDLE, LS_CLIENT_RECENT, LS_DOWNLOAD };
LedState ledState = LS_AP_IDLE;
unsigned long clientSolidUntil = 0;
int prevClientCount = 0;
unsigned long overlayUntil = 0;
const unsigned long BREATHE_MS = 1600;
const unsigned long FAST_BLINK_MS = 84;

// -------- Health/Error --------
uint8_t errorCode = 0; // 1:I2C bus, 2:SHT31, 3:RTC missing, 4:RTC invalid, 5:FS write, 6:FS ≥95%
bool downloadActive = false;

// -------- Time helpers types --------
struct Broken { int y, m, d, hh, mm, ss; };

// ----- fwd decls -----
void startWiFiAP();
void setupWeb();

void handleRoot();
void handleStatus();
void handleSetRtc();
void handleNtpSync();
void handleTodayCsv();
void handleDownloadCsv();
void handleList();
void handleDiag();
void handle204();
void handleHotspotDetect();
void handleNcsi();

uint8_t detectSHT();
bool i2cPresent(uint8_t addr);

bool ensureLogsDir();
bool ensureTodayCsv();
bool appendCsv(const String& path, const String& line);
String pathForDate(const String& ymd);
size_t streamFile(const String& path, const char* ctype);

uint32_t nowEpochUTC();
void breakEpochUTC(uint32_t e, Broken& b);
String fmtIST(uint32_t epochUTC);            // "YYYY-MM-DD-HH-mm-ss"
String todayYMD_IST(uint32_t epochUTC);

bool rtcReadSafe(DateTime* out);

// Battery (UI only)
bool batteryRead(float& vbat, int& pct);

// LED
void ledSet(const RGB& c, uint8_t b=255);
void ledOff();
void ledBoot();
void ledBreathe(const RGB& c, unsigned long periodMs=BREATHE_MS);
void ledOverlayFlash(const RGB& c, uint16_t ms=700);
void ledShowFastBlink(const RGB& c);
void ledUpdate();

// Background NTP helper
void tryBackgroundNtpIfDue();

// ================= Setup =================
void setup() {
  Serial.begin(115200);
  delay(150);

  led.begin(); led.show(); ledBoot();

  fsReady = FFat.begin(true);
  if (fsReady) ensureLogsDir();

  Wire.setTimeOut(1000);
  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL, 100000);

  shtAddr = detectSHT();
  if (shtAddr && sht31.begin(shtAddr)) { shtReady = true; sht31.heater(false); }

  // RTC presence: consider ACK at 0x68 as present even if begin() is quirky
  bool rtcAck = i2cPresent(0x68);
  rtcReady = rtc.begin() || rtcAck;

  // Load stored Wi-Fi creds (for background NTP)
  prefs.begin("amisense", true);
  savedSSID = prefs.getString("ssid", "");
  savedPASS = prefs.getString("pass", "");
  prefs.end();

  baseMillis = millis();
  curDateStr = todayYMD_IST(nowEpochUTC());
  ensureTodayCsv();

  WiFi.mode(WIFI_AP_STA);
  startWiFiAP();
  setupWeb();

  lastSampleMs = millis() - SAMPLE_PERIOD_MS; // first sample ASAP
}

// ================= Loop =================
void loop() {
  dnsServer.processNextRequest();
  server.handleClient();

  // Background NTP (spaced out, short windows)
  tryBackgroundNtpIfDue();

  // LED state
  if (downloadActive) {
    ledState = LS_DOWNLOAD;
  } else {
    int clients = WiFi.softAPgetStationNum();
    if (clients > 0 && prevClientCount == 0) clientSolidUntil = millis() + 2000;
    prevClientCount = clients;
    ledState = (millis() < clientSolidUntil) ? LS_CLIENT_RECENT : LS_AP_IDLE;
  }
  ledUpdate();

  // Periodic sample/log
  if (millis() - lastSampleMs >= SAMPLE_PERIOD_MS) {
    lastSampleMs = millis();

    // SHT31
    bool tOK=false, hOK=false;
    float tC = NAN, rh = NAN;
    if (shtReady) {
      tC = sht31.readTemperature();  tOK = !isnan(tC);
      rh = sht31.readHumidity();     hOK = !isnan(rh);
    }

    // Time: RTC if sane else fallback clock
    DateTime dt;
    bool rtcValid = rtcReadSafe(&dt);
    uint32_t epoch = rtcValid ? dt.unixtime() : nowEpochUTC();

    // CSV rotation
    String ymd = todayYMD_IST(epoch);
    if (ymd != curDateStr) { curDateStr = ymd; ensureTodayCsv(); }
    String path = pathForDate(curDateStr);

    // Ensure header
    if (!FFat.exists(path)) appendCsv(path, "timestamp_IST,temp_c,rh_percent\n");

    // Write CSV line
    String line = fmtIST(epoch); line += ",";
    line += (tOK ? String(tC,2) : String("NaN")); line += ",";
    line += (hOK ? String(rh,1) : String("NaN")); line += "\n";
    bool writeOK = appendCsv(path, line);

    // Error eval
    uint8_t ec = 0;
    bool busOK = i2cPresent(0x44) || i2cPresent(0x45);
    if (!busOK) ec = max<uint8_t>(ec, 1);
    if (!shtReady) ec = max<uint8_t>(ec, 2);

    bool rtcAck = i2cPresent(0x68);
    if (!rtcAck) ec = max<uint8_t>(ec, 3); // not detected
    else {
      if (!rtcValid) ec = max<uint8_t>(ec, 4); // present but invalid time
    }

    if (!writeOK) ec = max<uint8_t>(ec, 5);
    if (fsReady) {
      size_t total = FFat.totalBytes();
      if (total > 0) {
        size_t used  = total - FFat.freeBytes();
        int pct = (int)((used * 100ULL) / total);
        if (pct >= 95) ec = max<uint8_t>(ec, 6);
      }
    }
    errorCode = ec;
  }
}

// ================= Wi-Fi / Web =================
void startWiFiAP() {
  WiFi.softAPConfig(AP_IP, AP_GW, AP_MASK);
  bool ok = WiFi.softAP(AP_SSID, AP_PASS, 6, false, 4);
  Serial.printf("[WiFi] AP %s %s  IP=%s\n", AP_SSID, ok?"started":"FAILED", AP_IP.toString().c_str());
  dnsServer.start(DNS_PORT, "*", AP_IP);
}

void setupWeb() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/set-rtc", HTTP_GET, handleSetRtc);
  server.on("/ntp-sync", HTTP_GET, handleNtpSync);
  server.on("/log.csv", HTTP_GET, handleTodayCsv);
  server.on("/download", HTTP_GET, handleDownloadCsv);
  server.on("/list", HTTP_GET, handleList);
  server.on("/diag", HTTP_GET, handleDiag);

  // Captive helpers
  server.on("/generate_204", HTTP_GET, handle204);
  server.on("/gen_204", HTTP_GET, handle204);
  server.on("/hotspot-detect.html", HTTP_GET, handleHotspotDetect);
  server.on("/ncsi.txt", HTTP_GET, handleNcsi);

  server.onNotFound([](){
    server.sendHeader("Location", String("http://") + AP_IP.toString() + "/", true);
    server.send(302, "text/plain", "");
  });

  server.begin();
  Serial.println("[Web] HTTP server started");
}

// ========== Pages ==========
void handleRoot() {
  String today = curDateStr;
  String html =
"<!doctype html><html><head>"
"<meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>AmiSense Logger</title>"
"<style>"
":root{--bg:#f6faf8;--card:#ffffff;--fg:#111418;--muted:#6b7280;--ring:#d9f6f0;"
"--btn1:#10d2b0;--btn2:#5ef3d4;--btnText:#083a33;--btnBorder:#0fb39a}"
"html,body{background:var(--bg);color:var(--fg);margin:0;padding:0;font-family:system-ui,-apple-system,Segoe UI,Roboto,Arial,sans-serif}"
".wrap{max-width:980px;margin:0 auto;padding:20px}"
".card{background:var(--card);border:1px solid #e8eceb;border-radius:14px;box-shadow:0 10px 20px rgba(0,0,0,.04);padding:16px;margin:14px 0}"
"h1{font-size:1.35rem;margin:0 0 8px}"
".row{display:flex;gap:12px;flex-wrap:wrap}"
".col{flex:1;min-width:260px}"
".grid{display:grid;grid-template-columns:2fr 1fr;gap:12px}"
"@media(max-width:860px){.grid{grid-template-columns:1fr}}"
".muted{color:var(--muted);font-size:.9rem}"
".stat{font-size:1.8rem;font-weight:600}"
"label{display:block;font-size:.9rem;color:#2b3432;margin-bottom:6px}"
"input,button,select{padding:10px 12px;border-radius:10px;border:1px solid #cfd8d6;background:#fff;color:var(--fg)}"
".btn{display:inline-flex;align-items:center;gap:8px;padding:10px 16px;border-radius:12px;text-decoration:none;border:1px solid var(--btnBorder);"
"background:linear-gradient(135deg,var(--btn1),var(--btn2));color:var(--btnText);font-weight:600}"
".btn.secondary{background:#fff;border:1px solid #1a1f1e;color:#0e1312}"
".pill{display:inline-block;padding:4px 10px;border-radius:999px;border:1px solid #cfe9e3;background:var(--ring);color:#12443b;font-size:.8rem}"
"table{width:100%;border-collapse:collapse}"
"td{padding:6px 4px;border-bottom:1px solid #eef2f1;font-size:.95rem}"
"</style></head><body><div class='wrap'>"
"<div class='card'><h1>AmiSense Logger</h1><span id='statusPill' class='pill'>Loading...</span></div>"
"<div class='grid'>"
"  <div>"
"    <div class='card'>"
"      <div class='row'>"
"        <div class='col'><div class='muted'>Temperature (&deg;C)</div><div id='tC' class='stat'>--</div></div>"
"        <div class='col'><div class='muted'>Humidity (%)</div><div id='rh' class='stat'>--</div></div>"
"      </div>"
"      <div style='margin-top:10px'><span class='muted'>Device time (IST):</span> <b id='devTime'>--</b></div>"
"    </div>"
"    <div class='card'>"
"      <h3 style='margin:0 0 8px'>Downloads</h3>"
"      <div class='row'>"
"        <a class='btn' href='/log.csv'>Download Today (CSV)</a>"
"        <form action='/download' method='get' class='row'>"
"          <div><label for='date'>Pick date</label><input id='date' type='date' name='date' value='" + today + "' required></div>"
"          <div style='display:flex;align-items:end'><button class='btn secondary' type='submit'>Download CSV</button></div>"
"        </form>"
"      </div>"
"    </div>"
"    <div class='card'>"
"      <h3 style='margin:0 0 8px'>Time Sync</h3>"
"      <div class='row'>"
"        <button class='btn' id='phoneTimeBtn' type='button'>Sync Time from Device</button>"
"        <form action='/ntp-sync' method='get' class='row'>"
"          <div><label>Wi-Fi SSID</label><input name='ssid' placeholder='Your Wi-Fi SSID' required></div>"
"          <div><label>Password</label><input name='pass' placeholder='Password'></div>"
"          <div style='display:flex;align-items:end'><button class='btn secondary' type='submit'>Sync via NTP</button></div>"
"        </form>"
"      </div>"
"      <div class='muted' style='margin-top:6px'>Device-time uses this browser's clock. NTP joins your Wi-Fi briefly and writes RTC. Credentials are saved for infrequent background syncs.</div>"
"    </div>"
"  </div>"
"  <div>"
"    <div class='card'>"
"      <h3 style='margin:0 0 8px'>Health</h3>"
"      <table>"
"        <tr><td>Battery</td><td><span id='batV'>--</span> V (<span id='batP'>--</span>%)</td></tr>"
"        <tr><td>Storage Used</td><td><span id='fsP'>--</span>%</td></tr>"
"        <tr><td>Temperature Sensor</td><td id='shtSt'>--</td></tr>"
"        <tr><td>Real Time Sync</td><td id='rtcSt'>--</td></tr>"
"        <tr><td>AP clients</td><td id='cli'>0</td></tr>"
"      </table>"
"    </div>"
"    <div class='card'><small>SSID: <b>AmiSense-Logger</b> &nbsp; IP: <b>"+AP_IP.toString()+"</b> &nbsp; <a href='/diag'>Diagnostics</a></small></div>"
"  </div>"
"</div>"
"<script>"
"const pill=document.getElementById('statusPill');"
"function setPill(t){pill.textContent=t;}"
"async function refresh(){"
"  try{const r=await fetch('/status'); if(!r.ok) throw 0; const j=await r.json();"
"    document.getElementById('tC').textContent = (j.temp_c!=null)? j.temp_c.toFixed(2):'NaN';"
"    document.getElementById('rh').textContent = (j.rh_percent!=null)? j.rh_percent.toFixed(1):'NaN';"
"    document.getElementById('devTime').textContent = j.ts_ist;"
"    document.getElementById('batV').textContent = (j.vbat_v!=null)? j.vbat_v.toFixed(2):'--';"
"    document.getElementById('batP').textContent = (j.vbat_pct!=null)? j.vbat_pct: '--';"
"    document.getElementById('fsP').textContent  = j.fs_used_pct;"
"    document.getElementById('cli').textContent  = j.clients;"
"    document.getElementById('shtSt').textContent= j.sht31_ok ? 'OK' : 'Not detected';"
"    document.getElementById('rtcSt').textContent= (j.rtc_present?(j.rtc_valid?'OK (valid)':'Present (invalid)'):'Not detected');"
"    setPill(j.status || 'OK');"
"  }catch(e){ setPill('Offline'); }}"
"setInterval(refresh, 4000); refresh();"
"document.getElementById('phoneTimeBtn').onclick=async()=>{"
"  try{const epoch=Math.floor(Date.now()/1000);"
"      const r=await fetch('/set-rtc?epoch='+epoch);"
"      if(r.ok){ setPill('Time set from device'); } else setPill('Time set failed');"
"      setTimeout(refresh,800);"
"  }catch(e){ setPill('Time set failed'); }}"
"</script>"
"</body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

void handleStatus() {
  // Read SHT31 once for UI
  bool tOK=false, hOK=false;
  float tC = NAN, rh = NAN;
  if (shtReady) {
    tC = sht31.readTemperature();  tOK = !isnan(tC);
    rh = sht31.readHumidity();     hOK = !isnan(rh);
  }

  // Time (IST string only)
  DateTime dt;
  bool rtcValid = rtcReadSafe(&dt);
  uint32_t epoch = rtcValid ? dt.unixtime() : nowEpochUTC();

  // Battery (optional; UI only)
  float vbat = NAN; int pct = -1;
  batteryRead(vbat, pct);

  // Storage %
  int fsUsedPct = 0;
  if (fsReady) {
    size_t total = FFat.totalBytes();
    if (total > 0) {
      size_t used = total - FFat.freeBytes();
      fsUsedPct = (int)((used * 100ULL) / total);
    }
  }

  // RTC present by I2C ACK or rtcReady
  bool rtcPresent = rtcReady || i2cPresent(0x68);

  // Status text
  String st = "OK";
  if (downloadActive) st = "Downloading";
  else if (!rtcPresent) st = "RTC not detected";
  else if (!rtcValid)   st = "RTC time invalid";

  String j = "{";
  j += "\"temp_c\":"; j += (tOK? String(tC,2): "null"); j += ",";
  j += "\"rh_percent\":"; j += (hOK? String(rh,1): "null"); j += ",";
  j += "\"ts_ist\":\""; j += fmtIST(epoch); j += "\",";
  j += "\"rtc_present\":"; j += (rtcPresent? "true":"false"); j += ",";
  j += "\"rtc_valid\":"; j += (rtcValid? "true":"false"); j += ",";
  j += "\"time_synced\":"; j += (timeSynced? "true":"false"); j += ",";
  j += "\"sht31_ok\":"; j += (shtReady? "true":"false"); j += ",";
  j += "\"vbat_v\":"; j += (!isnan(vbat)? String(vbat,2): "null"); j += ",";
  j += "\"vbat_pct\":"; j += (pct>=0? String(pct): "null"); j += ",";
  j += "\"fs_used_pct\":"; j += String(fsUsedPct) + ",";
  j += "\"clients\":"; j += String(WiFi.softAPgetStationNum()) + ",";
  j += "\"status\":\""; j += st; j += "\"";
  j += "}";
  server.send(200, "application/json; charset=utf-8", j);
}

void handleSetRtc() {
  bool ok = false;
  if (server.hasArg("epoch")) {
    uint32_t epoch = (uint32_t) strtoul(server.arg("epoch").c_str(), nullptr, 10);
    if (epoch >= 1700000000UL && epoch < 2050000000UL) { // sanity window
      baseEpoch = epoch; baseMillis = millis(); timeSynced = true;
      if (!rtcReady) rtcReady = rtc.begin() || i2cPresent(0x68);
      if (rtcReady) { rtc.adjust(DateTime(epoch)); ok = true; }
      else ok = true; // SW clock set even if RTC absent
    }
  }
  if (ok) { server.send(200, "application/json; charset=utf-8", "{\"ok\":true}"); ledOverlayFlash(C_GREEN); }
  else     { server.send(400, "application/json; charset=utf-8", "{\"ok\":false}"); ledOverlayFlash(C_RED); }
}

void handleNtpSync() {
  if (!server.hasArg("ssid")) { server.send(400, "application/json; charset=utf-8", "{\"ok\":false,\"err\":\"missing ssid\"}"); return; }
  String ssid = server.arg("ssid");
  String pass = server.hasArg("pass") ? server.arg("pass") : "";

  // Save creds for future background syncs
  prefs.begin("amisense", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  savedSSID = ssid; savedPASS = pass;

  ledOverlayFlash(C_MAGENTA, 300);
  WiFi.begin(ssid.c_str(), pass.c_str());
  bool joined=false; unsigned long t0 = millis();
  while (millis()-t0 < WIFI_JOIN_TIMEOUT_MS) { if (WiFi.status()==WL_CONNECTED){ joined=true; break; } delay(200); }

  bool ok=false;
  if (joined) {
    configTzTime("IST-5:30", "pool.ntp.org", "time.google.com", "time.cloudflare.com");
    struct tm tm_info;
    if (getLocalTime(&tm_info, NTP_GET_TIMEOUT_MS)) {
      DateTime dt(tm_info.tm_year + 1900, tm_info.tm_mon + 1, tm_info.tm_mday,
                  tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec);
      if (!rtcReady) rtcReady = rtc.begin() || i2cPresent(0x68);
      if (rtcReady) rtc.adjust(dt);
      baseEpoch = dt.unixtime(); baseMillis = millis(); timeSynced = true;
      ok = true;
    }
  }
  lastNtpTryMs = millis();
  if (joined) WiFi.disconnect(true, false);

  if (ok) { server.send(200, "application/json; charset=utf-8", "{\"ok\":true}"); ledOverlayFlash(C_GREEN); }
  else     { server.send(500, "application/json; charset=utf-8", "{\"ok\":false}"); ledOverlayFlash(C_RED); }
}

void handleTodayCsv() { String path = pathForDate(curDateStr); streamFile(path, "text/csv"); }
void handleDownloadCsv() {
  if (!server.hasArg("date")) { server.send(400, "text/plain", "Missing ?date=YYYY-MM-DD"); return; }
  String date = server.arg("date");
  if (date.length()!=10 || date.charAt(4)!='-' || date.charAt(7)!='-') { server.send(400, "text/plain", "Bad date"); return; }
  String path = pathForDate(date); streamFile(path, "text/csv");
}
void handleList() {
  if (!fsReady) { server.send(500, "application/json; charset=utf-8", "{\"error\":\"fs not ready\"}"); return; }
  File dir = FFat.open("/logs");
  if (!dir || !dir.isDirectory()) { server.send(500, "application/json; charset=utf-8", "{\"error\":\"no logs dir\"}"); return; }
  String j = "[";
  bool first = true;
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    if (!f.isDirectory()) {
      String name = String(f.name());
      if (name.endsWith(".csv")) {
        if (!first) j += ",";
        first = false;
        j += "\""; j += name.substring(6); j += "\"";
      }
    } f.close();
  }
  j += "]";
  server.send(200, "application/json; charset=utf-8", j);
}
void handleDiag() {
  String s = "I2C scan: ";
  for (uint8_t a=0x03;a<=0x77;a++){ Wire.beginTransmission(a); if(Wire.endTransmission()==0){ s+="0x"; if(a<16)s+="0"; s+=String(a,HEX); s+=" "; } }
  size_t total = fsReady? FFat.totalBytes():0, freeb = fsReady? FFat.freeBytes():0;
  s += "\nFS total: " + String(total) + "  used: " + String(total - freeb);
  s += "\nSHT31: "; s += shtReady? ("detected at 0x"+String(shtAddr,HEX)) : "not detected";
  s += "\nRTC ack: "; s += i2cPresent(0x68) ? "yes" : "no";
  s += "\nRTC begin(): "; s += (rtcReady? "true" : "false");
  s += "\nTime synced: "; s += timeSynced? "yes" : "no";
  s += "\nAP SSID: "; s += AP_SSID; s += "  IP: "; s += AP_IP.toString();
  server.send(200, "text/plain; charset=utf-8", s);
}

// Captive helpers
void handle204(){ server.sendHeader("Location", "/", true); server.send(302, "text/plain", ""); }
void handleHotspotDetect(){ server.send(200, "text/html; charset=utf-8", "<html><meta http-equiv='refresh' content='0;url=/'/></html>"); }
void handleNcsi(){ server.send(200, "text/plain; charset=utf-8", "AmiSense"); }

// ================= Helpers =================
uint8_t detectSHT() {
  for (uint8_t a : { (uint8_t)0x44, (uint8_t)0x45 }) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) return a;
  }
  return 0;
}
bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
}

bool ensureLogsDir() { if (!FFat.exists("/logs")) return FFat.mkdir("/logs"); return true; }
bool ensureTodayCsv() {
  if (!fsReady) return false;
  String path = pathForDate(curDateStr);
  if (FFat.exists(path)) return true;
  return appendCsv(path, "timestamp_IST,temp_c,rh_percent\n");
}
String pathForDate(const String& ymd) { return String("/logs/") + ymd + ".csv"; }
bool appendCsv(const String& path, const String& line) {
  if (!fsReady) return false;
  if (!FFat.exists("/logs")) FFat.mkdir("/logs");
  File f = FFat.open(path, "a"); if (!f) { f = FFat.open(path, "w"); if (!f) return false; }
  size_t w = f.print(line); f.close(); return (w == line.length());
}
size_t streamFile(const String& path, const char* ctype) {
  if (!fsReady) { server.send(500, "text/plain", "FS not ready"); return 0; }
  if (!FFat.exists(path)) appendCsv(path, "timestamp_IST,temp_c,rh_percent\n");
  File f = FFat.open(path, "r");
  if (!f) { server.send(500, "text/plain", "Open error"); return 0; }
  downloadActive = true;
  size_t sent = server.streamFile(f, ctype);
  f.close();
  downloadActive = false;
  return sent;
}

// Time helpers
uint32_t nowEpochUTC() { return baseEpoch + (millis() - baseMillis)/1000U; }
void breakEpochUTC(uint32_t e, Broken& b) {
  uint32_t t = e;
  b.ss = t % 60; t /= 60;
  b.mm = t % 60; t /= 60;
  uint32_t days = t / 24; b.hh = t % 24;
  uint32_t z = days + 719468;
  int era = (int)(z / 146097);
  uint32_t doe = z - (uint32_t)era * 146097;
  int yoe = (int)((doe - doe/1460 + doe/36524 - doe/146096) / 365);
  int y = yoe + era * 400;
  uint32_t doy = doe - (uint32_t)(365*yoe + yoe/4 - yoe/100);
  uint32_t mp = (5*doy + 2)/153;
  int d = doy - (153*mp + 2)/5 + 1;
  int m = mp + (mp < 10 ? 3 : -9);
  y += (m <= 2);
  b.y = y; b.m = m; b.d = d;
}
String fmtIST(uint32_t epochUTC) {
  uint32_t ist = epochUTC + IST_OFFSET; Broken b; breakEpochUTC(ist, b);
  char buf[24];
  snprintf(buf, sizeof(buf), "%04d-%02d-%02d-%02d-%02d-%02d", b.y,b.m,b.d,b.hh,b.mm,b.ss);
  return String(buf);
}
String todayYMD_IST(uint32_t epochUTC) {
  uint32_t ist = epochUTC + IST_OFFSET; Broken b; breakEpochUTC(ist, b);
  char buf[16]; snprintf(buf, sizeof(buf), "%04d-%02d-%02d", b.y,b.m,b.d); return String(buf);
}

// RTC safe read: validates date range, ignores garbage
bool rtcReadSafe(DateTime* out) {
  if (!(rtcReady || i2cPresent(0x68))) return false;
  // if oscillator not running, treat invalid
  if (!rtc.isrunning()) return false;
  DateTime dt = rtc.now();
  int y = dt.year();
  if (y < 2023 || y > 2050) return false;   // reject bogus years
  if (out) *out = dt;
  return true;
}

// Battery reading (UI only)
bool batteryRead(float& vbat, int& pct) {
  vbat = NAN; pct = -1;
  if (BAT_ADC_PIN < 0) return false;

  static bool initADC = false;
  if (!initADC) { analogReadResolution(12); analogSetPinAttenuation(BAT_ADC_PIN, BAT_ADC_ATTEN); initADC = true; }

  uint32_t sum = 0; for (int i=0;i<BAT_SAMPLES;i++){ sum += analogRead(BAT_ADC_PIN); delay(4); }
  float raw = (float)sum / (float)BAT_SAMPLES;           // 0..4095
  const float VREF = 3.55f; float vadc = (raw / 4095.0f) * VREF;
  float scale = (BAT_R1_K + BAT_R2_K) / BAT_R2_K; vbat = vadc * scale;
  float v = constrain(vbat, 3.30f, 4.20f);
  pct = (int) roundf((v - 3.30f) * 100.0f / (4.20f - 3.30f)); pct = constrain(pct, 0, 100);
  return true;
}

// LED
void ledSet(const RGB& c, uint8_t b){ led.setBrightness(b); led.setPixelColor(0, led.Color(c.r,c.g,c.b)); led.show(); }
void ledOff(){ led.setBrightness(0); led.setPixelColor(0,0); led.show(); }
void ledBoot(){ for(int i=0;i<3;i++){ ledSet(C_WHITE,200); delay(120); ledOff(); delay(130);} }
void ledBreathe(const RGB& c, unsigned long periodMs){
  unsigned long t = millis() % periodMs; uint16_t phase = (t * 510UL) / periodMs;
  uint8_t b = phase <= 255 ? phase : (510 - phase); b = map(b, 0, 255, 5, 255); ledSet(c, b);
}
void ledOverlayFlash(const RGB& c, uint16_t ms){ ledSet(c,255); overlayUntil = millis()+ms; }
void ledShowFastBlink(const RGB& c){ unsigned long t = (millis() / FAST_BLINK_MS) & 1UL; if (t) ledSet(c,255); else ledOff(); }
void ledUpdate(){ if (millis() < overlayUntil) return; switch (ledState){ case LS_DOWNLOAD: ledShowFastBlink(C_MAGENTA); break; case LS_CLIENT_RECENT: ledSet(C_BLUE,255); break; default: ledBreathe(C_BLUE); break; } }

// Background NTP: infrequent, short attempts, minimal disruption
void tryBackgroundNtpIfDue() {
  if (savedSSID.isEmpty()) return;
  if (millis() - lastNtpTryMs < NTP_TRY_INTERVAL_MS) return;

  // If RTC already valid and recently synced, skip
  DateTime dt;
  if (rtcReadSafe(&dt)) { lastNtpTryMs = millis(); return; }

  // Try a short join + NTP window
  WiFi.begin(savedSSID.c_str(), savedPASS.c_str());
  bool joined=false; unsigned long t0 = millis();
  while (millis()-t0 < WIFI_JOIN_TIMEOUT_MS) { if (WiFi.status()==WL_CONNECTED){ joined=true; break; } delay(200); }

  if (joined) {
    configTzTime("IST-5:30", "pool.ntp.org", "time.google.com", "time.cloudflare.com");
    struct tm tm_info;
    if (getLocalTime(&tm_info, NTP_GET_TIMEOUT_MS)) {
      DateTime nd(tm_info.tm_year + 1900, tm_info.tm_mon + 1, tm_info.tm_mday,
                  tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec);
      if (!rtcReady) rtcReady = rtc.begin() || i2cPresent(0x68);
      if (rtcReady) rtc.adjust(nd);
      baseEpoch = nd.unixtime(); baseMillis = millis(); timeSynced = true;
    }
    WiFi.disconnect(true, false);
  }
  lastNtpTryMs = millis();
}
