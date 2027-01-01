// Data the clock fetches by itself: AEMET OpenData (forecast, observation, warnings),
// Spanish/Asturian/Gijón holidays (computed, no network), exchange rates and RSS news.
// Everything is stored language-neutral (codes, kinds, hours); the words are chosen when drawing.
// Included from main.cpp after Settings/Data; runs in fetchTask on core 0.
// Memory: no PSRAM, so big responses are parsed as streams (ArduinoJson filters, tar/RSS scanners).

// ---------- Sky codes (AEMET estadoCielo) ----------
struct SkyCode { uint8_t from, to; const char* desc[4]; const char* icon; };  // desc: ru, en, de, es
static const SkyCode SKY[] = {
  {11, 11, {"Ясно", "Clear", "Klar", "Despejado"}, "clear"},
  {12, 12, {"Малооблачно", "Mostly clear", "Heiter", "Poco nuboso"}, "partly"},
  {13, 13, {"Переменная облачность", "Partly cloudy", "Wechselnd bewölkt", "Intervalos nubosos"}, "partly"},
  {14, 14, {"Облачно", "Cloudy", "Bewölkt", "Nuboso"}, "cloud"},
  {15, 15, {"Сильная облачность", "Very cloudy", "Stark bewölkt", "Muy nuboso"}, "cloud"},
  {16, 16, {"Пасмурно", "Overcast", "Bedeckt", "Cubierto"}, "cloud"},
  {17, 17, {"Высокая облачность", "High clouds", "Hohe Wolken", "Nubes altas"}, "partly"},
  {23, 24, {"Облачно, дождь", "Cloudy, rain", "Bewölkt, Regen", "Nuboso con lluvia"}, "rain"},
  {25, 26, {"Дождь", "Rain", "Regen", "Lluvia"}, "rain"},
  {33, 34, {"Облачно, снег", "Cloudy, snow", "Bewölkt, Schnee", "Nuboso con nieve"}, "snow"},
  {35, 36, {"Снег", "Snow", "Schnee", "Nieve"}, "snow"},
  {43, 46, {"Небольшой дождь", "Light rain", "Leichter Regen", "Lluvia escasa"}, "rain"},
  {51, 54, {"Гроза", "Thunderstorm", "Gewitter", "Tormenta"}, "storm"},
  {61, 64, {"Гроза, небольшой дождь", "Storm, light rain", "Gewitter, etwas Regen", "Tormenta, lluvia escasa"}, "storm"},
  {71, 74, {"Небольшой снег", "Light snow", "Leichter Schnee", "Nieve escasa"}, "snow"},
  {81, 81, {"Туман", "Fog", "Nebel", "Niebla"}, "fog"},
  {82, 82, {"Дымка", "Mist", "Dunst", "Bruma"}, "fog"},
  {83, 83, {"Пыльная мгла", "Dust haze", "Staubdunst", "Calima"}, "fog"},
};
const char* skyName(int code) {
  for (auto& s : SKY) if (code >= s.from && code <= s.to) return s.desc[cfg.lang];
  return "";
}

// "14n" -> sky code (0 = unknown) + icon (sun|moon|partly|partly_n|cloud|rain|storm|snow|fog). False if empty.
bool skyOf(const char* v, int& sky, String& icon) {
  if (!v || !*v) return false;
  int code = atoi(v);
  bool night = strchr(v, 'n') != nullptr;
  sky = 0;
  icon = "cloud";
  for (auto& s : SKY)
    if (code >= s.from && code <= s.to) { sky = code; icon = s.icon; break; }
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
static const char* const HOLIDAYS[][4] = {  // ru, en, de, es
  {"Новый год", "New Year's Day", "Neujahr", "Año Nuevo"},
  {"День волхвов", "Epiphany", "Heilige Drei Könige", "Día de Reyes"},
  {"Карнавал", "Carnival", "Karneval", "Martes de Antroxu"},
  {"Чистый четверг", "Maundy Thursday", "Gründonnerstag", "Jueves Santo"},
  {"Страстная пятница", "Good Friday", "Karfreitag", "Viernes Santo"},
  {"День труда", "Labour Day", "Tag der Arbeit", "Día del Trabajo"},
  {"День святого Петра", "St Peter's Day", "Peter und Paul", "San Pedro"},
  {"Успение", "Assumption Day", "Mariä Himmelfahrt", "Asunción"},
  {"День Астурии", "Asturias Day", "Tag Asturiens", "Día de Asturias"},
  {"День Испании", "National Day", "Nationalfeiertag", "Fiesta Nacional"},
  {"День всех святых", "All Saints' Day", "Allerheiligen", "Todos los Santos"},
  {"День Конституции", "Constitution Day", "Tag der Verfassung", "Constitución"},
  {"Непорочное зачатие", "Inmaculada", "Mariä Empfängnis", "Inmaculada"},
  {"Рождество", "Christmas Day", "Weihnachten", "Navidad"},
};
void holidaysOfYear(int y, std::vector<Holiday>& out) {
  auto add = [&](long z, int n) { out.push_back({isoFromDays(z), n}); };
  auto fixed = [&](int m, int d, int n) { add(daysFromCivil(y, m, d), n); };
  // Easter Sunday (anonymous Gregorian algorithm).
  int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3;
  int h = (19 * a + b - d - g + 15) % 30, i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
  int m = (a + 11 * h + 22 * l) / 451;
  int em = (h + l - 7 * m + 114) / 31, ed = (h + l - 7 * m + 114) % 31 + 1;
  long easter = daysFromCivil(y, em, ed);
  fixed(1, 1, 0);
  fixed(1, 6, 1);
  add(easter - 47, 2);  // Gijón local
  add(easter - 3, 3);
  add(easter - 2, 4);
  fixed(5, 1, 5);
  fixed(6, 29, 6);  // Gijón local
  fixed(8, 15, 7);
  fixed(9, 8, 8);
  fixed(10, 12, 9);
  fixed(11, 1, 10);
  fixed(12, 6, 11);
  fixed(12, 8, 12);
  fixed(12, 25, 13);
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
int httpsGetOnce(const String& url, const char* apiKey, F body) {
  WiFiClientSecure tls;
  WiFiClient plain;  // for a user's own http:// feed
  tls.setInsecure();
  bool secure = !url.startsWith("http://");
  HTTPClient http;
  http.useHTTP10(true);  // no chunked encoding: the stream is the plain body
  http.setTimeout(15000);
  http.setConnectTimeout(10000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent("Mozilla/5.0 (SmallTV Graphite)");
  if (!http.begin(secure ? static_cast<WiFiClient&>(tls) : plain, url)) return -100;
  if (apiKey && *apiKey) http.addHeader("api_key", apiKey);
  int code = http.GET();
  if (code < 0) {  // keep the TLS reason and the memory picture for the error line
    char e[64];
    tlsErr = secure && tls.lastError(e, sizeof e) ? String(e) : String();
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
// A dropped packet or a short memory squeeze breaks a TLS handshake now and then: try once more.
template <typename F>
int httpsGet(const String& url, const char* apiKey, F body) {
  int code = httpsGetOnce(url, apiKey, body);
  if (code >= 0 || code == -100) return code;
  vTaskDelay(pdMS_TO_TICKS(2000));
  return httpsGetOnce(url, apiKey, body);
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
  int sky = 0, todaySky = 0;                   // AEMET sky codes: now, whole day
  String icon = "cloud", todayIcon = "cloud";
  int rainMode = 0;                            // 0 none, 1 from rainHour, 2 until rainHour, 3 all day
  String rainKind, rainHour;                   // rain|snow|storm, "15"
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
    int sky = 0;
    String icon;
    JsonVariantConst sv = k == idx ? dayPeriodAt(d["estadoCielo"], hour) : dayPeriod(d["estadoCielo"]);
    skyOf(sv.is<int>() ? String(sv.as<int>()).c_str() : jstr(sv), sky, icon);
    if (icon == "moon") icon = "sun";
    if (icon == "partly_n") icon = "partly";
    int mx = lroundf(jnum(d["temperatura"]["maxima"], 0)), mn = lroundf(jnum(d["temperatura"]["minima"], 0));
    if (k == idx) {
      w.todayIcon = icon;
      w.todaySky = sky;
      w.max = mx;
      w.min = mn;
      float p = jnum(dayPeriodAt(d["probPrecipitacion"], hour));
      w.pop = isnan(p) ? -1 : lroundf(p);
    } else {
      Day day;
      day.dow = weekdayOf(String(jstr(d["fecha"])).substring(0, 10));
      day.icon = icon;
      day.max = mx;
      day.min = mn;
      w.days.push_back(day);
    }
  }
  if (!dias.size()) err = "AEMET daily: empty";
  return dias.size() > 0;
}

// Rain line for the next 12 hours from a sorted list of hours, the current one first.
struct RainHour { String key, hh; bool wet, snow, storm; };
void rainFromHours(Weather& w, std::vector<RainHour>& hours) {
  if (hours.size() > 12) hours.resize(12);
  auto kind = [](const RainHour& h) { return String(h.snow ? "snow" : h.storm ? "storm" : "rain"); };
  if (!hours.empty() && hours[0].wet) {
    w.rainKind = kind(hours[0]);
    w.rainMode = 3;
    for (auto& h : hours) if (!h.wet) { w.rainMode = 2; w.rainHour = h.hh; break; }
  } else {
    for (auto& h : hours)
      if (h.wet) { w.rainKind = kind(h); w.rainMode = 1; w.rainHour = h.hh; break; }
  }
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
  std::vector<RainHour> hours;
  auto at = [](JsonArrayConst arr, const char* p) -> JsonVariantConst {
    for (JsonVariantConst x : arr) if (!strcmp(jstr(x["periodo"]), p)) return x["value"];
    return JsonVariantConst();
  };
  for (JsonVariantConst d : doc[0]["prediccion"]["dia"].as<JsonArrayConst>()) {
    String date = String(jstr(d["fecha"])).substring(0, 10);
    if (date == today) {
      int sky = 0;
      String icon;
      if (skyOf(jstr(at(d["estadoCielo"], hh)), sky, icon) && sky) { w.icon = icon; w.sky = sky; }
      float t = jnum(at(d["temperatura"], hh)), hu = jnum(at(d["humedadRelativa"], hh));
      if (!isnan(t)) { w.t = lroundf(t); w.ok = true; }
      if (!isnan(hu)) w.hum = lroundf(hu);
    }
    for (JsonVariantConst p : d["precipitacion"].as<JsonArrayConst>()) {
      const char* per = jstr(p["periodo"]);
      String key = date + " " + per;
      if (key < cur) continue;
      float rain = jnum(p["value"], 0), snow = jnum(at(d["nieve"], per), 0);
      int sky = 0;
      String icon;
      skyOf(jstr(at(d["estadoCielo"], per)), sky, icon);
      hours.push_back({key, per, rain + snow > 0.07f, snow > 0, icon == "storm"});
    }
  }
  std::sort(hours.begin(), hours.end(), [](const RainHour& a, const RainHour& b) { return a.key < b.key; });
  rainFromHours(w, hours);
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

// ---------- Open-Meteo: stands in while AEMET does not answer (no key needed) ----------
int skyFromWmo(int c) {  // WMO weather code -> AEMET sky code
  if (c <= 0) return 11;
  if (c == 1) return 12;
  if (c == 2) return 13;
  if (c == 3) return 16;
  if (c <= 48) return 81;                                      // fog
  if (c <= 57 || c == 61 || c == 80) return 43;                // drizzle, light rain
  if (c == 71 || c == 77 || c == 85) return 71;                // light snow
  if ((c >= 73 && c <= 75) || c == 86) return 35;              // snow
  if (c >= 95) return 51;                                      // storm
  return 25;                                                   // rain
}

String urlEncode(const String& s) {
  String o;
  char b[4];
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
    else { snprintf(b, sizeof b, "%%%02X", c); o += b; }
  }
  return o;
}

// Everything in one request: now, rain hours, today and four more days. The place is found by the town name.
bool fetchOpenMeteo(Weather& w, const String& city, const String& today, String& err) {
  static String placeFor;
  static float lat = 0, lon = 0;
  if (!city.length()) { err = "Open-Meteo: no town"; return false; }
  if (placeFor != city) {
    JsonDocument doc;
    bool parsed = false;
    int code = httpsGet("https://geocoding-api.open-meteo.com/v1/search?count=1&countryCode=ES&name=" + urlEncode(city), nullptr,
                        [&](Stream& s) { parsed = !deserializeJson(doc, s); });
    if (code != 200 || !parsed) { err = code != 200 ? httpErr("Open-Meteo", code) : String("Open-Meteo: bad JSON"); return false; }
    JsonVariantConst r = doc["results"][0];
    if (r["latitude"].isNull() || r["longitude"].isNull()) { err = "Open-Meteo: town not found"; return false; }
    lat = r["latitude"].as<float>();
    lon = r["longitude"].as<float>();
    placeFor = city;
  }
  JsonDocument doc;
  bool parsed = false;
  int code = httpsGet("https://api.open-meteo.com/v1/forecast?latitude=" + String(lat, 3) + "&longitude=" + String(lon, 3) +
                          "&timezone=auto&forecast_days=5&forecast_hours=13&current=temperature_2m,relative_humidity_2m,weather_code,is_day"
                          "&hourly=weather_code,precipitation&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max",
                      nullptr, [&](Stream& s) { parsed = !deserializeJson(doc, s); });
  if (code != 200 || !parsed) { err = code != 200 ? httpErr("Open-Meteo", code) : String("Open-Meteo: bad JSON"); return false; }

  JsonVariantConst cur = doc["current"], dy = doc["daily"], hr = doc["hourly"];
  auto sky = [](int wmo, bool night, int& code, String& icon) {
    code = skyFromWmo(wmo);
    skyOf((String(code) + (night ? "n" : "")).c_str(), code, icon);
  };
  if (!cur["temperature_2m"].isNull()) {
    w.t = lroundf(cur["temperature_2m"].as<float>());
    w.hum = cur["relative_humidity_2m"] | -1;
    w.ok = true;
  }
  if (!cur["weather_code"].isNull()) sky(cur["weather_code"].as<int>(), (cur["is_day"] | 1) == 0, w.sky, w.icon);

  bool gotToday = false;
  int n = dy["time"].size();
  for (int i = 0; i < n; i++) {
    String date = jstr(dy["time"][i]);
    if (date < today) continue;
    int c = 0;
    String icon;
    sky(dy["weather_code"][i] | 3, false, c, icon);
    int mx = lroundf(jnum(dy["temperature_2m_max"][i], 0)), mn = lroundf(jnum(dy["temperature_2m_min"][i], 0));
    if (date == today) {
      gotToday = true;
      w.todaySky = c;
      w.todayIcon = icon;
      w.max = mx;
      w.min = mn;
      w.pop = dy["precipitation_probability_max"][i] | -1;
    } else {
      Day d;
      d.icon = icon;
      d.dow = weekdayOf(date);
      d.max = mx;
      d.min = mn;
      w.days.push_back(d);
    }
  }
  if (!gotToday) { err = "Open-Meteo: empty"; return false; }

  // "precipitation" is the sum of the hour that ends at the given time, so the next value is this hour's rain.
  std::vector<RainHour> hours;
  int m = hr["time"].size();
  for (int i = 0; i + 1 < m; i++) {
    String key = jstr(hr["time"][i]);
    int c = skyFromWmo(hr["weather_code"][i] | 3);
    hours.push_back({key, key.substring(11, 13), jnum(hr["precipitation"][i + 1], 0) > 0.05f, c == 71 || c == 35, c == 51});
  }
  rainFromHours(w, hours);
  return true;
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

// Phenomenon name by its AEMET code; `raw` (Spanish) for a code we do not know.
String phenomenon(const String& code, const String& raw) {
  static const char* const T[][5] = {  // code, ru, en, de, es
    {"CO", "Волнение моря", "Coastal warning", "Küstenwarnung", "Fenómenos costeros"},
    {"VI", "Ветер", "Wind", "Wind", "Viento"},
    {"PR", "Дождь", "Rain", "Regen", "Lluvia"},
    {"TO", "Грозы", "Thunderstorms", "Gewitter", "Tormentas"},
    {"NE", "Снегопад", "Snowfall", "Schneefall", "Nevadas"},
    {"AT", "Жара", "Heat", "Hitze", "Calor"},
    {"BT", "Мороз", "Severe cold", "Frost", "Frío intenso"},
    {"NI", "Туман", "Fog", "Nebel", "Niebla"},
    {"PO", "Пыль", "Airborne dust", "Staub", "Polvo"},
    {"GA", "Галерна", "Galerna", "Galerna", "Galerna"},
    {"AV", "Лавины", "Avalanches", "Lawinen", "Aludes"},
    {"RI", "Пожароопасность", "Wildfire risk", "Waldbrandgefahr", "Riesgo de incendio"},
  };
  for (auto& p : T) if (code == p[0]) return p[1 + cfg.lang];
  return raw;
}

bool fetchAlerts(std::vector<Alert>& out, String& err) {
  String datos;
  if (!aemetDatos("/avisos_cap/ultimoelaborado/area/" + ac.area, datos, err)) return false;
  struct Raw { Alert a; };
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
      r.a.code = fen.substring(0, 2);
      r.a.ph = fen.substring(fen.indexOf(';') + 1);
      list.push_back(r);
    }
  });
  if (code != 200 || !readOk) { err = code != 200 ? httpErr("AEMET avisos", code) : String("AEMET avisos: read failed"); return false; }
  std::sort(list.begin(), list.end(), [](const Raw& x, const Raw& y) { return x.a.from < y.a.from || (x.a.from == y.a.from && x.a.lvl > y.a.lvl); });
  // Merge overlapping or back-to-back periods of one phenomenon: highest level, widest window.
  std::vector<Raw> merged;
  for (auto& r : list) {
    Raw* prev = nullptr;
    for (auto& m : merged) if (m.a.code == r.a.code && r.a.from <= m.a.to + 60) { prev = &m; break; }
    if (prev) { prev->a.to = max(prev->a.to, r.a.to); prev->a.lvl = max(prev->a.lvl, r.a.lvl); }
    else merged.push_back(r);
  }
  std::sort(merged.begin(), merged.end(), [](const Raw& x, const Raw& y) { return x.a.lvl > y.a.lvl || (x.a.lvl == y.a.lvl && x.a.from < y.a.from); });
  out.clear();
  for (auto& m : merged) if (out.size() < 3) out.push_back(m.a);
  return true;
}

// ---------- Exchange rates ----------
// Every currency is kept as its value in US dollars, so any pair is one division.
struct Currency { const char* code; const char* gecko; };  // gecko: CoinGecko id, nullptr for money
static const Currency CUR[] = {
  {"EUR", nullptr}, {"USD", nullptr}, {"GBP", nullptr}, {"CHF", nullptr}, {"RUB", nullptr}, {"UAH", nullptr}, {"BYN", nullptr},
  {"KZT", nullptr}, {"GEL", nullptr}, {"AMD", nullptr}, {"AZN", nullptr}, {"UZS", nullptr}, {"TRY", nullptr}, {"PLN", nullptr},
  {"CZK", nullptr}, {"HUF", nullptr}, {"RON", nullptr}, {"SEK", nullptr}, {"NOK", nullptr}, {"DKK", nullptr}, {"RSD", nullptr},
  {"ILS", nullptr}, {"AED", nullptr}, {"CNY", nullptr}, {"JPY", nullptr}, {"KRW", nullptr}, {"INR", nullptr}, {"THB", nullptr},
  {"CAD", nullptr}, {"AUD", nullptr}, {"BRL", nullptr}, {"MXN", nullptr}, {"ARS", nullptr}, {"COP", nullptr},
  {"BTC", "bitcoin"}, {"ETH", "ethereum"}, {"SOL", "solana"}, {"TON", "the-open-network"}, {"XRP", "ripple"},
  {"BNB", "binancecoin"}, {"LTC", "litecoin"}, {"DOGE", "dogecoin"},
};
static const int N_CUR = sizeof(CUR) / sizeof(CUR[0]);
static const int N_PAIRS = 4;
int curIndex(const String& code) {
  for (int i = 0; i < N_CUR; i++) if (code == CUR[i].code) return i;
  return -1;
}
// cfg.pairs is "EUR/USD,EUR/RUB,,BTC/USD": row `n` -> currency indexes; false for an empty row.
bool pairAt(const String& pairs, int n, int& base, int& quote) {
  base = quote = -1;
  int a = 0;
  while (n-- > 0) {
    a = pairs.indexOf(',', a);
    if (a < 0) return false;
    a++;
  }
  int b = pairs.indexOf(',', a);
  String p = pairs.substring(a, b < 0 ? pairs.length() : b);
  int s = p.indexOf('/');
  if (s < 0) return false;
  base = curIndex(p.substring(0, s));
  quote = curIndex(p.substring(s + 1));
  return base >= 0 && quote >= 0 && base != quote;
}
bool usesCur(const String& pairs, int cur) {
  for (int n = 0, b, q; n < N_PAIRS; n++) if (pairAt(pairs, n, b, q) && (b == cur || q == cur)) return true;
  return false;
}
bool usesCrypto(const String& pairs) {
  for (int i = 0; i < N_CUR; i++) if (CUR[i].gecko && usesCur(pairs, i)) return true;
  return false;
}

// Money: EUR based table from open.er-api.com (free, updated daily).
bool fetchFiat(float* usd, String& err) {
  JsonDocument f;
  for (auto& c : CUR) if (!c.gecko) f["rates"][c.code] = true;
  JsonDocument d;
  bool parsed = false;
  int code = httpsGet("https://open.er-api.com/v6/latest/EUR", nullptr, [&](Stream& s) { parsed = !deserializeJson(d, s, DeserializationOption::Filter(f)); });
  float eurUsd = d["rates"]["USD"] | 0.f;
  if (code != 200 || !parsed || eurUsd <= 0) { err = httpErr(L("Курсы", "Rates", "Kurse", "Divisas"), code); return false; }
  for (int i = 0; i < N_CUR; i++) {
    if (CUR[i].gecko) continue;
    float v = d["rates"][CUR[i].code] | 0.f;
    if (v > 0) usd[i] = eurUsd / v;
  }
  return true;
}

// Crypto used in the pairs, with the 24 h change (CoinGecko); Coinbase (price only) as a fallback.
bool fetchCrypto(const String& pairs, float* usd, float* chg, String& err) {
  String ids;
  for (int i = 0; i < N_CUR; i++)
    if (CUR[i].gecko && usesCur(pairs, i)) ids += (ids.length() ? "," : "") + String(CUR[i].gecko);
  JsonDocument d;
  int code = httpsGet("https://api.coingecko.com/api/v3/simple/price?ids=" + ids + "&vs_currencies=usd&include_24hr_change=true", nullptr,
                      [&](Stream& s) { deserializeJson(d, s); });
  bool all = true;
  for (int i = 0; i < N_CUR; i++) {
    if (!CUR[i].gecko || !usesCur(pairs, i)) continue;
    float v = d[CUR[i].gecko]["usd"] | 0.f;
    if (code == 200 && v > 0) {
      usd[i] = v;
      chg[i] = d[CUR[i].gecko]["usd_24h_change"] | NAN;
      continue;
    }
    JsonDocument c;
    int code2 = httpsGet(String("https://api.coinbase.com/v2/prices/") + CUR[i].code + "-USD/spot", nullptr, [&](Stream& s) { deserializeJson(c, s); });
    v = atof(jstr(c["data"]["amount"]));
    if (code2 == 200 && v > 0) { usd[i] = v; chg[i] = NAN; }
    else { all = false; err = httpErr(CUR[i].code, code2); }
  }
  return all;
}

// ---------- RSS news ----------
struct Feed { const char* src; const char* url; uint8_t group; };
// Feed groups in the settings page: language + topic.
static const char* const FEED_GROUPS[] = {"Русский: зарубежные", "Русский: российские", "Русский: технологии", "English", "Deutsch", "Español"};
static const uint8_t FEED_GROUP_LANG[] = {0, 0, 0, 1, 2, 3};
static const int N_GROUPS = sizeof(FEED_GROUPS) / sizeof(FEED_GROUPS[0]);
// Index = bit in cfg.newsMask; append new feeds at the end so saved choices keep their meaning.
static const Feed FEEDS[] = {
  {"DW", "https://rss.dw.com/xml/rss-ru-news", 0},
  {"BBC", "https://feeds.bbci.co.uk/russian/rss.xml", 0},
  {"Свобода", "https://www.svoboda.org/api/", 0},
  {"Euronews", "https://ru.euronews.com/rss", 0},
  {"ТАСС", "https://tass.ru/rss/v2.xml", 1},
  {"Интерфакс", "https://www.interfax.ru/rss", 1},
  {"Lenta.ru", "https://lenta.ru/rss/news", 1},
  {"Коммерсантъ", "https://www.kommersant.ru/rss/news.xml", 1},
  {"Ведомости", "https://www.vedomosti.ru/rss/news", 1},
  {"Хабр", "https://habr.com/ru/rss/news/", 2},
  {"3DNews", "https://3dnews.ru/news/rss/", 2},
  {"iXBT", "https://www.ixbt.com/export/news/rss.xml", 2},
  {"BBC News", "https://feeds.bbci.co.uk/news/world/rss.xml", 3},
  {"DW News", "https://rss.dw.com/xml/rss-en-world", 3},
  {"The Guardian", "https://www.theguardian.com/world/rss", 3},
  {"Al Jazeera", "https://www.aljazeera.com/xml/rss/all.xml", 3},
  {"Tagesschau", "https://www.tagesschau.de/index~rss2.xml", 4},
  {"DW Deutsch", "https://rss.dw.com/xml/rss-de-top", 4},
  {"Spiegel", "https://www.spiegel.de/schlagzeilen/index.rss", 4},
  {"heise", "https://www.heise.de/rss/heise.rdf", 4},
  {"BBC Mundo", "https://feeds.bbci.co.uk/mundo/rss.xml", 5},
  {"El País", "https://feeds.elpais.com/mrss-s/pages/ep/site/elpais.com/portada", 5},
  {"El Mundo", "https://e00-elmundo.uecdn.es/elmundo/rss/portada.xml", 5},
  {"El Comercio", "https://www.elcomercio.es/rss/2.0/?section=gijon", 5},
};
static const int N_FEEDS = sizeof(FEEDS) / sizeof(FEEDS[0]);

// Fold characters the fonts do not have: exotic spaces -> ' ', soft hyphens, zero-width marks and
// emoji -> nothing, non-breaking hyphen -> '-'.
String foldText(const String& in) {
  String o;
  o.reserve(in.length());
  for (size_t i = 0; i < in.length();) {
    uint8_t c = in[i];
    size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
    uint32_t cp = c;
    if (n == 2) cp = (c & 0x1F) << 6 | (in[i + 1] & 0x3F);
    if (n == 3 && i + 2 < in.length()) cp = (c & 0x0F) << 12 | (in[i + 1] & 0x3F) << 6 | (in[i + 2] & 0x3F);
    if (n == 4) cp = 0x10000;
    if (cp == 0xA0 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x2028 || cp == 0x2029) {
      if (o.length() && o[o.length() - 1] != ' ') o += ' ';
    } else if (cp == 0x2010 || cp == 0x2011) {
      o += '-';
    } else if (cp == ' ' && o.length() && o[o.length() - 1] == ' ') {
    } else if (cp != 0xAD && !(cp >= 0x200B && cp <= 0x200F) && cp != 0xFEFF && cp != 0xFE0F && cp < 0x10000) {
      for (size_t k = 0; k < n && i + k < in.length(); k++) o += in[i + k];
    }
    i += n;
  }
  o.trim();
  return o;
}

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
          else if (cp < 0x10000) { o += (char)(0xE0 | cp >> 12); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
        }
        i = e;
        continue;
      }
    }
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (c == ' ' && o.length() && o[o.length() - 1] == ' ') continue;
    o += c;
  }
  return foldText(o);
}

// Streams the feed and keeps only <title> and <pubDate> of each <item>: some feeds carry the whole
// article in every item (20-40 KB each), which must never be buffered.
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
  else if (out.size() == before) err = src + L(": нет новостей", ": no news", ": keine Meldungen", ": sin noticias");
  return out.size() > before;
}

// Freshest items from the chosen feeds (bits of `mask` plus an optional own feed), alternating
// outlets, at most `n`.
bool fetchNews(std::vector<News>& out, size_t n, uint32_t mask, const String& ownName, const String& ownUrl, String& err) {
  std::vector<std::pair<String, String>> feeds;
  for (int i = 0; i < N_FEEDS; i++) if (mask & (1UL << i)) feeds.push_back({FEEDS[i].src, FEEDS[i].url});
  if (ownUrl.startsWith("http")) feeds.push_back({ownName.length() ? ownName : String("RSS"), ownUrl});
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
