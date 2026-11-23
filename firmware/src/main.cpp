// SmallTV Graphite - clock, AEMET weather and Spanish news in Russian for GeekMagic SmallTV-PRO.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <time.h>

#include <mutex>
#include <algorithm>
#include <vector>

#include "board.h"
#include "fonts_gen.h"

#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif

static const char* TZ_SPAIN = "CET-1CEST,M3.5.0,M10.5.0/3";
static const char* AP_NAME = "SmallTV-Graphite";

// Setup hotspot password, unique per device (last bytes of the MAC); shown on the screen.
String apPassword() {
  uint64_t mac = ESP.getEfuseMac();
  char b[16];
  snprintf(b, sizeof b, "smalltv-%04X", (unsigned)((mac >> 32) & 0xFFFF));
  return b;
}

// ---------- Graphite palette (RGB888) ----------
static constexpr uint32_t C_BG = 0x000000;
static constexpr uint32_t C_FG = 0xF2F2F2;
static constexpr uint32_t C_MUTED = 0x9C9C9C;
static constexpr uint32_t C_ACCENT = 0xFF8A3D;
static constexpr uint32_t C_TRACK = 0x222222;

// ---------- Settings ----------
struct Settings {
  String ssid, pass;
  String adminPass;  // protects settings and /update when set
  // AEMET OpenData: API key, municipality, observation station, warning area and zone.
  String aemetKey, aemetMun = "33024", aemetStation = "1208H", alertArea = "63", alertZone = "633302";
  String city = "Gijón";
  int briDay = 80, briNight = 8;  // percent
  int nightFrom = 23, nightTo = 7;
  bool nightClock = false;  // at night show only a dim clock
  bool bgAnim = true;              // animated weather background
  String bgColor = "#000000";      // base background colour
  int secClock = 20, secWeather = 10, secNews = 10, newsPerCycle = 3;
  bool showRates = true;           // derived from `order`: is the rates screen on
  // Rotation order, one letter per screen: C clock, W weather, A warnings, N news, R rates.
  // Upper case = shown, lower case = switched off (keeps its place in the list).
  String order = "CWANR";
  int secAlert = 10;
  String tz = TZ_SPAIN;  // POSIX TZ string
  int secRates = 10;
  uint32_t newsMask = 3;           // bits = FEEDS[] in sources.inc (DW + BBC)
  String ownFeedName, ownFeedUrl;  // optional extra RSS feed
  int newsEvery = 30;              // news refresh, minutes
  String hostname = "smalltv";
  bool staticIp = false;
  String ip, mask, gw, dns1, dns2;
} cfg;
bool forceAp = false;  // set by the 10 s touch reset: boot straight into the setup hotspot
Preferences prefs;

// Keep only known screen letters, once each; add missing ones switched off; the clock is always on.
String sanitizeOrder(const String& in) {
  String out;
  for (char c : in) {
    char u = toupper(c);
    if (!strchr("CWANR", u)) continue;
    bool seen = false;
    for (char o : out) if (toupper(o) == u) seen = true;
    if (!seen) out += u == 'C' ? 'C' : c;
  }
  for (char u : String("CWANR")) {
    bool seen = false;
    for (char o : out) if (toupper(o) == u) seen = true;
    if (!seen) out += u == 'C' ? 'C' : (char)tolower(u);
  }
  return out;
}

void applyTz() {
  setenv("TZ", cfg.tz.c_str(), 1);
  tzset();
}

void loadSettings() {
  prefs.begin("graphite", true);
  cfg.ssid = prefs.getString("ssid", "");
  cfg.pass = prefs.getString("pass", "");
  cfg.adminPass = prefs.getString("adm", "");
  cfg.aemetKey = prefs.getString("akey", "");
  cfg.aemetMun = prefs.getString("amun", "33024");
  cfg.aemetStation = prefs.getString("asta", "1208H");
  cfg.alertArea = prefs.getString("aarea", "63");
  cfg.alertZone = prefs.getString("azone", "633302");
  cfg.city = prefs.getString("city", "Gijón");
  cfg.briDay = prefs.getInt("bday", 80);
  cfg.briNight = prefs.getInt("bnight", 8);
  cfg.nightFrom = prefs.getInt("nfrom", 23);
  cfg.nightClock = prefs.getBool("nclk", false);
  cfg.bgAnim = prefs.getBool("bga", true);
  cfg.bgColor = prefs.getString("bgc", "#000000");
  cfg.nightTo = prefs.getInt("nto", 7);
  cfg.secClock = prefs.getInt("tclk", 20);
  cfg.secWeather = prefs.getInt("twx", 10);
  cfg.secNews = prefs.getInt("tnews", 10);
  cfg.newsPerCycle = prefs.getInt("nnews", 3);
  cfg.showRates = prefs.getBool("rts", true);
  cfg.order = sanitizeOrder(prefs.getString("ord", cfg.showRates ? "CWANR" : "CWANr"));
  cfg.showRates = cfg.order.indexOf('R') >= 0;
  cfg.secAlert = prefs.getInt("tal", prefs.getInt("twx", 10));
  cfg.tz = prefs.getString("tz", TZ_SPAIN);
  cfg.secRates = prefs.getInt("trts", 10);
  cfg.newsMask = prefs.getUInt("nsrc", 3);
  cfg.ownFeedName = prefs.getString("nname", "");
  cfg.ownFeedUrl = prefs.getString("nurl", "");
  cfg.newsEvery = prefs.getInt("nint", 30);
  cfg.hostname = prefs.getString("host", "smalltv");
  cfg.staticIp = prefs.getBool("sip", false);
  cfg.ip = prefs.getString("ip", "");
  cfg.mask = prefs.getString("mask", "255.255.255.0");
  cfg.gw = prefs.getString("gw", "");
  cfg.dns1 = prefs.getString("dns1", "");
  cfg.dns2 = prefs.getString("dns2", "");
  forceAp = prefs.getBool("forceap", false);
  prefs.end();
  if (forceAp) {
    prefs.begin("graphite", false);
    prefs.remove("forceap");
    prefs.end();
  }
}

void saveSettings() {
  prefs.begin("graphite", false);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.remove("srv");  // the VPS backend is gone
  prefs.remove("tok");
  prefs.putString("adm", cfg.adminPass);
  prefs.putString("akey", cfg.aemetKey);
  prefs.putString("amun", cfg.aemetMun);
  prefs.putString("asta", cfg.aemetStation);
  prefs.putString("aarea", cfg.alertArea);
  prefs.putString("azone", cfg.alertZone);
  prefs.putString("city", cfg.city);
  prefs.putInt("bday", cfg.briDay);
  prefs.putInt("bnight", cfg.briNight);
  prefs.putInt("nfrom", cfg.nightFrom);
  prefs.putBool("nclk", cfg.nightClock);
  prefs.putBool("bga", cfg.bgAnim);
  prefs.putString("bgc", cfg.bgColor);
  prefs.putInt("nto", cfg.nightTo);
  prefs.putInt("tclk", cfg.secClock);
  prefs.putInt("twx", cfg.secWeather);
  prefs.putInt("tnews", cfg.secNews);
  prefs.putInt("nnews", cfg.newsPerCycle);
  prefs.remove("bfrom");  // the morning brief is gone
  prefs.putBool("rts", cfg.showRates);
  prefs.putString("ord", cfg.order);
  prefs.putInt("tal", cfg.secAlert);
  prefs.putString("tz", cfg.tz);
  prefs.putInt("trts", cfg.secRates);
  prefs.putUInt("nsrc", cfg.newsMask);
  prefs.putString("nname", cfg.ownFeedName);
  prefs.putString("nurl", cfg.ownFeedUrl);
  prefs.putInt("nint", cfg.newsEvery);
  prefs.remove("bto");
  prefs.remove("tbrief");
  prefs.putString("host", cfg.hostname);
  prefs.putBool("sip", cfg.staticIp);
  prefs.putString("ip", cfg.ip);
  prefs.putString("mask", cfg.mask);
  prefs.putString("gw", cfg.gw);
  prefs.putString("dns1", cfg.dns1);
  prefs.putString("dns2", cfg.dns2);
  prefs.end();
}

// The stock firmware keeps Wi-Fi in LittleFS:/.sys/config.json as {"a": ssid, "p": pass}.
void importStockWifi() {
  if (cfg.ssid.length()) return;
  if (!LittleFS.begin(false, "/littlefs", 5, "spiffs")) return;
  File f = LittleFS.open("/.sys/config.json", "r");
  if (f) {
    JsonDocument doc;
    if (!deserializeJson(doc, f)) {
      cfg.ssid = doc["a"] | "";
      cfg.pass = doc["p"] | "";
    }
    f.close();
  }
  LittleFS.end();
  if (cfg.ssid.length()) saveSettings();
}

// ---------- Recovery ----------
// 1) OTA rollback: the bootloader boots a fresh image as "pending verify". We confirm it only
//    after Wi-Fi is up and the firmware has run for VALIDATE_AFTER_MS; any reset before that
//    makes the bootloader go back to the previous firmware (stock, on the first install).
// 2) Crash guard: three crashes in a row -> safe mode (no display, only Wi-Fi + web + OTA).
// 3) Task watchdog on the main loop (30 s) turns hangs into resets, which count as crashes.
static const uint32_t VALIDATE_AFTER_MS = 90000;
static const uint32_t WDT_TIMEOUT_S = 30;
extern "C" bool verifyRollbackLater() { return true; }
bool otaPending = false, otaValidated = false;

void checkOtaState() {
  esp_ota_img_states_t st;
  const esp_partition_t* running = esp_ota_get_running_partition();
  otaPending = running && esp_ota_get_state_partition(running, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
}

RTC_NOINIT_ATTR uint32_t rtcMagic;
RTC_NOINIT_ATTR uint32_t rtcCrashes;
bool safeMode = false;

void crashGuard() {
  esp_reset_reason_t r = esp_reset_reason();
  bool crash = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
  if (rtcMagic != 0xC10CC10C) { rtcMagic = 0xC10CC10C; rtcCrashes = 0; }
  rtcCrashes = crash ? rtcCrashes + 1 : 0;
  safeMode = rtcCrashes >= 3;
}

// ---------- Data ----------
struct Day { String d, icon; int max = 0, min = 0; };
struct News { String title, src; time_t ts = 0; };
struct Alert { int lvl = 1; String ph, txt; time_t from = 0, to = 0; };
struct Holiday { String d, n; };
struct Data {
  bool hasWeather = false;
  String city, icon, desc, sunrise, sunset;  // icon/desc: right now
  String todayIcon = "cloud", todayDesc;      // forecast for the whole day
  int t = 0, min = 0, max = 0, hum = -1, wind = -1, pop = -1;
  String rainText, rainKind;  // "Дождь с ~15:00", rain|snow|storm; empty = no rain in 12 h
  bool rainNow = false;
  std::vector<Day> days;
  std::vector<News> news;
  std::vector<Alert> alerts;
  std::vector<Holiday> hol;
  time_t fetchedAt = 0;
  String error;  // last fetch error, "" when the last fetch worked
  float eurUsd = 0, eurRub = 0, btcUsd = 0, btcChg = NAN;  // exchange rates
  time_t ratesAt = 0;
};
// `data` and the cfg strings are shared with the fetch task (core 0):
// touch them only while holding dataMutex. `view` is the main loop's own copy (core 1 only).
Data data, view;
std::mutex dataMutex;
volatile bool fetchNow = true;
volatile bool fetchWxNow = false, fetchNewsNow = false, fetchRatesNow = false;  // after a settings change

void setError(const String& e) {
  std::lock_guard<std::mutex> lock(dataMutex);
  data.error = e;
}

struct AemetCfg { String key, mun, station, area, zone; } ac;  // fetch task's copy of the settings
#include "sources.inc"

String errWx, errAl, errNews, errRates;

void publishErrors() {
  String e;
  for (auto* x : {&errWx, &errAl, &errNews, &errRates})
    if (x->length()) e += (e.length() ? " · " : "") + *x;
  std::lock_guard<std::mutex> lock(dataMutex);
  data.error = e;
}

bool due(uint32_t at) { return (int32_t)(millis() - at) >= 0; }

void fetchTask(void*) {
  uint32_t nextWx = 0, nextAl = 0, nextNews = 0, nextFiat = 0, nextBtc = 0;
  String holDay;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    tm t;
    if (WiFi.status() != WL_CONNECTED || !getLocalTime(&t, 0) || t.tm_year < 120) continue;
    if (fetchNow) { fetchNow = false; nextWx = nextAl = nextNews = nextFiat = nextBtc = millis(); }
    if (fetchWxNow) { fetchWxNow = false; nextWx = nextAl = millis(); }
    if (fetchNewsNow) { fetchNewsNow = false; nextNews = millis(); }
    if (fetchRatesNow) { fetchRatesNow = false; nextFiat = nextBtc = millis(); }
    String city, ownName, ownUrl;
    bool showRates;
    uint32_t newsMask;
    int newsEvery;
    {
      std::lock_guard<std::mutex> lock(dataMutex);
      city = cfg.city;
      ownName = cfg.ownFeedName;
      ownUrl = cfg.ownFeedUrl;
      newsMask = cfg.newsMask;
      newsEvery = cfg.newsEvery;
      showRates = cfg.showRates;
      ac = {cfg.aemetKey, cfg.aemetMun, cfg.aemetStation, cfg.alertArea, cfg.alertZone};
    }
    char td[11];
    strftime(td, sizeof td, "%Y-%m-%d", &t);
    String today = td;

    if (today != holDay) {  // holidays are computed, once a day
      auto h = upcomingHolidays(today, 3);
      std::lock_guard<std::mutex> lock(dataMutex);
      data.hol = h;
      holDay = today;
    }

    if (!ac.key.length()) {
      errWx = "нет ключа AEMET";
      errAl = "";
    } else if (due(nextWx)) {
      Weather w;
      String e;
      bool ok = fetchDaily(w, today, t.tm_hour, e);
      if (ok) {
        vTaskDelay(pdMS_TO_TICKS(1500));
        String e2;
        fetchHourly(w, today, t.tm_hour, e2);
        vTaskDelay(pdMS_TO_TICKS(1500));
        fetchObservation(w, e2);
        std::lock_guard<std::mutex> lock(dataMutex);
        data.hasWeather = true;
        data.city = city;
        data.t = w.ok ? w.t : w.max;
        data.hum = w.hum;
        data.icon = w.desc.length() ? w.icon : w.todayIcon;
        data.desc = w.desc.length() ? w.desc : w.todayDesc;
        data.todayIcon = w.todayIcon;
        data.todayDesc = w.todayDesc;
        data.min = w.min;
        data.max = w.max;
        data.pop = w.pop;
        data.rainText = w.rainText;
        data.rainKind = w.rainKind;
        data.rainNow = w.rainNow;
        data.days = w.days;
        data.fetchedAt = time(nullptr);
      }
      errWx = ok ? "" : e;
      nextWx = millis() + (ok ? 15UL : 3UL) * 60 * 1000;
      publishErrors();
      continue;
    } else if (due(nextAl)) {
      std::vector<Alert> al;
      String e;
      bool ok = fetchAlerts(al, e);
      if (ok) {
        std::lock_guard<std::mutex> lock(dataMutex);
        data.alerts = al;
      }
      errAl = ok ? "" : e;
      nextAl = millis() + (ok ? 15UL : 3UL) * 60 * 1000;
      publishErrors();
      continue;
    }

    if (showRates && due(nextFiat)) {
      Rates r;
      String e;
      bool ok = fetchFiat(r, e);
      if (ok) {
        std::lock_guard<std::mutex> lock(dataMutex);
        data.eurUsd = r.eurUsd;
        data.eurRub = r.eurRub;
        data.ratesAt = time(nullptr);
      }
      errRates = ok ? "" : e;
      nextFiat = millis() + (ok ? 60UL : 5UL) * 60 * 1000;
      publishErrors();
      continue;
    }
    if (showRates && due(nextBtc)) {
      Rates r;
      String e;
      bool ok = fetchBtc(r, e);
      if (ok) {
        std::lock_guard<std::mutex> lock(dataMutex);
        data.btcUsd = r.btcUsd;
        data.btcChg = r.btcChg;
        data.ratesAt = time(nullptr);
      }
      errRates = ok ? "" : e;
      nextBtc = millis() + (ok ? 5UL : 2UL) * 60 * 1000;
      publishErrors();
      continue;
    }
    if (due(nextNews)) {
      std::vector<News> n;
      String e;
      bool ok = fetchNews(n, 12, newsMask, ownName, ownUrl, e);
      if (ok) {
        std::lock_guard<std::mutex> lock(dataMutex);
        data.news = n;
      }
      errNews = e;  // also reports a single dead feed while the others work
      nextNews = millis() + (ok ? (uint32_t)newsEvery : 5UL) * 60 * 1000;
      publishErrors();
    }
  }
}

// ---------- Display and fonts ----------
LGFX tft;
LGFX_Sprite strip(&tft);  // 240 x stripH band, the whole screen is drawn band by band
LGFX_Sprite anim(&tft);   // the animated weather icon area
LGFX_Sprite* cv = &strip;  // canvas the draw functions paint on
int stripH = 80;
int ox = 0, oy = 0;  // screen position of the canvas' top-left corner

// Animated icon area on the weather screen.
static const int AX = 10, AY = 38, AW = 100, AH = 84;
bool animOk = false;

struct Font {
  lgfx::PointerWrapper src;
  lgfx::VLWfont vlw;
  void load(const uint8_t* p) { src.set(p); vlw.loadFont(&src); }
};
Font fClock, fTemp, fMid, fH1, fBody, fSmall, fSmallM, iBig, iMid, iSmall;

void use(Font& f, uint32_t color) {
  cv->setFont(&f.vlw);
  cv->setTextColor(color);
}

void text(const String& s, int x, int y, textdatum_t datum = textdatum_t::baseline_left) {
  cv->setTextDatum(datum);
  cv->drawString(s.c_str(), x - ox, y - oy);
}
int width(const String& s) { return cv->textWidth(s.c_str()); }
void rect(int x, int y, int w, int h, uint32_t c) { cv->fillRect(x - ox, y - oy, w, h, c); }
void wline(float x0, float y0, float x1, float y1, float r, uint32_t c) { cv->drawWideLine(x0 - ox, y0 - oy, x1 - ox, y1 - oy, r, c); }
void dot(float x, float y, float r, uint32_t c) { cv->fillSmoothCircle(x - ox, y - oy, r, c); }
void glyph(Font& f, const char* g, int x, int y, uint32_t c) {
  use(f, c);
  cv->setTextDatum(textdatum_t::middle_center);
  cv->drawString(g, x - ox, y - oy);
}

// Text with extra letter spacing, centred on x.
void spaced(const String& s, int cx, int y, int spacing) {
  std::vector<String> chars;
  for (size_t i = 0; i < s.length();) {
    uint8_t c = s[i];
    size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
    chars.push_back(s.substring(i, i + n));
    i += n;
  }
  int total = 0;
  for (auto& ch : chars) total += width(ch) + spacing;
  total -= spacing;
  int x = cx - total / 2;
  for (auto& ch : chars) { text(ch, x, y); x += width(ch) + spacing; }
}

// Word wrap for UTF-8 text in the current font. The last line gets "…" when text does not fit.
std::vector<String> wrap(const String& s, int maxW, int maxLines) {
  std::vector<String> lines;
  String line, word;
  auto push = [&](const String& l) { lines.push_back(l); };
  String src = s + " ";
  for (size_t i = 0; i < src.length(); i++) {
    char c = src[i];
    if (c != ' ') { word += c; continue; }
    if (!word.length()) continue;
    String candidate = line.length() ? line + " " + word : word;
    if (width(candidate) <= maxW) {
      line = candidate;
    } else {
      if (line.length()) push(line);
      line = word;
    }
    word = "";
    if ((int)lines.size() >= maxLines) break;
  }
  if (line.length() && (int)lines.size() < maxLines) push(line);
  bool truncated = false;
  {
    String joined;
    for (auto& l : lines) joined += (joined.length() ? " " : "") + l;
    truncated = joined.length() < s.length();
  }
  if (truncated && !lines.empty()) {
    String& last = lines.back();
    while (last.length() && width(last + "…") > maxW) {
      int cut = last.length() - 1;
      while (cut > 0 && (static_cast<uint8_t>(last[cut]) & 0xC0) == 0x80) cut--;
      last = last.substring(0, cut);
    }
    last.trim();
    last += "…";
  }
  return lines;
}

const char* iconGlyph(const String& name) {
  if (name == "sun") return ICON_SUN;
  if (name == "moon") return ICON_MOON_STARS;
  if (name == "rain") return ICON_RAIN;
  if (name == "storm") return ICON_STORM;
  if (name == "snow") return ICON_SNOW;
  if (name == "fog") return ICON_FOG;
  return ICON_CLOUD;
}

// Small static weather icon centred on (cx, cy). "partly" = cloud with a small sun behind it.
void weatherIcon(const String& name, int cx, int cy, Font& big, Font& small, int size) {
  if (name == "partly" || name == "partly_n") {
    glyph(small, name == "partly" ? ICON_SUN : ICON_MOON, cx - size / 4, cy - size / 4, name == "partly" ? C_ACCENT : C_MUTED);
    glyph(big, ICON_CLOUD, cx + size / 10, cy + size / 10, C_FG);
    return;
  }
  glyph(big, iconGlyph(name), cx, cy, name == "sun" ? C_ACCENT : C_FG);
}

// ---------- Animated weather icon (big, on the weather screen) ----------
static constexpr uint32_t C_RAIN = 0x6FB7FF;
static constexpr uint32_t C_BOLT = 0xFFD23F;
float frac(float x) { return x - floorf(x); }
uint32_t mix(uint32_t a, uint32_t b, float t) {
  t = constrain(t, 0.f, 1.f);
  auto ch = [&](int s) { return (uint32_t)(((a >> s) & 255) * (1 - t) + ((b >> s) & 255) * t) << s; };
  return ch(16) | ch(8) | ch(0);
}

uint32_t bgAt(float y);  // background colour at screen row y (animated background)

// Outline sun like the Tabler glyph, with slowly turning, breathing rays.
void sunAnim(float cx, float cy, float r, uint32_t ms) {
  cv->fillArc(cx - ox, cy - oy, (int)(r - 2.2f), (int)(r + 0.9f), 0, 360, C_ACCENT);
  float rot = ms * 0.012f * DEG_TO_RAD, grow = 1.5f * sinf(ms / 700.f);
  for (int i = 0; i < 8; i++) {
    float a = rot + i * PI / 4, r0 = r + 4.5f, r1 = r * 1.75f + grow;
    wline(cx + r0 * cosf(a), cy + r0 * sinf(a), cx + r1 * cosf(a), cy + r1 * sinf(a), r * 0.17f, C_ACCENT);
  }
}

// Falling streaks / flakes under a cloud whose bottom edge is at y0.
void precip(float cx, float y0, uint32_t ms, int cols, float period, bool snow) {
  float fall = AY + AH - 4 - y0;
  for (int c = 0; c < cols; c++) {
    float x = cx + (c - (cols - 1) / 2.f) * (snow ? 11 : 12);
    for (int k = 0; k < 2; k++) {
      float p = frac(ms / period + c * 0.37f + k * 0.5f);
      float y = y0 + p * fall;
      uint32_t col = mix(snow ? C_FG : C_RAIN, bgAt(y), p > 0.75f ? (p - 0.75f) * 4 : 0);
      if (snow) dot(x + 3 * sinf(ms / 400.f + c + k * 2), y, 2.1f, col);
      else wline(x - p * 4, y, x - p * 4 - 2, y + 6, 1.3f, col);
    }
  }
}

void weatherAnim(const String& name, int cx, int cy, uint32_t ms) {
  float drift = 3.5f * sinf(ms / 1000.f);
  if (name == "sun") { sunAnim(cx, cy, 13, ms); return; }
  if (name == "moon") {
    glyph(iBig, ICON_MOON, cx - 6, cy + 2, C_FG);
    const float sx[] = {18, 26, 6}, sy[] = {-20, 2, -30}, per[] = {2100, 2900, 3700};
    for (int i = 0; i < 3; i++) {
      float tw = (sinf(ms / per[i] * 2 * PI) + 1) / 2;
      uint32_t c = mix(C_TRACK, C_FG, tw);
      float s = 1.5f + 2.f * tw;
      wline(cx + sx[i] - s, cy + sy[i], cx + sx[i] + s, cy + sy[i], 0.9f, c);
      wline(cx + sx[i], cy + sy[i] - s, cx + sx[i], cy + sy[i] + s, 0.9f, c);
    }
    return;
  }
  if (name == "partly" || name == "partly_n") {
    if (name == "partly") sunAnim(cx - 14, cy - 14, 7.5f, ms);
    else glyph(iMid, ICON_MOON, cx - 14, cy - 14, C_MUTED);
    glyph(iBig, ICON_CLOUD, cx + 6 + drift, cy + 6, C_FG);
    return;
  }
  if (name == "fog") {
    for (int i = 0; i < 4; i++) {
      float y = cy - 15 + i * 10, len = i % 2 ? 34 : 44, x = cx - len / 2 + 6 * sinf(ms / 1800.f + i * 1.3f);
      wline(x, y, x + len, y, 2.2f, i % 2 ? C_MUTED : C_FG);
    }
    return;
  }
  if (name == "rain" || name == "storm" || name == "snow") {
    glyph(iBig, ICON_CLOUD, cx + drift * 0.5f, cy - 12, C_FG);
    float bottom = cy + 3;
    if (name == "snow") precip(cx, bottom, ms, 4, 1800, true);
    else precip(cx, bottom, ms, name == "storm" ? 2 : 3, name == "storm" ? 700 : 520, false);
    if (name == "storm") {
      uint32_t p = ms % 3200;
      if (p < 110 || (p > 230 && p < 330)) {
        int x = cx, y = bottom + 2;
        cv->fillTriangle(x + 5 - ox, y - oy, x - 6 - ox, y + 15 - oy, x + 2 - ox, y + 13 - oy, C_BOLT);
        cv->fillTriangle(x - 2 - ox, y + 11 - oy, x + 6 - ox, y + 11 - oy, x - 4 - ox, y + 30 - oy, C_BOLT);
      }
    }
    return;
  }
  // cloud: two clouds drifting against each other
  glyph(iMid, ICON_CLOUD, cx - 22 - drift, cy - 16, C_MUTED);
  glyph(iBig, ICON_CLOUD, cx + 4 + drift, cy + 4, C_FG);
}

// ---------- Screens ----------
enum Screen { S_CLOCK = 0, S_WEATHER = 1, S_NEWS = 2, S_ALERT = 5, S_RATES = 6, S_INFO = 7 };
Screen screen = S_CLOCK;
uint32_t screenSince = 0, screenGen = 0;  // screenGen changes on every screen switch
void goScreen(Screen s) { screen = s; screenSince = millis(); screenGen++; }
int newsIdx = 0, newsShownThisCycle = 0, alertIdx = 0;
bool apMode = false;
bool wifiStarted = false;
// Test hooks for /screen.bmp: fixed animation phase, forced icon, demo data.
int32_t animPhase = -1;
String iconForce;
String sceneForce;  // /screen.bmp?bg=rain test hook

const char* DOW_UP[] = {"ВОСКРЕСЕНЬЕ", "ПОНЕДЕЛЬНИК", "ВТОРНИК", "СРЕДА", "ЧЕТВЕРГ", "ПЯТНИЦА", "СУББОТА"};
const char* DOW_SHORT[] = {"вс", "пн", "вт", "ср", "чт", "пт", "сб"};
const char* MONTHS[] = {"января", "февраля", "марта", "апреля", "мая", "июня",
                        "июля", "августа", "сентября", "октября", "ноября", "декабря"};
const char* LEVEL_NAME[] = {"", "Жёлтый уровень", "Оранжевый уровень", "Красный уровень"};
const uint32_t LEVEL_COLOR[] = {C_MUTED, 0xFFD23F, 0xFF8A3D, 0xFF453A};

bool timeValid(tm& t) { return getLocalTime(&t, 0) && t.tm_year > 120; }

// Night hours from the settings; a tap on the pad wakes the clock for a minute.
uint32_t nightWakeUntil = 0;
bool isNight() {
  tm t;
  if (!timeValid(t)) return false;
  return cfg.nightFrom > cfg.nightTo ? (t.tm_hour >= cfg.nightFrom || t.tm_hour < cfg.nightTo)
                                     : (t.tm_hour >= cfg.nightFrom && t.tm_hour < cfg.nightTo);
}
bool nightAwake() { return nightWakeUntil && (int32_t)(nightWakeUntil - millis()) > 0; }
bool nightFace = false;  // /screen.bmp?night=1 test hook
bool nightMode() { return nightFace || (cfg.nightClock && isNight() && !nightAwake()); }
uint32_t animMs() { return animPhase >= 0 ? (uint32_t)animPhase : millis(); }

String temp(int t) { return String(t) + "°"; }

String isoDay(time_t ts) {
  tm t;
  localtime_r(&ts, &t);
  char b[11];
  strftime(b, sizeof b, "%Y-%m-%d", &t);
  return b;
}

// "Сегодня: День Конституции" / "Завтра праздник: …" or "".
String holidayLine(const Data& d) {
  if (d.hol.empty() || time(nullptr) < 1700000000) return "";
  time_t now = time(nullptr);
  String today = isoDay(now), tomorrow = isoDay(now + 86400);
  for (auto& h : d.hol) if (h.d == today) return "Сегодня: " + h.n;
  for (auto& h : d.hol) if (h.d == tomorrow) return "Завтра: " + h.n;
  return "";
}

// Warnings that have not expired yet, most severe first (fetchAlerts sorts them).
int activeAlerts(const Data& d) {
  time_t now = time(nullptr);
  int n = 0;
  for (auto& a : d.alerts) if (now < 1700000000 || a.to > now) n++;
  return n;
}
int topLevel(const Data& d) {
  time_t now = time(nullptr);
  int lvl = 0;
  for (auto& a : d.alerts) if (now < 1700000000 || a.to > now) lvl = max(lvl, a.lvl);
  return lvl;
}

// Night face: only the time and the date, in grey, nothing that moves except the minutes.
void drawNightClock() {
  tm t;
  bool ok = timeValid(t);
  use(fClock, 0xB4B4B4);
  char hm[6];
  if (ok) snprintf(hm, sizeof hm, "%02d:%02d", t.tm_hour, t.tm_min); else strcpy(hm, "--:--");
  text(hm, 120, 146, textdatum_t::baseline_center);
  use(fBody, 0x6A6A6A);
  if (ok) text(String(DOW_SHORT[t.tm_wday]) + ", " + String(t.tm_mday) + " " + MONTHS[t.tm_mon], 120, 180, textdatum_t::baseline_center);
  if (wifiStarted && WiFi.status() != WL_CONNECTED) {
    use(iSmall, 0x5A5A5A);
    text(ICON_WIFI_OFF, 222, 30, textdatum_t::baseline_right);
  }
}

void drawClock(const Data& d) {
  if (nightMode()) { drawNightClock(); return; }
  tm t;
  bool ok = timeValid(t);
  use(fBody, C_MUTED);
  spaced(ok ? DOW_UP[t.tm_wday] : "", 120, 26, 2);

  use(fClock, C_FG);
  char hm[6];
  if (ok) snprintf(hm, sizeof hm, "%02d:%02d", t.tm_hour, t.tm_min); else strcpy(hm, "--:--");
  text(hm, 120, 106, textdatum_t::baseline_center);

  use(fBody, C_FG);
  if (ok) text(String(t.tm_mday) + " " + MONTHS[t.tm_mon], 120, 134, textdatum_t::baseline_center);

  // One info line: holiday, else rain.
  String hol = holidayLine(d);
  String info = hol.length() ? hol : d.rainText;
  if (info.length()) {
    uint32_t col = hol.length() ? C_ACCENT : C_FG;
    use(fBody, col);
    int iw = hol.length() ? 0 : 20;
    auto l = wrap(info, 234 - iw, 1);
    String s = l.empty() ? "" : l[0];
    int x = 120 - (width(s) + iw) / 2;
    if (iw) {
      use(iSmall, C_RAIN);
      text(ICON_UMBRELLA, x, 157);
    }
    use(fBody, col);
    text(s, x + iw, 157);
  }

  // Bottom: temperature now (left) and humidity (right).
  use(fBody, C_MUTED);
  text(d.city.length() ? d.city : cfg.city, 20, 177);
  text("влажность", 220, 177, textdatum_t::baseline_right);
  if (d.hasWeather) {
    String ic = d.icon == "partly_n" ? "moon" : d.icon;
    weatherIcon(d.icon, 33, 203, iMid, iSmall, 24);
    use(fMid, C_FG);
    text(temp(d.t), 52, 218);
    if (d.hum >= 0) {
      use(fMid, C_FG);
      String h = String(d.hum) + "%";
      text(h, 220, 218, textdatum_t::baseline_right);
      glyph(iMid, ICON_DROPLET, 220 - width(h) - 16, 203, C_RAIN);
    }
  } else {
    use(fMid, C_MUTED);
    text("—", 20, 218);
  }

  int lvl = topLevel(d);
  if (lvl) {
    use(iSmall, LEVEL_COLOR[lvl]);
    text(ICON_ALERT, 18, 24);
  }
  if (wifiStarted && WiFi.status() != WL_CONNECTED) {
    use(iSmall, C_ACCENT);
    text(ICON_WIFI_OFF, 222, 24, textdatum_t::baseline_right);
  }
}

// Upper-case for ASCII, Latin-1 letters (á→Á, ñ→Ñ) and Cyrillic (а→А, ё→Ё) in UTF-8.
String upper(const String& in) {
  String out = in;
  for (size_t i = 0; i < out.length(); i++) {
    uint8_t c = out[i];
    if (c >= 'a' && c <= 'z') { out.setCharAt(i, c - 32); continue; }
    if (i + 1 >= out.length()) break;
    uint8_t n = out[i + 1];
    if (c == 0xC3 && n >= 0xA0 && n <= 0xBE && n != 0xB7) { out.setCharAt(i + 1, n - 0x20); i++; }
    else if (c == 0xD0 && n >= 0xB0 && n <= 0xBF) { out.setCharAt(i + 1, n - 0x20); i++; }
    else if (c == 0xD1 && n >= 0x80 && n <= 0x8F) { out.setCharAt(i, 0xD0); out.setCharAt(i + 1, n + 0x20); i++; }
    else if (c == 0xD1 && n == 0x91) { out.setCharAt(i, 0xD0); out.setCharAt(i + 1, 0x81); i++; }
    else if (c >= 0xC0) i++;
  }
  return out;
}

// Forecast: today (animated icon, max / min, description, rain) and the next four days.
void drawWeather(const Data& d) {
  use(fBody, C_MUTED);
  String head = "ПРОГНОЗ · " + upper(d.city.length() ? d.city : cfg.city);
  text(head, 20, 28);
  int lvl = topLevel(d);
  if (lvl) {
    use(iSmall, LEVEL_COLOR[lvl]);
    text(ICON_ALERT, 222, 28, textdatum_t::baseline_right);
  }
  if (!d.hasWeather) {
    use(fBody, C_FG);
    text("Нет данных о погоде", 20, 110);
    use(fBody, C_MUTED);
    auto l = wrap(d.error.length() ? d.error : String("Жду ответа AEMET"), 200, 3);
    int y = 134;
    for (auto& x : l) { text(x, 20, y); y += 18; }
    return;
  }
  weatherAnim(iconForce.length() ? iconForce : d.todayIcon, 60, 80, animMs());

  use(fBody, C_MUTED);
  text("Сегодня", 118, 60);
  use(fMid, C_FG);
  String mx = temp(d.max);
  text(mx, 116, 100);
  int x = 116 + width(mx) + 2;
  use(fBody, C_MUTED);
  text("/" + temp(d.min), x, 100);

  use(fBody, C_FG);
  auto desc = wrap(d.todayDesc, 200, 1);
  if (!desc.empty()) text(desc[0], 20, 144);
  if (d.rainText.length()) {
    use(iSmall, C_RAIN);
    text(ICON_UMBRELLA, 20, 164);
    use(fBody, C_FG);
    text(d.rainText, 40, 164);
  } else if (d.pop >= 0) {
    use(iSmall, C_MUTED);
    text(ICON_DROPLET, 20, 164);
    use(fBody, C_MUTED);
    text("Осадки " + String(d.pop) + "%", 40, 164);
  }

  int n = min<int>(4, d.days.size());
  for (int i = 0; i < n; i++) {
    int cx = 20 + 200 * (2 * i + 1) / 8;
    use(fBody, C_MUTED);
    text(d.days[i].d, cx, 190, textdatum_t::baseline_center);
    weatherIcon(d.days[i].icon, cx, 207, iMid, iSmall, 24);
    use(fBody, C_FG);
    String a = temp(d.days[i].max);
    use(fBody, C_MUTED);
    String b = "/" + String(d.days[i].min);
    int wa = width(a), wb = width(b);
    use(fBody, C_FG);
    text(a, cx - (wa + wb) / 2, 233);
    use(fBody, C_MUTED);
    text(b, cx - (wa + wb) / 2 + wa, 233);
  }
}

String ago(time_t ts) {
  time_t now = time(nullptr);
  long m = (now - ts) / 60;
  if (ts == 0 || now < 1700000000) return "";
  if (m < 2) return "только что";
  if (m < 60) return String(m) + " мин назад";
  if (m < 24 * 60) return String(m / 60) + " ч назад";
  return String(m / 1440) + " дн назад";
}

void drawNews(const Data& d) {
  use(fBody, C_MUTED);
  text("ГЛАВНОЕ В МИРЕ", 20, 28);
  if (d.news.empty()) {
    use(fBody, C_FG);
    text("Новостей пока нет", 20, 110);
    return;
  }
  const News& n = d.news[newsIdx % d.news.size()];
  text(String(newsIdx % d.news.size() + 1) + "/" + String(d.news.size()), 220, 28, textdatum_t::baseline_right);
  rect(20, 38, 28, 3, C_ACCENT);

  // Headline only, vertically centred between the header and the footer.
  use(fH1, C_FG);
  auto lines = wrap(n.title, 200, 6);
  const int lh = 27;
  int y = 128 - (int)lines.size() * lh / 2 + 18;
  for (auto& l : lines) { text(l, 20, y); y += lh; }
  use(fBody, C_MUTED);
  String foot = n.src;
  String a = ago(n.ts);
  if (a.length()) foot += " · " + a;
  text(foot, 20, 230);
}

// "до 18:00" for a running warning, "с 22:00 сб до 06:00 вс" for an upcoming one.
String alertWhen(const Alert& a) {
  auto hm = [](time_t ts, bool withDay) {
    if (ts % 60 == 59) ts++;  // AEMET ends periods at hh:59:59
    tm t;
    localtime_r(&ts, &t);
    char b[8];
    snprintf(b, sizeof b, "%02d:%02d", t.tm_hour, t.tm_min);
    return String(b) + (withDay ? String(" ") + DOW_SHORT[t.tm_wday] : String(""));
  };
  time_t now = time(nullptr);
  bool otherDay = isoDay(a.to - 1) != isoDay(now);
  if (a.from <= now) return "до " + hm(a.to, otherDay);
  return "с " + hm(a.from, isoDay(a.from) != isoDay(now)) + " до " + hm(a.to, otherDay);
}

// "1,0974", "60 783": comma decimals, thin-space thousands.
String fmtNum(float v, int dec) {
  char b[24];
  snprintf(b, sizeof b, "%.*f", dec, v);
  String s = b;
  int end = s.indexOf('.');
  if (end < 0) end = s.length();
  String out;
  for (int i = 0; i < end; i++) {
    out += s[i];
    int left = end - i - 1;
    if (left > 0 && left % 3 == 0 && s[i] != '-') out += ' ';
  }
  if (end < (int)s.length()) out += "," + s.substring(end + 1);
  return out;
}

void drawRates(const Data& d) {
  use(fBody, C_MUTED);
  text("КУРСЫ", 20, 28);
  if (d.ratesAt) {
    tm t;
    localtime_r(&d.ratesAt, &t);
    char b[6];
    snprintf(b, sizeof b, "%02d:%02d", t.tm_hour, t.tm_min);
    text(b, 220, 28, textdatum_t::baseline_right);
  }
  rect(20, 38, 28, 3, C_ACCENT);
  struct Row { const char* name; float v; int dec; };
  Row rows[] = {{"EUR/USD", d.eurUsd, 4},
                {"EUR/RUB", d.eurRub, 2},
                {"USD/RUB", d.eurUsd > 0 ? d.eurRub / d.eurUsd : 0, 2},
                {"BTC/USD", d.btcUsd, 0}};
  for (int i = 0; i < 4; i++) {
    int y = 84 + i * 46;
    bool chg = i == 3 && !isnan(d.btcChg);
    use(fBody, C_MUTED);
    text(rows[i].name, 20, chg ? y - 10 : y - 2);
    int labelEnd = 20 + width(rows[i].name) + 3;
    if (chg) {
      use(fBody, d.btcChg >= 0 ? 0x4CD07D : 0xFF5A52);
      text((d.btcChg >= 0 ? "+" : "") + fmtNum(d.btcChg, 1) + "%", 20, y + 7);
    }
    if (rows[i].v > 0) {
      String v = fmtNum(rows[i].v, rows[i].dec);
      use(fMid, C_FG);
      if (220 - width(v) < labelEnd) v.replace(" ", "");      // drop the thousands gap first
      if (220 - width(v) < labelEnd) use(fH1, C_FG);  // e.g. BTC above 100 000
      text(v, 220, y + 4, textdatum_t::baseline_right);
    } else {
      use(fBody, C_MUTED);
      text("—", 220, y - 6, textdatum_t::baseline_right);
    }
    if (i < 3) rect(20, y + 17, 200, 1, C_TRACK);
  }
}

void drawAlert(const Data& d) {
  std::vector<const Alert*> list;
  time_t now = time(nullptr);
  for (auto& a : d.alerts) if (now < 1700000000 || a.to > now) list.push_back(&a);
  use(fBody, C_MUTED);
  text("ПРЕДУПРЕЖДЕНИЕ", 20, 28);
  if (list.empty()) {
    use(fBody, C_FG);
    text("Предупреждений нет", 20, 110);
    return;
  }
  const Alert& a = *list[alertIdx % list.size()];
  if (list.size() > 1) text(String(alertIdx % list.size() + 1) + "/" + String(list.size()), 220, 28, textdatum_t::baseline_right);
  uint32_t col = LEVEL_COLOR[a.lvl];
  rect(20, 38, 28, 3, col);
  // Headline only: icon, what, level, when.
  glyph(iBig, ICON_ALERT, 120, 96, col);
  use(fH1, C_FG);
  auto ph = wrap(a.ph, 200, 1);
  if (!ph.empty()) text(ph[0], 120, 162, textdatum_t::baseline_center);
  use(fBody, col);
  text(LEVEL_NAME[a.lvl], 120, 188, textdatum_t::baseline_center);
  use(fBody, C_MUTED);
  text(alertWhen(a), 120, 212, textdatum_t::baseline_center);
}

void drawSetup() {
  use(fH1, C_FG);
  text("Настройка Wi-Fi", 20, 50);
  use(fBody, C_MUTED);
  text("Подключитесь к сети", 20, 82);
  use(fBody, C_FG);
  text(AP_NAME, 20, 103);
  use(fBody, C_MUTED);
  text("Пароль", 20, 132);
  use(fBody, C_ACCENT);
  text(apPassword(), 20, 153);
  use(fBody, C_MUTED);
  text("и откройте в браузере", 20, 184);
  use(fBody, C_FG);
  text("192.168.4.1", 20, 205);
}

// Shown while the pad is held: a 10 s hold resets the network settings.
uint32_t holdMs();
void drawHold() {
  uint32_t held = holdMs();
  if (held < 3000) return;
  rect(0, 176, 240, 64, bgAt(176));
  use(fBody, C_FG);
  int left = held >= 10000 ? 0 : (10999 - held) / 1000;
  text(left ? "Сброс сети через " + String(left) + " с" : String("Сбрасываю сеть…"), 120, 204, textdatum_t::baseline_center);
  rect(30, 216, 180, 3, C_TRACK);
  rect(30, 216, 180 * min<uint32_t>(held, 10000) / 10000, 3, C_ACCENT);
}

// Where to find the clock: shown for a while after boot and on a long touch.
void drawInfo() {
  use(fBody, C_MUTED);
  text("ПОДКЛЮЧЕНИЕ", 20, 28);
  rect(20, 38, 28, 3, C_ACCENT);
  bool up = WiFi.status() == WL_CONNECTED;
  if (!up) {
    use(fH1, C_FG);
    text("Нет Wi-Fi", 20, 80);
    use(fBody, C_MUTED);
    text("Сеть " + (cfg.ssid.length() ? cfg.ssid : String("не задана")), 20, 108);
    text("Часы переподключаются", 20, 150);
    text("сами. Точка настройки", 20, 178);
    text("включается, если сети", 20, 198);
    text("нет при загрузке.", 20, 218);
    return;
  }
  use(fBody, C_MUTED);
  text("Откройте в браузере", 20, 72);
  use(fH1, C_ACCENT);
  text(WiFi.localIP().toString(), 20, 100);
  use(fBody, C_FG);
  text("или " + cfg.hostname + ".local", 20, 124);
  use(fBody, C_MUTED);
  text("Wi-Fi", 20, 162);
  use(fBody, C_FG);
  text(WiFi.SSID(), 20, 183);
  use(fBody, C_MUTED);
  text(String(WiFi.RSSI()) + " dBm · прошивка " FW_VERSION, 20, 212);
}

bool showSetup() { return apMode && wifiStarted && (forceAp || WiFi.status() != WL_CONNECTED); }

// ---------- Animated weather background ----------
// Calm, low-contrast scenes drawn procedurally over the chosen base colour: a tinted sky
// gradient plus sun glow, stars, drifting clouds, rain, snow or fog bands. Particles are
// pure functions of time (no state), so any strip or region can be redrawn independently.
uint32_t bgBase = 0x000000, bgTop = 0x000000;
bool bgOn = false;  // background animation active for the frame being drawn

uint32_t parseColor(const String& hex) {
  if (hex.length() == 7 && hex[0] == '#') return strtoul(hex.c_str() + 1, nullptr, 16) & 0xFFFFFF;
  return 0;
}
bool bgActive() { return cfg.bgAnim && !nightMode() && !showSetup(); }

uint32_t bgAt(float y) {
  if (!bgOn) return nightMode() ? 0 : bgBase;
  float k = constrain(y / 175.f, 0.f, 1.f);
  return mix(bgTop, bgBase, k * k * (3 - 2 * k));
}

uint32_t hash32(uint32_t x) {
  x ^= x >> 16; x *= 0x7feb352d; x ^= x >> 15; x *= 0x846ca68b; x ^= x >> 16;
  return x;
}
float rnd(int i, int salt) { return (hash32(i * 7919u + salt * 104729u) & 0xFFFF) / 65535.f; }

String bgScene() {
  if (sceneForce.length()) return sceneForce;
  if (!view.hasWeather) return "";
  return screen == S_WEATHER ? view.todayIcon : view.icon;
}

uint32_t tintOf(const String& sc) {
  if (sc == "sun") return 0x3C6A9E;
  if (sc == "partly") return 0x3A5878;
  if (sc == "moon" || sc == "partly_n") return 0x16264A;
  if (sc == "rain") return 0x2A3746;
  if (sc == "storm") return 0x232736;
  if (sc == "snow") return 0x46505E;
  if (sc == "fog") return 0x4A4E54;
  return 0x3A4048;
}

void bgCloud(float x, float y, float s, uint32_t c) {
  dot(x, y, 14 * s, c);
  dot(x + 17 * s, y - 9 * s, 18 * s, c);
  dot(x + 37 * s, y - 3 * s, 15 * s, c);
  dot(x + 51 * s, y + 3 * s, 11 * s, c);
  cv->fillRect((int)(x - ox), (int)(y - oy), (int)(51 * s), (int)(14 * s), c);
}

void bgClouds(uint32_t ms, int n, float light) {
  for (int i = 0; i < n; i++) {
    float sp = 3.f + 2.5f * i, sc = 0.8f + 0.5f * rnd(i, 6);
    float y = 22 + i * 27 + 10 * rnd(i, 8);
    float x = fmodf(rnd(i, 7) * 420 + ms / 1000.f * sp, 420) - 110;
    bgCloud(x, y, sc, mix(bgAt(y), 0xFFFFFF, light + 0.025f * i));
  }
}

void bgGlow(float cx, float cy, float scale, uint32_t ms) {
  float br = 1 + 0.04f * sinf(ms / 1900.f);
  for (int i = 0; i < 10; i++) {  // many thin steps read as a smooth glow
    float r = (92 - 7.5f * i) * scale * br, a = 0.02f + 0.019f * i;
    dot(cx, cy, r, mix(bgAt(cy), 0xFFC27A, a * (0.8f + 0.2f * scale)));
  }
}

void paintBackground(uint32_t ms) {
  int w = cv->width(), h = cv->height();
  bgOn = bgActive();
  if (!bgOn) { cv->fillScreen(nightMode() ? 0 : bgBase); return; }
  String sc = bgScene();
  bgTop = mix(bgBase, tintOf(sc), 0.55f);
  if (sc == "storm") {  // now and then the sky lights up
    uint32_t p = ms % 7000;
    float f = p < 120 ? 0.3f : (p > 220 && p < 320) ? 0.18f : 0;
    bgTop = mix(bgTop, 0xC8D2FF, f);
  }
  for (int y = 0; y < h; y++) cv->drawFastHLine(0, y, w, bgAt(y + oy));

  if (sc == "sun") bgGlow(198, 30, 1, ms);
  if (sc == "partly") { bgGlow(198, 30, 0.7f, ms); bgClouds(ms, 2, 0.11f); }
  if (sc == "moon" || sc == "partly_n") {
    for (int i = 0; i < 40; i++) {
      float y = rnd(i, 2) * 160, x = rnd(i, 1) * 240;
      float tw = (sinf(ms / (900.f + rnd(i, 3) * 1700.f) + i) + 1) / 2;
      dot(x, y, 0.7f + 0.7f * rnd(i, 5), mix(bgAt(y), 0xFFFFFF, 0.1f + 0.45f * tw * rnd(i, 4)));
    }
    if (sc == "partly_n") bgClouds(ms, 2, 0.08f);
  }
  if (sc == "cloud" || sc == "") bgClouds(ms, 4, 0.10f);
  if (sc == "rain" || sc == "storm") {
    bgClouds(ms, 3, 0.08f);
    for (int i = 0; i < 46; i++) {
      float sp = 0.24f * (0.8f + 0.4f * rnd(i, 10));
      float y = fmodf(rnd(i, 9) * 270 + ms * sp, 270) - 20, x = rnd(i, 8) * 300 - y * 0.25f;
      cv->drawLine((int)(x - ox), (int)(y - oy), (int)(x - 3 - ox), (int)(y + 11 - oy), mix(bgAt(y), 0x9CC4F0, 0.22f));
    }
  }
  if (sc == "snow") {
    for (int i = 0; i < 44; i++) {
      float y = fmodf(rnd(i, 9) * 260 + ms * 0.022f * (0.6f + 0.8f * rnd(i, 10)), 260) - 10;
      float x = rnd(i, 8) * 240 + 8 * sinf(ms / 1500.f + i);
      dot(x, y, 1.1f + rnd(i, 5), mix(bgAt(y), 0xFFFFFF, 0.32f));
    }
  }
  if (sc == "fog") {
    for (int i = 0; i < 5; i++) {
      float y = 28 + i * 42, x = -50 + 30 * sinf(ms / 5000.f + i * 1.7f);
      for (int k = 0; k < 3; k++)  // soft edges: three nested bands
        cv->fillRoundRect((int)(x + k * 12 - ox), (int)(y + k * 4 - oy), 340 - k * 24, 22 - k * 8, 11 - k * 4,
                          mix(bgAt(y), 0xFFFFFF, 0.025f + 0.02f * k));
    }
  }
}

void drawScreen(bool setup) {
  if (setup) drawSetup();
  else if (screen == S_CLOCK) drawClock(view);
  else if (screen == S_WEATHER) drawWeather(view);
  else if (screen == S_ALERT) drawAlert(view);
  else if (screen == S_RATES) drawRates(view);
  else if (screen == S_INFO) drawInfo();
  else drawNews(view);
  drawHold();
}

void refreshView() {
  std::lock_guard<std::mutex> lock(dataMutex);
  view = data;
}

uint32_t frameMs = 0;  // last full-frame render time
void render(bool refresh = true) {
  uint32_t t0 = millis();
  if (refresh) refreshView();
  cv = &strip;
  ox = 0;
  bool setup = showSetup();
  uint32_t ms = animMs();
  for (oy = 0; oy < 240; oy += stripH) {
    paintBackground(ms);
    drawScreen(setup);
    strip.pushSprite(0, oy);
  }
  frameMs = millis() - t0;
}

// Redraw only the icon area of the weather screen (everything in it, clipped), ~14 fps.
void renderAnim() {
  if (!animOk || screen != S_WEATHER || !view.hasWeather || showSetup() || holdMs() >= 3000) return;
  cv = &anim;
  ox = AX;
  oy = AY;
  paintBackground(animMs());
  drawScreen(false);
  anim.pushSprite(AX, AY);
  cv = &strip;
  ox = oy = 0;
}

// Stream what is on screen as a 24-bit BMP (top-down), strip by strip.
void sendScreenshot(WebServer& srv, bool setup, bool demo) {
  refreshView();
  if (demo) {
    time_t now = time(nullptr);
    view.rainText = "Дождь с ~14:00";
    view.hol.insert(view.hol.begin(), Holiday{isoDay(now + 86400), "День Конституции"});
    if (view.alerts.empty()) {
      Alert a;
      a.lvl = 2; a.ph = "Волнение моря"; a.txt = "Западный ветер 62–74 км/ч, волны 4–5 м.";
      a.from = now - 600; a.to = now + 7 * 3600;
      view.alerts.push_back(a);
    }
  }
  cv = &strip;
  ox = 0;
  const uint32_t rowBytes = 240 * 3, imgBytes = rowBytes * 240;
  uint8_t hdr[54] = {'B', 'M'};
  auto put32 = [&](int off, uint32_t v) { memcpy(hdr + off, &v, 4); };
  put32(2, 54 + imgBytes); put32(10, 54); put32(14, 40); put32(18, 240); put32(22, (uint32_t)-240);
  hdr[26] = 1; hdr[28] = 24; put32(34, imgBytes);
  srv.setContentLength(54 + imgBytes);
  srv.send(200, "image/bmp", "");
  srv.sendContent((const char*)hdr, 54);
  std::vector<uint8_t> row(rowBytes);
  uint32_t ms = animMs();
  for (oy = 0; oy < 240; oy += stripH) {
    paintBackground(ms);
    drawScreen(setup);
    for (int y = 0; y < stripH && oy + y < 240; y++) {
      for (int x = 0; x < 240; x++) {
        auto c = strip.readPixelRGB(x, y);
        row[x * 3] = c.B8(); row[x * 3 + 1] = c.G8(); row[x * 3 + 2] = c.R8();
      }
      srv.sendContent((const char*)row.data(), rowBytes);
      esp_task_wdt_reset();
    }
  }
}

// Rotation follows cfg.order; warnings, news and rates are skipped when there is nothing to show.
Screen screenOf(char c) {
  switch (toupper(c)) {
    case 'W': return S_WEATHER;
    case 'A': return S_ALERT;
    case 'N': return S_NEWS;
    case 'R': return S_RATES;
    default: return S_CLOCK;
  }
}
char letterOf(Screen s) { return s == S_WEATHER ? 'W' : s == S_ALERT ? 'A' : s == S_NEWS ? 'N' : s == S_RATES ? 'R' : 'C'; }

void nextScreen() {
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    view = data;
  }
  bool hasNews = !view.news.empty();
  int nAlerts = activeAlerts(view);
  bool ratesOk = view.eurUsd > 0 || view.btcUsd > 0;
  auto stamp = [] { screenSince = millis(); screenGen++; };
  // Screens with several pages first.
  if (screen == S_ALERT && ++alertIdx < nAlerts) { stamp(); return; }
  if (screen == S_NEWS) {
    newsIdx++;
    if (hasNews && ++newsShownThisCycle <= cfg.newsPerCycle) { stamp(); return; }
  }
  if (screen == S_INFO) { screen = S_CLOCK; stamp(); return; }
  String up = cfg.order;
  up.toUpperCase();
  int i = max(0, up.indexOf(letterOf(screen)));
  int n = cfg.order.length();
  Screen next = S_CLOCK;
  for (int k = 1; k <= n; k++) {
    char c = cfg.order[(i + k) % n];
    if (!isupper((unsigned char)c)) continue;  // switched off
    Screen s2 = screenOf(c);
    if (s2 == S_ALERT && !nAlerts) continue;
    if (s2 == S_NEWS && (!hasNews || cfg.newsPerCycle <= 0)) continue;
    if (s2 == S_RATES && !ratesOk) continue;
    next = s2;
    break;
  }
  screen = next;
  if (screen == S_ALERT) alertIdx = 0;
  if (screen == S_NEWS) newsShownThisCycle = 1;
  stamp();
}

void rotate() {
  if (screen == S_INFO) {  // also at night: it was asked for
    if (millis() - screenSince >= 15000) goScreen(S_CLOCK);
    return;
  }
  if (nightMode()) {
    if (screen != S_CLOCK) goScreen(S_CLOCK);
    return;
  }
  int sec = screen == S_CLOCK ? cfg.secClock : screen == S_WEATHER ? cfg.secWeather
          : screen == S_ALERT ? cfg.secAlert
          : screen == S_RATES ? cfg.secRates : cfg.secNews;
  if (millis() - screenSince >= 1000UL * sec) nextScreen();
}

// ---------- Brightness and transitions ----------
int curBri = -1;
void setBri(int v) {
  v = constrain(v, 0, 255);
  if (v != curBri) { curBri = v; tft.setBrightness(v); }
}

// Brightness preview from the settings page (slider moved): shown for a few seconds.
int previewPct = -1;
uint32_t previewUntil = 0;

int targetBri() {
  int pct = isNight() && !nightAwake() ? cfg.briNight : cfg.briDay;
  if (previewPct >= 0 && (int32_t)(previewUntil - millis()) > 0) pct = previewPct;
  return constrain(pct, 0, 100) * 255 / 100;
}
void applyBrightness() { setBri(targetBri()); }

// Screen change: draw the new screen straight over the old one, backlight stays on.
void transition() {
  render();
  applyBrightness();
}

// ---------- Touch pad ----------
uint16_t touchBase = 0;
uint32_t touchDownAt = 0;
bool touchDown = false, longFired = false, resetFired = false;
uint32_t holdMs() { return touchDown ? millis() - touchDownAt : 0; }

void networkReset() {
  cfg.staticIp = false;
  saveSettings();
  prefs.begin("graphite", false);
  prefs.putBool("forceap", true);
  prefs.end();
  delay(500);
  ESP.restart();
}

void touchInit() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) { sum += touchRead(PIN_TOUCH); delay(5); }
  touchBase = sum / 16;
}

void touchPoll() {
  if (!touchBase) return;
  uint16_t v = touchRead(PIN_TOUCH);
  bool pressed = v < touchBase * 85 / 100;
  if (pressed && !touchDown) { touchDown = true; longFired = false; resetFired = false; touchDownAt = millis(); }
  if (pressed && touchDown && !resetFired && millis() - touchDownAt > 10000) {
    resetFired = true;
    render();
    networkReset();
  }
  if (pressed && touchDown && !longFired && millis() - touchDownAt > 800) {
    longFired = true;
    goScreen(S_INFO);
    fetchNow = true;
  }
  if (!pressed && touchDown) {
    touchDown = false;
    if (!longFired && millis() - touchDownAt > 40) {
      if (nightMode()) { nightWakeUntil = millis() + 60000; goScreen(S_WEATHER); }  // wake for a minute
      else nextScreen();
    }
  }
  if (!pressed && !touchDown && v > touchBase) touchBase = (touchBase * 31 + v) / 32;  // slow drift
}

// ---------- Web UI ----------
WebServer web(80);
DNSServer dns;

bool authed() {
  if (!cfg.adminPass.length()) return true;
  if (web.authenticate("admin", cfg.adminPass.c_str())) return true;
  web.requestAuthentication(DIGEST_AUTH, "SmallTV");
  return false;
}

String esc(const String& s) {
  String o;
  for (char c : s) {
    if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;"; else o += c;
  }
  return o;
}

const char PAGE_HEAD[] PROGMEM = R"(<!doctype html><html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>SmallTV Graphite</title><style>
body{font-family:system-ui,sans-serif;background:#000;color:#f2f2f2;max-width:520px;margin:0 auto;padding:16px}
h1{font-weight:300;font-size:26px}h2{font-weight:500;font-size:15px;color:#ff8a3d;margin-top:26px}
label{display:block;font-size:13px;color:#9a9a9a;margin:12px 0 4px}
input{width:100%;box-sizing:border-box;background:#141414;color:#f2f2f2;border:1px solid #333;border-radius:8px;padding:9px}
.row{display:flex;gap:10px}.row>div{flex:1}button{margin-top:18px;background:#ff8a3d;color:#000;border:0;border-radius:8px;padding:10px 18px;font-size:15px}
.muted{color:#7a7a7a;font-size:13px}a{color:#ff8a3d}
button.sec{background:#222;color:#f2f2f2;margin-top:8px}
button.net{display:block;width:100%;text-align:left;background:#141414;color:#f2f2f2;margin-top:6px;padding:9px}
.rng{padding:0;accent-color:#ff8a3d}label.chk{color:#f2f2f2;font-size:14px;margin-top:16px}.sw{display:flex;flex-wrap:wrap;gap:6px}
.sw button{margin-top:8px;color:#f2f2f2;border:1px solid #444;padding:8px 10px;font-size:13px}label.chk input{width:auto;margin-right:8px}
.sr{display:flex;align-items:center;gap:6px;margin-top:6px}.sr label.chk{flex:1;margin:0}
.sr input[type=number]{width:64px}.sr button{margin:0;padding:7px 11px;background:#222;color:#f2f2f2}
.radios label{display:inline-block;color:#f2f2f2;font-size:14px;margin-right:18px}.radios input{width:auto;margin-right:6px}
.feeds{display:grid;grid-template-columns:1fr 1fr;column-gap:10px}.feeds label.chk{margin-top:8px}
.grp{grid-column:1/-1;color:#9a9a9a;font-size:13px;margin-top:14px}
select{width:100%;background:#141414;color:#f2f2f2;border:1px solid #333;border-radius:8px;padding:9px}
</style></head><body>)";

void field(String& h, const char* label, const char* name, const String& value, const char* type = "text") {
  h += "<label>" + String(label) + "</label><input type=\"" + type + "\" name=\"" + name + "\" value=\"" + esc(value) + "\">";
}
void numField(String& h, const char* label, const char* name, int value) { field(h, label, name, String(value), "number"); }

void handleRoot() {
  if (!authed()) return;
  String h = FPSTR(PAGE_HEAD);
  h += "<h1>SmallTV Graphite</h1><p class=muted>Прошивка " FW_VERSION " · IP " + WiFi.localIP().toString() +
       " · Wi-Fi " + esc(WiFi.SSID()) + " " + String(WiFi.RSSI()) + " dBm<br>";
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    h += data.fetchedAt ? "Данные обновлены " + ago(data.fetchedAt) : String("Данных ещё нет");
    if (data.error.length()) h += " · ошибка: " + esc(data.error);
  }
  if (otaPending) h += "<br>Новая прошивка ещё не подтверждена: при сбое вернётся предыдущая.";
  h += "</p><form method=post action=/save onsubmit=so()>";
  h += "<input type=hidden name=form value=1>";
  h += "<h2>Погода AEMET</h2>";
  h += String("<label>Ключ API AEMET (") + (cfg.aemetKey.length() ? "задан, " : "") +
       "пусто — не менять; выдают бесплатно на opendata.aemet.es)</label><input type=password name=akey value=\"\">";
  field(h, "Город (как подписывать)", "city", cfg.city);
  h += "<div class=row><div>";
  field(h, "Код муниципалитета", "amun", cfg.aemetMun);
  h += "</div><div>";
  field(h, "Метеостанция", "asta", cfg.aemetStation);
  h += "</div></div><div class=row><div>";
  field(h, "Область предупреждений", "aarea", cfg.alertArea);
  h += "</div><div>";
  field(h, "Зона предупреждений", "azone", cfg.alertZone);
  h += "</div></div><p class=muted>Хихон: муниципалитет 33024, станция 1208H (Musel), область 63 (Астурия), "
       "зона 633302 (восточное побережье).</p>";
  h += "<h2>Новости</h2><p class=muted>Заголовки из выбранных лент чередуются, сначала свежие.</p><div class=feeds>";
  {
    const char* group = "";
    for (int i = 0; i < N_FEEDS; i++) {
      if (strcmp(group, FEEDS[i].group)) { group = FEEDS[i].group; h += String("<div class=grp>") + group + "</div>"; }
      h += String("<label class=chk><input type=checkbox name=nf") + i + " value=1" + (cfg.newsMask & (1UL << i) ? " checked" : "") +
           "> " + FEEDS[i].src + "</label>";
    }
  }
  h += "</div><div class=row><div style=\"flex:1\">";
  field(h, "Своя лента: название", "nname", cfg.ownFeedName);
  h += "</div><div style=\"flex:2\">";
  field(h, "Адрес RSS", "nurl", cfg.ownFeedUrl);
  h += "</div></div><label>Обновлять новости</label><select name=nint>";
  for (int m : {10, 15, 30, 60, 120, 180}) {
    h += String("<option value=") + m + (cfg.newsEvery == m ? " selected" : "") + ">" +
         (m < 60 ? "каждые " + String(m) + " мин" : m == 60 ? String("каждый час") : "каждые " + String(m / 60) + " ч") + "</option>";
  }
  h += "</select>";
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    if (data.news.size()) h += "<p class=muted>Сейчас загружено заголовков: " + String(data.news.size()) + ".</p>";
  }
  h += "<h2>Экраны</h2><p class=muted>Порядок показа (стрелками), включение и секунды на экране. "
       "Предупреждения, новости и курсы пропускаются, если показывать нечего.</p><div id=ord>";
  for (char c : cfg.order) {
    char u = toupper(c);
    const char* name = u == 'C' ? "Часы" : u == 'W' ? "Прогноз погоды" : u == 'A' ? "Предупреждения AEMET"
                     : u == 'N' ? "Новости, на заголовок" : "Курсы валют и BTC";
    const char* field = u == 'C' ? "tclk" : u == 'W' ? "twx" : u == 'A' ? "tal" : u == 'N' ? "tnews" : "trts";
    int sec = u == 'C' ? cfg.secClock : u == 'W' ? cfg.secWeather : u == 'A' ? cfg.secAlert : u == 'N' ? cfg.secNews : cfg.secRates;
    h += String("<div class=sr data-k=") + u + "><label class=chk><input type=checkbox class=en" + (isupper((unsigned char)c) ? " checked" : "") +
         (u == 'C' ? " disabled" : "") + "> " + name + "</label><input type=number name=" + field + " value=" + sec +
         " min=3 max=3600 title=\"секунд\"><button type=button onclick=mv(this,-1)>↑</button><button type=button onclick=mv(this,1)>↓</button></div>";
  }
  h += "</div><input type=hidden name=ord id=ordv value=\"" + cfg.order + "\"><div class=row><div>";
  numField(h, "Новостей за круг", "nnews", cfg.newsPerCycle);
  h += "</div><div></div></div>";
  h += "<h2>Время</h2>";
  {
    tm t;
    char now[48] = "время ещё не получено";
    if (timeValid(t)) strftime(now, sizeof now, "%H:%M, %d.%m.%Y", &t);
    h += String("<p class=muted>Сейчас на часах: ") + now + "</p>";
  }
  static const char* const TZS[][2] = {
    {"Испания, Франция, Германия, Италия (CET)", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Канары, Португалия, Великобритания (WET)", "WET0WEST,M3.5.0/1,M10.5.0"},
    {"Украина, Латвия, Литва, Эстония, Финляндия (EET)", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Калининград (UTC+2)", "<+02>-2"},
    {"Москва, Минск, Стамбул (UTC+3)", "<+03>-3"},
    {"Самара, Баку, Тбилиси, Ереван (UTC+4)", "<+04>-4"},
    {"Екатеринбург, Ташкент, Алматы (UTC+5)", "<+05>-5"},
    {"Омск (UTC+6)", "<+06>-6"},
    {"Новосибирск, Красноярск (UTC+7)", "<+07>-7"},
    {"Иркутск (UTC+8)", "<+08>-8"},
    {"Якутск (UTC+9)", "<+09>-9"},
    {"Владивосток (UTC+10)", "<+10>-10"},
    {"Магадан (UTC+11)", "<+11>-11"},
    {"Камчатка (UTC+12)", "<+12>-12"},
    {"UTC", "UTC0"},
  };
  bool known = false;
  h += "<label>Часовой пояс</label><select name=tzs>";
  for (auto& z : TZS) {
    bool sel = cfg.tz == z[1];
    known |= sel;
    h += String("<option value=\"") + esc(z[1]) + "\"" + (sel ? " selected" : "") + ">" + z[0] + "</option>";
  }
  h += "</select>";
  field(h, "Своя строка POSIX TZ (необязательно, важнее списка)", "tzc", known ? String() : cfg.tz);
  h += "<p class=muted>Переход на летнее время в поясах CET, WET и EET учитывается сам.</p>";
  h += "<h2>Яркость</h2>";
  auto slider = [&](const char* label, const char* name, int v, int lo) {
    h += String("<label>") + label + ": <b id=v_" + name + ">" + v + "</b>%</label><input type=range class=rng name=" + name +
         " min=" + lo + " max=100 value=" + v + " oninput=bri(this)>";
  };
  slider("Днём", "bday", cfg.briDay, 1);
  slider("Ночью", "bnight", cfg.briNight, 1);
  h += "<p class=muted>Часы сразу показывают выбранную яркость на несколько секунд.</p>";
  h += String("<label class=chk><input type=checkbox name=nclk value=1") + (cfg.nightClock ? " checked" : "") +
       "> Ночной режим: ночью только тусклые часы, без погоды и новостей</label>"
       "<p class=muted>Касание сенсора ночью показывает остальные экраны на минуту.</p><div class=row><div>";
  numField(h, "Ночь с, ч", "nfrom", cfg.nightFrom);
  h += "</div><div>";
  numField(h, "до, ч", "nto", cfg.nightTo);
  h += "</div></div><h2>Фон</h2>";
  h += String("<label class=chk><input type=checkbox name=bga value=1") + (cfg.bgAnim ? " checked" : "") +
       "> Анимированный фон по погоде: солнце, звёзды, облака, дождь, снег, туман</label>";
  h += "<label>Цвет фона</label><input type=color name=bgc id=bgc value=\"" + esc(cfg.bgColor) + "\" style=\"height:42px;padding:2px\">"
       "<div class=sw>";
  static const char* const SW[][2] = {{"#000000", "Чёрный"}, {"#121417", "Графит"}, {"#0A1322", "Синий"},
                                       {"#17110B", "Тёплый"}, {"#0B1510", "Зелёный"}, {"#1A0E16", "Сливовый"}};
  for (auto& c : SW)
    h += String("<button type=button style=\"background:") + c[0] + "\" onclick=\"document.getElementById('bgc').value='" + c[0] +
         "'\">" + c[1] + "</button>";
  h += "</div><p class=muted>Цвет работает и без анимации. Ночью в ночном режиме фон всегда чёрный.</p>";
  h += "<h2>Wi-Fi</h2>";
  h += "<label>Сеть</label><input name=ssid id=ssid list=nets value=\"" + esc(cfg.ssid) + "\"><datalist id=nets></datalist>"
       "<button type=button class=sec onclick=scan()>Найти сети</button><div id=netlist></div>";
  h += "<label>Пароль (пусто — не менять)</label><input type=password name=pass value=\"\">";
  h += "<h2>Сеть</h2><p class=muted>Сейчас: IP " + WiFi.localIP().toString() + " · маска " + WiFi.subnetMask().toString() +
       " · шлюз " + WiFi.gatewayIP().toString() + " · DNS " + WiFi.dnsIP(0).toString() + "</p>";
  field(h, "Имя в сети (откроется как имя.local)", "host", cfg.hostname);
  h += String("<div class=radios><label><input type=radio name=ipm value=dhcp onchange=toggleIp()") + (cfg.staticIp ? "" : " checked") +
       "> Автоматически (DHCP)</label><label><input type=radio name=ipm value=static onchange=toggleIp()" + (cfg.staticIp ? " checked" : "") +
       "> Статический IP</label></div><div id=st>";
  field(h, "IP-адрес", "ip", cfg.ip.length() ? cfg.ip : WiFi.localIP().toString());
  field(h, "Маска", "mask", cfg.mask.length() ? cfg.mask : WiFi.subnetMask().toString());
  field(h, "Шлюз", "gw", cfg.gw.length() ? cfg.gw : WiFi.gatewayIP().toString());
  field(h, "DNS 1 (пусто — шлюз)", "dns1", cfg.dns1);
  field(h, "DNS 2 (пусто — 1.1.1.1)", "dns2", cfg.dns2);
  h += "<p class=muted>Если со статическим адресом часы пропадут из сети, подержите палец на сенсоре сверху 10 секунд: "
       "вернётся DHCP и включится сеть настройки.</p></div>";
  h += "<h2>Доступ</h2><label>Пароль на эту страницу, логин admin (пусто — не менять, «-» — убрать)</label>"
       "<input type=password name=adm value=\"\">";
  h += "<button>Сохранить</button></form>";
  h += "<h2>Прошивка</h2><form method=post action=/update enctype=multipart/form-data>"
       "<input type=file name=fw accept=.bin><button>Обновить</button></form>"
       "<p class=muted><a href=/reboot>Перезагрузить</a></p>"
       "<script>function mv(b,d){const r=b.parentNode,p=r.parentNode;"
       "if(d<0&&r.previousElementSibling)p.insertBefore(r,r.previousElementSibling);"
       "else if(d>0&&r.nextElementSibling)p.insertBefore(r.nextElementSibling,r)}"
       "function so(){let s='';document.querySelectorAll('#ord .sr').forEach(r=>{const k=r.dataset.k;"
       "s+=r.querySelector('.en').checked?k:k.toLowerCase()});document.getElementById('ordv').value=s}"
       "let bt;function bri(e){document.getElementById('v_'+e.name).textContent=e.value;"
       "clearTimeout(bt);bt=setTimeout(()=>fetch('/bri?v='+e.value),120)}"
       "function toggleIp(){document.getElementById('st').style.display="
       "document.querySelector('input[name=ipm]:checked').value=='static'?'block':'none'}toggleIp();"
       "function scan(){const l=document.getElementById('netlist');l.textContent='Ищу сети…';"
       "fetch('/scan').then(r=>r.json()).then(a=>{const d=document.getElementById('nets');d.innerHTML='';l.innerHTML='';"
       "a.forEach(n=>{const o=document.createElement('option');o.value=n.s;d.appendChild(o);"
       "const b=document.createElement('button');b.type='button';b.className='net';"
       "b.textContent=n.s+'  '+n.r+' dBm'+(n.l?'':'  (открытая)');b.onclick=()=>{document.getElementById('ssid').value=n.s};"
       "l.appendChild(b)});if(!a.length)l.textContent='Сети не найдены'}).catch(()=>l.textContent='Не удалось найти сети')}"
       "</script></body></html>";
  web.send(200, "text/html; charset=utf-8", h);
}

void handleSave() {
  if (!authed()) return;
  auto num = [](const char* n, int def, int lo, int hi) {
    return web.hasArg(n) && web.arg(n).length() ? constrain(web.arg(n).toInt(), lo, hi) : def;
  };
  auto netSig = [] {
    return cfg.ssid + "|" + cfg.pass + "|" + cfg.hostname + "|" + String(cfg.staticIp) + "|" + cfg.ip + "|" + cfg.mask + "|" +
           cfg.gw + "|" + cfg.dns1 + "|" + cfg.dns2;
  };
  // Validate the static IP settings before changing anything.
  bool wantStatic = web.arg("ipm") == "static";
  if (wantStatic) {
    IPAddress a, m, g, d;
    String bad;
    if (!a.fromString(web.arg("ip"))) bad = "IP-адрес";
    else if (!m.fromString(web.arg("mask"))) bad = "маска";
    else if (!g.fromString(web.arg("gw"))) bad = "шлюз";
    else if (web.arg("dns1").length() && !d.fromString(web.arg("dns1"))) bad = "DNS 1";
    else if (web.arg("dns2").length() && !d.fromString(web.arg("dns2"))) bad = "DNS 2";
    if (bad.length()) {
      web.send(400, "text/html; charset=utf-8", String(FPSTR(PAGE_HEAD)) + "<h1>Ошибка</h1><p>Неверно указано поле: " + bad +
                                                    ". Ничего не сохранено.</p><p><a href=/>Назад</a></p>");
      return;
    }
  }
  String oldNet = netSig();
  // Refetch only what the change affects (AEMET limits requests).
  auto wxSig = [] { return cfg.aemetKey + "|" + cfg.aemetMun + "|" + cfg.aemetStation + "|" + cfg.alertArea + "|" + cfg.alertZone + "|" + cfg.city; };
  auto newsSig = [] { return String(cfg.newsMask) + "|" + cfg.ownFeedName + "|" + cfg.ownFeedUrl; };
  String oldWx = wxSig(), oldNews = newsSig();
  bool oldRates = cfg.showRates;
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    if (web.arg("akey").length()) { cfg.aemetKey = web.arg("akey"); cfg.aemetKey.trim(); }
    auto str = [](const char* n, String& v) { if (web.hasArg(n) && web.arg(n).length()) { v = web.arg(n); v.trim(); } };
    str("city", cfg.city);
    str("amun", cfg.aemetMun);
    str("asta", cfg.aemetStation);
    str("aarea", cfg.alertArea);
    str("azone", cfg.alertZone);
    if (web.hasArg("form")) {
      uint32_t m = 0;
      for (int i = 0; i < N_FEEDS; i++) if (web.hasArg("nf" + String(i))) m |= 1UL << i;
      cfg.newsMask = m;
      cfg.ownFeedName = web.arg("nname"); cfg.ownFeedName.trim();
      cfg.ownFeedUrl = web.arg("nurl"); cfg.ownFeedUrl.trim();
    }
  }
  cfg.secClock = num("tclk", cfg.secClock, 3, 3600);
  cfg.secWeather = num("twx", cfg.secWeather, 3, 3600);
  cfg.secNews = num("tnews", cfg.secNews, 3, 3600);
  cfg.newsPerCycle = num("nnews", cfg.newsPerCycle, 0, 20);
  cfg.secRates = num("trts", cfg.secRates, 3, 3600);
  cfg.secAlert = num("tal", cfg.secAlert, 3, 3600);
  if (web.hasArg("ord")) {
    cfg.order = sanitizeOrder(web.arg("ord"));
    cfg.showRates = cfg.order.indexOf('R') >= 0;
  }
  if (web.hasArg("tzs") || web.hasArg("tzc")) {
    String z = web.arg("tzc");
    z.trim();
    if (!z.length()) z = web.arg("tzs");
    if (z.length() && z.length() < 64) { cfg.tz = z; applyTz(); }
  }
  cfg.newsEvery = num("nint", cfg.newsEvery, 5, 24 * 60);
  cfg.briDay = num("bday", cfg.briDay, 1, 100);
  cfg.briNight = num("bnight", cfg.briNight, 1, 100);
  if (web.hasArg("form")) { cfg.nightClock = web.hasArg("nclk"); cfg.bgAnim = web.hasArg("bga"); }
  {
    String c = web.arg("bgc");
    bool hex = c.length() == 7 && c[0] == '#';
    for (int i = 1; hex && i < 7; i++) hex = isxdigit((unsigned char)c[i]);
    if (hex) { cfg.bgColor = c; bgBase = parseColor(c); }
  }
  previewPct = -1;
  cfg.nightFrom = num("nfrom", cfg.nightFrom, 0, 23);
  cfg.nightTo = num("nto", cfg.nightTo, 0, 23);
  if (web.arg("ssid").length()) {
    if (web.arg("ssid") != cfg.ssid && !web.arg("pass").length()) cfg.pass = "";  // new network, maybe open
    cfg.ssid = web.arg("ssid");
  }
  if (web.arg("pass").length()) cfg.pass = web.arg("pass");
  if (web.hasArg("ipm")) {
    cfg.staticIp = wantStatic;
    if (wantStatic) {
      cfg.ip = web.arg("ip"); cfg.mask = web.arg("mask"); cfg.gw = web.arg("gw");
      cfg.dns1 = web.arg("dns1"); cfg.dns2 = web.arg("dns2");
    }
  }
  if (web.arg("host").length()) {
    String hn;
    for (char c : web.arg("host")) {
      c = tolower(c);
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') hn += c;
    }
    if (hn.length()) cfg.hostname = hn.substring(0, 32);
  }
  if (web.arg("adm") == "-") cfg.adminPass = "";
  else if (web.arg("adm").length()) cfg.adminPass = web.arg("adm");
  saveSettings();
  if (wxSig() != oldWx) fetchWxNow = true;
  if (newsSig() != oldNews) fetchNewsNow = true;
  if (cfg.showRates && !oldRates) fetchRatesNow = true;
  if (netSig() != oldNet || forceAp) {
    String where = cfg.staticIp ? "http://" + cfg.ip + "/" : "http://" + cfg.hostname + ".local/";
    web.send(200, "text/html; charset=utf-8",
             String(FPSTR(PAGE_HEAD)) + "<h1>Сохранено</h1><p>Часы перезагружаются и подключаются к сети «" + esc(cfg.ssid) +
                 "».</p><p>Через минуту откройте <a href=\"" + where + "\">" + where + "</a>" +
                 (cfg.staticIp ? "" : " или адрес, который выдаст роутер") +
                 ".</p><p class=muted>Если подключиться не получится, часы снова создадут сеть " + AP_NAME + ".</p>");
    delay(800);
    ESP.restart();
  }
  web.sendHeader("Location", "/");
  web.send(303);
}

void handleUpdateDone() {
  if (!authed()) return;
  bool ok = !Update.hasError();
  web.send(200, "text/html; charset=utf-8",
           String(FPSTR(PAGE_HEAD)) + (ok ? "<h1>Готово</h1><p>Перезагружаюсь…</p>" : "<h1>Ошибка обновления</h1><p>" +
                                                                                       esc(Update.errorString()) + "</p>"));
  if (ok) { delay(500); ESP.restart(); }
}

void handleUpdateUpload() {
  if (cfg.adminPass.length() && !web.authenticate("admin", cfg.adminPass.c_str())) return;
  HTTPUpload& up = web.upload();
  esp_task_wdt_reset();
  if (up.status == UPLOAD_FILE_START) {
    Update.begin(UPDATE_SIZE_UNKNOWN);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    Update.write(up.buf, up.currentSize);
  } else if (up.status == UPLOAD_FILE_END) {
    Update.end(true);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
  }
}

void webInit() {
  web.on("/", HTTP_GET, handleRoot);
  web.on("/save", HTTP_POST, handleSave);
  web.on("/update", HTTP_GET, handleRoot);
  web.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  web.on("/reboot", HTTP_GET, [] {
    if (!authed()) return;
    web.send(200, "text/plain", "rebooting");
    delay(300);
    ESP.restart();
  });
  web.on("/bri", HTTP_GET, [] {
    if (!authed()) return;
    previewPct = constrain(web.arg("v").toInt(), 0, 100);
    previewUntil = millis() + 4000;
    setBri(targetBri());
    web.send(204);
  });
  web.on("/scan", HTTP_GET, [] {
    if (!authed()) return;
    int n = WiFi.scanNetworks();
    struct Net { String ssid; int rssi; bool locked; };
    std::vector<Net> nets;
    for (int i = 0; i < n; i++) {
      String ss = WiFi.SSID(i);
      if (!ss.length()) continue;
      bool dup = false;
      for (auto& x : nets)
        if (x.ssid == ss) { dup = true; x.rssi = max(x.rssi, (int)WiFi.RSSI(i)); }
      if (!dup) nets.push_back({ss, (int)WiFi.RSSI(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN});
    }
    WiFi.scanDelete();
    std::sort(nets.begin(), nets.end(), [](const Net& a, const Net& b) { return a.rssi > b.rssi; });
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (auto& x : nets) {
      JsonObject o = arr.add<JsonObject>();
      o["s"] = x.ssid;
      o["r"] = x.rssi;
      o["l"] = x.locked;
    }
    String out;
    serializeJson(doc, out);
    web.send(200, "application/json", out);
  });
  web.on("/screen.bmp", HTTP_GET, [] {
    if (safeMode) { web.send(503, "text/plain", "safe mode"); return; }
    // s: 0 clock, 1 weather, 2 news, 3 setup, 5 warnings, 6 rates, 7 connection; t: animation phase (ms);
    // icon: force a weather icon; demo=1: add sample rain, holiday and warning.
    int s = web.arg("s").toInt();
    bool setup = web.arg("s") == "3";
    if (web.hasArg("s") && !setup && (s <= 2 || (s >= 5 && s <= 7))) goScreen((Screen)s);
    animPhase = web.hasArg("t") ? web.arg("t").toInt() : -1;
    iconForce = web.arg("icon");
    sceneForce = web.arg("bg");
    nightFace = web.arg("night") == "1";
    sendScreenshot(web, setup, web.arg("demo") == "1");
    animPhase = -1;
    iconForce = "";
    sceneForce = "";
    nightFace = false;
  });
  web.on("/api/state", HTTP_GET, [] {
    JsonDocument doc;
    doc["fw"] = FW_VERSION;
    doc["screen"] = (int)screen;
    doc["heap"] = ESP.getFreeHeap();
    doc["maxBlock"] = ESP.getMaxAllocHeap();
    doc["minHeap"] = ESP.getMinFreeHeap();
    doc["maxAlloc"] = ESP.getMaxAllocHeap();
    doc["rssi"] = WiFi.RSSI();
    doc["safe"] = safeMode;
    doc["otaPending"] = otaPending;
    doc["otaValidated"] = otaValidated;
    doc["uptime"] = millis() / 1000;
    doc["frameMs"] = frameMs;
    doc["touch"] = touchRead(PIN_TOUCH);
    doc["touchBase"] = touchBase;
    doc["ip"] = WiFi.localIP().toString();
    doc["host"] = cfg.hostname;
    {
      std::lock_guard<std::mutex> lock(dataMutex);
      doc["error"] = data.error;
      doc["fetchedAt"] = (long)data.fetchedAt;
      doc["news"] = data.news.size();
      doc["weather"] = data.hasWeather;
    }
    String out;
    serializeJson(doc, out);
    web.send(200, "application/json", out);
  });
  web.onNotFound([] {
    if (apMode) { web.sendHeader("Location", "http://192.168.4.1/"); web.send(302); return; }
    web.send(404, "text/plain", "not found");
  });
  web.begin();
}

// ---------- Wi-Fi ----------
void feedWdt() { esp_task_wdt_reset(); }

void applyStaticIp() {
  IPAddress ip, gw, mask, d1, d2;
  if (!cfg.staticIp || !ip.fromString(cfg.ip) || !gw.fromString(cfg.gw) || !mask.fromString(cfg.mask)) return;
  if (!d1.fromString(cfg.dns1)) d1 = gw;
  if (!d2.fromString(cfg.dns2)) d2 = IPAddress(1, 1, 1, 1);
  WiFi.config(ip, gw, mask, d1, d2);
}

uint32_t apSince = 0;
void startAp() {
  apMode = true;
  apSince = millis();
  WiFi.mode(WIFI_AP_STA);  // the STA half is needed for scanning networks
  WiFi.setSleep(false);
  WiFi.softAP(AP_NAME, apPassword().c_str());
  dns.start(53, "*", WiFi.softAPIP());
}

void wifiInit() {
  WiFi.persistent(false);
  WiFi.setHostname(cfg.hostname.c_str());
  wifiStarted = true;
  if (forceAp) {
    WiFi.setAutoReconnect(false);
    startAp();
  } else {
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);  // mains powered: no modem sleep, fewer stalls on a weak signal
    // With several access points (mesh, repeater) pick the strongest, not the first one found.
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
    WiFi.setAutoReconnect(true);
    applyStaticIp();
    if (cfg.ssid.length()) {
      WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
      uint32_t start = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) { delay(200); feedWdt(); }
    }
    if (WiFi.status() != WL_CONNECTED) startAp();
  }
  MDNS.begin(cfg.hostname.c_str());
  MDNS.addService("http", "tcp", 80);
}

// Keep trying the saved network; drop the setup hotspot once we are connected.
void wifiService() {
  static uint32_t lastTry = 0;
  if (forceAp) {
    // After a touch reset the hotspot stays up for 10 minutes, then the clock boots normally.
    if (millis() - apSince > 10UL * 60 * 1000) ESP.restart();
    return;
  }
  bool up = WiFi.status() == WL_CONNECTED;
  if (up && apMode && millis() - lastTry > 5000) {
    dns.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    apMode = false;
  }
  // Retrying makes the radio hop channels, so do not do it while someone is on the hotspot.
  if (!up && cfg.ssid.length() && millis() - lastTry > 60000 && (!apMode || WiFi.softAPgetStationNum() == 0)) {
    lastTry = millis();
    WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  }
}

// ---------- Main ----------
uint32_t lastRender = 0, lastAnim = 0, bootAt = 0;
int lastSecond = -1;
uint32_t lastGen = 0;

void setup() {
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
  esp_task_wdt_add(nullptr);
  crashGuard();
  checkOtaState();
  loadSettings();
  importStockWifi();
  bgBase = parseColor(cfg.bgColor);

  if (!safeMode) {
    tft.init();
    tft.setRotation(0);
    setBri(cfg.briDay * 255 / 100);
    tft.fillScreen(TFT_BLACK);

    fClock.load(f_clock); fTemp.load(f_temp); fMid.load(f_mid); fH1.load(f_h1); fBody.load(f_body);
    fSmall.load(f_small); fSmallM.load(f_small_m);
    iBig.load(i_big); iMid.load(i_mid); iSmall.load(i_small);

    strip.setColorDepth(16);
    stripH = 80;
    if (!strip.createSprite(240, stripH)) { stripH = 40; strip.createSprite(240, stripH); }
    anim.setColorDepth(16);
    animOk = anim.createSprite(AW, AH) != nullptr;
    render();
  }
  feedWdt();
  wifiInit();
  configTzTime(cfg.tz.c_str(), "pool.ntp.org", "time.google.com");
  webInit();
  if (!safeMode) {
    touchInit();
    xTaskCreatePinnedToCore(fetchTask, "fetch", 20480, nullptr, 1, nullptr, 0);
  }
  screenSince = bootAt = millis();
  if (WiFi.status() == WL_CONNECTED && !safeMode) goScreen(S_INFO);  // show the address once after boot
}

void loop() {
  feedWdt();
  web.handleClient();
  if (apMode) dns.processNextRequest();
  wifiService();

  uint32_t up = millis() - bootAt;
  if (rtcCrashes && up > 60000) rtcCrashes = 0;  // stable for a minute
  // Confirm a fresh OTA image only once it has proven itself: Wi-Fi up, running for a while.
  if (otaPending && !otaValidated && !safeMode && up > VALIDATE_AFTER_MS && WiFi.status() == WL_CONNECTED) {
    otaValidated = esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
  }
  if (safeMode) { delay(10); return; }

  touchPoll();
  rotate();
  tm t;
  int sec = timeValid(t) ? t.tm_sec : (millis() / 1000) % 60;
  if (screenGen != lastGen) {
    lastGen = screenGen;
    lastSecond = sec;
    lastRender = millis();
    if (touchDown && holdMs() >= 3000) render(); else transition();
  } else if (sec != lastSecond || millis() - lastRender > 1000) {
    lastSecond = sec;
    lastRender = lastAnim = millis();
    applyBrightness();
    render();
  } else if (bgActive() && !(touchDown && holdMs() >= 3000)) {
    if (millis() - lastAnim >= 110) { lastAnim = millis(); render(false); }
  } else if (millis() - lastAnim >= 70) {
    lastAnim = millis();
    renderAnim();
  }
  delay(5);
}
