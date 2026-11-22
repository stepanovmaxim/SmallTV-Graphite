// Spanish news from RSS, translated and shortened into Russian with Claude.
import fs from "node:fs";
import Anthropic from "@anthropic-ai/sdk";
import { z } from "zod";
import { zodOutputFormat } from "@anthropic-ai/sdk/helpers/zod";

export const DEFAULT_FEEDS = [
  { src: "20minutos", url: "https://www.20minutos.es/rss/" },
  { src: "El País", url: "https://feeds.elpais.com/mrss-s/pages/ep/site/elpais.com/portada" },
  { src: "Europa Press", url: "https://www.europapress.es/rss/rss.aspx?ch=00066" },
  { src: "Asturias", url: "https://news.google.com/rss/search?q=Gij%C3%B3n+OR+Asturias+when:1d&hl=es&gl=ES&ceid=ES:es" },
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

const Translation = z.object({
  items: z.array(z.object({ id: z.string(), title: z.string(), summary: z.string() })),
});

const SYSTEM = `Ты редактор новостной ленты для маленького экрана настольных часов (240×240 пикселей).
Читатель — русскоязычный житель Хихона (Астурия, Испания).
Для каждой новости на испанском напиши:
- title: заголовок на естественном русском, до 65 символов, без кавычек-«ёлочек» вокруг всего заголовка;
- summary: одно короткое предложение с сутью, до 110 символов, не повторяющее заголовок. Если описания нет, перескажи заголовок другими словами.
Имена и названия — в принятой русской передаче (Хихон, Астурия, Овьедо, Санчес, Фейхоо, PSOE → ИСРП, PP → Народная партия).
Не добавляй фактов, которых нет в исходном тексте. Верни все id без изменений.`;

export class NewsService {
  constructor({ apiKey, model, feeds, cacheFile, count = 10, maxAgeH = 24 }) {
    this.client = apiKey ? new Anthropic({ apiKey }) : null;
    this.model = model;
    this.feeds = feeds;
    this.count = count;
    this.maxAgeH = maxAgeH;
    this.cacheFile = cacheFile;
    this.cache = {};
    try { this.cache = JSON.parse(fs.readFileSync(cacheFile, "utf8")); } catch { /* first run */ }
  }

  async translate(items) {
    const todo = items.filter((x) => !this.cache[x.id]);
    if (!todo.length || !this.client) return;
    const input = todo.map((x) => ({ id: x.id, title: x.title, description: x.desc }));
    const res = await this.client.messages.parse({
      model: this.model,
      max_tokens: 8000,
      output_config: { effort: "low", format: zodOutputFormat(Translation) },
      system: SYSTEM,
      messages: [{ role: "user", content: JSON.stringify(input) }],
    });
    if (res.stop_reason === "refusal" || !res.parsed_output) {
      throw new Error(`translation failed: stop_reason=${res.stop_reason}`);
    }
    const now = Date.now();
    for (const t of res.parsed_output.items) this.cache[t.id] = { title: t.title, summary: t.summary, at: now };
    // Forget translations older than three days.
    for (const [k, v] of Object.entries(this.cache)) if (now - v.at > 3 * 86400e3) delete this.cache[k];
    fs.writeFileSync(this.cacheFile, JSON.stringify(this.cache));
  }

  async get() {
    const results = await Promise.allSettled(this.feeds.map(readFeed));
    const lists = results.map((r, i) => {
      if (r.status === "rejected") console.warn(`[news] ${this.feeds[i].src}: ${r.reason.message}`);
      return r.status === "fulfilled" ? r.value : [];
    });
    const items = mix(lists, this.count, this.maxAgeH);
    try { await this.translate(items); } catch (e) { console.warn(`[news] ${e.message}`); }
    return items.map((x) => {
      const t = this.cache[x.id];
      return { t: t?.title ?? x.title, s: t?.summary ?? "", src: x.src, ts: x.ts, ru: Boolean(t) };
    });
  }
}
