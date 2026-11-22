// SmallTV Graphite backend: one small JSON for the clock with weather and news.
//   GET /api/v1/screen?token=...   -> { ts, w: {...}, news: [...] }
//   GET /health                    -> ok
import http from "node:http";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { getWeather } from "./aemet.js";
import { NewsService, DEFAULT_FEEDS } from "./news.js";

const env = process.env;
const ROOT = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const cfg = {
  port: Number(env.PORT || 4630),
  host: env.BIND_HOST || "127.0.0.1",
  token: env.DEVICE_TOKEN || "",
  aemetKey: env.AEMET_API_KEY || "",
  municipio: env.AEMET_MUNICIPIO || "33024", // Gijón
  station: env.AEMET_STATION ?? "1208H", // Gijón, Musel
  city: env.CITY_NAME || "Gijón",
  weatherMin: Number(env.WEATHER_EVERY_MIN || 15),
  newsMin: Number(env.NEWS_EVERY_MIN || 30),
};

const news = new NewsService({
  apiKey: env.ANTHROPIC_API_KEY,
  model: env.CLAUDE_MODEL || "claude-haiku-5-5",
  feeds: env.NEWS_FEEDS ? JSON.parse(env.NEWS_FEEDS) : DEFAULT_FEEDS,
  cacheFile: path.join(ROOT, "translations.json"),
  count: Number(env.NEWS_COUNT || 10),
});

const state = { w: null, news: [], wAt: 0, nAt: 0, errors: {} };

async function refreshWeather() {
  if (!cfg.aemetKey) { state.errors.weather = "AEMET_API_KEY is not set"; return; }
  try {
    state.w = await getWeather({ key: cfg.aemetKey, municipio: cfg.municipio, station: cfg.station, city: cfg.city });
    state.wAt = Date.now();
    delete state.errors.weather;
    console.log(`[weather] ${state.w.t}° ${state.w.desc} (${state.w.source})`);
  } catch (e) {
    state.errors.weather = e.message;
    console.warn(`[weather] ${e.message}`);
  }
}

async function refreshNews() {
  try {
    state.news = await news.get();
    state.nAt = Date.now();
    delete state.errors.news;
    console.log(`[news] ${state.news.length} items, ${state.news.filter((n) => n.ru).length} in Russian`);
  } catch (e) {
    state.errors.news = e.message;
    console.warn(`[news] ${e.message}`);
  }
}

function payload() {
  return { ts: Math.floor(Date.now() / 1000), w: state.w, news: state.news, wAt: Math.floor(state.wAt / 1000) };
}

if (process.argv.includes("--once")) {
  await Promise.all([refreshWeather(), refreshNews()]);
  console.log(JSON.stringify({ ...payload(), errors: state.errors }, null, 2));
  process.exit(0);
}

await Promise.all([refreshWeather(), refreshNews()]);
setInterval(refreshWeather, cfg.weatherMin * 60e3);
setInterval(refreshNews, cfg.newsMin * 60e3);

http.createServer((req, res) => {
  const url = new URL(req.url, "http://x");
  if (url.pathname === "/health") {
    res.writeHead(200, { "content-type": "application/json" });
    return res.end(JSON.stringify({ ok: true, errors: state.errors, wAt: state.wAt, nAt: state.nAt }));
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
