// Morning brief: Claude writes 2-3 sentences about the day from weather, warnings, holidays and news.
// Also translates AEMET warning texts to Russian.
import fs from "node:fs";
import Anthropic from "@anthropic-ai/sdk";
import { z } from "zod";
import { zodOutputFormat } from "@anthropic-ai/sdk/helpers/zod";

const SYSTEM = `Ты пишешь утреннюю сводку для маленького экрана настольных часов (240×240 пикселей).
Читатель — русскоязычный житель города {CITY} в Испании. Приветствие уже есть в заголовке экрана, не здоровайся.
По данным ниже напиши 2–3 коротких предложения, СТРОГО не больше 180 символов вместе с пробелами
(на экране помещается только 8 коротких строк): погода на день (температура от и до, дождь — только если будет),
предупреждение AEMET одной фразой, если есть, праздник, если есть, и одна главная новость в мире в 5–8 словах.
Пример длины и тона: «До 17°, облачно, дождя не будет. Жёлтое предупреждение: волны до 4 м до 18:00. В мире: ЕС согласовал новые санкции против Ирана.»
Пиши живо и по делу, как заботливый помощник. Не выдумывай ничего, чего нет в данных.
Без эмодзи, без markdown, без кавычек вокруг всего текста.`;

const ALERT_SYSTEM = `Переведи тексты метеопредупреждений AEMET с испанского на русский для экрана часов.
Каждый перевод — коротко, до 90 символов, единицы как в оригинале (км/ч, м). Поле i копируй без изменений.`;
const AlertTr = z.object({ items: z.array(z.object({ i: z.number(), ru: z.string() })) });

// Keep only characters the clock's fonts have.
export function fit(s) {
  return s
    .replace(/[‐‑‒]/g, "-")
    .replace(/[^\x20-\x7EА-яЁё°·«»—–…№’“”€áéíóúñüÁÉÍÓÚÑÜ¿¡çàèòï]/g, "")
    .replace(/\s+/g, " ")
    .trim();
}

export class Brief {
  constructor({ apiKey, model, file, city }) {
    this.client = apiKey ? new Anthropic({ apiKey }) : null;
    this.model = model;
    this.file = file;
    this.city = city;
    this.tr = new Map(); // Spanish warning text -> Russian
    try { this.last = JSON.parse(fs.readFileSync(file, "utf8")); } catch { this.last = null; }
  }

  forDay(day) { return this.last?.date === day ? this.last : null; }

  async make(day, facts) {
    if (!this.client) throw new Error("no ANTHROPIC_API_KEY");
    const res = await this.client.messages.create({
      model: this.model,
      max_tokens: 1000,
      output_config: { effort: "low" },
      system: SYSTEM.replace("{CITY}", this.city),
      messages: [{ role: "user", content: JSON.stringify(facts) }],
    });
    let text = fit(res.content.filter((b) => b.type === "text").map((b) => b.text).join(" "));
    if (!text) throw new Error(`empty brief, stop_reason=${res.stop_reason}`);
    if (text.length > 200) {
      // Too long for the screen: one round of shortening.
      const short = await this.client.messages.create({
        model: this.model,
        max_tokens: 600,
        output_config: { effort: "low" },
        system: "Сократи текст до 180 символов, сохранив самое важное. Верни только текст.",
        messages: [{ role: "user", content: text }],
      });
      const t2 = fit(short.content.filter((b) => b.type === "text").map((b) => b.text).join(" "));
      if (t2 && t2.length < text.length) text = t2;
    }
    this.last = { date: day, text, at: Math.floor(Date.now() / 1000) };
    fs.writeFileSync(this.file, JSON.stringify(this.last));
    return this.last;
  }

  // Russian texts for warnings (cached); falls back to the Spanish original.
  async translate(texts) {
    const todo = [...new Set(texts.filter((t) => t && !this.tr.has(t)))];
    if (todo.length && this.client) {
      try {
        const res = await this.client.messages.parse({
          model: this.model,
          max_tokens: 2000,
          output_config: { effort: "low", format: zodOutputFormat(AlertTr) },
          system: ALERT_SYSTEM,
          messages: [{ role: "user", content: JSON.stringify(todo.map((es, i) => ({ i, es }))) }],
        });
        for (const it of res.parsed_output?.items ?? []) if (todo[it.i]) this.tr.set(todo[it.i], fit(it.ru));
      } catch (e) {
        console.warn(`[alerts] translate: ${e.message}`);
      }
    }
    return texts.map((t) => this.tr.get(t) ?? fit(t));
  }
}
