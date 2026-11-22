// Public holidays: national + Asturias from Nager.Date, plus Gijón's two local days.
const RU = [
  [/año nuevo/i, "Новый год"], [/reyes|epifan/i, "День волхвов"], [/jueves santo/i, "Чистый четверг"],
  [/viernes santo/i, "Страстная пятница"], [/lunes de pascua/i, "Пасхальный понедельник"],
  [/trabajo/i, "День труда"], [/asunci/i, "Успение Богородицы"], [/d[ií]a de asturias/i, "День Астурии"],
  [/fiesta nacional/i, "День Испании"], [/santos/i, "День всех святых"], [/constituci/i, "День Конституции"],
  [/inmaculada/i, "Непорочное зачатие"], [/navidad/i, "Рождество"], [/san jos/i, "День святого Иосифа"],
  [/santiago/i, "День святого Иакова"], [/carnaval/i, "Карнавал (Антрошу)"], [/san pedro/i, "День святого Петра"],
  [/corpus/i, "Праздник Тела Христова"],
];
const ru = (name) => RU.find(([re]) => re.test(name))?.[1] ?? name;
const iso = (d) => d.toISOString().slice(0, 10);

// Gijón: Carnival Tuesday (Easter - 47 days) and San Pedro (29 June). LOCAL_HOLIDAYS overrides
// them: "2026-02-17=Martes de Carnaval;2026-06-29=San Pedro".
function gijonLocal(year, goodFriday) {
  const out = [{ d: `${year}-06-29`, name: "San Pedro" }];
  if (goodFriday) {
    const t = new Date(`${goodFriday}T12:00:00Z`);
    t.setUTCDate(t.getUTCDate() + 2 - 47);
    out.push({ d: iso(t), name: "Martes de Carnaval" });
  }
  return out;
}

export class Holidays {
  constructor({ region = "ES-AS", local = "" } = {}) {
    this.region = region;
    this.local = local;
    this.years = new Map(); // year -> { at, list: [{d, n, local}] }
  }

  async year(y) {
    const cached = this.years.get(y);
    if (cached && Date.now() - cached.at < 24 * 3600e3) return cached.list;
    const r = await fetch(`https://date.nager.at/api/v3/PublicHolidays/${y}/ES`, { signal: AbortSignal.timeout(15000) });
    if (!r.ok) throw new Error(`Nager ${y}: HTTP ${r.status}`);
    const all = await r.json();
    const list = all
      .filter((h) => !h.counties || h.counties.includes(this.region))
      .map((h) => ({ d: h.date, n: ru(h.localName), local: false }));
    const goodFriday = all.find((h) => /viernes santo/i.test(h.localName))?.date;
    const extra = this.local
      ? this.local.split(";").map((s) => s.split("="))
          .filter(([d]) => d?.trim().startsWith(String(y)))
          .map(([d, name]) => ({ d: d.trim(), name: (name || "Местный праздник").trim() }))
      : gijonLocal(y, goodFriday);
    for (const e of extra) list.push({ d: e.d, n: ru(e.name), local: true });
    list.sort((a, b) => a.d.localeCompare(b.d));
    this.years.set(y, { at: Date.now(), list });
    return list;
  }

  // Next `n` holidays from `today` (YYYY-MM-DD, Madrid), today included.
  async upcoming(today, n = 3) {
    const y = Number(today.slice(0, 4));
    const lists = await Promise.all([this.year(y), this.year(y + 1).catch(() => [])]);
    return lists.flat().filter((h) => h.d >= today).slice(0, n);
  }
}
