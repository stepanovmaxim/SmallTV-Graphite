// SmallTV Graphite - clock, AEMET weather, RSS news and exchange rates for GeekMagic SmallTV-PRO.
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
#include <lwip/sockets.h>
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
  int lang = 1;                    // 0 ru, 1 en, 2 de, 3 es
  String pairs = "EUR/USD,EUR/GBP,EUR/CHF,BTC/USD";  // rows of the rates screen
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

// Interface text in the chosen language.
const char* L(const char* ru, const char* en, const char* de, const char* es) {
  return cfg.lang == 0 ? ru : cfg.lang == 2 ? de : cfg.lang == 3 ? es : en;
}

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
  // Clocks set up before 2.8 had no language setting: they were Russian with rouble rates.
  bool old = prefs.isKey("bday") && !prefs.isKey("lang");
  cfg.lang = constrain(prefs.getInt("lang", old ? 0 : 1), 0, 3);
  cfg.pairs = prefs.getString("pairs", old ? "EUR/USD,EUR/RUB,USD/RUB,BTC/USD" : "EUR/USD,EUR/GBP,EUR/CHF,BTC/USD");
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
  cfg.newsMask = prefs.getUInt("nsrc", old ? 3 : 0x3000);  // DW + BBC, Russian or English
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
  prefs.putInt("lang", cfg.lang);
  prefs.putString("pairs", cfg.pairs);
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
struct Day { String icon; int dow = 0; int max = 0, min = 0; };
struct News { String title, src; time_t ts = 0; };
struct Alert { int lvl = 1; String code, ph; time_t from = 0, to = 0; };
struct Holiday { String d; int n; };
struct Data {
  bool hasWeather = false;
  String city, icon = "cloud";                // icon: right now
  String todayIcon = "cloud";                 // forecast for the whole day
  int todaySky = 0;                           // AEMET sky code
  int t = 0, min = 0, max = 0, hum = -1, pop = -1;
  time_t tAt = 0;                             // when t / hum were last updated, 0 = unknown
  int rainMode = 0;                           // see Weather
  String rainKind, rainHour;
  time_t rainAt = 0;
  std::vector<Day> days;
  std::vector<News> news;
  std::vector<Alert> alerts;
  std::vector<Holiday> hol;
  time_t fetchedAt = 0;
  bool backup = false;  // the forecast is from Open-Meteo, AEMET does not answer
  String error;  // last fetch error, "" when the last fetch worked
  float usd[48] = {0}, chg[48] = {0};         // per CUR[]: value in USD, 24 h change in % (NAN = unknown)
  time_t ratesAt = 0;
};
// `data` and the cfg strings are shared with the fetch task (core 0):
// touch them only while holding dataMutex. `view` is the main loop's own copy (core 1 only).
Data data, view;
std::mutex dataMutex;
volatile bool fetchNow = true;
volatile bool fetchWxNow = false, fetchNewsNow = false, fetchRatesNow = false;  // after a settings change

struct AemetCfg { String key, mun, station, area, zone; } ac;  // fetch task's copy of the settings
#include "sources.inc"
static_assert(N_CUR <= 48, "Data::usd is too small");

String errWx, errAl, errNews, errFiat, errCrypto;

void publishErrors() {
  String e;
  for (auto* x : {&errWx, &errAl, &errNews, &errFiat, &errCrypto})
    if (x->length()) e += (e.length() ? " · " : "") + *x;
  std::lock_guard<std::mutex> lock(dataMutex);
  data.error = e;
}

bool due(uint32_t at) { return (int32_t)(millis() - at) >= 0; }

void fetchTask(void*) {
  uint32_t nextWx = 0, nextAl = 0, nextNews = 0, nextFiat = 0, nextBtc = 0;
  String holDay;
  time_t aemetAt = 0, backupAt = 0;  // last good answers
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    tm t;
    if (WiFi.status() != WL_CONNECTED || !getLocalTime(&t, 0) || t.tm_year < 120) continue;
    if (fetchNow) { fetchNow = false; nextWx = nextAl = nextNews = nextFiat = nextBtc = millis(); }
    if (fetchWxNow) {  // maybe another town: forget the old one
      fetchWxNow = false;
      nextWx = nextAl = millis();
      aemetAt = backupAt = 0;
      std::lock_guard<std::mutex> lock(dataMutex);
      data.hasWeather = false;
      data.tAt = data.rainAt = 0;
      data.rainMode = 0;
      data.hum = -1;
      data.alerts.clear();
    }
    if (fetchNewsNow) { fetchNewsNow = false; nextNews = millis(); }
    if (fetchRatesNow) { fetchRatesNow = false; nextFiat = nextBtc = millis(); }
    String city, ownName, ownUrl, pairs;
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
      pairs = cfg.pairs;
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
      String e = L("нет ключа AEMET", "no AEMET key", "kein AEMET-Schlüssel", "falta la clave de AEMET");
      if (errWx != e || errAl.length()) { errWx = e; errAl = ""; publishErrors(); }
    } else if (due(nextWx)) {
      Weather w;
      String e;
      bool ok = fetchDaily(w, today, t.tm_hour, e), backup = false, hourly = false;
      if (ok) {
        vTaskDelay(pdMS_TO_TICKS(1500));
        String e2;
        hourly = fetchHourly(w, today, t.tm_hour, e2);
        vTaskDelay(pdMS_TO_TICKS(1500));
        fetchObservation(w, e2);
        aemetAt = time(nullptr);
      } else {
        // A single failure is no reason to switch: wait until the AEMET data is half an hour old.
        time_t now = time(nullptr);
        if (now - aemetAt > 30 * 60 && now - backupAt > 14 * 60) {
          w = Weather();
          String e2;
          backup = hourly = fetchOpenMeteo(w, city, today, e2);
          if (backup) backupAt = now; else e += " · " + e2;
        }
      }
      if (ok || backup) {
        std::lock_guard<std::mutex> lock(dataMutex);
        time_t now = time(nullptr);
        data.city = city;
        // When only the hourly forecast or the station fails, keep the previous "now" values:
        // refreshView() drops them once they are too old.
        if (w.ok) { data.t = w.t; data.tAt = now; if (w.hum >= 0) data.hum = w.hum; }
        if (hourly) {
          data.icon = w.sky ? w.icon : w.todayIcon;
          data.rainMode = w.rainMode;
          data.rainKind = w.rainKind;
          data.rainHour = w.rainHour;
          data.rainAt = now;
        } else if (!data.rainAt) {
          data.icon = w.todayIcon;
        }
        data.hasWeather = true;
        data.todayIcon = w.todayIcon;
        data.todaySky = w.todaySky;
        data.min = w.min;
        data.max = w.max;
        data.pop = w.pop;
        data.days = w.days;
        data.fetchedAt = now;
        data.backup = backup;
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
      float usd[N_CUR] = {0};
      String e;
      bool ok = fetchFiat(usd, e);
      if (ok) {
        std::lock_guard<std::mutex> lock(dataMutex);
        for (int i = 0; i < N_CUR; i++) if (usd[i] > 0) data.usd[i] = usd[i];
        data.ratesAt = time(nullptr);
      }
      errFiat = ok ? "" : e;
      nextFiat = millis() + (ok ? 60UL : 5UL) * 60 * 1000;
      publishErrors();
      continue;
    }
    if (showRates && due(nextBtc)) {
      bool ok = true;
      errCrypto = "";
      if (usesCrypto(pairs)) {
        float usd[N_CUR] = {0}, chg[N_CUR] = {0};
        ok = fetchCrypto(pairs, usd, chg, errCrypto);
        std::lock_guard<std::mutex> lock(dataMutex);
        for (int i = 0; i < N_CUR; i++)
          if (usd[i] > 0) { data.usd[i] = usd[i]; data.chg[i] = chg[i]; data.ratesAt = time(nullptr); }
      }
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
Font fClock, fMid, fH1, fBody, iBig, iMid, iSmall;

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

size_t charLen(uint8_t c) { return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4; }  // UTF-8

// Text with extra letter spacing, centred on x.
void spaced(const String& s, int cx, int y, int spacing) {
  std::vector<String> chars;
  for (size_t i = 0; i < s.length();) {
    size_t n = charLen(s[i]);
    chars.push_back(s.substring(i, i + n));
    i += n;
  }
  int total = 0;
  for (auto& ch : chars) total += width(ch) + spacing;
  total -= spacing;
  int x = cx - total / 2;
  for (auto& ch : chars) { text(ch, x, y); x += width(ch) + spacing; }
}

// Word wrap for UTF-8 text in the current font; words wider than a line are split. The last line
// gets "…" when the text does not fit.
std::vector<String> wrap(const String& s, int maxW, int maxLines) {
  std::vector<String> lines;
  String line;
  size_t i = 0;
  while (i < s.length() && (int)lines.size() < maxLines) {
    if (s[i] == ' ') { i++; continue; }
    int e = s.indexOf(' ', i);
    if (e < 0) e = s.length();
    String word = s.substring(i, e);
    i = e;
    String candidate = line.length() ? line + " " + word : word;
    if (width(candidate) <= maxW) { line = candidate; continue; }
    if (line.length()) lines.push_back(line);
    while (width(word) > maxW && (int)lines.size() < maxLines) {
      size_t cut = charLen(word[0]);
      for (size_t k = cut; k < word.length(); k += charLen(word[k])) {
        if (width(word.substring(0, k)) > maxW) break;
        cut = k;
      }
      lines.push_back(word.substring(0, cut));
      word = word.substring(cut);
    }
    line = word;
  }
  while (i < s.length() && s[i] == ' ') i++;
  bool truncated = i < s.length();
  if (line.length()) {
    if ((int)lines.size() < maxLines) lines.push_back(line); else truncated = true;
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

// Tables by language: ru, en, de, es.
const char* const DOW_UP[4][7] = {
  {"ВОСКРЕСЕНЬЕ", "ПОНЕДЕЛЬНИК", "ВТОРНИК", "СРЕДА", "ЧЕТВЕРГ", "ПЯТНИЦА", "СУББОТА"},
  {"SUNDAY", "MONDAY", "TUESDAY", "WEDNESDAY", "THURSDAY", "FRIDAY", "SATURDAY"},
  {"SONNTAG", "MONTAG", "DIENSTAG", "MITTWOCH", "DONNERSTAG", "FREITAG", "SAMSTAG"},
  {"DOMINGO", "LUNES", "MARTES", "MIÉRCOLES", "JUEVES", "VIERNES", "SÁBADO"}};
const char* const DOW_CAP[4][7] = {  // forecast columns
  {"Вс", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"}, {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"},
  {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"}, {"Dom", "Lun", "Mar", "Mié", "Jue", "Vie", "Sáb"}};
const char* const DOW_SHORT[4][7] = {  // inside a sentence
  {"вс", "пн", "вт", "ср", "чт", "пт", "сб"}, {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"},
  {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"}, {"dom", "lun", "mar", "mié", "jue", "vie", "sáb"}};
const char* const MONTHS[4][12] = {
  {"января", "февраля", "марта", "апреля", "мая", "июня", "июля", "августа", "сентября", "октября", "ноября", "декабря"},
  {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"},
  {"Januar", "Februar", "März", "April", "Mai", "Juni", "Juli", "August", "September", "Oktober", "November", "Dezember"},
  {"enero", "febrero", "marzo", "abril", "mayo", "junio", "julio", "agosto", "septiembre", "octubre", "noviembre", "diciembre"}};
const char* const LEVEL_NAME[4][4] = {
  {"", "Жёлтый уровень", "Оранжевый уровень", "Красный уровень"}, {"", "Yellow level", "Orange level", "Red level"},
  {"", "Stufe Gelb", "Stufe Orange", "Stufe Rot"}, {"", "Nivel amarillo", "Nivel naranja", "Nivel rojo"}};
String dateText(const tm& t) {  // "3 декабря", "3 December", "3. Dezember", "3 de diciembre"
  return String(t.tm_mday) + L(" ", " ", ". ", " de ") + MONTHS[cfg.lang][t.tm_mon];
}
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
bool nightAwake() {
  // Forget an expired wake-up: left alone, the 32-bit millis() comparison turns true again after 25 days.
  if (nightWakeUntil && (int32_t)(nightWakeUntil - millis()) <= 0) nightWakeUntil = 0;
  return nightWakeUntil != 0;
}
bool nightFace = false;  // /screen.bmp?night=1 test hook
bool nightMode() { return nightFace || (cfg.nightClock && isNight() && !nightAwake()); }
// Animation clock. The scenes use float maths, which gets coarse for big numbers (after a couple of
// weeks of uptime everything would jerk), so it restarts now and then: on a screen change after
// 10 minutes (invisible), or after 2 hours at the latest.
uint32_t animBase = 0;
void animRebase() { if (millis() - animBase > 600000) animBase = millis(); }
uint32_t animMs() {
  if (animPhase >= 0) return animPhase;
  if (millis() - animBase > 7200000) animBase = millis();
  return millis() - animBase;
}

String temp(int t) { return String(t) + "°"; }

String isoDay(time_t ts) {
  tm t;
  localtime_r(&ts, &t);
  char b[11];
  strftime(b, sizeof b, "%Y-%m-%d", &t);
  return b;
}

// "Rain from ~15:00", "Rain until ~15:00", "Rain all day" or "".
String rainLine(const Data& d) {
  if (!d.rainMode) return "";
  String s = d.rainKind == "snow" ? L("Снег", "Snow", "Schnee", "Nieve")
           : d.rainKind == "storm" ? L("Гроза", "Storm", "Gewitter", "Tormenta") : L("Дождь", "Rain", "Regen", "Lluvia");
  if (d.rainMode == 3) return s + L(" весь день", " all day", " ganztags", " todo el día");
  return s + (d.rainMode == 1 ? L(" с ~", " from ~", " ab ~", " desde ~") : L(" до ~", " until ~", " bis ~", " hasta ~")) + d.rainHour + ":00";
}

// "Today: Constitution Day" / "Tomorrow: ..." or "".
String holidayLine(const Data& d) {
  if (d.hol.empty() || time(nullptr) < 1700000000) return "";
  time_t now = time(nullptr);
  String today = isoDay(now), tomorrow = isoDay(now + 86400);
  for (auto& h : d.hol) if (h.d == today) return L("Сегодня: ", "Today: ", "Heute: ", "Hoy: ") + String(HOLIDAYS[h.n][cfg.lang]);
  for (auto& h : d.hol) if (h.d == tomorrow) return L("Завтра: ", "Tomorrow: ", "Morgen: ", "Mañana: ") + String(HOLIDAYS[h.n][cfg.lang]);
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
  if (ok) text(String(DOW_SHORT[cfg.lang][t.tm_wday]) + ", " + dateText(t), 120, 180, textdatum_t::baseline_center);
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
  spaced(ok ? DOW_UP[cfg.lang][t.tm_wday] : "", 120, 26, 2);

  use(fClock, C_FG);
  char hm[6];
  if (ok) snprintf(hm, sizeof hm, "%02d:%02d", t.tm_hour, t.tm_min); else strcpy(hm, "--:--");
  text(hm, 120, 106, textdatum_t::baseline_center);

  use(fBody, C_FG);
  if (ok) text(dateText(t), 120, 134, textdatum_t::baseline_center);

  // One info line: holiday, else rain.
  String hol = holidayLine(d);
  String info = hol.length() ? hol : rainLine(d);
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
  text(L("влажность", "humidity", "Feuchte", "humedad"), 220, 177, textdatum_t::baseline_right);
  if (d.hasWeather && d.tAt) {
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
  String head = L("ПРОГНОЗ · ", "FORECAST · ", "WETTER · ", "TIEMPO · ") + upper(d.city.length() ? d.city : cfg.city);
  text(head, 20, 28);
  int lvl = topLevel(d);
  if (lvl) {
    use(iSmall, LEVEL_COLOR[lvl]);
    text(ICON_ALERT, 222, 28, textdatum_t::baseline_right);
  }
  if (!d.hasWeather) {
    use(fBody, C_FG);
    text(L("Нет данных о погоде", "No weather data", "Keine Wetterdaten", "Sin datos del tiempo"), 20, 110);
    use(fBody, C_MUTED);
    auto l = wrap(d.error.length() ? d.error : String(L("Жду ответа AEMET", "Waiting for AEMET", "Warte auf AEMET", "Esperando a AEMET")), 200, 3);
    int y = 134;
    for (auto& x : l) { text(x, 20, y); y += 18; }
    return;
  }
  weatherAnim(iconForce.length() ? iconForce : d.todayIcon, 60, 80, animMs());

  use(fBody, C_MUTED);
  text(L("Сегодня", "Today", "Heute", "Hoy"), 118, 60);
  use(fMid, C_FG);
  String mx = temp(d.max);
  text(mx, 116, 100);
  int x = 116 + width(mx) + 2;
  use(fBody, C_MUTED);
  text("/" + temp(d.min), x, 100);

  use(fBody, C_FG);
  auto desc = wrap(skyName(d.todaySky), 200, 1);
  if (!desc.empty()) text(desc[0], 20, 144);
  String rain = rainLine(d);
  if (rain.length()) {
    use(iSmall, C_RAIN);
    text(ICON_UMBRELLA, 20, 164);
    use(fBody, C_FG);
    text(rain, 40, 164);
  } else if (d.pop >= 0) {
    use(iSmall, C_MUTED);
    text(ICON_DROPLET, 20, 164);
    use(fBody, C_MUTED);
    text(L("Осадки ", "Rain chance ", "Regenrisiko ", "Prob. lluvia ") + String(d.pop) + "%", 40, 164);
  }

  int n = min<int>(4, d.days.size());
  for (int i = 0; i < n; i++) {
    int cx = 20 + 200 * (2 * i + 1) / 8;
    use(fBody, C_MUTED);
    text(DOW_CAP[cfg.lang][d.days[i].dow], cx, 190, textdatum_t::baseline_center);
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
  if (m < 2) return L("только что", "just now", "gerade eben", "ahora mismo");
  long v = m < 60 ? m : m < 24 * 60 ? m / 60 : m / 1440;
  const char* unit = m < 60 ? L(" мин", " min", " Min.", " min") : m < 24 * 60 ? L(" ч", " h", " Std.", " h") : L(" дн", " d", " T.", " d");
  return L("", "", "vor ", "hace ") + String(v) + unit + L(" назад", " ago", "", "");
}

void drawNews(const Data& d) {
  use(fBody, C_MUTED);
  text(L("НОВОСТИ", "NEWS", "NACHRICHTEN", "NOTICIAS"), 20, 28);
  if (d.news.empty()) {
    use(fBody, C_FG);
    text(L("Новостей пока нет", "No news yet", "Noch keine Nachrichten", "Aún no hay noticias"), 20, 110);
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

// "until 18:00" for a running warning, "22:00 Sat – 06:00 Sun" for an upcoming one.
String alertWhen(const Alert& a) {
  auto hm = [](time_t ts, bool withDay) {
    if (ts % 60 == 59) ts++;  // AEMET ends periods at hh:59:59
    tm t;
    localtime_r(&ts, &t);
    char b[8];
    snprintf(b, sizeof b, "%02d:%02d", t.tm_hour, t.tm_min);
    return String(b) + (withDay ? String(" ") + DOW_SHORT[cfg.lang][t.tm_wday] : String(""));
  };
  time_t now = time(nullptr);
  bool otherDay = isoDay(a.to - 1) != isoDay(now);
  if (a.from <= now) return L("до ", "until ", "bis ", "hasta ") + hm(a.to, otherDay);
  return hm(a.from, isoDay(a.from) != isoDay(now)) + " – " + hm(a.to, otherDay);
}

// "1,0974", "60 783" (ru, de, es) or "1.0974", "60,783" (en).
String fmtNum(float v, int dec, bool group = true) {
  char b[32];
  snprintf(b, sizeof b, "%.*f", dec, v);
  String s = b;
  int end = s.indexOf('.');
  if (end < 0) end = s.length();
  String out;
  for (int i = 0; i < end; i++) {
    out += s[i];
    int left = end - i - 1;
    if (group && left > 0 && left % 3 == 0 && s[i] != '-') out += cfg.lang == 1 ? ',' : ' ';
  }
  if (end < (int)s.length()) out += (cfg.lang == 1 ? "." : ",") + s.substring(end + 1);
  return out;
}

bool ratesReady(const Data& d) {  // at least one row has a value
  for (int n = 0, b, q; n < N_PAIRS; n++)
    if (pairAt(cfg.pairs, n, b, q) && d.usd[b] > 0 && d.usd[q] > 0) return true;
  return false;
}

void drawRates(const Data& d) {
  use(fBody, C_MUTED);
  text(L("КУРСЫ", "RATES", "KURSE", "DIVISAS"), 20, 28);
  if (d.ratesAt) {
    tm t;
    localtime_r(&d.ratesAt, &t);
    char b[6];
    snprintf(b, sizeof b, "%02d:%02d", t.tm_hour, t.tm_min);
    text(b, 220, 28, textdatum_t::baseline_right);
  }
  rect(20, 38, 28, 3, C_ACCENT);
  int row = 0;
  for (int n = 0; n < N_PAIRS; n++) {
    int b, q;
    if (!pairAt(cfg.pairs, n, b, q)) continue;
    int y = 84 + row * 46;
    if (row++) rect(20, y - 29, 200, 1, C_TRACK);
    bool ok = d.usd[b] > 0 && d.usd[q] > 0;
    // The 24 h change is known against the dollar only.
    bool chg = ok && CUR[b].gecko && !strcmp(CUR[q].code, "USD") && !isnan(d.chg[b]);
    String name = String(CUR[b].code) + "/" + CUR[q].code;
    use(fBody, C_MUTED);
    text(name, 20, chg ? y - 10 : y - 2);
    int labelEnd = 20 + width(name) + 3;
    if (chg) {
      use(fBody, d.chg[b] >= 0 ? 0x4CD07D : 0xFF5A52);
      text((d.chg[b] >= 0 ? "+" : "") + fmtNum(d.chg[b], 1) + "%", 20, y + 7);
    }
    if (ok) {
      float v = d.usd[b] / d.usd[q];
      int dec = v >= 1000 ? 0 : v >= 10 ? 2 : v >= 0.01f ? 4 : 6;
      String s = fmtNum(v, dec);
      use(fMid, C_FG);
      if (220 - width(s) < labelEnd) s = fmtNum(v, dec, false);  // drop the thousands gap first
      if (220 - width(s) < labelEnd) {                           // e.g. BTC above 100 000
        s = fmtNum(v, dec);
        use(fH1, C_FG);
      }
      text(s, 220, y + 4, textdatum_t::baseline_right);
    } else {
      use(fBody, C_MUTED);
      text("—", 220, y - 2, textdatum_t::baseline_right);
    }
  }
  if (!row) {
    use(fBody, C_FG);
    text(L("Пары не выбраны", "No pairs selected", "Keine Paare gewählt", "Sin pares elegidos"), 20, 110);
  }
}

void drawAlert(const Data& d) {
  std::vector<const Alert*> list;
  time_t now = time(nullptr);
  for (auto& a : d.alerts) if (now < 1700000000 || a.to > now) list.push_back(&a);
  use(fBody, C_MUTED);
  text(L("ПРЕДУПРЕЖДЕНИЕ", "WARNING", "WARNUNG", "AVISO"), 20, 28);
  if (list.empty()) {
    use(fBody, C_FG);
    text(L("Предупреждений нет", "No warnings", "Keine Warnungen", "Sin avisos"), 20, 110);
    return;
  }
  const Alert& a = *list[alertIdx % list.size()];
  if (list.size() > 1) text(String(alertIdx % list.size() + 1) + "/" + String(list.size()), 220, 28, textdatum_t::baseline_right);
  uint32_t col = LEVEL_COLOR[a.lvl];
  rect(20, 38, 28, 3, col);
  // Headline only: icon, what, level, when.
  glyph(iBig, ICON_ALERT, 120, 96, col);
  use(fH1, C_FG);
  auto ph = wrap(phenomenon(a.code, a.ph), 220, 1);
  if (!ph.empty()) text(ph[0], 120, 162, textdatum_t::baseline_center);
  use(fBody, col);
  text(LEVEL_NAME[cfg.lang][a.lvl], 120, 188, textdatum_t::baseline_center);
  use(fBody, C_MUTED);
  text(alertWhen(a), 120, 212, textdatum_t::baseline_center);
}

void drawSetup() {
  use(fH1, C_FG);
  text(L("Настройка Wi-Fi", "Wi-Fi setup", "WLAN einrichten", "Configurar Wi-Fi"), 20, 50);
  use(fBody, C_MUTED);
  text(L("Подключитесь к сети", "Connect to the network", "Mit dem WLAN verbinden", "Conéctese a la red"), 20, 82);
  use(fBody, C_FG);
  text(AP_NAME, 20, 103);
  use(fBody, C_MUTED);
  text(L("Пароль", "Password", "Passwort", "Contraseña"), 20, 132);
  use(fBody, C_ACCENT);
  text(apPassword(), 20, 153);
  use(fBody, C_MUTED);
  text(L("и откройте в браузере", "and open in a browser", "und im Browser öffnen", "y abra en el navegador"), 20, 184);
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
  text(left ? L("Сброс сети через ", "Network reset in ", "Netz-Reset in ", "Reinicio de red en ") + String(left) + L(" с", " s", " s", " s")
            : String(L("Сбрасываю сеть…", "Resetting network…", "Netz wird zurückgesetzt…", "Reiniciando la red…")), 120, 204, textdatum_t::baseline_center);
  rect(30, 216, 180, 3, C_TRACK);
  rect(30, 216, 180 * min<uint32_t>(held, 10000) / 10000, 3, C_ACCENT);
}

// Where to find the clock: shown for a while after boot and on a long touch.
void drawInfo() {
  use(fBody, C_MUTED);
  text(L("ПОДКЛЮЧЕНИЕ", "CONNECTION", "VERBINDUNG", "CONEXIÓN"), 20, 28);
  rect(20, 38, 28, 3, C_ACCENT);
  bool up = WiFi.status() == WL_CONNECTED;
  if (!up) {
    use(fH1, C_FG);
    text(L("Нет Wi-Fi", "No Wi-Fi", "Kein WLAN", "Sin Wi-Fi"), 20, 80);
    use(fBody, C_MUTED);
    text(cfg.ssid.length() ? cfg.ssid : String(L("Сеть не задана", "No network set", "Kein Netz gespeichert", "Red no configurada")), 20, 108);
    const char* help = L("Часы переподключаются сами. Точка настройки включается, если сети нет при загрузке.",
                         "The clock keeps reconnecting. Its setup hotspot starts if there is no network at power-up.",
                         "Die Uhr verbindet sich selbst neu. Ohne Netz beim Einschalten startet ihr Setup-WLAN.",
                         "El reloj se reconecta solo. Si no hay red al encenderlo, crea su red de configuración.");
    int y = 144;
    for (auto& l : wrap(help, 200, 5)) { text(l, 20, y); y += 20; }
    return;
  }
  use(fBody, C_MUTED);
  text(L("Откройте в браузере", "Open in a browser", "Im Browser öffnen", "Abra en el navegador"), 20, 72);
  use(fH1, C_ACCENT);
  text(WiFi.localIP().toString(), 20, 100);
  use(fBody, C_FG);
  text(L("или ", "or ", "oder ", "o ") + cfg.hostname + ".local", 20, 124);
  use(fBody, C_MUTED);
  text("Wi-Fi", 20, 162);
  use(fBody, C_FG);
  text(WiFi.SSID(), 20, 183);
  use(fBody, C_MUTED);
  text(String(WiFi.RSSI()) + " dBm · v" FW_VERSION, 20, 212);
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
  // Do not pass off old readings as current ones when AEMET has been unreachable for hours.
  time_t now = time(nullptr);
  if (view.tAt && now - view.tAt > 3 * 3600) { view.tAt = 0; view.hum = -1; }
  if (view.rainAt && now - view.rainAt > 3 * 3600) { view.rainMode = 0; view.icon = view.todayIcon; }
  if (view.hasWeather && now - view.fetchedAt > 8 * 3600) view.hasWeather = false;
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
extern WebServer web;
// Long answers go out in small pieces and only while the socket has room. A blocking send to a client
// with a bad connection would freeze the screen and, after 30 s, trip the watchdog.
uint32_t outDeadline = 0;
bool outAlive = false;
void outBegin(uint32_t maxMs) { outDeadline = millis() + maxMs; outAlive = true; }
bool outSend(WebServer& srv, const char* p, size_t n) {
  int fd = srv.client().fd();
  while (outAlive && n) {
    esp_task_wdt_reset();
    fd_set w;
    FD_ZERO(&w);
    if (fd >= 0) FD_SET(fd, &w);
    timeval tv = {0, 100000};
    int res = fd < 0 ? -1 : select(fd + 1, nullptr, &w, nullptr, &tv);
    if (res < 0 || (int32_t)(millis() - outDeadline) > 0) {
      if (fd >= 0) shutdown(fd, SHUT_RDWR);
      outAlive = false;
      break;
    }
    if (!res) continue;
    size_t k = min(n, (size_t)1400);
    srv.sendContent(p, k);
    p += k;
    n -= k;
  }
  return outAlive;
}

void sendScreenshot(WebServer& srv, bool setup, bool demo) {
  refreshView();
  if (demo) {
    time_t now = time(nullptr);
    view.rainMode = 1; view.rainKind = "rain"; view.rainHour = "14";
    if (web.arg("hol") != "0") view.hol.insert(view.hol.begin(), Holiday{isoDay(now + 86400), 11});
    if (view.alerts.empty()) {
      Alert a;
      a.lvl = 2; a.code = "CO";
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
  outBegin(12000);
  outSend(srv, (const char*)hdr, 54);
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
      if (!outSend(srv, (const char*)row.data(), rowBytes)) return;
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
  refreshView();
  bool hasNews = !view.news.empty();
  int nAlerts = activeAlerts(view);
  bool ratesOk = ratesReady(view);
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
  if (previewPct >= 0 && (int32_t)(previewUntil - millis()) <= 0) previewPct = -1;  // over, forget it
  if (previewPct >= 0) pct = previewPct;
  return constrain(pct, 0, 100) * 255 / 100;
}
void applyBrightness() { setBri(targetBri()); }

// Screen change: draw the new screen straight over the old one, backlight stays on.
void transition() {
  animRebase();
  render();
  applyBrightness();
}

// ---------- Touch pad ----------
float touchBase = 0;  // untouched level, follows slow drift both ways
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
  touchBase = sum / 16.f;
}

void touchPoll() {
  if (touchBase < 1) return;
  uint16_t v = touchRead(PIN_TOUCH);
  bool pressed = v < touchBase * 0.85f;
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
      if (nightMode()) nightWakeUntil = (millis() + 60000) | 1;  // wake for a minute
      nextScreen();
    }
  }
  if (!pressed && !touchDown) touchBase += (v - touchBase) / 256;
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

const char PAGE_HEAD[] PROGMEM = R"(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>SmallTV Graphite</title><style>
body{font-family:system-ui,sans-serif;background:#000;color:#f2f2f2;max-width:520px;margin:0 auto;padding:16px}
h1{font-weight:300;font-size:26px}h2{font-weight:500;font-size:15px;color:#ff8a3d;margin-top:26px}
label{display:block;font-size:13px;color:#9a9a9a;margin:12px 0 4px}
input{width:100%;box-sizing:border-box;background:#141414;color:#f2f2f2;border:1px solid #333;border-radius:8px;padding:9px}
.row{display:flex;gap:10px}.row>div{flex:1}button{margin-top:18px;background:#ff8a3d;color:#000;border:0;border-radius:8px;padding:10px 18px;font-size:15px}
.lang a{margin-right:14px;color:#9a9a9a;text-decoration:none}.lang a.on{color:#ff8a3d}
.pair{display:flex;align-items:center;gap:8px;margin-top:6px}
.muted{color:#8a8a8a;font-size:13px}a{color:#ff8a3d}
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

const char* const LANG_NAME[] = {"Русский", "English", "Deutsch", "Español"};

// The page is built in pieces: as one string it would need a 25 KB block, which a TLS fetch running at
// the same time may not leave free.
void handleRoot() {
  if (!authed()) return;
  std::vector<String> parts;
  parts.reserve(24);
  String h;
  h.reserve(4096);
  auto flush = [&] { if (h.length()) parts.push_back(h); h = ""; };
  auto check = [&](const char* name, bool on, const char* label) {
    h += String("<label class=chk><input type=checkbox name=") + name + " value=1" + (on ? " checked" : "") + "> " + label + "</label>";
  };
  auto note = [&](const char* s) { h += String("<p class=muted>") + s + "</p>"; };
  auto head = [&](const char* s) { flush(); h += String("<h2>") + s + "</h2>"; };

  h += "<div class=lang>";
  for (int i = 0; i < 4; i++) h += String("<a href=/lang?v=") + i + (i == cfg.lang ? " class=on>" : ">") + LANG_NAME[i] + "</a>";
  h += String("</div><h1>SmallTV Graphite</h1><p class=muted>") + L("Прошивка ", "Firmware ", "Firmware ", "Firmware ") + FW_VERSION " · IP " +
       WiFi.localIP().toString() + " · Wi-Fi " + esc(WiFi.SSID()) + " " + String(WiFi.RSSI()) + " dBm<br>";
  size_t nNews;
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    nNews = data.news.size();
    h += data.fetchedAt ? L("Погода обновлена: ", "Weather updated: ", "Wetter aktualisiert: ", "Tiempo actualizado: ") + ago(data.fetchedAt) + (data.backup ? " (Open-Meteo)" : "")
                        : String(L("Погоды ещё нет", "No weather yet", "Noch kein Wetter", "Aún sin datos del tiempo"));
    if (data.error.length()) h += L(" · ошибка: ", " · error: ", " · Fehler: ", " · error: ") + esc(data.error);
  }
  if (otaPending && !otaValidated)
    h += String("<br>") + L("Новая прошивка ещё не подтверждена: при сбое вернётся предыдущая.",
                            "The new firmware is not confirmed yet: if it fails, the previous one comes back.",
                            "Die neue Firmware ist noch nicht bestätigt: Bei einem Fehler kehrt die vorherige zurück.",
                            "El nuevo firmware aún no está confirmado: si falla, vuelve el anterior.");
  h += "</p><form method=post action=/save onsubmit=so()><input type=hidden name=form value=1>";

  head(L("Погода AEMET", "AEMET weather", "Wetter (AEMET)", "El tiempo (AEMET)"));
  h += String("<label>") + L("Ключ API AEMET (", "AEMET API key (", "AEMET-API-Schlüssel (", "Clave API de AEMET (") +
       (cfg.aemetKey.length() ? L("задан, пусто — не менять", "set, leave empty to keep", "gesetzt, leer lassen = behalten", "guardada, vacío = no cambiar")
                              : L("не задан", "not set", "nicht gesetzt", "sin configurar")) +
       L("; выдают бесплатно на opendata.aemet.es)", "; free at opendata.aemet.es)", "; kostenlos auf opendata.aemet.es)", "; gratis en opendata.aemet.es)") +
       "</label><input type=password name=akey value=\"\">";
  field(h, L("Город (как подписывать)", "Town (label on the screen)", "Ort (Anzeigename)", "Localidad (nombre en pantalla)"), "city", cfg.city);
  h += "<div class=row><div>";
  field(h, L("Код муниципалитета", "Municipality code", "Gemeindecode", "Código de municipio"), "amun", cfg.aemetMun);
  h += "</div><div>";
  field(h, L("Метеостанция", "Weather station", "Wetterstation", "Estación"), "asta", cfg.aemetStation);
  h += "</div></div><div class=row><div>";
  field(h, L("Область предупреждений", "Warning area", "Warngebiet", "Área de avisos"), "aarea", cfg.alertArea);
  h += "</div><div>";
  field(h, L("Зона предупреждений", "Warning zone", "Warnzone", "Zona de avisos"), "azone", cfg.alertZone);
  h += "</div></div>";
  note(L("Хихон: муниципалитет 33024, станция 1208H (Musel), область 63 (Астурия), зона 633302 (восточное побережье).",
         "Gijón: municipality 33024, station 1208H (Musel), area 63 (Asturias), zone 633302 (eastern coast).",
         "Gijón: Gemeinde 33024, Station 1208H (Musel), Gebiet 63 (Asturien), Zone 633302 (Ostküste).",
         "Gijón: municipio 33024, estación 1208H (Musel), área 63 (Asturias), zona 633302 (litoral oriental)."));

  head(L("Новости", "News", "Nachrichten", "Noticias"));
  note(L("Заголовки из выбранных лент чередуются, сначала свежие.", "Headlines from the chosen feeds alternate, newest first.",
         "Schlagzeilen der gewählten Feeds wechseln sich ab, neueste zuerst.", "Los titulares de las fuentes elegidas se alternan, primero los más recientes."));
  h += "<div class=feeds>";
  for (int pass = 0; pass < 2; pass++)  // the interface language first
    for (int g = 0; g < N_GROUPS; g++) {
      if ((FEED_GROUP_LANG[g] == cfg.lang) != (pass == 0)) continue;
      h += String("<div class=grp>") + FEED_GROUPS[g] + "</div>";
      for (int i = 0; i < N_FEEDS; i++)
        if (FEEDS[i].group == g) check(("nf" + String(i)).c_str(), cfg.newsMask & (1UL << i), FEEDS[i].src);
    }
  h += "</div><div class=row><div style=\"flex:1\">";
  field(h, L("Своя лента: название", "Own feed: name", "Eigener Feed: Name", "Fuente propia: nombre"), "nname", cfg.ownFeedName);
  h += "</div><div style=\"flex:2\">";
  field(h, L("Адрес RSS (UTF-8)", "RSS address (UTF-8)", "RSS-Adresse (UTF-8)", "Dirección RSS (UTF-8)"), "nurl", cfg.ownFeedUrl);
  h += String("</div></div><label>") + L("Обновлять новости", "Refresh news", "Nachrichten aktualisieren", "Actualizar noticias") + "</label><select name=nint>";
  for (int m : {10, 15, 30, 60, 120, 180})
    h += String("<option value=") + m + (cfg.newsEvery == m ? " selected" : "") + ">" + L("каждые ", "every ", "alle ", "cada ") +
         (m < 60 ? String(m) + L(" мин", " min", " Min.", " min") : String(m / 60) + L(" ч", " h", " Std.", " h")) + "</option>";
  h += String("</select><p class=muted>") + L("Загружено заголовков: ", "Headlines loaded: ", "Geladene Schlagzeilen: ", "Titulares cargados: ") + String(nNews) + "</p>";

  head(L("Экраны", "Screens", "Anzeigen", "Pantallas"));
  note(L("Порядок показа (стрелками), включение и секунды на экране. Предупреждения, новости и курсы пропускаются, если показывать нечего.",
         "Order (arrows), on/off and seconds on screen. Warnings, news and rates are skipped when there is nothing to show.",
         "Reihenfolge (Pfeile), an/aus und Sekunden. Warnungen, Nachrichten und Kurse werden übersprungen, wenn es nichts zu zeigen gibt.",
         "Orden (flechas), activar y segundos. Los avisos, las noticias y las divisas se omiten si no hay nada que mostrar."));
  h += "<div id=ord>";
  for (char c : cfg.order) {
    char u = toupper(c);
    const char* name = u == 'C' ? L("Часы", "Clock", "Uhr", "Reloj")
                     : u == 'W' ? L("Прогноз погоды", "Weather forecast", "Wettervorhersage", "Previsión del tiempo")
                     : u == 'A' ? L("Предупреждения AEMET", "AEMET warnings", "AEMET-Warnungen", "Avisos de AEMET")
                     : u == 'N' ? L("Новости, на заголовок", "News, per headline", "Nachrichten, je Schlagzeile", "Noticias, por titular")
                                : L("Курсы валют", "Exchange rates", "Wechselkurse", "Divisas");
    const char* fld = u == 'C' ? "tclk" : u == 'W' ? "twx" : u == 'A' ? "tal" : u == 'N' ? "tnews" : "trts";
    int sec = u == 'C' ? cfg.secClock : u == 'W' ? cfg.secWeather : u == 'A' ? cfg.secAlert : u == 'N' ? cfg.secNews : cfg.secRates;
    h += String("<div class=sr data-k=") + u + "><label class=chk><input type=checkbox class=en" + (isupper((unsigned char)c) ? " checked" : "") +
         (u == 'C' ? " disabled" : "") + "> " + name + "</label><input type=number name=" + fld + " value=" + sec +
         " min=3 max=3600><button type=button onclick=mv(this,-1)>↑</button><button type=button onclick=mv(this,1)>↓</button></div>";
  }
  h += "</div><input type=hidden name=ord id=ordv value=\"" + cfg.order + "\"><div class=row><div>";
  numField(h, L("Новостей за круг", "Headlines per round", "Schlagzeilen pro Runde", "Titulares por vuelta"), "nnews", cfg.newsPerCycle);
  h += "</div><div></div></div>";

  head(L("Курсы валют", "Exchange rates", "Wechselkurse", "Divisas"));
  note(L("До четырёх пар. Криптовалюты обновляются раз в 5 минут, остальные курсы — раз в день.",
         "Up to four pairs. Crypto is refreshed every 5 minutes, other rates change once a day.",
         "Bis zu vier Paare. Krypto wird alle 5 Minuten aktualisiert, andere Kurse ändern sich einmal täglich.",
         "Hasta cuatro pares. Las criptomonedas se actualizan cada 5 minutos; el resto, una vez al día."));
  for (int n = 0; n < N_PAIRS; n++) {
    int b, q;
    if (!pairAt(cfg.pairs, n, b, q)) b = q = -1;
    h += "<div class=pair>";
    for (int side = 0; side < 2; side++) {
      int cur = side ? q : b;
      h += String(side ? "<span>/</span>" : "") + "<select name=p" + (side ? "q" : "b") + n + "><option value=\"\">—</option>";
      for (int i = 0; i < N_CUR; i++) h += String("<option") + (i == cur ? " selected>" : ">") + CUR[i].code + "</option>";
      h += "</select>";
    }
    h += "</div>";
    flush();
  }

  head(L("Время", "Time", "Zeit", "Hora"));
  {
    tm t;
    char now[32] = "—";
    if (timeValid(t)) strftime(now, sizeof now, "%H:%M, %d.%m.%Y", &t);
    h += String("<p class=muted>") + L("Сейчас на часах: ", "The clock shows: ", "Die Uhr zeigt: ", "El reloj marca: ") + now + "</p>";
  }
  const char* const TZS[][2] = {
    {L("Испания, Франция, Германия, Италия (CET)", "Spain, France, Germany, Italy (CET)", "Deutschland, Spanien, Frankreich, Italien (MEZ)", "España, Francia, Alemania, Italia (CET)"), "CET-1CEST,M3.5.0,M10.5.0/3"},
    {L("Канары, Португалия, Великобритания (WET)", "United Kingdom, Portugal, Canary Islands (WET)", "Großbritannien, Portugal, Kanaren (WEZ)", "Canarias, Portugal, Reino Unido (WET)"), "WET0WEST,M3.5.0/1,M10.5.0"},
    {L("Украина, Балтия, Финляндия, Греция (EET)", "Ukraine, Baltics, Finland, Greece (EET)", "Ukraine, Baltikum, Finnland, Griechenland (OEZ)", "Ucrania, países bálticos, Finlandia, Grecia (EET)"), "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {L("Калининград (UTC+2)", "Kaliningrad (UTC+2)", "Kaliningrad (UTC+2)", "Kaliningrado (UTC+2)"), "<+02>-2"},
    {L("Москва, Минск, Стамбул (UTC+3)", "Moscow, Minsk, Istanbul (UTC+3)", "Moskau, Minsk, Istanbul (UTC+3)", "Moscú, Minsk, Estambul (UTC+3)"), "<+03>-3"},
    {L("Самара, Баку, Тбилиси, Ереван (UTC+4)", "Samara, Baku, Tbilisi, Yerevan (UTC+4)", "Samara, Baku, Tiflis, Jerewan (UTC+4)", "Samara, Bakú, Tiflis, Ereván (UTC+4)"), "<+04>-4"},
    {L("Екатеринбург, Ташкент, Алматы (UTC+5)", "Yekaterinburg, Tashkent, Almaty (UTC+5)", "Jekaterinburg, Taschkent, Almaty (UTC+5)", "Ekaterimburgo, Taskent, Almaty (UTC+5)"), "<+05>-5"},
    {L("Омск (UTC+6)", "Omsk (UTC+6)", "Omsk (UTC+6)", "Omsk (UTC+6)"), "<+06>-6"},
    {L("Новосибирск, Красноярск (UTC+7)", "Novosibirsk, Krasnoyarsk (UTC+7)", "Nowosibirsk, Krasnojarsk (UTC+7)", "Novosibirsk, Krasnoyarsk (UTC+7)"), "<+07>-7"},
    {L("Иркутск (UTC+8)", "Irkutsk (UTC+8)", "Irkutsk (UTC+8)", "Irkutsk (UTC+8)"), "<+08>-8"},
    {L("Якутск (UTC+9)", "Yakutsk (UTC+9)", "Jakutsk (UTC+9)", "Yakutsk (UTC+9)"), "<+09>-9"},
    {L("Владивосток (UTC+10)", "Vladivostok (UTC+10)", "Wladiwostok (UTC+10)", "Vladivostok (UTC+10)"), "<+10>-10"},
    {L("Магадан (UTC+11)", "Magadan (UTC+11)", "Magadan (UTC+11)", "Magadán (UTC+11)"), "<+11>-11"},
    {L("Камчатка (UTC+12)", "Kamchatka (UTC+12)", "Kamtschatka (UTC+12)", "Kamchatka (UTC+12)"), "<+12>-12"},
    {"UTC", "UTC0"},
  };
  bool known = false;
  h += String("<label>") + L("Часовой пояс", "Time zone", "Zeitzone", "Zona horaria") + "</label><select name=tzs>";
  for (auto& z : TZS) {
    bool sel = cfg.tz == z[1];
    known |= sel;
    h += String("<option value=\"") + esc(z[1]) + "\"" + (sel ? " selected" : "") + ">" + z[0] + "</option>";
  }
  h += "</select>";
  field(h, L("Своя строка POSIX TZ (необязательно, важнее списка)", "Own POSIX TZ string (optional, overrides the list)",
             "Eigene POSIX-TZ-Zeichenkette (optional, hat Vorrang)", "Cadena POSIX TZ propia (opcional, tiene prioridad)"), "tzc", known ? String() : cfg.tz);
  note(L("Переход на летнее время в поясах CET, WET и EET учитывается сам.", "Daylight saving time in CET, WET and EET is automatic.",
         "Die Sommerzeit in MEZ, WEZ und OEZ wird automatisch berücksichtigt.", "El horario de verano en CET, WET y EET es automático."));

  head(L("Яркость", "Brightness", "Helligkeit", "Brillo"));
  auto slider = [&](const char* label, const char* name, int v) {
    h += String("<label>") + label + ": <b id=v_" + name + ">" + v + "</b>%</label><input type=range class=rng name=" + name +
         " min=1 max=100 value=" + v + " oninput=bri(this)>";
  };
  slider(L("Днём", "Day", "Tag", "Día"), "bday", cfg.briDay);
  slider(L("Ночью", "Night", "Nacht", "Noche"), "bnight", cfg.briNight);
  note(L("Часы сразу показывают выбранную яркость на несколько секунд.", "The clock previews the chosen brightness for a few seconds.",
         "Die Uhr zeigt die gewählte Helligkeit einige Sekunden lang an.", "El reloj muestra el brillo elegido durante unos segundos."));
  check("nclk", cfg.nightClock, L("Ночной режим: ночью только тусклые часы, без погоды и новостей", "Night mode: only a dim clock at night, no weather or news",
                                  "Nachtmodus: nachts nur eine gedimmte Uhr, kein Wetter, keine Nachrichten", "Modo noche: solo un reloj tenue, sin tiempo ni noticias"));
  note(L("Касание сенсора ночью показывает остальные экраны на минуту.", "A tap on the touch pad at night shows the other screens for a minute.",
         "Antippen des Sensors zeigt nachts eine Minute lang die anderen Anzeigen.", "Un toque en el sensor por la noche muestra las demás pantallas durante un minuto."));
  h += "<div class=row><div>";
  numField(h, L("Ночь с, ч", "Night from, h", "Nacht ab, Uhr", "Noche desde, h"), "nfrom", cfg.nightFrom);
  h += "</div><div>";
  numField(h, L("до, ч", "to, h", "bis, Uhr", "hasta, h"), "nto", cfg.nightTo);
  h += "</div></div>";

  head(L("Фон", "Background", "Hintergrund", "Fondo"));
  check("bga", cfg.bgAnim, L("Анимированный фон по погоде: солнце, звёзды, облака, дождь, снег, туман", "Animated weather background: sun, stars, clouds, rain, snow, fog",
                             "Animierter Wetterhintergrund: Sonne, Sterne, Wolken, Regen, Schnee, Nebel", "Fondo animado según el tiempo: sol, estrellas, nubes, lluvia, nieve, niebla"));
  h += String("<label>") + L("Цвет фона", "Background colour", "Hintergrundfarbe", "Color de fondo") + "</label><input type=color name=bgc id=bgc value=\"" +
       esc(cfg.bgColor) + "\" style=\"height:42px;padding:2px\"><div class=sw>";
  const char* const SW[][2] = {
    {"#000000", L("Чёрный", "Black", "Schwarz", "Negro")}, {"#121417", L("Графит", "Graphite", "Graphit", "Grafito")},
    {"#0A1322", L("Синий", "Blue", "Blau", "Azul")}, {"#17110B", L("Тёплый", "Warm", "Warm", "Cálido")},
    {"#0B1510", L("Зелёный", "Green", "Grün", "Verde")}, {"#1A0E16", L("Сливовый", "Plum", "Pflaume", "Ciruela")}};
  for (auto& c : SW)
    h += String("<button type=button style=\"background:") + c[0] + "\" onclick=\"document.getElementById('bgc').value='" + c[0] + "'\">" + c[1] + "</button>";
  h += "</div>";
  note(L("Цвет работает и без анимации. В ночном режиме фон всегда чёрный.", "The colour works without the animation too. In night mode the background is always black.",
         "Die Farbe gilt auch ohne Animation. Im Nachtmodus ist der Hintergrund immer schwarz.", "El color funciona también sin animación. En modo noche el fondo es siempre negro."));

  head("Wi-Fi");
  h += String("<label>") + L("Сеть", "Network", "Netzwerk", "Red") + "</label><input name=ssid id=ssid list=nets value=\"" + esc(cfg.ssid) +
       "\"><datalist id=nets></datalist><button type=button class=sec onclick=scan()>" + L("Найти сети", "Find networks", "Netzwerke suchen", "Buscar redes") +
       "</button><div id=netlist></div><label>" + L("Пароль (пусто — не менять)", "Password (empty = keep)", "Passwort (leer = behalten)", "Contraseña (vacío = no cambiar)") +
       "</label><input type=password name=pass value=\"\">";

  head(L("Сеть", "Network", "Netzwerk", "Red"));
  h += "<p class=muted>IP " + WiFi.localIP().toString() + " · " + L("маска ", "mask ", "Maske ", "máscara ") + WiFi.subnetMask().toString() + " · " +
       L("шлюз ", "gateway ", "Gateway ", "puerta de enlace ") + WiFi.gatewayIP().toString() + " · DNS " + WiFi.dnsIP(0).toString() + "</p>";
  field(h, L("Имя в сети (откроется как имя.local)", "Host name (opens as name.local)", "Hostname (erreichbar als name.local)", "Nombre en la red (se abre como nombre.local)"), "host", cfg.hostname);
  h += String("<div class=radios><label><input type=radio name=ipm value=dhcp onchange=toggleIp()") + (cfg.staticIp ? "" : " checked") + "> " +
       L("Автоматически (DHCP)", "Automatic (DHCP)", "Automatisch (DHCP)", "Automática (DHCP)") +
       "</label><label><input type=radio name=ipm value=static onchange=toggleIp()" + (cfg.staticIp ? " checked" : "") + "> " +
       L("Статический IP", "Static IP", "Statische IP", "IP fija") + "</label></div><div id=st>";
  field(h, L("IP-адрес", "IP address", "IP-Adresse", "Dirección IP"), "ip", cfg.ip.length() ? cfg.ip : WiFi.localIP().toString());
  field(h, L("Маска", "Mask", "Subnetzmaske", "Máscara"), "mask", cfg.mask.length() ? cfg.mask : WiFi.subnetMask().toString());
  field(h, L("Шлюз", "Gateway", "Gateway", "Puerta de enlace"), "gw", cfg.gw.length() ? cfg.gw : WiFi.gatewayIP().toString());
  field(h, L("DNS 1 (пусто — шлюз)", "DNS 1 (empty = gateway)", "DNS 1 (leer = Gateway)", "DNS 1 (vacío = puerta de enlace)"), "dns1", cfg.dns1);
  field(h, L("DNS 2 (пусто — 1.1.1.1)", "DNS 2 (empty = 1.1.1.1)", "DNS 2 (leer = 1.1.1.1)", "DNS 2 (vacío = 1.1.1.1)"), "dns2", cfg.dns2);
  note(L("Если со статическим адресом часы пропадут из сети, подержите палец на сенсоре сверху 10 секунд: вернётся DHCP и включится сеть настройки.",
         "If the clock disappears with a static address, hold the touch pad on top for 10 seconds: DHCP returns and the setup hotspot starts.",
         "Ist die Uhr mit statischer Adresse nicht erreichbar, den Sensor oben 10 Sekunden halten: DHCP kehrt zurück und das Setup-WLAN startet.",
         "Si el reloj desaparece con una IP fija, mantenga pulsado el sensor superior 10 segundos: vuelve DHCP y se activa la red de configuración."));
  h += "</div>";

  head(L("Доступ", "Access", "Zugriff", "Acceso"));
  h += String("<label>") + L("Пароль на эту страницу, логин admin (пусто — не менять, «-» — убрать)", "Password for this page, user admin (empty = keep, “-” = remove)",
                             "Passwort für diese Seite, Benutzer admin (leer = behalten, „-“ = entfernen)", "Contraseña de esta página, usuario admin (vacío = no cambiar, «-» = quitar)") +
       "</label><input type=password name=adm value=\"\"><button>" + L("Сохранить", "Save", "Speichern", "Guardar") + "</button></form>";

  head(L("Прошивка", "Firmware", "Firmware", "Firmware"));
  h += String("<form method=post action=/update enctype=multipart/form-data><input type=file name=fw accept=.bin required><button>") +
       L("Обновить", "Update", "Aktualisieren", "Actualizar") + "</button></form><p class=muted><a href=/reboot>" + L("Перезагрузить", "Restart", "Neu starten", "Reiniciar") + "</a></p>";
  h += String("<script>const T=['") + L("Ищу сети…", "Searching…", "Suche…", "Buscando…") + "','" + L("открытая", "open", "offen", "abierta") + "','" +
       L("Сети не найдены", "No networks found", "Keine Netzwerke gefunden", "No se encontraron redes") + "','" +
       L("Не удалось найти сети", "Search failed", "Suche fehlgeschlagen", "Error en la búsqueda") + "'];";
  h += "function mv(b,d){const r=b.parentNode,p=r.parentNode;"
       "if(d<0&&r.previousElementSibling)p.insertBefore(r,r.previousElementSibling);"
       "else if(d>0&&r.nextElementSibling)p.insertBefore(r.nextElementSibling,r)}"
       "function so(){let s='';document.querySelectorAll('#ord .sr').forEach(r=>{const k=r.dataset.k;"
       "s+=r.querySelector('.en').checked?k:k.toLowerCase()});document.getElementById('ordv').value=s}"
       "let bt;function bri(e){document.getElementById('v_'+e.name).textContent=e.value;"
       "clearTimeout(bt);bt=setTimeout(()=>fetch('/bri?v='+e.value),120)}"
       "function toggleIp(){document.getElementById('st').style.display="
       "document.querySelector('input[name=ipm]:checked').value=='static'?'block':'none'}toggleIp();"
       "function scan(){const l=document.getElementById('netlist');l.textContent=T[0];"
       "fetch('/scan').then(r=>r.json()).then(a=>{const d=document.getElementById('nets');d.innerHTML='';l.innerHTML='';"
       "a.forEach(n=>{const o=document.createElement('option');o.value=n.s;d.appendChild(o);"
       "const b=document.createElement('button');b.type='button';b.className='net';"
       "b.textContent=n.s+'  '+n.r+' dBm'+(n.l?'':'  ('+T[1]+')');b.onclick=()=>{document.getElementById('ssid').value=n.s};"
       "l.appendChild(b)});if(!a.length)l.textContent=T[2]}).catch(()=>l.textContent=T[3])}"
       "</script></body></html>";
  flush();
  size_t total = strlen(PAGE_HEAD);
  for (auto& x : parts) total += x.length();
  web.setContentLength(total);
  web.send(200, "text/html; charset=utf-8", "");
  outBegin(8000);
  outSend(web, PAGE_HEAD, strlen(PAGE_HEAD));
  for (auto& x : parts) outSend(web, x.c_str(), x.length());
}

// A short message page with an already translated title and body.
void sendPage(int code, const String& title, const String& body) {
  web.send(code, "text/html; charset=utf-8", String(FPSTR(PAGE_HEAD)) + "<h1>" + title + "</h1>" + body + "</body></html>");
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
    if (!a.fromString(web.arg("ip"))) bad = L("IP-адрес", "IP address", "IP-Adresse", "dirección IP");
    else if (!m.fromString(web.arg("mask"))) bad = L("маска", "mask", "Subnetzmaske", "máscara");
    else if (!g.fromString(web.arg("gw"))) bad = L("шлюз", "gateway", "Gateway", "puerta de enlace");
    else if (web.arg("dns1").length() && !d.fromString(web.arg("dns1"))) bad = "DNS 1";
    else if (web.arg("dns2").length() && !d.fromString(web.arg("dns2"))) bad = "DNS 2";
    if (bad.length()) {
      sendPage(400, L("Ошибка", "Error", "Fehler", "Error"),
               "<p>" + String(L("Неверно указано поле: ", "Invalid field: ", "Ungültiges Feld: ", "Campo no válido: ")) + bad +
                   L(". Ничего не сохранено.", ". Nothing was saved.", ". Nichts wurde gespeichert.", ". No se ha guardado nada.") +
                   "</p><p><a href=/>" + L("Назад", "Back", "Zurück", "Volver") + "</a></p>");
      return;
    }
  }
  String oldNet = netSig();
  // Refetch only what the change affects (AEMET limits requests).
  auto wxSig = [] { return cfg.aemetKey + "|" + cfg.aemetMun + "|" + cfg.aemetStation + "|" + cfg.alertArea + "|" + cfg.alertZone + "|" + cfg.city; };
  auto newsSig = [] { return String(cfg.newsMask) + "|" + cfg.ownFeedName + "|" + cfg.ownFeedUrl; };
  String oldWx = wxSig(), oldNews = newsSig();
  String oldRates = cfg.showRates ? cfg.pairs : String();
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
    if (web.hasArg("pb0")) {
      String p;
      for (int n = 0; n < N_PAIRS; n++) {
        String b = web.arg("pb" + String(n)), q = web.arg("pq" + String(n));
        if (n) p += ",";
        if (curIndex(b) >= 0 && curIndex(q) >= 0 && b != q) p += b + "/" + q;
      }
      cfg.pairs = p;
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
  if (cfg.showRates && cfg.pairs != oldRates) fetchRatesNow = true;
  if (netSig() != oldNet || forceAp) {
    String where = cfg.staticIp ? "http://" + cfg.ip + "/" : "http://" + cfg.hostname + ".local/";
    sendPage(200, L("Сохранено", "Saved", "Gespeichert", "Guardado"),
             "<p>" + String(L("Часы перезагружаются и подключаются к сети ", "The clock restarts and connects to ", "Die Uhr startet neu und verbindet sich mit ",
                              "El reloj se reinicia y se conecta a ")) + "<b>" + esc(cfg.ssid) + "</b>.</p><p>" +
                 L("Через минуту откройте ", "In a minute open ", "Öffnen Sie in einer Minute ", "Dentro de un minuto abra ") + "<a href=\"" + where + "\">" + where + "</a>" +
                 (cfg.staticIp ? "" : L(" или адрес с экрана часов", " or the address shown on the clock", " oder die auf der Uhr angezeigte Adresse", " o la dirección que muestra el reloj")) +
                 ".</p><p class=muted>" + L("Если подключиться не получится, часы снова создадут сеть ", "If it cannot connect, the clock opens its hotspot again: ",
                                            "Klappt die Verbindung nicht, öffnet die Uhr wieder ihr WLAN ", "Si no logra conectarse, el reloj volverá a crear la red ") + AP_NAME + ".</p>");
    delay(800);
    ESP.restart();
  }
  web.sendHeader("Location", "/");
  web.send(303);
}

// OTA result: true only when a whole image was received, checked and made bootable. An empty form or
// a broken upload must not count as success.
bool updateOk = false;
void handleUpdateDone() {
  if (!authed()) return;
  bool ok = updateOk;
  updateOk = false;
  if (ok) sendPage(200, L("Готово", "Done", "Fertig", "Listo"), "<p>" + String(L("Перезагружаюсь…", "Restarting…", "Neustart…", "Reiniciando…")) + "</p>");
  else sendPage(400, L("Ошибка обновления", "Update failed", "Aktualisierung fehlgeschlagen", "Error de actualización"),
                "<p>" + (Update.hasError() ? esc(Update.errorString()) : String(L("Файл не получен", "No file received", "Keine Datei empfangen", "No se recibió ningún archivo"))) +
                    "</p><p><a href=/>" + L("Назад", "Back", "Zurück", "Volver") + "</a></p>");
  if (ok) { delay(500); ESP.restart(); }
}

void handleUpdateUpload() {
  if (cfg.adminPass.length() && !web.authenticate("admin", cfg.adminPass.c_str())) return;
  HTTPUpload& up = web.upload();
  esp_task_wdt_reset();
  if (up.status == UPLOAD_FILE_START) {
    updateOk = false;
    if (Update.isRunning()) Update.abort();
    if (up.filename.length()) Update.begin(UPDATE_SIZE_UNKNOWN);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (Update.isRunning()) Update.write(up.buf, up.currentSize);
  } else if (up.status == UPLOAD_FILE_END) {
    updateOk = Update.isRunning() && up.totalSize > 0 && Update.end(true);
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
  web.on("/lang", HTTP_GET, [] {
    if (!authed()) return;
    if (web.hasArg("v")) {
      cfg.lang = constrain(web.arg("v").toInt(), 0, 3);
      saveSettings();
      screenGen++;  // redraw at once
    }
    web.sendHeader("Location", "/");
    web.send(303);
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
    doc["rssi"] = WiFi.RSSI();
    doc["safe"] = safeMode;
    doc["otaPending"] = otaPending;
    doc["otaValidated"] = otaValidated;
    doc["uptime"] = millis() / 1000;
    doc["reset"] = (int)esp_reset_reason();  // 1 power, 3 restart, 4 crash, 6 watchdog
    doc["frameMs"] = frameMs;
    doc["touch"] = touchRead(PIN_TOUCH);
    doc["touchBase"] = lroundf(touchBase);
    doc["ip"] = WiFi.localIP().toString();
    doc["host"] = cfg.hostname;
    doc["lang"] = cfg.lang;
    {
      std::lock_guard<std::mutex> lock(dataMutex);
      doc["error"] = data.error;
      doc["fetchedAt"] = (long)data.fetchedAt;
      doc["source"] = data.backup ? "open-meteo" : "aemet";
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

    fClock.load(f_clock); fMid.load(f_mid); fH1.load(f_h1); fBody.load(f_body);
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
