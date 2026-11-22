// AEMET Meteoalerta warnings (CAP files in a tar archive) for one forecast zone.
const BASE = "https://opendata.aemet.es/opendata/api";
const LEVEL = { amarillo: 1, naranja: 2, rojo: 3 };
const PHEN = {
  CO: "Волнение на море", VI: "Ветер", PR: "Дождь", TO: "Грозы", NE: "Снегопад", AT: "Жара",
  BT: "Мороз", NI: "Туман", PO: "Пыль", GA: "Галерна", AV: "Лавины", RI: "Пожароопасность",
};

function untar(buf) {
  const files = [];
  for (let off = 0; off + 512 <= buf.length;) {
    const name = buf.subarray(off, off + 100).toString("latin1").replace(/\0.*$/s, "");
    if (!name) break;
    const size = parseInt(buf.subarray(off + 124, off + 136).toString("latin1").replace(/\0.*$/s, "").trim(), 8) || 0;
    files.push({ name, body: buf.subarray(off + 512, off + 512 + size).toString("utf8") });
    off += 512 + Math.ceil(size / 512) * 512;
  }
  return files;
}

const tag = (xml, name) => xml.match(new RegExp(`<${name}>([\\s\\S]*?)</${name}>`))?.[1]?.trim() ?? "";
const param = (xml, name) =>
  xml.match(new RegExp(`<valueName>${name}</valueName>\\s*<value>([^<]*)</value>`))?.[1]?.trim() ?? "";

function parseCap(xml) {
  const info = xml.match(/<info>(?:(?!<\/info>)[\s\S])*?<language>es-ES<\/language>[\s\S]*?<\/info>/)?.[0];
  if (!info) return null;
  const lvl = LEVEL[param(info, "AEMET-Meteoalerta nivel").toLowerCase()];
  if (!lvl) return null;
  const [code, name] = param(info, "AEMET-Meteoalerta fenomeno").split(";");
  return {
    lvl,
    code,
    ph: PHEN[code] ?? name ?? "",
    zone: param(info, "AEMET-Meteoalerta zona"),
    from: Math.floor(Date.parse(tag(info, "onset")) / 1000),
    to: Math.floor(Date.parse(tag(info, "expires")) / 1000),
    es: tag(info, "description"),
  };
}

// Active and upcoming (next 36 h) warnings for zones starting with `zone`
// ("633302" = Litoral oriental asturiano with Gijón; its coastal part is "633302C").
export async function getAlerts({ key, area = "63", zone = "633302" }) {
  const r = await fetch(`${BASE}/avisos_cap/ultimoelaborado/area/${area}`, { headers: { api_key: key } });
  const meta = await r.json().catch(() => ({}));
  if (!meta.datos) throw new Error(`AEMET avisos: ${meta.estado ?? r.status} ${meta.descripcion ?? ""}`);
  const d = await fetch(meta.datos);
  if (!d.ok) throw new Error(`AEMET avisos datos: ${d.status}`);
  const now = Date.now() / 1000;
  const list = untar(Buffer.from(await d.arrayBuffer()))
    .filter((f) => f.name.endsWith(".xml"))
    .map((f) => parseCap(f.body))
    .filter((a) => a && a.zone.startsWith(zone) && a.to > now && a.from < now + 36 * 3600)
    .sort((a, b) => a.from - b.from || b.lvl - a.lvl);
  // Merge overlapping or back-to-back periods of one phenomenon: highest level, widest window.
  const out = [];
  for (const a of list) {
    const prev = out.find((x) => x.code === a.code && a.from <= x.to + 60);
    if (prev) {
      prev.to = Math.max(prev.to, a.to);
      if (a.lvl > prev.lvl) { prev.lvl = a.lvl; prev.es = a.es; }
    } else out.push({ ...a });
  }
  return out.sort((a, b) => b.lvl - a.lvl || a.from - b.from);
}
