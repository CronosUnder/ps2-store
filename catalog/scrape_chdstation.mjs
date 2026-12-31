#!/usr/bin/env node
// Scrape CHD Station's PS2 CHD set for the ActionSTORE PS2 catalogue.
//
// chdstation.com hosts lossless CHD disc images for PS2 (PCSX2 / PS5SX2 read
// .chd directly), one page per game with its serial, region and direct .chd
// link. Used as the download mirror for vimm-sourced variants (vimm's own
// dl2 file host for PS2/Wii answers HTTP 500 to everything).
//
// Output: data/src/sources/chdstation-ps2.json
//   [{slug, title, serial, region, size, chd, url}]
//
// Usage: node catalog/scrape_chdstation.mjs [--refresh]
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const CACHE_DIR = path.join(ROOT, 'data', 'src', 'sources');
const OUT = path.join(CACHE_DIR, 'chdstation-ps2.json');
const REFRESH = process.argv.includes('--refresh');
const B = 'https://chdstation.com';
const UA = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36';

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function httpText(url, { tries = 4, timeout = 30000 } = {}) {
  let lastErr;
  for (let i = 0; i < tries; i++) {
    try {
      const c = new AbortController();
      const t = setTimeout(() => c.abort(), timeout);
      const res = await fetch(url, { headers: { 'User-Agent': UA, Accept: 'text/html,application/xml' }, signal: c.signal });
      clearTimeout(t);
      if (!res.ok) throw new Error(`HTTP ${res.status}`);
      return await res.text();
    } catch (e) {
      lastErr = e;
      await sleep(600 * (i + 1));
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
const normSerial = (s) => {
  const m = String(s || '').toUpperCase().match(/([A-Z]{4})[-_ ]?(\d{3})[-_. ]?(\d{2})/);
  return m ? `${m[1]}-${m[2]}${m[3]}` : '';
};

async function scrape() {
  const cached = fs.existsSync(OUT) && !REFRESH ? JSON.parse(fs.readFileSync(OUT, 'utf8')) : null;
  if (cached && Array.isArray(cached) && cached.length) return cached;

  const index = await httpText(`${B}/sitemap.xml`);
  const maps = [...index.matchAll(/<loc>([^<]+sitemap-ps2-\d+\.xml)<\/loc>/g)].map((m) => m[1]);
  const urls = [];
  for (const m of maps) {
    const x = await httpText(m);
    for (const mm of x.matchAll(/<loc>([^<]+)<\/loc>/g)) {
      const u = mm[1].trim();
      if (/\/ps2-chd\/[^/]+$/.test(u)) urls.push(u);
    }
  }
  const uniq = [...new Set(urls)];
  console.log(`[chdstation] ${uniq.length} PS2 pages`);

  const rows = [];
  let done = 0;
  await mapPool(uniq, 5, async (url) => {
    try {
      const html = await httpText(url);
      const slug = url.split('/').pop();
      const h1 = html.match(/<h1[^>]*>([\s\S]*?)<\/h1>/);
      let title = h1 ? decodeEntities(h1[1].replace(/<[^>]+>/g, '')).replace(/\s*[—–-]\s*PS2\s*$/i, '').trim() : '';
      const desc = html.match(/<meta name="description" content="([^"]*)"/);
      const dtext = desc ? decodeEntities(desc[1]) : '';
      const serialRaw = (html.match(/Serial<\/[^>]+>\s*<[^>]+>\s*([^<]+)/i) || [])[1] || (dtext.match(/serial\s+([A-Z]{4}[-_ ]?\d{3}[-_. ]?\d{2})/i) || [])[1] || '';
      const serial = normSerial(serialRaw);
      const region = /NTSC-U|USA|North America/i.test(dtext) ? 'US' : /PAL|Europe/i.test(dtext) ? 'EU' : /NTSC-J|Japan/i.test(dtext) ? 'JP' : '';
      const specs = html.replace(/<[^>]+>/g, ' ').replace(/\s+/g, ' ');
      const sizeM = specs.match(/(\d+(?:\.\d+)?)\s*(GB|MB)/i);
      const size = sizeM ? Math.round(Number(sizeM[1]) * (sizeM[2].toUpperCase() === 'GB' ? 1e9 : 1e6)) : 0;
      const dl = await httpText(url.replace(/\/$/, '') + '/download');
      const chd = (dl.match(/https:\/\/download\.chdstation\.com\/[^"'\s<>]+\.chd/i) || [])[0] || '';
      if (!title || !chd) return;
      rows.push({ slug, title, serial, region, size, chd, url });
    } catch (e) {
      console.log(`[chdstation] ${url} failed: ${e.message}`);
    }
    done++;
    if (done % 100 === 0) console.log(`[chdstation] ${done}/${uniq.length}`);
    await sleep(60);
  });

  rows.sort((a, b) => a.title.localeCompare(b.title));
  fs.mkdirSync(CACHE_DIR, { recursive: true });
  fs.writeFileSync(OUT, JSON.stringify(rows));
  console.log(`[chdstation] ${rows.length} games with direct .chd (${rows.filter((r) => r.serial).length} with serial)`);
  return rows;
}

scrape().catch((e) => { console.log('FAILED', e.message); process.exit(1); });
