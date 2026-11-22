// Top world news from RSS: Claude picks the most important stories and rewrites them in Russian.
import Anthropic from "@anthropic-ai/sdk";
import { z } from "zod";
import { zodOutputFormat } from "@anthropic-ai/sdk/helpers/zod";

export const DEFAULT_FEEDS = [
  { src: "BBC", url: "https://feeds.bbci.co.uk/news/world/rss.xml" },
  { src: "The Guardian", url: "https://www.theguardian.com/world/rss" },
  { src: "Al Jazeera", url: "https://www.aljazeera.com/xml/rss/all.xml" },
  { src: "El País", url: "https://feeds.elpais.com/mrss-s/pages/ep/site/elpais.com/section/internacional/portada" },
  { src: "Google News", url: "https://news.google.com/rss/headlines/section/topic/WORLD?hl=en-GB&gl=GB&ceid=GB:en" },
];

const ENTITIES = { amp: "&", lt: "<", gt: ">", quot: '"', apos: "'", nbsp: " " };
function clean(s = "") {
  return s
    .replace(/<!\[CDATA\[([\s\S]*?)\]\]>/g, "$1")
    .replace(/<[^>]+>/g, " ")
    .replace(/&(#x?[0-9a-f]+|\w+);/gi, (m, e) => {
      if (e[0] === "#") return String.fromCodePoint(e[1].toLowerCase() === "x" ? parseInt(e.slice(2), 16) : parseInt(e.slice(1), 10));
      return ENTITIES[e.toLowerCase()] ?? m;
    })
    .replace(/<[^>]+>/g, " ")
    .replace(/\s+/g, " ")
    .trim();
}
const tag = (xml, name) => xml.match(new RegExp(`<${name}[^>]*>([\\s\\S]*?)</${name}>`, "i"))?.[1] ?? "";

async function readFeed({ src, url }) {
  const r = await fetch(url, { headers: { "user-agent": "Mozilla/5.0 (SmallTV news)" }, signal: AbortSignal.timeout(15000) });
  if (!r.ok) throw new Error(`${src}: HTTP ${r.status}`);
  const xml = await r.text();
  return [...xml.matchAll(/<item[\s>][\s\S]*?<\/item>/gi)].map(([item]) => {
    let title = clean(tag(item, "title"));
    let source = src;
    // Google News titles end with " - Outlet".
    const gn = url.includes("news.google.com") && title.match(/^(.*) - ([^-]+)$/);
    if (gn) { title = gn[1].trim(); source = gn[2].trim(); }
    return {
      id: clean(tag(item, "guid")) || clean(tag(item, "link")) || title,
      title,
      desc: clean(tag(item, "description")).slice(0, 400),
      src: source,
      ts: Math.floor((Date.parse(clean(tag(item, "pubDate"))) || Date.now()) / 1000),
    };
  }).filter((x) => x.title);
}

// Take the freshest items, alternating between feeds so one outlet does not fill the screen.
function mix(lists, n, maxAgeH) {
  const cutoff = Date.now() / 1000 - maxAgeH * 3600;
  const queues = lists.map((l) => l.filter((x) => x.ts >= cutoff).sort((a, b) => b.ts - a.ts));
  const out = [], seen = new Set();
  while (out.length < n && queues.some((q) => q.length)) {
    for (const q of queues) {
      const it = q.shift();
      if (!it) continue;
      const key = it.title.toLowerCase().slice(0, 60);
      if (seen.has(key)) continue;
      seen.add(key);
      out.push(it);
      if (out.length >= n) break;
    }
  }
  return out.sort((a, b) => b.ts - a.ts);
}

const Selection = z.object({
  items: z.array(z.object({ id: z.string(), title: z.string(), summary: z.string() })),
});

const SYSTEM = `Ты выпускающий редактор мировой новостной ленты для экрана настольных часов (240×240 пикселей).
Читатель — русскоязычный житель Испании, хочет видеть главные события в мире за последние сутки.
Тебе дают список свежих новостей из разных изданий (на английском, испанском и других языках).
1. Выбери до {N} самых важных мировых новостей: крупные политические события, войны и переговоры,
   катастрофы, экономика с глобальными последствиями, важные научные и технологические события.
   Пропускай местную рутину, спорт (кроме исключительного), светскую хронику и колонки мнений.
2. Если несколько изданий пишут об одном событии, оставь одну новость.
3. Упорядочь по важности, самая важная первой.
4. Для каждой выбранной новости напиши:
   - title: заголовок на естественном русском, до 65 символов, без кавычек-«ёлочек» вокруг всего заголовка;
   - summary: одно короткое предложение с сутью, до 110 символов, не повторяющее заголовок.
Имена и названия — в принятой русской передаче. Не добавляй фактов, которых нет в исходном тексте.
Поле id копируй из исходной новости без изменений.`;

export class NewsService {
  constructor({ apiKey, model, feeds, count = 10, poolSize = 40, maxAgeH = 18 }) {
    this.client = apiKey ? new Anthropic({ apiKey }) : null;
    this.model = model;
    this.feeds = feeds;
    this.count = count;
    this.poolSize = poolSize;
    this.maxAgeH = maxAgeH;
    this.lastKey = "";
    this.lastResult = [];
  }

  async select(pool) {
    const input = pool.map((x) => ({ id: x.id, source: x.src, title: x.title, description: x.desc }));
    const res = await this.client.messages.parse({
      model: this.model,
      max_tokens: 8000,
      output_config: { effort: "low", format: zodOutputFormat(Selection) },
      system: SYSTEM.replace("{N}", String(this.count)),
      messages: [{ role: "user", content: JSON.stringify(input) }],
    });
    if (res.stop_reason === "refusal" || !res.parsed_output) {
      throw new Error(`selection failed: stop_reason=${res.stop_reason}`);
    }
    const byId = new Map(pool.map((x) => [x.id, x]));
    return res.parsed_output.items
      .filter((t) => byId.has(t.id))
      .slice(0, this.count)
      .map((t) => {
        const src = byId.get(t.id);
        return { t: t.title, s: t.summary, src: src.src, ts: src.ts, ru: true };
      });
  }

  async get() {
    const results = await Promise.allSettled(this.feeds.map(readFeed));
    const lists = results.map((r, i) => {
      if (r.status === "rejected") console.warn(`[news] ${this.feeds[i].src}: ${r.reason.message}`);
      return r.status === "fulfilled" ? r.value : [];
    });
    const pool = mix(lists, this.poolSize, this.maxAgeH);
    const key = pool.map((x) => x.id).sort().join("|");
    if (key === this.lastKey && this.lastResult.length) return this.lastResult;
    if (this.client && pool.length) {
      try {
        this.lastResult = await this.select(pool);
        this.lastKey = key;
        return this.lastResult;
      } catch (e) {
        console.warn(`[news] ${e.message}`);
        if (this.lastResult.length) return this.lastResult;
      }
    }
    // No API key or Claude failed: freshest items, untranslated.
    return pool.slice(0, this.count).map((x) => ({ t: x.title, s: "", src: x.src, ts: x.ts, ru: false }));
  }
}
