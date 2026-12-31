#!/usr/bin/env node
// Scrape romsfun.com's PS2 Redump set for the ActionSTORE PS2 catalogue.
//
// romsfun hosts a near-complete PS2 Redump archive as per-game zips on its file
// host. Each file's download page is /download/<slug>-<gid>/<n>; its real link
// is minted through admin-ajax.php (action=k_get_download: a ticket, a ~7 s
// wait, then the signed sto.romsfast.com URL - valid 24 h). ps2d does that
// resolution at download time, so the catalogue only stores the coordinates
// (slug, gid, n).
//
// The game list comes from the site's WordPress REST API (rom post type,
// console=8 is PlayStation 2: 5461 games, 100 per request). One download-page
// request per game yields its file table. Cloudflare rate-limits the site
// (~4-5 req/s), so requests are paced and 403/429 backs off; progress is saved
// as it goes and an interrupted run resumes.
//
// Output: data/src/sources/romsfun-ps2.json
//   { "<normkey>": { name, slug, gid, n, size } }
//   normkey = lowercase letters+digits of the Redump name ("godofwariiusa")
//
// Usage: node catalog/scrape_romsfun.mjs [--refresh] [--limit=N]
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawn } from 'node:child_process';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const SRC = path.join(ROOT, 'data', 'src', 'sources');
const OUT = path.join(SRC, 'romsfun-ps2.json');
const LIST_CACHE = path.join(SRC, 'romsfun-ps2-games.json');
const DONE_CACHE = path.join(SRC, 'romsfun-ps2-done.json');
const REFRESH = process.argv.includes('--refresh');
const LIMIT = Number((process.argv.find((a) => a.startsWith('--limit=')) || '').slice(8)) || 0;
const UA = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36';

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
function curlText(url, { tries = 6, timeout = 30000 } = {}) {
  return new Promise((resolve, reject) => {
    (async () => {
      let lastErr;
      for (let i = 0; i < tries; i++) {
        try {
          const out = await new Promise((res, rej) => {
            const p = spawn('curl.exe', [
              '-4', '-s', '-L', '--compressed', '-m', String(Math.floor(timeout / 1000)), '-A', UA,
              '-H', 'Accept: text/html,application/json', '-H', 'Accept-Language: en-US,en;q=0.9',
              '-w', '\n__HTTP__%{http_code}', url,
            ]);
            let buf = '';
            p.stdout.on('data', (d) => { buf += d.toString('utf8'); });
            p.on('error', rej);
            p.on('close', () => {
              const m = buf.lastIndexOf('__HTTP__');
              const code = m >= 0 ? Number(buf.slice(m + 8).trim()) : 0;
              const body = m >= 0 ? buf.slice(0, m).replace(/\n$/, '') : '';
              if (code === 200) res(body);
              else rej(Object.assign(new Error('HTTP ' + code), { retry: code === 403 || code === 429 || code === 520 || code === 503 }));
            });
          });
          resolve(out);
          return;
        } catch (e) {
          lastErr = e;
          await sleep(e && e.retry ? 2500 + i * 2500 : 600 * (i + 1));
        }
      }
      reject(new Error(url + ' -> ' + (lastErr && lastErr.message)));
    })();
  });
}
async function mapPool(items, n, fn) {
  let i = 0;
  const workers = Array.from({ length: Math.min(n, items.length) }, async () => {
    while (i < items.length) {
      const idx = i++;
      await fn(items[idx], idx);
    }
  });
  await Promise.all(workers);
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
const normKey = (s) => String(s || '').toLowerCase().replace(/[^a-z0-9]+/g, '');
const readJson = (p, def) => { try { return JSON.parse(fs.readFileSync(p, 'utf8')); } catch { return def; } };

async function buildGamesList() {
  let games = readJson(LIST_CACHE, []);
  if (Array.isArray(games) && games.length >= 5000 && !REFRESH) return games;
  games = [];
  for (let page = 1; page <= 60; page++) {
    const url = `https://romsfun.com/wp-json/wp/v2/rom?console=8&per_page=100&page=${page}&_fields=id,slug,link,title`;
    let arr;
    try { arr = JSON.parse(await curlText(url)); } catch (e) { console.log(`[romsfun] rest ${page} failed: ${e.message}`); break; }
    if (!Array.isArray(arr) || !arr.length) break;
    for (const g of arr) {
      if (!g || !g.id || !g.slug) continue;
      games.push({ id: Number(g.id), slug: String(g.slug), title: decodeEntities(g.title && g.title.rendered ? g.title.rendered : '') });
    }
    if (page % 10 === 0) { console.log(`[romsfun] rest ${page}/55 (${games.length} games)`); fs.writeFileSync(LIST_CACHE, JSON.stringify(games)); }
    if (arr.length < 100) break;
    await sleep(450);
  }
  fs.writeFileSync(LIST_CACHE, JSON.stringify(games));
  console.log(`[romsfun] ${games.length} PS2 games from the REST API`);
  return games;
}

async function main() {
  let entries = REFRESH ? {} : readJson(OUT, {});
  const done = new Set(REFRESH ? [] : readJson(DONE_CACHE, []));
  let games = await buildGamesList();
  if (!games.length) throw new Error('empty PS2 game list');
  // the older scraper keyed its done-list by the game page URL: adopt those
  const slugById = new Map(games.map((g) => [g.slug, g.id]));
  for (const key of [...done]) {
    const m = key.match(/^dl:(.+)-(\d+)$/);
    if (!m) {
      const s = key.replace(/^.*\/roms\/playstation-2\//, '').replace(/\.html$/, '');
      if (slugById.has(s)) { done.delete(key); done.add(`dl:${s}-${slugById.get(s)}`); }
    }
  }
  const todo = games.filter((g) => !done.has(`dl:${g.slug}-${g.id}`));
  if (LIMIT) todo.length = Math.min(todo.length, LIMIT);
  console.log(`[romsfun] ${todo.length} to fetch (${done.size} done, ${Object.keys(entries).length} entries)`);

  let added = 0, failed = 0, lastSave = Date.now();
  await mapPool(todo, 4, async (g) => {
    try {
      const html = await curlText(`https://romsfun.com/download/${g.slug}-${g.id}`);
      const rows = html.split(/<tr[^>]*>/).slice(1).map((s) => s.split(/<\/tr>/)[0]);
      for (const tr of rows) {
        const a = tr.match(/href="(?:https?:\/\/romsfun\.com)?\/download\/([a-z0-9-]+)-(\d+)\/(\d+)"/);
        if (!a) continue;
        const aName = tr.match(/\/download\/[a-z0-9-]+-\d+\/\d+"[^>]*>([\s\S]*?)<\/a>/);
        if (!aName) continue;
        const name = decodeEntities(aName[1].replace(/<[^>]+>/g, '')).replace(/\s+/g, ' ').trim();
        if (!name) continue;
        const tds = tr.split(/<td[^>]*>/).slice(1).map((x) => decodeEntities(x.replace(/<[^>]+>/g, '')).trim());
        if (!/redump/i.test(tds[1] || '')) continue;
        const key = normKey(name);
        if (!key || entries[key]) continue;
        entries[key] = { name, slug: a[1], gid: Number(a[2]), n: Number(a[3]), size: tds[2] || '' };
        added++;
      }
      done.add(`dl:${g.slug}-${g.id}`);
    } catch (e) {
      failed++;
    }
    if (Date.now() - lastSave > 8000) {
      fs.writeFileSync(OUT, JSON.stringify(entries));
      fs.writeFileSync(DONE_CACHE, JSON.stringify([...done]));
      console.log(`[romsfun] ${done.size}/${games.length} pages, ${Object.keys(entries).length} entries (+${added}), ${failed} failed`);
      lastSave = Date.now();
    }
    await sleep(40);
  });
  fs.mkdirSync(SRC, { recursive: true });
  fs.writeFileSync(OUT, JSON.stringify(entries));
  fs.writeFileSync(DONE_CACHE, JSON.stringify([...done]));
  console.log(`[romsfun] done: ${Object.keys(entries).length} Redump entries (${failed} failed)`);
}

main().catch((e) => { console.log('FAILED', e.message); process.exit(1); });
