#!/usr/bin/env node
// Scrape the PS2 game sources for the ActionSTORE PS2 catalogue.
//
// Sources (cached in data/src/sources/<name>.json; refetch with --refresh):
//   vimm       vimm.net   PS2 Vault: letter pages (/vault/PS2/A..Z) for the title list,
//                         then every vault page for its media (ID, GoodTitle, Serial,
//                         Version, Zipped size) = the complete Redump PS2 disc set.
//   romspedia  romspedia.com  /roms/playstation-2 listing cards + /download direct zip
//   dlpsgame   dlpsgame.com   WordPress REST posts, category 5917 (PS2) - link-protected
//                             aggregators, kept for the gap list only
//   ps3-roms   ps3-roms.com   WordPress REST rom type console=19 (PS2) - empty today
//
// Usage: node catalog/scrape_ps2.mjs [--refresh] [--sources=vimm,romspedia] [--limit=N]
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const CACHE_DIR = path.join(ROOT, 'data', 'src', 'sources');
const REFRESH = process.argv.includes('--refresh');
const SRC_ARG = (process.argv.find((a) => a.startsWith('--sources=')) || '').slice(10);
const ONLY = SRC_ARG ? new Set(SRC_ARG.split(',').map((s) => s.trim()).filter(Boolean)) : null;
const LIMIT = Number((process.argv.find((a) => a.startsWith('--limit=')) || '').slice(8)) || 0;

const UA = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36';
fs.mkdirSync(CACHE_DIR, { recursive: true });

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function httpText(url, { tries = 4, timeout = 25000 } = {}) {
  let lastErr;
  for (let i = 0; i < tries; i++) {
    try {
      const c = new AbortController();
      const t = setTimeout(() => c.abort(), timeout);
      const res = await fetch(url, { headers: { 'User-Agent': UA, Accept: 'text/html,application/json' }, signal: c.signal });
      clearTimeout(t);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      return await res.text();
    } catch (e) {
      lastErr = e;
      await sleep(700 * (i + 1));
    }
  }
  throw new Error(`${url} -> ${lastErr && lastErr.message}`);
}
async function mapPool(items, n, fn) {
  const out = new Array(items.length);
  let i = 0;
  const workers = Array.from({ length: Math.min(n, items.length) }, async () => {
    while (i < items.length) {
      const idx = i++;
      out[idx] = await fn(items[idx], idx);
    }
  });
  await Promise.all(workers);
  return out;
}
function decodeEntities(s) {
  return String(s ?? '')
    .replace(/&#(\d+);/g, (_, n) => String.fromCodePoint(Number(n)))
    .replace(/&#x([0-9a-f]+);/gi, (_, h) => String.fromCodePoint(parseInt(h, 16)))
    .replace(/&nbsp;/g, ' ')
    .replace(/&amp;/g, '&')
    .replace(/&quot;/g, '"')
    .replace(/&#0?39;|&apos;/g, "'")
    .replace(/&lt;/g, '<')
    .replace(/&gt;/g, '>');
}
function cachePut(name, data) {
  const f = path.join(CACHE_DIR, `${name}.json`);
  fs.writeFileSync(f + '.tmp', JSON.stringify(data));
  fs.renameSync(f + '.tmp', f);
}
function cacheGet(name) {
  const f = path.join(CACHE_DIR, `${name}.json`);
  if (fs.existsSync(f)) { try { return JSON.parse(fs.readFileSync(f, 'utf8')); } catch {} }
  return null;
}

// ---- region normalisation -----------------------------------------------------------
// vimm flag titles: USA, Europe, Japan, Asia, Korea, Australia, Brazil, World...
function regionNorm(r) {
  const s = String(r || '').toLowerCase();
  if (/usa|united states|u\.s/.test(s)) return 'US';
  if (/europe|\beu\b/.test(s)) return 'EU';
  if (/japan|\bjp\b/.test(s)) return 'JP';
  if (/asia/.test(s)) return 'ASIA';
  if (/korea/.test(s)) return 'KR';
  if (/australia|oceania/.test(s)) return 'AU';
  if (/brazil/.test(s)) return 'BR';
  return '';
}

// ---- vimm PS2 vault -------------------------------------------------------------------
// The vault's letter listing defaults to Europe-only; the region filter is a
// cookie ("filters") written by the GET /vault/?p=list&action=filters form.
// Submit the form once with every country ticked (demo/unlicensed/hacked/
// translated/bonus stay 0) and use the cookie for the letter pages: that is
// the full Redump PS2 set (USA, Europe, Japan, Asia, Korea...).
const VIMM_ALL_COUNTRIES = ['1','2','3','35','31','4','5','6','38','43','7','8','9','10','11','12','13','27','33','34','14','15','16','30','17','18','40','19','42','28','29','20','32','44','37','21','22','36','23','39','41','24','25','26'];
async function vimmFilterCookie() {
  const qs = VIMM_ALL_COUNTRIES.map((x) => `countries[]=${x}`).join('&');
  // every region, translated releases on, no demos/prototypes/unlicensed/bonus,
  // every version (old+new revisions) and every disc
  const url = `https://vimm.net/vault/?p=list&section=A&system=PS2&action=filters&${qs}&prototype=0&hacked=0&translated=1&unlicensed=0&bonus=0&demo=0&version=all&discs=all`;
  const res = await fetch(url, { headers: { 'User-Agent': UA } });
  await res.text();
  const setc = typeof res.headers.getSetCookie === 'function' ? res.headers.getSetCookie() : [];
  const cookie = setc.map((c) => c.split(';')[0]).join('; ');
  if (!/filters=/.test(cookie)) throw new Error('vimm filter cookie was not set');
  return cookie;
}
async function vimmListPage(url, cookie) {
  const res = await fetch(url, { headers: { 'User-Agent': UA, Cookie: cookie } });
  if (!res.ok) throw new Error(`HTTP ${res.status}`);
  return await res.text();
}
async function scrapeVimm() {
  const cached = cacheGet('vimm-ps2');
  if (cached && !REFRESH) return cached;
  const B = 'https://vimm.net';
  let listing = !REFRESH ? cacheGet('vimm-ps2-listing') : null;
  if (listing && Array.isArray(listing) && listing.length) {
    console.log(`[vimm] ${listing.length} vault entries (cached listing)`);
  } else {
  const cookie = await vimmFilterCookie();
  console.log('[vimm] region filter cookie set (all countries)');
  listing = [];
  const seenIds = new Set();
  for (const letter of 'ABCDEFGHIJKLMNOPQRSTUVWXYZ#') {
    const base = letter === '#'
      ? `${B}/vault/?p=list&system=PS2&section=number`
      : `${B}/vault/PS2/${letter}/`;
    let page = 1, nLetter = 0, maxPage = 1;
    for (;;) {
      const url = page === 1 ? base : `${base}?page=${page}`;
      let html;
      try { html = await vimmListPage(url, cookie); } catch (e) { if (page === 1 && letter !== '#') throw e; break; }
      // pagination links: /vault/PS2/G/?page=N  (or ?p=list&...&page=N)
      for (const mm of html.matchAll(/[?&]page=(\d+)/g)) {
        const p = Number(mm[1]);
        if (p > maxPage) maxPage = p;
      }
      const trs = html.split(/<tr[^>]*>/).slice(1).map((s) => s.split(/<\/tr>/)[0]);
      let n = 0;
      for (const tr of trs) {
        const a = tr.match(/<a href="\/vault\/(\d+)"[^>]*>([^<]+)<\/a>/);
        if (!a) continue;
        const titleCell = tr.split(/<\/td>/)[0] || '';
        if (!/media-icon/.test(titleCell)) continue;
        const id = Number(a[1]);
        if (seenIds.has(id)) continue;
        seenIds.add(id);
        const tds = tr.split(/<td[^>]*>/).slice(1);
        const regionTd = tds[1] || '';
        const regions = [...regionTd.matchAll(/title="([^"]+)"/g)].map((m) => decodeEntities(m[1]));
        const regionImgs = [...regionTd.matchAll(/\/flags\/([a-z0-9_-]+)\.(?:png|svg)/g)].map((m) => m[1]);
        const version = decodeEntities((tds[2] || '').replace(/<[^>]+>/g, '')).trim();
        const langs = decodeEntities((tds[3] || '').replace(/<[^>]+>/g, '')).trim();
        const rating = decodeEntities((tds[4] || '').replace(/<[^>]+>/g, '')).trim();
        const title = decodeEntities(a[2]).replace(/^([^,]+),\s*(The|A|An)\b(:?)/i, (m, t, art, colon) => `${art} ${t}${colon}`);
        listing.push({
          id, title, url: `${B}/vault/${id}`,
          regions: regions.length ? regions : regionImgs.length ? regionImgs : ['?'],
          version, langs, rating,
        });
        n++;
        nLetter++;
      }
      if (n === 0 || page >= maxPage || page >= 60) break;
      page++;
      await sleep(140);
    }
    console.log(`[vimm] ${letter}: ${nLetter} (${page} page${page === 1 ? '' : 's'}, total ${listing.length})`);
    await sleep(120);
  }
  cachePut('vimm-ps2-listing', listing);
  }
  console.log(`[vimm] ${listing.length} vault entries — fetching vault pages for media…`);

  let prev = cacheGet('vimm-ps2-media');
  const media = prev && !REFRESH ? prev : {};
  let done = 0;
  const todo = listing.filter((e) => !media[e.id]);
  await mapPool(todo, 4, async (e) => {
    try {
      const html = await httpText(e.url);
      const mm = html.match(/const allMedia=(\[[\s\S]*?\]);/);
      if (!mm) throw new Error('no allMedia');
      const arr = JSON.parse(mm[1]);
      media[e.id] = (Array.isArray(arr) ? arr : []).map((m) => {
        let good = '';
        try { good = Buffer.from(String(m.GoodTitle || ''), 'base64').toString('utf8'); } catch {}
        return {
          mediaId: Number(m.ID || 0),
          name: good,
          serial: String(m.Serial || '').trim(),
          version: String(m.Version || '').trim(),
          zippedKB: Number(m.Zipped || 0),
          altKB: Number(m.AltZipped || 0),
        };
      });
    } catch (err) {
      console.log(`[vimm] vault ${e.id} (${e.title}) failed: ${err.message}`);
      media[e.id] = media[e.id] || null;
    }
    done++;
    if (done % 150 === 0) { cachePut('vimm-ps2-media', media); console.log(`[vimm] vault pages ${done}/${todo.length}`); }
    await sleep(90);
  });
  cachePut('vimm-ps2-media', media);
  const out = listing.map((e) => ({ ...e, media: media[e.id] || [] }));
  cachePut('vimm-ps2', out);
  console.log(`[vimm] done: ${out.length} titles, ${out.reduce((a, x) => a + x.media.length, 0)} media (${out.filter((x) => !x.media.length).length} without media)`);
  return out;
}

// ---- ps3-roms PS2 (console 19; empty today) -------------------------------------------
async function scrapePs3Roms() {
  const B = 'https://ps3-roms.com';
  const list = [];
  for (let page = 1; page <= 30; page++) {
    let j;
    try { j = JSON.parse(await httpText(`${B}/wp-json/wp/v2/rom?console=19&per_page=100&page=${page}&_fields=id,slug,title,link`)); } catch { break; }
    if (!Array.isArray(j) || !j.length) break;
    for (const g of j) {
      const title = decodeEntities(g.title.rendered)
        .replace(/\s+(?:PS2\s+)?ROM\s*&\s*(?:ISO|PKG).*$/i, '')
        .replace(/\s+Download\s+ROM\s*&\s*ISO.*$/i, '')
        .trim();
      list.push({ id: g.id, slug: g.slug, title, url: g.link, regions: [], size: '', files: null, nofiles: null });
      if (LIMIT && list.length >= LIMIT) break;
    }
    if (j.length < 100) break;
    await sleep(120);
  }
  cachePut('ps3-roms-ps2', list);
  console.log(`[ps3-roms] ${list.length} PS2 entries`);
  return list;
}

// ---- dlpsgame PS2 (category 5917) -----------------------------------------------------
async function scrapeDlps() {
  const cached = cacheGet('dlpsgame-ps2');
  if (cached && !REFRESH) return cached;
  const rows = [];
  for (let page = 1; page <= 80; page++) {
    const j = JSON.parse(await httpText(`https://dlpsgame.com/wp-json/wp/v2/posts?categories=5917&per_page=100&page=${page}&_fields=id,slug,title,link,date`));
    if (!Array.isArray(j) || !j.length) break;
    for (const p of j) {
      const title = decodeEntities(p.title.rendered).replace(/\s+/g, ' ').trim();
      rows.push({ id: p.id, slug: p.slug, title, url: p.link, date: String(p.date || '').slice(0, 10) });
    }
    if (j.length < 100) break;
    await sleep(100);
  }
  cachePut('dlpsgame-ps2', rows);
  console.log(`[dlpsgame] ${rows.length} PS2 posts`);
  return rows;
}

// ---- romspedia PS2 --------------------------------------------------------------------
function safeName(s) {
  return String(s || '').replace(/[\\/:*?"<>|\u0000-\u001f]+/g, ' ').replace(/\s+/g, ' ').trim().slice(0, 110);
}
async function scrapeRomsPedia() {
  const cached = cacheGet('romspedia-ps2');
  if (cached && !REFRESH) return cached;
  const B = 'https://www.romspedia.com';
  const rows = [];
  for (let page = 1; page <= 60; page++) {
    const url = page === 1 ? `${B}/roms/playstation-2` : `${B}/roms/playstation-2/page/${page}`;
    let html;
    try { html = await httpText(url); } catch { break; }
    const seen = new Set();
    const anchors = [...html.matchAll(/<a href="(\/roms\/playstation-2\/[a-z0-9-]+)"[^>]*title="([^"]+)"/gi)];
    for (const m of anchors) {
      if (seen.has(m[1])) continue;
      seen.add(m[1]);
      const title = decodeEntities(m[2]).replace(/\s+ROM\s*$/i, '').trim();
      rows.push({ title, url: B + m[1] });
    }
    const next = new RegExp(`href=['"]/roms/playstation-2/page/${page + 1}['"]`).test(html);
    if (!next || !anchors.length) break;
    await sleep(120);
  }
  console.log(`[romspedia] ${rows.length} listed titles — resolving download pages…`);
  const resolved = {};
  let n = 0;
  await mapPool(rows, 4, async (r) => {
    try {
      const html = await httpText(r.url.replace(/\/$/, '') + '/download');
      const m = html.match(/https:\/\/downloads\.romspedia\.com\/[^"'\s<>]+\.(?:zip|7z|iso|rar)/i);
      if (!m) return;
      const dl = decodeEntities(m[0]);
      const base64 = decodeURIComponent(dl.split('/').pop() || '');
      resolved[r.url] = {
        url: dl,
        name: safeName(base64.replace(/\.(?:zip|7z|iso|rar)$/i, '')),
        ext: (dl.match(/\.([a-z0-9]{2,4})$/i) || [])[1]?.toLowerCase() || 'zip',
      };
    } catch {}
    n++;
    if (n % 100 === 0) { cachePut('romspedia-ps2-resolved', resolved); console.log(`[romspedia] ${n}/${rows.length}`); }
    await sleep(120);
  });
  cachePut('romspedia-ps2-resolved', resolved);
  const out = rows.map((r) => ({ ...r, dl: resolved[r.url] || null }));
  cachePut('romspedia-ps2', out);
  console.log(`[romspedia] done: ${out.length} titles, ${out.filter((x) => x.dl).length} with direct link`);
  return out;
}

// ---- PS3-Pro/PSN-Content: PlayStation Store PS2 Classics ------------------------------
// The database's PS2 entries are the official "PS2 Classic" packages: a PS3 .pkg
// on the PlayStation CDN plus the title's 16-byte RAP key. ps2d downloads the
// .pkg and decrypts the disc image out of it (native/service/ps2psn.c); the
// variant carries rx "psn" and the RAP key in "kl".
async function scrapePsnClassics() {
  const cached = cacheGet('psnclassics-ps2');
  if (cached && !REFRESH) return cached;
  const url =
    'https://raw.githubusercontent.com/PS3-Pro/PSN-Content/master/resources/database/content/official/games.tsv';
  const tsv = await httpText(url);
  const lines = tsv.split(/\r?\n/);
  const hdr = (lines[0] || '').split('\t').map((h) => h.trim().toLowerCase());
  const col = (name) => hdr.indexOf(name.toLowerCase());
  const iId = col('Title ID'), iReg = col('Region'), iName = col('Name'), iPkg = col('PKG direct link'),
    iRap = col('RAP'), iCid = col('Content ID'), iSize = col('File Size');
  const out = [];
  for (const ln of lines.slice(1)) {
    if (!ln) continue;
    const c = ln.split('\t');
    const name = String(c[iName] || '').trim();
    if (!/\(PS2 Classics?\)\s*$/i.test(name)) continue;
    let pkg = String(c[iPkg] || '').trim();
    const rap = String(c[iRap] || '').trim();
    if (!/^https?:\/\//i.test(pkg) || !/^[0-9a-fA-F]{32}$/.test(rap)) continue;
    pkg = pkg.replace(/^https:\/\//i, 'http://'); // the CDN answers plain http (https handshake fails)
    out.push({
      tid: String(c[iId] || '').trim(),
      region: String(c[iReg] || '').trim(),
      name: name.replace(/\s*\(PS2 Classics?\)\s*$/i, '').trim(),
      pkg,
      rap: rap.toLowerCase(),
      cid: String(c[iCid] || '').trim(),
      size: Number(c[iSize] || 0) || 0,
    });
  }
  cachePut('psnclassics-ps2', out);
  console.log(`[psn] ${out.length} PS2 Classics (PS3-Pro/PSN-Content)`);
  return out;
}

const SOURCES = {
  vimm: scrapeVimm,
  'ps3-roms': scrapePs3Roms,
  dlpsgame: scrapeDlps,
  romspedia: scrapeRomsPedia,
  psn: scrapePsnClassics,
};
for (const [name, fn] of Object.entries(SOURCES)) {
  if (ONLY && !ONLY.has(name)) continue;
  try { await fn(); } catch (e) { console.log(`[${name}] FAILED: ${e.message}`); }
}
