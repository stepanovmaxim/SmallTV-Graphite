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
static constexpr uint32_t C_MUTED = 0x7A7A7A;
static constexpr uint32_t C_ACCENT = 0xFF8A3D;
static constexpr uint32_t C_TRACK = 0x222222;

// ---------- Settings ----------
struct Settings {
  String ssid, pass;
  String server;  // full URL of /api/v1/screen
  String token;
  String adminPass;  // protects settings and /update when set
  int briDay = 80, briNight = 8;  // percent
  int nightFrom = 23, nightTo = 7;
  int secClock = 20, secWeather = 10, secNews = 10, newsPerCycle = 3;
  String hostname = "smalltv";
  bool staticIp = false;
  String ip, mask, gw, dns1, dns2;
} cfg;
bool forceAp = false;  // set by the 10 s touch reset: boot straight into the setup hotspot
Preferences prefs;

void loadSettings() {
  prefs.begin("graphite", true);
  cfg.ssid = prefs.getString("ssid", "");
  cfg.pass = prefs.getString("pass", "");
  cfg.server = prefs.getString("srv", "");
  cfg.token = prefs.getString("tok", "");
  cfg.adminPass = prefs.getString("adm", "");
  cfg.briDay = prefs.getInt("bday", 80);
  cfg.briNight = prefs.getInt("bnight", 8);
  cfg.nightFrom = prefs.getInt("nfrom", 23);
  cfg.nightTo = prefs.getInt("nto", 7);
  cfg.secClock = prefs.getInt("tclk", 20);
  cfg.secWeather = prefs.getInt("twx", 10);
  cfg.secNews = prefs.getInt("tnews", 10);
  cfg.newsPerCycle = prefs.getInt("nnews", 3);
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
  prefs.putString("srv", cfg.server);
  prefs.putString("tok", cfg.token);
  prefs.putString("adm", cfg.adminPass);
  prefs.putInt("bday", cfg.briDay);
  prefs.putInt("bnight", cfg.briNight);
  prefs.putInt("nfrom", cfg.nightFrom);
  prefs.putInt("nto", cfg.nightTo);
  prefs.putInt("tclk", cfg.secClock);
  prefs.putInt("twx", cfg.secWeather);
  prefs.putInt("tnews", cfg.secNews);
  prefs.putInt("nnews", cfg.newsPerCycle);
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

// ---------- Data from the server ----------
struct Day { String d, icon; int max = 0, min = 0; };
struct News { String title, summary, src; time_t ts = 0; };
struct Data {
  bool hasWeather = false;
  String city, icon, desc, sunrise, sunset;
  int t = 0, min = 0, max = 0, hum = -1, wind = -1, pop = -1;
  std::vector<Day> days;
  std::vector<News> news;
  time_t fetchedAt = 0;
  String error;  // last fetch error, "" when the last fetch worked
};
// `data` and the cfg.server / cfg.token strings are shared with the fetch task (core 0):
// touch them only while holding dataMutex.
Data data;
std::mutex dataMutex;
volatile bool fetchNow = true;

void setError(const String& e) {
  std::lock_guard<std::mutex> lock(dataMutex);
  data.error = e;
}

bool parsePayload(const String& body, Data& out) {
  JsonDocument doc;
  if (deserializeJson(doc, body)) return false;
  JsonObject w = doc["w"];
  if (!w.isNull()) {
    out.hasWeather = true;
    out.city = w["city"] | "";
    out.icon = w["icon"] | "cloud";
    out.desc = w["desc"] | "";
    out.t = w["t"] | 0;
    out.min = w["min"] | 0;
    out.max = w["max"] | 0;
    out.hum = w["hum"] | -1;
    out.wind = w["wind"] | -1;
    out.pop = w["pop"] | -1;
    out.sunrise = w["sunrise"] | "";
    out.sunset = w["sunset"] | "";
    for (JsonObject d : w["days"].as<JsonArray>()) {
      Day day;
      day.d = d["d"] | "";
      day.icon = d["icon"] | "cloud";
      day.max = d["max"] | 0;
      day.min = d["min"] | 0;
      out.days.push_back(day);
    }
  }
  for (JsonObject n : doc["news"].as<JsonArray>()) {
    News item;
    item.title = n["t"] | "";
    item.summary = n["s"] | "";
    item.src = n["src"] | "";
    item.ts = n["ts"] | 0;
    if (item.title.length()) out.news.push_back(item);
  }
  out.fetchedAt = time(nullptr);
  return true;
}

void fetchTask(void*) {
  uint32_t nextAt = 0;
  for (;;) {
    String server, token;
    {
      std::lock_guard<std::mutex> lock(dataMutex);
      server = cfg.server;
      token = cfg.token;
    }
    if ((fetchNow || millis() >= nextAt) && WiFi.status() == WL_CONNECTED && server.length()) {
      fetchNow = false;
      bool ok = false;
      HTTPClient http;
      WiFiClientSecure tls;
      WiFiClient plain;
      tls.setInsecure();
      bool https = server.startsWith("https://");
      http.setTimeout(15000);
      http.setConnectTimeout(10000);
      if (https ? http.begin(tls, server) : http.begin(plain, server)) {
        http.addHeader("X-Device-Token", token);
        int code = http.GET();
        if (code == 200) {
          Data fresh;
          if (parsePayload(http.getString(), fresh)) {
            std::lock_guard<std::mutex> lock(dataMutex);
            std::swap(data, fresh);
            ok = true;
          } else {
            setError("bad JSON");
          }
        } else {
          setError(code < 0 ? HTTPClient::errorToString(code) : "HTTP " + String(code));
        }
        http.end();
      } else {
        setError("bad server URL");
      }
      nextAt = millis() + (ok ? 10UL * 60 * 1000 : 60UL * 1000);
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// ---------- Display and fonts ----------
LGFX tft;
LGFX_Sprite strip(&tft);
int stripH = 80;
int oy = 0;  // y of the strip being drawn, in screen coordinates

struct Font {
  lgfx::PointerWrapper src;
  lgfx::VLWfont vlw;
  void load(const uint8_t* p) { src.set(p); vlw.loadFont(&src); }
};
Font fClock, fTemp, fH1, fBody, fSmall, fSmallM, iBig, iMid, iSmall;

void use(Font& f, uint32_t color) {
  strip.setFont(&f.vlw);
  strip.setTextColor(color);
}

void text(const String& s, int x, int y, textdatum_t datum = textdatum_t::baseline_left) {
  strip.setTextDatum(datum);
  strip.drawString(s.c_str(), x, y - oy);
}
int width(const String& s) { return strip.textWidth(s.c_str()); }
void rect(int x, int y, int w, int h, uint32_t c) { strip.fillRect(x, y - oy, w, h, c); }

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

// Weather icon centred on (cx, cy). "partly" = cloud with a small orange sun behind it.
void weatherIcon(const String& name, int cx, int cy, Font& big, Font& small, int size) {
  strip.setTextDatum(textdatum_t::middle_center);
  if (name == "partly" || name == "partly_n") {
    use(small, name == "partly" ? C_ACCENT : C_MUTED);
    strip.drawString(name == "partly" ? ICON_SUN : ICON_MOON, cx - size / 4, cy - size / 4 - oy);
    use(big, C_FG);
    strip.drawString(ICON_CLOUD, cx + size / 10, cy + size / 10 - oy);
    return;
  }
  use(big, name == "sun" ? C_ACCENT : C_FG);
  strip.drawString(iconGlyph(name), cx, cy - oy);
}

// ---------- Screens ----------
enum Screen { S_CLOCK, S_WEATHER, S_NEWS };
Screen screen = S_CLOCK;
uint32_t screenSince = 0;
int newsIdx = 0, newsShownThisCycle = 0;
bool apMode = false;
bool wifiStarted = false;

const char* DOW_UP[] = {"ВОСКРЕСЕНЬЕ", "ПОНЕДЕЛЬНИК", "ВТОРНИК", "СРЕДА", "ЧЕТВЕРГ", "ПЯТНИЦА", "СУББОТА"};
const char* MONTHS[] = {"января", "февраля", "марта", "апреля", "мая", "июня",
                        "июля", "августа", "сентября", "октября", "ноября", "декабря"};

bool timeValid(tm& t) { return getLocalTime(&t, 0) && t.tm_year > 120; }

String temp(int t) { return String(t) + "°"; }

void drawClock(const Data& d) {
  tm t;
  bool ok = timeValid(t);
  use(fSmall, C_MUTED);
  spaced(ok ? DOW_UP[t.tm_wday] : "", 120, 36, 2);

  use(fClock, C_FG);
  char hm[6];
  if (ok) snprintf(hm, sizeof hm, "%02d:%02d", t.tm_hour, t.tm_min); else strcpy(hm, "--:--");
  text(hm, 120, 130, textdatum_t::baseline_center);

  use(fBody, C_FG);
  if (ok) text(String(t.tm_mday) + " " + MONTHS[t.tm_mon], 120, 162, textdatum_t::baseline_center);

  if (d.hasWeather) {
    use(fSmall, C_MUTED);
    String w = temp(d.t) + "  " + d.city;
    int iw = 20, tw = width(w);
    int x = 120 - (iw + tw) / 2;
    String ic = d.icon == "partly" ? "sun" : d.icon == "partly_n" ? "moon" : d.icon;
    use(iSmall, d.icon == "sun" || d.icon == "partly" ? C_ACCENT : C_MUTED);
    text(iconGlyph(ic), x, 198);
    use(fSmall, C_MUTED);
    text(w, x + iw, 198);
  }

  rect(30, 214, 180, 3, C_TRACK);
  if (ok) rect(30, 214, 180 * t.tm_sec / 59, 3, C_ACCENT);

  if (wifiStarted && WiFi.status() != WL_CONNECTED) {
    use(iSmall, C_ACCENT);
    text(ICON_WIFI_OFF, 222, 30, textdatum_t::baseline_right);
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

void drawWeather(const Data& d) {
  use(fSmall, C_MUTED);
  String head = upper(d.city.length() ? d.city : String("Погода"));
  text(head + " · AEMET", 20, 30);
  if (!d.hasWeather) {
    use(fBody, C_FG);
    text("Нет данных о погоде", 20, 110);
    use(fSmall, C_MUTED);
    text(d.error.length() ? d.error : "Жду ответа сервера", 20, 134);
    return;
  }
  use(fTemp, C_FG);
  text(temp(d.t), 16, 108);
  weatherIcon(d.icon, 182, 78, iBig, iMid, 58);

  use(fBody, C_FG);
  auto desc = wrap(d.desc, 200, 1);
  if (!desc.empty()) text(desc[0], 20, 136);
  use(fSmall, C_MUTED);
  String det = "мин " + temp(d.min) + " · макс " + temp(d.max);
  if (d.wind >= 0) det += " · " + String(d.wind) + " км/ч";
  text(det, 20, 158);

  int n = min<int>(4, d.days.size());
  for (int i = 0; i < n; i++) {
    int cx = 20 + 200 * (2 * i + 1) / 8;
    use(fSmall, C_MUTED);
    text(d.days[i].d, cx, 188, textdatum_t::baseline_center);
    weatherIcon(d.days[i].icon, cx, 206, iMid, iSmall, 24);
    use(fSmall, C_FG);
    text(temp(d.days[i].max), cx, 232, textdatum_t::baseline_center);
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
  use(fSmall, C_MUTED);
  text("ГЛАВНОЕ В МИРЕ", 20, 28);
  if (d.news.empty()) {
    use(fBody, C_FG);
    text("Новостей пока нет", 20, 110);
    return;
  }
  const News& n = d.news[newsIdx % d.news.size()];
  text(String(newsIdx % d.news.size() + 1) + "/" + String(d.news.size()), 220, 28, textdatum_t::baseline_right);
  rect(20, 38, 28, 3, C_ACCENT);

  use(fH1, C_FG);
  auto lines = wrap(n.title, 200, 4);
  int y = 68;
  for (auto& l : lines) { text(l, 20, y); y += 25; }

  if (n.summary.length()) {
    use(fSmall, C_MUTED);
    int room = (212 - (y + 2)) / 18 + 1;
    if (room > 0) {
      y += 2;
      for (auto& l : wrap(n.summary, 200, room)) { text(l, 20, y); y += 18; }
    }
  }
  use(fSmall, C_MUTED);
  String foot = n.src;
  String a = ago(n.ts);
  if (a.length()) foot += " · " + a;
  text(foot, 20, 230);
}

void drawSetup() {
  use(fH1, C_FG);
  text("Настройка Wi-Fi", 20, 50);
  use(fSmall, C_MUTED);
  text("Подключитесь к сети", 20, 82);
  use(fBody, C_FG);
  text(AP_NAME, 20, 103);
  use(fSmall, C_MUTED);
  text("Пароль", 20, 132);
  use(fBody, C_ACCENT);
  text(apPassword(), 20, 153);
  use(fSmall, C_MUTED);
  text("и откройте в браузере", 20, 184);
  use(fBody, C_FG);
  text("192.168.4.1", 20, 205);
}

// Shown while the pad is held: a 10 s hold resets the network settings.
uint32_t holdMs();
void drawHold() {
  uint32_t held = holdMs();
  if (held < 3000) return;
  rect(0, 176, 240, 64, C_BG);
  use(fSmall, C_FG);
  int left = held >= 10000 ? 0 : (10999 - held) / 1000;
  text(left ? "Сброс сети через " + String(left) + " с" : String("Сбрасываю сеть…"), 120, 204, textdatum_t::baseline_center);
  rect(30, 216, 180, 3, C_TRACK);
  rect(30, 216, 180 * min<uint32_t>(held, 10000) / 10000, 3, C_ACCENT);
}

void render() {
  Data snapshot;
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    snapshot = data;
  }
  for (oy = 0; oy < 240; oy += stripH) {
    strip.fillScreen(C_BG);
    if (apMode && wifiStarted && (forceAp || WiFi.status() != WL_CONNECTED)) drawSetup();
    else if (screen == S_CLOCK) drawClock(snapshot);
    else if (screen == S_WEATHER) drawWeather(snapshot);
    else drawNews(snapshot);
    drawHold();
    strip.pushSprite(0, oy);
  }
}

// Stream what is on screen as a 24-bit BMP (top-down), strip by strip.
void sendScreenshot(WebServer& srv, bool setup) {
  Data snapshot;
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    snapshot = data;
  }
  const uint32_t rowBytes = 240 * 3, imgBytes = rowBytes * 240;
  uint8_t hdr[54] = {'B', 'M'};
  auto put32 = [&](int off, uint32_t v) { memcpy(hdr + off, &v, 4); };
  put32(2, 54 + imgBytes); put32(10, 54); put32(14, 40); put32(18, 240); put32(22, (uint32_t)-240);
  hdr[26] = 1; hdr[28] = 24; put32(34, imgBytes);
  srv.setContentLength(54 + imgBytes);
  srv.send(200, "image/bmp", "");
  srv.sendContent((const char*)hdr, 54);
  std::vector<uint8_t> row(rowBytes);
  for (oy = 0; oy < 240; oy += stripH) {
    strip.fillScreen(C_BG);
    if (setup) drawSetup();
    else if (screen == S_CLOCK) drawClock(snapshot);
    else if (screen == S_WEATHER) drawWeather(snapshot);
    else drawNews(snapshot);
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

size_t newsCount() {
  std::lock_guard<std::mutex> lock(dataMutex);
  return data.news.size();
}

void nextScreen() {
  if (screen == S_CLOCK) {
    screen = S_WEATHER;
  } else if (screen == S_WEATHER) {
    if (newsCount()) { screen = S_NEWS; newsShownThisCycle = 1; } else screen = S_CLOCK;
  } else {
    newsIdx++;
    if (++newsShownThisCycle > cfg.newsPerCycle || newsCount() == 0) screen = S_CLOCK;
  }
  screenSince = millis();
}

void rotate() {
  uint32_t dwell = 1000UL * (screen == S_CLOCK ? cfg.secClock : screen == S_WEATHER ? cfg.secWeather : cfg.secNews);
  if (millis() - screenSince >= dwell) nextScreen();
}

// ---------- Brightness ----------
void applyBrightness() {
  tm t;
  int pct = cfg.briDay;
  if (timeValid(t)) {
    bool night = cfg.nightFrom > cfg.nightTo ? (t.tm_hour >= cfg.nightFrom || t.tm_hour < cfg.nightTo)
                                             : (t.tm_hour >= cfg.nightFrom && t.tm_hour < cfg.nightTo);
    if (night) pct = cfg.briNight;
  }
  tft.setBrightness(constrain(pct, 0, 100) * 255 / 100);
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
    screen = S_CLOCK;
    screenSince = millis();
    fetchNow = true;
  }
  if (!pressed && touchDown) {
    touchDown = false;
    if (!longFired && millis() - touchDownAt > 40) nextScreen();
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
.radios label{display:inline-block;color:#f2f2f2;font-size:14px;margin-right:18px}.radios input{width:auto;margin-right:6px}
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
  h += "</p><form method=post action=/save>";
  h += "<h2>Сервер</h2>";
  field(h, "Адрес API (…/api/v1/screen)", "srv", cfg.server);
  h += String("<label>Токен устройства (") + (cfg.token.length() ? "задан, " : "") +
       "пусто — не менять)</label><input type=password name=tok value=\"\">";
  h += "<h2>Экраны, секунд</h2><div class=row><div>";
  numField(h, "Часы", "tclk", cfg.secClock);
  h += "</div><div>";
  numField(h, "Погода", "twx", cfg.secWeather);
  h += "</div><div>";
  numField(h, "Новость", "tnews", cfg.secNews);
  h += "</div><div>";
  numField(h, "Новостей за круг", "nnews", cfg.newsPerCycle);
  h += "</div></div><h2>Яркость, %</h2><div class=row><div>";
  numField(h, "Днём", "bday", cfg.briDay);
  h += "</div><div>";
  numField(h, "Ночью", "bnight", cfg.briNight);
  h += "</div><div>";
  numField(h, "Ночь с, ч", "nfrom", cfg.nightFrom);
  h += "</div><div>";
  numField(h, "до, ч", "nto", cfg.nightTo);
  h += "</div></div><h2>Wi-Fi</h2>";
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
       "<script>function toggleIp(){document.getElementById('st').style.display="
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
  {
    std::lock_guard<std::mutex> lock(dataMutex);
    cfg.server = web.arg("srv");
    cfg.server.trim();
    if (web.arg("tok").length()) cfg.token = web.arg("tok");
  }
  cfg.secClock = num("tclk", cfg.secClock, 3, 3600);
  cfg.secWeather = num("twx", cfg.secWeather, 3, 3600);
  cfg.secNews = num("tnews", cfg.secNews, 3, 3600);
  cfg.newsPerCycle = num("nnews", cfg.newsPerCycle, 0, 20);
  cfg.briDay = num("bday", cfg.briDay, 1, 100);
  cfg.briNight = num("bnight", cfg.briNight, 0, 100);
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
  fetchNow = true;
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
    bool setup = web.arg("s") == "3";
    if (web.hasArg("s") && !setup) { screen = (Screen)constrain(web.arg("s").toInt(), 0, 2); screenSince = millis(); }
    sendScreenshot(web, setup);
  });
  web.on("/api/state", HTTP_GET, [] {
    JsonDocument doc;
    doc["fw"] = FW_VERSION;
    doc["screen"] = (int)screen;
    doc["heap"] = ESP.getFreeHeap();
    doc["maxAlloc"] = ESP.getMaxAllocHeap();
    doc["rssi"] = WiFi.RSSI();
    doc["safe"] = safeMode;
    doc["otaPending"] = otaPending;
    doc["otaValidated"] = otaValidated;
    doc["uptime"] = millis() / 1000;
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
    apMode = false;
  }
  // Retrying makes the radio hop channels, so do not do it while someone is on the hotspot.
  if (!up && cfg.ssid.length() && millis() - lastTry > 60000 && (!apMode || WiFi.softAPgetStationNum() == 0)) {
    lastTry = millis();
    WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  }
}

// ---------- Main ----------
uint32_t lastRender = 0, bootAt = 0;
int lastSecond = -1;
Screen lastScreen = S_CLOCK;

void setup() {
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
  esp_task_wdt_add(nullptr);
  crashGuard();
  checkOtaState();
  loadSettings();
  importStockWifi();

  if (!safeMode) {
    tft.init();
    tft.setRotation(0);
    tft.setBrightness(cfg.briDay * 255 / 100);
    tft.fillScreen(TFT_BLACK);

    fClock.load(f_clock); fTemp.load(f_temp); fH1.load(f_h1); fBody.load(f_body);
    fSmall.load(f_small); fSmallM.load(f_small_m);
    iBig.load(i_big); iMid.load(i_mid); iSmall.load(i_small);

    strip.setColorDepth(16);
    stripH = 80;
    if (!strip.createSprite(240, stripH)) { stripH = 40; strip.createSprite(240, stripH); }
    render();
  }
  feedWdt();
  wifiInit();
  configTzTime(TZ_SPAIN, "pool.ntp.org", "time.google.com");
  webInit();
  if (!safeMode) {
    touchInit();
    xTaskCreatePinnedToCore(fetchTask, "fetch", 16384, nullptr, 1, nullptr, 0);
  }
  screenSince = bootAt = millis();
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
  if (sec != lastSecond || screen != lastScreen || millis() - lastRender > 1000) {
    lastSecond = sec;
    lastScreen = screen;
    lastRender = millis();
    applyBrightness();
    render();
  }
  delay(10);
}
