#!/usr/bin/env node
// Fetch the PS2 metadata caches into data/src/ (skipped when present; --refresh refetches).
//   fkweb-ps2.json      fkweb.com.br PS2 catalogue: serial -> title/genre/release/publisher
//   opl-cfg.json        Tom-Bruise/PS2-OPL-CFG-Database (ScreenScraper genres):
//                       serial -> { title, genre, release, developer, publisher, players }
//   launchbox-ps2.json  PS3-Pro/PSN-Content launchbox ps2.json -> title -> releaseDate
//   ps2-covers.json     xlenore/ps2-covers tree: serials that have covers/default/<SERIAL>.jpg
import fs from 'node:fs';
import path from 'node:path';
import { execSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const SRC = path.join(ROOT, 'data', 'src');
fs.mkdirSync(SRC, { recursive: true });
const REFRESH = process.argv.includes('--refresh');
const UA = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0 Safari/537.36';

async function fetchJson(url) {
  const r = await fetch(url, { headers: { 'User-Agent': UA } });
  if (!r.ok) throw new Error(`${url} -> HTTP ${r.status}`);
  return await r.json();
}
function need(name, minBytes = 1000) {
  const f = path.join(SRC, name);
  return REFRESH || !fs.existsSync(f) || fs.statSync(f).size < minBytes;
}

// 1. fkweb PS2 catalogue
if (need('fkweb-ps2.json')) {
  const j = await fetchJson('https://fkweb.com.br/site/ps2/dados/ps2-jogos.json');
  fs.writeFileSync(path.join(SRC, 'fkweb-ps2.json'), JSON.stringify(j));
  console.log('fkweb-ps2.json', j.length, 'entries');
} else console.log('fkweb-ps2.json cached');

// 2. OPL CFG database (screen-scraper genres per serial)
if (need('opl-cfg.json')) {
  const tmp = '/tmp/ps2-opl-cfg.tgz';
  const br = (await fetchJson('https://api.github.com/repos/Tom-Bruise/PS2-OPL-CFG-Database')).default_branch || 'master';
  execSync(`curl -sL -o ${tmp} "https://codeload.github.com/Tom-Bruise/PS2-OPL-CFG-Database/tar.gz/refs/heads/${br}"`);
  execSync(`rm -rf /tmp/ps2-opl-cfg && mkdir -p /tmp/ps2-opl-cfg && tar -xzf ${tmp} -C /tmp/ps2-opl-cfg`);
  const top = fs.readdirSync('/tmp/ps2-opl-cfg')[0];
  const dir = path.join('/tmp/ps2-opl-cfg', top, 'CFG_en');
  const out = {};
  let n = 0;
  for (const f of fs.readdirSync(dir)) {
    if (!/\.cfg$/i.test(f)) continue;
    const m = f.match(/^([A-Z]{4})_(\d{3})\.(\d{2})\.cfg$/i);
    if (!m) continue;
    const serial = `${m[1].toUpperCase()}-${m[2]}${m[3]}`;
    const txt = fs.readFileSync(path.join(dir, f), 'utf8');
    const get = (k) => { const mm = txt.match(new RegExp('^' + k + '=(.*)$', 'm')); return mm ? mm[1].trim() : ''; };
    const e = {
      title: get('Title'), genre: get('Genre'), release: get('Release'),
      developer: get('Developer'), publisher: get('Publisher'), region: get('Region'),
    };
    if (e.title || e.genre) { out[serial] = e; n++; }
  }
  fs.writeFileSync(path.join(SRC, 'opl-cfg.json'), JSON.stringify(out));
  console.log('opl-cfg.json', n, 'serials');
} else console.log('opl-cfg.json cached');

// 3. launchbox PS2 (release dates + developer/publisher)
if (need('launchbox-ps2.json')) {
  const j = await fetchJson('https://raw.githubusercontent.com/PS3-Pro/PSN-Content/main/resources/database/launchbox/ps2.json');
  fs.writeFileSync(path.join(SRC, 'launchbox-ps2.json'), JSON.stringify(j));
  console.log('launchbox-ps2.json', Object.keys(j.titles || {}).length, 'titles');
} else console.log('launchbox-ps2.json cached');

// 3b. codermert/playnite-ps2-store catalogue (Wikidata genres/categories + serials)
if (need('playnite-ps2.json')) {
  const j = await fetchJson('https://raw.githubusercontent.com/codermert/playnite-ps2-store/main/src/catalog.json');
  fs.writeFileSync(path.join(SRC, 'playnite-ps2.json'), JSON.stringify(j));
  console.log('playnite-ps2.json', j.length, 'entries');
} else console.log('playnite-ps2.json cached');

// 4. xlenore/ps2-covers: serial -> cover file name (covers/default)
if (need('ps2-covers.json')) {
  const j = await fetchJson('https://api.github.com/repos/xlenore/ps2-covers/git/trees/main?recursive=1');
  const covers = {};
  for (const t of j.tree || []) {
    if (t.type !== 'blob' || !t.path.startsWith('covers/default/')) continue;
    const f = t.path.slice('covers/default/'.length);
    covers[f.replace(/\.[a-z0-9]+$/i, '').toUpperCase()] = f;
  }
  fs.writeFileSync(path.join(SRC, 'ps2-covers.json'), JSON.stringify(covers));
  console.log('ps2-covers.json', Object.keys(covers).length, 'serials');
} else console.log('ps2-covers.json cached');
