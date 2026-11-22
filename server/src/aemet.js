// AEMET OpenData: municipality forecast (daily + hourly) and the latest station observation.
// Every AEMET call is two steps: the API answers with a "datos" URL, the data lives there
// (encoded as ISO-8859-15).

const BASE = "https://opendata.aemet.es/opendata/api";
const TZ = "Europe/Madrid";

const SKY = {
  11: ["Ясно", "clear"], 12: ["Малооблачно", "partly"], 13: ["Переменная облачность", "partly"],
  14: ["Облачно", "cloud"], 15: ["Сильная облачность", "cloud"], 16: ["Пасмурно", "cloud"],
  17: ["Высокая облачность", "partly"],
  23: ["Облачно, дождь", "rain"], 24: ["Облачно, дождь", "rain"], 25: ["Дождь", "rain"], 26: ["Дождь", "rain"],
  33: ["Облачно, снег", "snow"], 34: ["Облачно, снег", "snow"], 35: ["Снег", "snow"], 36: ["Снег", "snow"],
  43: ["Небольшой дождь", "rain"], 44: ["Небольшой дождь", "rain"], 45: ["Небольшой дождь", "rain"], 46: ["Небольшой дождь", "rain"],
  51: ["Гроза", "storm"], 52: ["Гроза", "storm"], 53: ["Гроза", "storm"], 54: ["Гроза", "storm"],
  61: ["Гроза, небольшой дождь", "storm"], 62: ["Гроза, небольшой дождь", "storm"],
  63: ["Гроза, небольшой дождь", "storm"], 64: ["Гроза, небольшой дождь", "storm"],
  71: ["Небольшой снег", "snow"], 72: ["Небольшой снег", "snow"], 73: ["Небольшой снег", "snow"], 74: ["Небольшой снег", "snow"],
  81: ["Туман", "fog"], 82: ["Дымка", "fog"], 83: ["Пыльная мгла", "fog"],
};
const DOW = ["Вс", "Пн", "Вт", "Ср", "Чт", "Пт", "Сб"];

// "14n" -> { desc, icon } where icon is one of sun|moon|partly|partly_n|cloud|rain|storm|snow|fog
export function sky(value) {
  const s = String(value ?? "");
  const night = s.endsWith("n");
  const [desc, kind] = SKY[parseInt(s, 10)] ?? ["", "cloud"];
  let icon = kind;
  if (kind === "clear") icon = night ? "moon" : "sun";
  if (kind === "partly") icon = night ? "partly_n" : "partly";
  return { desc, icon, night };
}

async function aemet(path, key) {
  const r = await fetch(`${BASE}${path}`, { headers: { api_key: key, accept: "application/json" } });
  const meta = await r.json().catch(() => ({}));
  if (!r.ok || !meta.datos) throw new Error(`AEMET ${path}: ${meta.estado ?? r.status} ${meta.descripcion ?? ""}`);
  const d = await fetch(meta.datos);
  if (!d.ok) throw new Error(`AEMET datos ${path}: ${d.status}`);
  const text = new TextDecoder("latin1").decode(await d.arrayBuffer());
  return JSON.parse(text);
}

// Local date (YYYY-MM-DD) and hour in Madrid for a JS Date.
export function madrid(date = new Date()) {
  const p = Object.fromEntries(new Intl.DateTimeFormat("en-CA", {
    timeZone: TZ, year: "numeric", month: "2-digit", day: "2-digit", hour: "2-digit", minute: "2-digit", hourCycle: "h23",
  }).formatToParts(date).map((x) => [x.type, x.value]));
  return { day: `${p.year}-${p.month}-${p.day}`, hour: parseInt(p.hour, 10), minute: parseInt(p.minute, 10) };
}

const num = (v) => (v === "" || v == null || Number.isNaN(Number(v)) ? null : Math.round(Number(v)));
const pick = (arr, periodo) => arr?.find((x) => x.periodo === periodo && x.value !== "") ?? arr?.find((x) => x.value !== "");

function hourlyNow(hourly, now) {
  const { day, hour } = madrid(now);
  const d = hourly?.[0]?.prediccion?.dia?.find((x) => x.fecha?.startsWith(day));
  if (!d) return null;
  const hh = String(hour).padStart(2, "0");
  const at = (arr) => arr?.find((x) => x.periodo === hh) ?? null;
  const skyNow = at(d.estadoCielo);
  const wind = d.vientoAndRachaMax?.find((x) => x.periodo === hh && x.velocidad);
  // Precipitation probability comes in 6-hour windows like "0814".
  const pop = d.probPrecipitacion?.find((x) => {
    const a = parseInt(x.periodo.slice(0, 2), 10), b = parseInt(x.periodo.slice(2), 10);
    return hour >= a && hour < (b || 24);
  });
  return {
    t: num(at(d.temperatura)?.value),
    feels: num(at(d.sensTermica)?.value),
    hum: num(at(d.humedadRelativa)?.value),
    wind: num(wind?.velocidad?.[0]),
    windDir: wind?.direccion?.[0] ?? null,
    pop: num(pop?.value),
    sky: skyNow ? sky(skyNow.value) : null,
    sunrise: d.orto ?? null,
    sunset: d.ocaso ?? null,
  };
}

// Rain in the next 12 hours from the hourly forecast:
//   { now: true, text: "Дождь до ~18:00" } or { now: false, text: "Дождь с ~15:00", kind }.
const mm = (v) => (v === "Ip" ? 0.05 : Number(v) || 0);
export function rainSoon(hourly, now = new Date()) {
  const { day, hour } = madrid(now);
  const cur = `${day} ${String(hour).padStart(2, "0")}`;
  const hours = [];
  for (const d of hourly?.[0]?.prediccion?.dia ?? []) {
    const date = d.fecha?.slice(0, 10);
    for (const p of d.precipitacion ?? []) {
      const snow = mm(d.nieve?.find((x) => x.periodo === p.periodo)?.value);
      const sk = sky(d.estadoCielo?.find((x) => x.periodo === p.periodo)?.value).icon;
      hours.push({ key: `${date} ${p.periodo}`, hh: p.periodo, wet: mm(p.value) + snow >= 0.1, snow: snow > 0, storm: sk === "storm" });
    }
  }
  hours.sort((a, b) => a.key.localeCompare(b.key));
  const next = hours.filter((h) => h.key >= cur).slice(0, 12);
  if (!next.length) return null;
  const word = (h) => (h.snow ? "Снег" : h.storm ? "Гроза" : "Дождь");
  const kind = (h) => (h.snow ? "snow" : h.storm ? "storm" : "rain");
  if (next[0].wet) {
    const dry = next.find((h) => !h.wet);
    return { now: true, kind: kind(next[0]), text: dry ? `${word(next[0])} до ~${dry.hh}:00` : `${word(next[0])} весь день` };
  }
  const first = next.find((h) => h.wet);
  if (!first) return null;
  return { now: false, kind: kind(first), text: `${word(first)} с ~${first.hh}:00` };
}

async function observation(station, key) {
  const obs = await aemet(`/observacion/convencional/datos/estacion/${station}`, key);
  const last = obs.filter((o) => o.ta != null).at(-1);
  if (!last) return null;
  return { t: num(last.ta), hum: num(last.hr), wind: last.vv != null ? Math.round(last.vv * 3.6) : null, at: last.fint };
}

export async function getWeather({ key, municipio, station, city }) {
  const now = new Date();
  const [daily, hourly, obs] = await Promise.all([
    aemet(`/prediccion/especifica/municipio/diaria/${municipio}`, key),
    aemet(`/prediccion/especifica/municipio/horaria/${municipio}`, key).catch(() => null),
    station ? observation(station, key).catch(() => null) : null,
  ]);
  const days = daily?.[0]?.prediccion?.dia ?? [];
  const { day } = madrid(now);
  const todayIdx = Math.max(0, days.findIndex((d) => d.fecha?.startsWith(day)));
  const today = days[todayIdx];
  const h = hourlyNow(hourly, now);

  const todaySky = sky(pick(today?.estadoCielo, "00-24")?.value);
  const nowSky = h?.sky ?? todaySky;
  const forecast = days.slice(todayIdx + 1, todayIdx + 5).map((d) => {
    const s = sky(pick(d.estadoCielo, "00-24")?.value);
    const dt = new Date(`${d.fecha.slice(0, 10)}T12:00:00Z`);
    return {
      d: DOW[dt.getUTCDay()],
      icon: s.icon === "moon" ? "sun" : s.icon === "partly_n" ? "partly" : s.icon,
      max: num(d.temperatura?.maxima),
      min: num(d.temperatura?.minima),
    };
  });

  return {
    city: city || daily?.[0]?.nombre || "",
    t: obs?.t ?? h?.t ?? num(today?.temperatura?.maxima),
    feels: h?.feels ?? null,
    icon: nowSky.icon,
    desc: nowSky.desc,
    min: num(today?.temperatura?.minima),
    max: num(today?.temperatura?.maxima),
    hum: obs?.hum ?? h?.hum ?? null,
    wind: obs?.wind ?? h?.wind ?? null,
    windDir: h?.windDir ?? null,
    pop: h?.pop ?? num(pick(today?.probPrecipitacion, "00-24")?.value),
    sunrise: h?.sunrise ?? null,
    sunset: h?.sunset ?? null,
    days: forecast,
    rain: hourly ? rainSoon(hourly, now) : null,
    source: obs ? "observation" : "forecast",
  };
}
