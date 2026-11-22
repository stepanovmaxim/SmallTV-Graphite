// Data the clock fetches by itself: AEMET OpenData (forecast, observation, warnings),
// Spanish/Asturian/Gijón holidays (computed, no network) and Russian-language RSS news.
// Included from main.cpp after Settings/Data; runs in fetchTask on core 0.
// Memory: no PSRAM, so big responses are parsed as streams (ArduinoJson filters, tar/RSS scanners).

// ---------- Sky codes (AEMET estadoCielo) ----------
struct SkyCode { uint8_t code; const char* desc; const char* icon; };
static const SkyCode SKY[] = {
  {11, "Ясно", "clear"}, {12, "Малооблачно", "partly"}, {13, "Переменная облачность", "partly"},
  {14, "Облачно", "cloud"}, {15, "Сильная облачность", "cloud"}, {16, "Пасмурно", "cloud"},
  {17, "Высокая облачность", "partly"},
  {23, "Облачно, дождь", "rain"}, {24, "Облачно, дождь", "rain"}, {25, "Дождь", "rain"}, {26, "Дождь", "rain"},
  {33, "Облачно, снег", "snow"}, {34, "Облачно, снег", "snow"}, {35, "Снег", "snow"}, {36, "Снег", "snow"},
  {43, "Небольшой дождь", "rain"}, {44, "Небольшой дождь", "rain"}, {45, "Небольшой дождь", "rain"}, {46, "Небольшой дождь", "rain"},
  {51, "Гроза", "storm"}, {52, "Гроза", "storm"}, {53, "Гроза", "storm"}, {54, "Гроза", "storm"},
  {61, "Гроза, небольшой дождь", "storm"}, {62, "Гроза, небольшой дождь", "storm"},
  {63, "Гроза, небольшой дождь", "storm"}, {64, "Гроза, небольшой дождь", "storm"},
  {71, "Небольшой снег", "snow"}, {72, "Небольшой снег", "snow"}, {73, "Небольшой снег", "snow"}, {74, "Небольшой снег", "snow"},
  {81, "Туман", "fog"}, {82, "Дымка", "fog"}, {83, "Пыльная мгла", "fog"},
};

// "14n" -> desc + icon (sun|moon|partly|partly_n|cloud|rain|storm|snow|fog). False if empty.
bool skyOf(const char* v, String& desc, String& icon) {
  if (!v || !*v) return false;
  int code = atoi(v);
  bool night = strchr(v, 'n') != nullptr;
  desc = "";
  icon = "cloud";
  for (auto& s : SKY)
    if (s.code == code) { desc = s.desc; icon = s.icon; break; }
  if (icon == "clear") icon = night ? "moon" : "sun";
  else if (icon == "partly") icon = night ? "partly_n" : "partly";
  return true;
}

// JSON value that AEMET sends either as a string ("0.1", "Ip", "") or a number.
float jnum(JsonVariantConst v, float def = NAN) {
  if (v.is<const char*>()) {
    const char* s = v.as<const char*>();
    if (!s || !*s) return def;
    if (!strcmp(s, "Ip")) return 0.05f;  // "inapreciable": a trace
    return atof(s);
  }
  if (v.is<float>() || v.is<int>()) return v.as<float>();
  return def;
}
const char* jstr(JsonVariantConst v) {
  const char* s = v.as<const char*>();
  return s ? s : "";
}

// ---------- Dates ----------
// Days since 1970-01-01 for a civil date and back (Howard Hinnant's algorithms).
long daysFromCivil(int y, int m, int d) {
  y -= m <= 2;
  long era = (y >= 0 ? y : y - 399) / 400;
  long yoe = y - era * 400;
  long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}
void civilFromDays(long z, int& y, int& m, int& d) {
  z += 719468;
  long era = (z >= 0 ? z : z - 146096) / 146097;
  long doe = z - era * 146097;
  long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  long mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp + (mp < 10 ? 3 : -9);
  y = yoe + era * 400 + (m <= 2);
}
String isoFromDays(long z) {
  int y, m, d;
  civilFromDays(z, y, m, d);
  char b[11];
  snprintf(b, sizeof b, "%04d-%02d-%02d", y, m, d);
  return b;
}
int weekdayOf(const String& iso) {  // 0 = Sunday
  long z = daysFromCivil(iso.substring(0, 4).toInt(), iso.substring(5, 7).toInt(), iso.substring(8, 10).toInt());
  return (int)(((z % 7) + 11) % 7);  // 1970-01-01 was a Thursday
}

// "2026-11-21T22:00:00+01:00" -> unix time.
time_t parseIso(const String& s) {
  int y, mo, d, h, mi, se = 0, oh = 0, om = 0;
  char sign = '+';
  if (sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d%c%d:%d", &y, &mo, &d, &h, &mi, &se, &sign, &oh, &om) < 5) return 0;
  long off = (oh * 60 + om) * 60L * (sign == '-' ? -1 : 1);
  return (time_t)(daysFromCivil(y, mo, d) * 86400L + h * 3600L + mi * 60L + se - off);
}

// "Sun, 22 Nov 2026 16:47:03 GMT" / "... +0300" -> unix time.
time_t parseRfc822(const String& s) {
  static const char* MON = "JanFebMarAprMayJunJulAugSepOctNovDec";
  int d, y, h, mi, se = 0;
  char mon[4] = {0}, tz[8] = {0};
  const char* p = strchr(s.c_str(), ',');
  p = p ? p + 1 : s.c_str();
  if (sscanf(p, "%d %3s %d %d:%d:%d %7s", &d, mon, &y, &h, &mi, &se, tz) < 5) return 0;
  const char* f = strstr(MON, mon);
  if (!f) return 0;
  int mo = (f - MON) / 3 + 1;
  long off = 0;
  if (tz[0] == '+' || tz[0] == '-') {
    int v = atoi(tz + 1);
    off = ((v / 100) * 60 + v % 100) * 60L * (tz[0] == '-' ? -1 : 1);
  }
  return (time_t)(daysFromCivil(y, mo, d) * 86400L + h * 3600L + mi * 60L + se - off);
}

// ---------- Holidays (computed) ----------
// National + Asturias + Gijón local days. Sunday substitutions that Asturias sometimes decides
// on are not known in advance and are not included.
void holidaysOfYear(int y, std::vector<Holiday>& out) {
  auto add = [&](long z, const char* n) { out.push_back({isoFromDays(z), n}); };
  auto fixed = [&](int m, int d, const char* n) { add(daysFromCivil(y, m, d), n); };
  // Easter Sunday (anonymous Gregorian algorithm).
  int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3;
  int h = (19 * a + b - d - g + 15) % 30, i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
  int m = (a + 11 * h + 22 * l) / 451;
  int em = (h + l - 7 * m + 114) / 31, ed = (h + l - 7 * m + 114) % 31 + 1;
  long easter = daysFromCivil(y, em, ed);
  fixed(1, 1, "Новый год");
  fixed(1, 6, "День волхвов");
  add(easter - 47, "Карнавал (Антрошу)");  // Gijón local
  add(easter - 3, "Чистый четверг");
  add(easter - 2, "Страстная пятница");
  fixed(5, 1, "День труда");
  fixed(6, 29, "День святого Петра");  // Gijón local
  fixed(8, 15, "Успение Богородицы");
  fixed(9, 8, "День Астурии");
  fixed(10, 12, "День Испании");
  fixed(11, 1, "День всех святых");
  fixed(12, 6, "День Конституции");
  fixed(12, 8, "Непорочное зачатие");
  fixed(12, 25, "Рождество");
  std::sort(out.begin(), out.end(), [](const Holiday& x, const Holiday& z) { return x.d < z.d; });
}

std::vector<Holiday> upcomingHolidays(const String& today, size_t n) {
  std::vector<Holiday> all, out;
  int y = today.substring(0, 4).toInt();
  holidaysOfYear(y, all);
  holidaysOfYear(y + 1, all);
  for (auto& h : all)
    if (h.d >= today && out.size() < n) out.push_back(h);
  return out;
}

// ---------- HTTPS ----------
// GET a URL; on HTTP 200 hands the body stream to `body`. Returns the HTTP code (<0 = transport error).
String tlsErr;  // last TLS failure reason from httpsGet
template <typename F>
int httpsGet(const String& url, const char* apiKey, F body) {
  WiFiClientSecure tls;
  tls.setInsecure();
  HTTPClient http;
  http.useHTTP10(true);  // no chunked encoding: the stream is the plain body
  http.setTimeout(15000);
  http.setConnectTimeout(10000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent("Mozilla/5.0 (SmallTV Graphite)");
  if (!http.begin(tls, url)) return -100;
  if (apiKey && *apiKey) http.addHeader("api_key", apiKey);
  int code = http.GET();
  if (code < 0) {  // keep the TLS reason and the memory picture for the error line
    char e[64];
    tlsErr = tls.lastError(e, sizeof e) ? String(e) : String();
    tlsErr += " heap " + String(ESP.getFreeHeap() / 1024) + "/" + String(ESP.getMaxAllocHeap() / 1024) + "K";
  }
  if (code == 200) {
    Stream& s = http.getStream();
    s.setTimeout(10000);
    body(s);
  }
  http.end();
  return code;
}

String httpErr(const char* what, int code) {
  return String(what) + ": " + (code < 0 ? HTTPClient::errorToString(code) : "HTTP " + String(code));
}

// AEMET step 1: the API answers with a short-lived "datos" URL where the data lives.
bool aemetDatos(const String& path, String& datos, String& err) {
  datos = "";
  JsonDocument f;
  f["datos"] = true;
  f["estado"] = true;
  int code = httpsGet("https://opendata.aemet.es/opendata/api" + path, ac.key.c_str(), [&](Stream& s) {
    JsonDocument d;
    if (!deserializeJson(d, s, DeserializationOption::Filter(f))) {
      datos = jstr(d["datos"]);
      if (!datos.length()) err = "AEMET: estado " + String(d["estado"] | 0);
    }
  });
  if (!datos.length() && !err.length()) err = httpErr("AEMET", code);
  return datos.length() > 0;
}

// ---------- Weather ----------
struct Weather {
  bool ok = false;
  int t = 0, hum = -1, min = 0, max = 0, pop = -1;
  String icon = "cloud", desc;            // now
  String todayIcon = "cloud", todayDesc;  // whole day
  String rainText, rainKind;
  bool rainNow = false;
  std::vector<Day> days;
};

// estadoCielo / probPrecipitacion of a daily forecast day: the "00-24" period, else the first set.
bool hasValue(JsonVariantConst v) { return v.is<int>() || v.is<float>() || strlen(jstr(v)) > 0; }
JsonVariantConst dayPeriod(JsonArrayConst arr) {
  for (JsonVariantConst x : arr)
    if (!strcmp(jstr(x["periodo"]), "00-24") && hasValue(x["value"])) return x["value"];
  for (JsonVariantConst x : arr)
    if (hasValue(x["value"])) return x["value"];
  return JsonVariantConst();
}

// For today: the narrowest forecast period ("12-18", "12-24", ...) that contains `hour`.
JsonVariantConst dayPeriodAt(JsonArrayConst arr, int hour) {
  JsonVariantConst best;
  int span = 99;
  for (JsonVariantConst x : arr) {
    int a, b;
    if (!hasValue(x["value"]) || sscanf(jstr(x["periodo"]), "%d-%d", &a, &b) != 2) continue;
    if (hour >= a && hour < b && b - a < span) { span = b - a; best = x["value"]; }
  }
  return span < 99 ? best : dayPeriod(arr);
}

bool fetchDaily(Weather& w, const String& today, int hour, String& err) {
  String datos;
  if (!aemetDatos("/prediccion/especifica/municipio/diaria/" + ac.mun, datos, err)) return false;
  JsonDocument f;
  JsonObject fd = f[0]["prediccion"]["dia"][0].to<JsonObject>();
  fd["fecha"] = true;
  fd["estadoCielo"][0]["value"] = true;
  fd["estadoCielo"][0]["periodo"] = true;
  fd["probPrecipitacion"][0]["value"] = true;
  fd["probPrecipitacion"][0]["periodo"] = true;
  fd["temperatura"]["maxima"] = true;
  fd["temperatura"]["minima"] = true;
  JsonDocument doc;
  bool parsed = false;
  int code = httpsGet(datos, nullptr, [&](Stream& s) { parsed = !deserializeJson(doc, s, DeserializationOption::Filter(f)); });
  if (code != 200 || !parsed) { err = code != 200 ? httpErr("AEMET daily", code) : String("AEMET daily: bad JSON"); return false; }
  JsonArrayConst dias = doc[0]["prediccion"]["dia"];
  int idx = 0, i = 0;
  for (JsonVariantConst d : dias) {
    if (String(jstr(d["fecha"])).startsWith(today)) { idx = i; break; }
    i++;
  }
  i = 0;
  for (JsonVariantConst d : dias) {
    int k = i++;
    if (k < idx || k > idx + 4) continue;
    String desc, icon;
    JsonVariantConst sv = k == idx ? dayPeriodAt(d["estadoCielo"], hour) : dayPeriod(d["estadoCielo"]);
    skyOf(sv.is<int>() ? String(sv.as<int>()).c_str() : jstr(sv), desc, icon);
    if (icon == "moon") icon = "sun";
    if (icon == "partly_n") icon = "partly";
    int mx = lroundf(jnum(d["temperatura"]["maxima"], 0)), mn = lroundf(jnum(d["temperatura"]["minima"], 0));
    if (k == idx) {
      w.todayIcon = icon;
      w.todayDesc = desc;
      w.max = mx;
      w.min = mn;
      float p = jnum(dayPeriodAt(d["probPrecipitacion"], hour));
      w.pop = isnan(p) ? -1 : lroundf(p);
    } else {
      static const char* DOW_CAP[] = {"Вс", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"};
      Day day;
      day.d = DOW_CAP[weekdayOf(String(jstr(d["fecha"])).substring(0, 10))];
      day.icon = icon;
      day.max = mx;
      day.min = mn;
      w.days.push_back(day);
    }
  }
  return idx < (int)dias.size();
}

// Hourly forecast: the sky / temperature / humidity right now and rain in the next 12 hours.
bool fetchHourly(Weather& w, const String& today, int hour, String& err) {
  String datos;
  if (!aemetDatos("/prediccion/especifica/municipio/horaria/" + ac.mun, datos, err)) return false;
  JsonDocument f;
  JsonObject fd = f[0]["prediccion"]["dia"][0].to<JsonObject>();
  fd["fecha"] = true;
  for (const char* k : {"estadoCielo", "precipitacion", "nieve", "temperatura", "humedadRelativa"}) {
    fd[k][0]["value"] = true;
    fd[k][0]["periodo"] = true;
  }
  JsonDocument doc;
  bool parsed = false;
  int code = httpsGet(datos, nullptr, [&](Stream& s) { parsed = !deserializeJson(doc, s, DeserializationOption::Filter(f)); });
  if (code != 200 || !parsed) { err = code != 200 ? httpErr("AEMET hourly", code) : String("AEMET hourly: bad JSON"); return false; }

  char hh[3];
  snprintf(hh, sizeof hh, "%02d", hour);
  String cur = today + " " + hh;
  struct H { String key, hh; bool wet, snow, storm; };
  std::vector<H> hours;
  auto at = [](JsonArrayConst arr, const char* p) -> JsonVariantConst {
    for (JsonVariantConst x : arr) if (!strcmp(jstr(x["periodo"]), p)) return x["value"];
    return JsonVariantConst();
  };
  for (JsonVariantConst d : doc[0]["prediccion"]["dia"].as<JsonArrayConst>()) {
    String date = String(jstr(d["fecha"])).substring(0, 10);
    if (date == today) {
      String desc, icon;
      if (skyOf(jstr(at(d["estadoCielo"], hh)), desc, icon)) { w.icon = icon; w.desc = desc; }
      float t = jnum(at(d["temperatura"], hh)), hu = jnum(at(d["humedadRelativa"], hh));
      if (!isnan(t)) { w.t = lroundf(t); w.ok = true; }
      if (!isnan(hu)) w.hum = lroundf(hu);
    }
    for (JsonVariantConst p : d["precipitacion"].as<JsonArrayConst>()) {
      const char* per = jstr(p["periodo"]);
      String key = date + " " + per;
      if (key < cur) continue;
      float rain = jnum(p["value"], 0), snow = jnum(at(d["nieve"], per), 0);
      String desc, icon;
      skyOf(jstr(at(d["estadoCielo"], per)), desc, icon);
      hours.push_back({key, per, rain + snow >= 0.1f, snow > 0, icon == "storm"});
    }
  }
  std::sort(hours.begin(), hours.end(), [](const H& a, const H& b) { return a.key < b.key; });
  if (hours.size() > 12) hours.resize(12);
  auto label = [](const H& h) { return String(h.snow ? "Снег" : h.storm ? "Гроза" : "Дождь"); };
  auto kind = [](const H& h) { return String(h.snow ? "snow" : h.storm ? "storm" : "rain"); };
  if (!hours.empty() && hours[0].wet) {
    w.rainNow = true;
    w.rainKind = kind(hours[0]);
    const H* dry = nullptr;
    for (auto& h : hours) if (!h.wet) { dry = &h; break; }
    w.rainText = dry ? label(hours[0]) + " до ~" + dry->hh + ":00" : label(hours[0]) + " весь день";
  } else {
    for (auto& h : hours)
      if (h.wet) { w.rainKind = kind(h); w.rainText = label(h) + " с ~" + h.hh + ":00"; break; }
  }
  return true;
}

// Latest station observation: measured temperature and humidity.
bool fetchObservation(Weather& w, String& err) {
  if (!ac.station.length()) return false;
  String datos;
  if (!aemetDatos("/observacion/convencional/datos/estacion/" + ac.station, datos, err)) return false;
  JsonDocument f;
  f[0]["ta"] = true;
  f[0]["hr"] = true;
  JsonDocument doc;
  bool parsed = false;
  int code = httpsGet(datos, nullptr, [&](Stream& s) { parsed = !deserializeJson(doc, s, DeserializationOption::Filter(f)); });
  if (code != 200 || !parsed) { err = httpErr("AEMET observation", code); return false; }
  bool got = false;
  for (JsonVariantConst o : doc.as<JsonArrayConst>()) {
    if (o["ta"].isNull()) continue;
    w.t = lroundf(o["ta"].as<float>());
    if (!o["hr"].isNull()) w.hum = lroundf(o["hr"].as<float>());
    got = true;
  }
  if (got) w.ok = true;
  return got;
}

// ---------- AEMET warnings: tar archive of CAP XML files ----------
String xmlTag(const String& x, const char* name) {
  String open = String("<") + name + ">", close = String("</") + name + ">";
  int a = x.indexOf(open);
  if (a < 0) return "";
  a += open.length();
  int b = x.indexOf(close, a);
  return b < 0 ? "" : x.substring(a, b);
}
String capParam(const String& x, const char* name) {
  int a = x.indexOf(String("<valueName>") + name + "</valueName>");
  if (a < 0) return "";
  a = x.indexOf("<value>", a);
  if (a < 0) return "";
  a += 7;
  int b = x.indexOf("</value>", a);
  return b < 0 ? "" : x.substring(a, b);
}

const char* phenomenon(const String& code) {
  static const char* const T[][2] = {
    {"CO", "Волнение моря"}, {"VI", "Ветер"}, {"PR", "Дождь"}, {"TO", "Грозы"}, {"NE", "Снегопад"},
    {"AT", "Жара"}, {"BT", "Мороз"}, {"NI", "Туман"}, {"PO", "Пыль"}, {"GA", "Галерна"}, {"AV", "Лавины"},
    {"RI", "Пожароопасность"},
  };
  for (auto& p : T) if (code == p[0]) return p[1];
  return nullptr;
}

bool fetchAlerts(std::vector<Alert>& out, String& err) {
  String datos;
  if (!aemetDatos("/avisos_cap/ultimoelaborado/area/" + ac.area, datos, err)) return false;
  struct Raw { Alert a; String code; };
  std::vector<Raw> list;
  time_t now = time(nullptr);
  bool readOk = true;
  int code = httpsGet(datos, nullptr, [&](Stream& s) {
    uint8_t hdr[512];
    while (s.readBytes(hdr, 512) == 512) {
      if (!hdr[0]) break;
      char sz[13];
      memcpy(sz, hdr + 124, 12);
      sz[12] = 0;
      size_t size = strtoul(sz, nullptr, 8), padded = (size + 511) / 512 * 512;
      hdr[99] = 0;
      bool xml = String((char*)hdr).endsWith(".xml") && size < 32000;
      String body;
      if (xml) {
        std::unique_ptr<char[]> buf(new (std::nothrow) char[size + 1]);
        if (!buf || s.readBytes(buf.get(), size) != size) { readOk = false; return; }
        buf[size] = 0;
        body = buf.get();
        padded -= size;
      }
      uint8_t skip[128];
      while (padded) {
        size_t n = s.readBytes(skip, min<size_t>(padded, sizeof skip));
        if (!n) { readOk = false; return; }
        padded -= n;
      }
      if (!xml) continue;
      // The first <info> block is es-ES; it holds level, phenomenon, zone, onset and expiry.
      int a = body.indexOf("<info>"), b = body.indexOf("</info>");
      if (a < 0 || b < 0) continue;
      String info = body.substring(a, b);
      body = "";
      String lv = capParam(info, "AEMET-Meteoalerta nivel");
      int lvl = lv == "amarillo" ? 1 : lv == "naranja" ? 2 : lv == "rojo" ? 3 : 0;
      if (!lvl || !capParam(info, "AEMET-Meteoalerta zona").startsWith(ac.zone)) continue;
      Raw r;
      r.a.lvl = lvl;
      r.a.from = parseIso(xmlTag(info, "onset"));
      r.a.to = parseIso(xmlTag(info, "expires"));
      if (r.a.to <= now || r.a.from > now + 36 * 3600) continue;
      String fen = capParam(info, "AEMET-Meteoalerta fenomeno");  // "CO;Costeros"
      r.code = fen.substring(0, 2);
      const char* ph = phenomenon(r.code);
      r.a.ph = ph ? String(ph) : fen.substring(fen.indexOf(';') + 1);
      list.push_back(r);
    }
  });
  if (code != 200 || !readOk) { err = code != 200 ? httpErr("AEMET avisos", code) : String("AEMET avisos: read failed"); return false; }
  std::sort(list.begin(), list.end(), [](const Raw& x, const Raw& y) { return x.a.from < y.a.from || (x.a.from == y.a.from && x.a.lvl > y.a.lvl); });
  // Merge overlapping or back-to-back periods of one phenomenon: highest level, widest window.
  std::vector<Raw> merged;
  for (auto& r : list) {
    Raw* prev = nullptr;
    for (auto& m : merged) if (m.code == r.code && r.a.from <= m.a.to + 60) { prev = &m; break; }
    if (prev) { prev->a.to = max(prev->a.to, r.a.to); prev->a.lvl = max(prev->a.lvl, r.a.lvl); }
    else merged.push_back(r);
  }
  std::sort(merged.begin(), merged.end(), [](const Raw& x, const Raw& y) { return x.a.lvl > y.a.lvl || (x.a.lvl == y.a.lvl && x.a.from < y.a.from); });
  out.clear();
  for (auto& m : merged) if (out.size() < 3) out.push_back(m.a);
  return true;
}

// ---------- Exchange rates ----------
struct Rates { float eurUsd = 0, eurRub = 0, btcUsd = 0, btcChg = NAN; };

// EUR -> USD, RUB (open.er-api.com, free, updated daily).
bool fetchFiat(Rates& r, String& err) {
  JsonDocument f;
  f["rates"]["USD"] = true;
  f["rates"]["RUB"] = true;
  JsonDocument d;
  bool parsed = false;
  int code = httpsGet("https://open.er-api.com/v6/latest/EUR", nullptr, [&](Stream& s) { parsed = !deserializeJson(d, s, DeserializationOption::Filter(f)); });
  r.eurUsd = d["rates"]["USD"] | 0.f;
  r.eurRub = d["rates"]["RUB"] | 0.f;
  if (code != 200 || !parsed || r.eurUsd <= 0) { err = httpErr("Курсы", code); return false; }
  return true;
}

// BTC/USD with the 24 h change (CoinGecko), price only from Coinbase as a fallback.
bool fetchBtc(Rates& r, String& err) {
  JsonDocument d;
  bool parsed = false;
  int code = httpsGet("https://api.coingecko.com/api/v3/simple/price?ids=bitcoin&vs_currencies=usd&include_24hr_change=true", nullptr,
                      [&](Stream& s) { parsed = !deserializeJson(d, s); });
  if (code == 200 && parsed && (d["bitcoin"]["usd"] | 0.f) > 0) {
    r.btcUsd = d["bitcoin"]["usd"] | 0.f;
    r.btcChg = d["bitcoin"]["usd_24h_change"] | NAN;
    return true;
  }
  JsonDocument c;
  code = httpsGet("https://api.coinbase.com/v2/prices/BTC-USD/spot", nullptr, [&](Stream& s) { parsed = !deserializeJson(c, s); });
  float v = atof(jstr(c["data"]["amount"]));
  if (code == 200 && parsed && v > 0) { r.btcUsd = v; r.btcChg = NAN; return true; }
  err = httpErr("BTC", code);
  return false;
}

// ---------- Russian-language RSS news ----------
struct Feed { const char* src; const char* url; const char* group; };
// Index = bit in cfg.newsMask; append new feeds at the end so saved choices keep their meaning.
static const Feed FEEDS[] = {
  {"DW", "https://rss.dw.com/xml/rss-ru-news", "Зарубежные"},
  {"BBC", "https://feeds.bbci.co.uk/russian/rss.xml", "Зарубежные"},
  {"Meduza", "https://meduza.io/rss/all", "Зарубежные"},
  {"Свобода", "https://www.svoboda.org/api/", "Зарубежные"},
  {"Euronews", "https://ru.euronews.com/rss", "Зарубежные"},
  {"Новая газета", "https://novayagazeta.eu/feed/rss", "Зарубежные"},
  {"ТАСС", "https://tass.ru/rss/v2.xml", "Российские"},
  {"Интерфакс", "https://www.interfax.ru/rss", "Российские"},
  {"Lenta.ru", "https://lenta.ru/rss/news", "Российские"},
  {"Коммерсантъ", "https://www.kommersant.ru/rss/news.xml", "Российские"},
  {"Ведомости", "https://www.vedomosti.ru/rss/news", "Российские"},
  {"Хабр", "https://habr.com/ru/rss/news/", "Технологии"},
  {"3DNews", "https://3dnews.ru/news/rss/", "Технологии"},
  {"iXBT", "https://www.ixbt.com/export/news/rss.xml", "Технологии"},
};
static const int N_FEEDS = sizeof(FEEDS) / sizeof(FEEDS[0]);

String xmlText(String s) {
  int a = s.indexOf("<![CDATA[");
  if (a >= 0) {
    int b = s.indexOf("]]>", a);
    s = s.substring(a + 9, b < 0 ? s.length() : b);
  }
  String o;
  o.reserve(s.length());
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '<') { int e = s.indexOf('>', i); if (e < 0) break; i = e; o += ' '; continue; }
    if (c == '&') {
      int e = s.indexOf(';', i);
      if (e > 0 && e - i <= 8) {
        String ent = s.substring(i + 1, e);
        uint32_t cp = 0;
        if (ent == "amp") o += '&'; else if (ent == "lt") o += '<'; else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"'; else if (ent == "apos") o += '\'';
        else if (ent == "nbsp") o += ' ';
        else if (ent[0] == '#') cp = ent[1] == 'x' ? strtoul(ent.c_str() + 2, nullptr, 16) : strtoul(ent.c_str() + 1, nullptr, 10);
        if (cp) {  // UTF-8 encode
          if (cp < 0x80) o += (char)cp;
          else if (cp < 0x800) { o += (char)(0xC0 | cp >> 6); o += (char)(0x80 | (cp & 63)); }
          else { o += (char)(0xE0 | cp >> 12); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
        }
        i = e;
        continue;
      }
    }
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (c == ' ' && o.length() && o[o.length() - 1] == ' ') continue;
    o += c;
  }
  o.trim();
  return o;
}

// Streams the feed and keeps only <title> and <pubDate> of each <item>: some feeds carry the whole
// article in every item (Meduza, Novaya Gazeta: 20-40 KB each), which must never be buffered.
bool fetchFeed(const String& src, const String& url, std::vector<News>& out, size_t maxItems, String& err) {
  size_t before = out.size();
  int code = httpsGet(url, nullptr, [&](Stream& s) {
    String buf, title, pub;
    buf.reserve(2048);
    bool inItem = false;
    char chunk[513];
    uint32_t start = millis();
    while (millis() - start < 30000) {
      int n = s.readBytes(chunk, 512);
      if (n <= 0) break;
      chunk[n] = 0;
      buf += chunk;
      for (;;) {
        if (!inItem) {
          int a = buf.indexOf("<item");
          if (a < 0) { if (buf.length() > 16) buf.remove(0, buf.length() - 16); break; }
          buf.remove(0, a + 5);
          inItem = true;
          title = pub = "";
          continue;
        }
        int end = buf.indexOf("</item>");
        int keep = -1;  // start of a wanted tag whose closing part has not arrived yet
        auto grab = [&](const char* name, String& v) {
          if (v.length()) return;
          String o = String("<") + name + ">", c = String("</") + name + ">";
          int a = buf.indexOf(o);
          if (a < 0 || (end >= 0 && a > end)) return;
          int b = buf.indexOf(c, a);
          if (b < 0) { if (end < 0) keep = keep < 0 ? a : min(keep, a); return; }
          v = buf.substring(a + o.length(), b);
          if (!v.length()) v = " ";
        };
        grab("title", title);
        grab("pubDate", pub);
        if (end < 0) {  // item goes on: drop everything we do not need
          int cut = keep >= 0 ? keep : max(0, (int)buf.length() - 16);
          if (cut > 0) buf.remove(0, cut);
          if (buf.length() > 8192) { buf = ""; inItem = false; }  // a runaway tag
          break;
        }
        buf.remove(0, end + 7);
        inItem = false;
        News n2;
        n2.title = xmlText(title);
        // BBC titles are often two sentences: keep the first one.
        int dot = n2.title.indexOf(". ");
        if (n2.title.length() > 80 && dot > 30) n2.title = n2.title.substring(0, dot);
        n2.src = src;
        n2.ts = parseRfc822(pub);
        if (n2.title.length()) out.push_back(n2);
        if (out.size() - before >= maxItems) return;
      }
    }
  });
  if (code != 200) err = httpErr(src.c_str(), code) + (code < 0 ? " (" + tlsErr + ")" : String());
  else if (out.size() == before) err = src + ": нет новостей";
  return out.size() > before;
}

// Freshest items from the chosen feeds (bits of `mask` plus an optional own feed), alternating
// outlets, at most `n`.
bool fetchNews(std::vector<News>& out, size_t n, uint32_t mask, const String& ownName, const String& ownUrl, String& err) {
  std::vector<std::pair<String, String>> feeds;
  for (int i = 0; i < N_FEEDS; i++) if (mask & (1UL << i)) feeds.push_back({FEEDS[i].src, FEEDS[i].url});
  if (ownUrl.startsWith("http")) feeds.push_back({ownName.length() ? ownName : String("Своя лента"), ownUrl});
  if (feeds.empty()) { out.clear(); return true; }
  std::vector<std::vector<News>> lists;
  bool any = false;
  for (auto& f : feeds) {
    std::vector<News> l;
    String e;
    if (fetchFeed(f.first, f.second, l, 6, e)) any = true; else if (e.length()) err += (err.length() ? " · " : "") + e;
    std::sort(l.begin(), l.end(), [](const News& a, const News& b) { return a.ts > b.ts; });
    lists.push_back(l);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
  out.clear();
  for (size_t i = 0; out.size() < n; i++) {
    bool added = false;
    for (auto& l : lists)
      if (i < l.size() && out.size() < n) { out.push_back(l[i]); added = true; }
    if (!added) break;
  }
  return any;
}
