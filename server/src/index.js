// SmallTV Graphite backend: one small JSON for the clock with weather, warnings, holidays,
// the morning brief and news.
//   GET /api/v1/screen?token=...   -> { ts, w, news, wAt, al, hol, brief }
//   GET /health                    -> ok
import http from "node:http";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { getWeather, madrid } from "./aemet.js";
import { getAlerts } from "./alerts.js";
import { Holidays } from "./holidays.js";
import { Brief } from "./brief.js";
import { NewsService, DEFAULT_FEEDS } from "./news.js";

const env = process.env;
const ROOT = path.join(path.dirname(fileURLToPath(import.meta.url)), "..");
const cfg = {
  port: Number(env.PORT || 4630),
  host: env.BIND_HOST || "127.0.0.1",
  token: env.DEVICE_TOKEN || "",
  aemetKey: env.AEMET_API_KEY || "",
  municipio: env.AEMET_MUNICIPIO || "33024", // Gijón
  station: env.AEMET_STATION ?? "1208H", // Gijón, Musel
  alertArea: env.AEMET_ALERT_AREA || "63", // Asturias
  alertZone: env.AEMET_ALERT_ZONE || "633302", // Litoral oriental asturiano (Gijón)
  city: env.CITY_NAME || "Gijón",
  weatherMin: Number(env.WEATHER_EVERY_MIN || 15),
  newsMin: Number(env.NEWS_EVERY_MIN || 30),
  briefAt: env.BRIEF_AT || "07:50", // generated a bit before the clock shows it at 8:00
  briefUntil: Number(env.BRIEF_UNTIL_H || 12),
};
const model = env.CLAUDE_MODEL || "claude-haiku-5-5";

const news = new NewsService({
  apiKey: env.ANTHROPIC_API_KEY,
  model,
  feeds: env.NEWS_FEEDS ? JSON.parse(env.NEWS_FEEDS) : DEFAULT_FEEDS,
  count: Number(env.NEWS_COUNT || 10),
});
const holidays = new Holidays({ region: env.HOLIDAY_REGION || "ES-AS", local: env.LOCAL_HOLIDAYS || "" });
const brief = new Brief({ apiKey: env.ANTHROPIC_API_KEY, model, file: path.join(ROOT, "brief.json"), city: cfg.city });

const state = { w: null, news: [], al: [], hol: [], wAt: 0, nAt: 0, errors: {} };

async function step(name, fn) {
  try {
    await fn();
    delete state.errors[name];
  } catch (e) {
    state.errors[name] = e.message;
    console.warn(`[${name}] ${e.message}`);
  }
}

const refreshWeather = () => step("weather", async () => {
  if (!cfg.aemetKey) throw new Error("AEMET_API_KEY is not set");
  state.w = await getWeather({ key: cfg.aemetKey, municipio: cfg.municipio, station: cfg.station, city: cfg.city });
  state.wAt = Date.now();
  console.log(`[weather] ${state.w.t}° ${state.w.desc} (${state.w.source})${state.w.rain ? " · " + state.w.rain.text : ""}`);
});

const refreshAlerts = () => step("alerts", async () => {
  if (!cfg.aemetKey) return;
  const list = (await getAlerts({ key: cfg.aemetKey, area: cfg.alertArea, zone: cfg.alertZone })).slice(0, 3);
  const ru = await brief.translate(list.map((a) => a.es));
  state.al = list.map((a, i) => ({ lvl: a.lvl, ph: a.ph, txt: ru[i], from: a.from, to: a.to }));
  console.log(`[alerts] ${state.al.length ? state.al.map((a) => `${a.ph} ${a.lvl}`).join(", ") : "none"}`);
});

const refreshHolidays = () => step("holidays", async () => {
  state.hol = await holidays.upcoming(madrid().day, 3);
});

const refreshNews = () => step("news", async () => {
  state.news = await news.get();
  state.nAt = Date.now();
  console.log(`[news] ${state.news.length} items, ${state.news.filter((n) => n.ru).length} in Russian`);
});

// ---------- Morning brief ----------
const LEVEL_RU = ["", "жёлтый", "оранжевый", "красный"];
const fmt = (ts, opts) => new Intl.DateTimeFormat("ru-RU", { timeZone: "Europe/Madrid", ...opts }).format(new Date(ts * 1000));
const daysBetween = (a, b) => Math.round((Date.parse(b) - Date.parse(a)) / 864e5);

function briefFacts(day) {
  const now = Math.floor(Date.now() / 1000);
  const w = state.w;
  return {
    date: fmt(now, { weekday: "long", day: "numeric", month: "long" }),
    weather: w && {
      city: w.city, now: w.t, desc: w.desc, min: w.min, max: w.max, windKmh: w.wind,
      rain: w.rain?.text ?? "дождя в ближайшие 12 часов не ожидается",
      tomorrow: w.days?.[0] && { desc_icon: w.days[0].icon, min: w.days[0].min, max: w.days[0].max },
    },
    aemetWarnings: state.al.map((a) => ({
      level: LEVEL_RU[a.lvl], what: a.ph, text: a.txt,
      from: fmt(a.from, { weekday: "short", hour: "2-digit", minute: "2-digit" }),
      to: fmt(a.to, { weekday: "short", hour: "2-digit", minute: "2-digit" }),
    })),
    holidays: state.hol
      .map((h) => ({ name: h.n, when: ["сегодня", "завтра"][daysBetween(day, h.d)] }))
      .filter((h) => h.when),
    worldNews: state.news.slice(0, 4).map((n) => n.t),
  };
}

let briefTriedAt = 0;
async function maybeBrief(force = false) {
  const { day, hour, minute } = madrid();
  const [bh, bm] = cfg.briefAt.split(":").map(Number);
  const inWindow = hour * 60 + minute >= bh * 60 + bm && hour < cfg.briefUntil;
  if (!force && (!inWindow || brief.forDay(day) || Date.now() - briefTriedAt < 10 * 60e3)) return;
  briefTriedAt = Date.now();
  await step("brief", async () => {
    // AEMET allows only a few calls a minute: refresh only when the data is not fresh already.
    if (Date.now() - state.wAt > 5 * 60e3) await Promise.all([refreshWeather(), refreshAlerts()]);
    await refreshHolidays();
    const b = await brief.make(day, briefFacts(day));
    console.log(`[brief] ${b.text}`);
  });
}

function payload() {
  const { day } = madrid();
  const b = brief.forDay(day);
  return {
    ts: Math.floor(Date.now() / 1000),
    w: state.w,
    news: state.news,
    wAt: Math.floor(state.wAt / 1000),
    al: state.al,
    hol: state.hol,
    brief: b ? { d: b.date, t: b.text } : null,
  };
}

const all = () => Promise.all([refreshWeather(), refreshAlerts(), refreshHolidays(), refreshNews()]);

if (process.argv.includes("--once")) {
  await all();
  if (process.argv.includes("--brief")) await maybeBrief(true);
  console.log(JSON.stringify({ ...payload(), errors: state.errors }, null, 2));
  process.exit(0);
}

await all();
setInterval(() => { refreshWeather(); refreshAlerts(); }, cfg.weatherMin * 60e3);
setInterval(refreshNews, cfg.newsMin * 60e3);
setInterval(refreshHolidays, 3600e3);
setInterval(() => maybeBrief(), 60e3);
maybeBrief();

http.createServer((req, res) => {
  const url = new URL(req.url, "http://x");
  if (url.pathname === "/health") {
    res.writeHead(200, { "content-type": "application/json" });
    return res.end(JSON.stringify({ ok: true, errors: state.errors, wAt: state.wAt, nAt: state.nAt, brief: brief.last?.date ?? null }));
  }
  if (url.pathname === "/api/v1/screen") {
    const given = url.searchParams.get("token") || req.headers["x-device-token"];
    if (cfg.token && given !== cfg.token) {
      res.writeHead(401);
      return res.end("unauthorized");
    }
    res.writeHead(200, { "content-type": "application/json; charset=utf-8", "cache-control": "no-store" });
    return res.end(JSON.stringify(payload()));
  }
  res.writeHead(404);
  res.end("not found");
}).listen(cfg.port, cfg.host, () => console.log(`[http] listening on ${cfg.host}:${cfg.port}`));
