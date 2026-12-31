#!/usr/bin/env node
// Build the ActionSTORE PS2 catalogue (data/catalog.jsonl).
//
// Sources (scraped by catalog/scrape_ps2.mjs + catalog/fetch_meta.mjs, cached in data/src/):
//   vimm-ps2.json      vimm.net PS2 Vault: the complete Redump disc set per release
//                      (title, region, GoodTitle, Serial, Version, zipped size)
//   romspedia-ps2.json romspedia.com PS2 listing with resolved direct zip links
//   fkweb-ps2.json     fkweb.com.br PS2 catalogue: serial -> title/genre/release
//   opl-cfg.json       Tom-Bruise/PS2-OPL-CFG-Database: serial -> ScreenScraper genre/release
//   launchbox-ps2.json launchbox PS2 title -> release date
//   ps2-covers.json    xlenore/ps2-covers: serials with covers/default/<SERIAL>.jpg
//
// Output line (compact JSON, one line per TITLE, regional/disc versions inside):
//   {"id":1,"t":"God of War","g":8209,"v":[
//     {"id":1,"tid":"SCUS-97399","r":"US","sz":677... ,"d":"2005-03-22","ts":..,"u":"https://vimm.net/vault/8414",
//      "rk":"none","cv":1,"cu":"https://raw.githubusercontent.com/xlenore/ps2-covers/main/covers/default/SCUS-97399.jpg",
//      "k":"disc","rx":"vimm","fn":"God of War (USA)"}]}
//
// Variant fields on top of the PS3 catalogue format:
//   k  = "disc"           archive/disc source
//   rx = "vimm"|"direct"  how ps2d turns u into a downloadable file
//   fn = "<stem>"         name used in the PS5SX2 games folder (<fn>.iso)
//
// Usage: node catalog/build_catalog.mjs
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const SRC = path.join(ROOT, 'data', 'src');
const SOURCES = path.join(SRC, 'sources');
const OUT = path.join(ROOT, 'data', 'catalog.jsonl');
const OUT_GAPS = path.join(ROOT, 'data', 'candidates', 'dlpsgame-gaps.json');

const readJson = (p, def) => { try { return JSON.parse(fs.readFileSync(p, 'utf8')); } catch { return def; } };

const vimm = readJson(path.join(SOURCES, 'vimm-ps2.json'), []);
const romspedia = readJson(path.join(SOURCES, 'romspedia-ps2.json'), []);
const psnclassics = readJson(path.join(SOURCES, 'psnclassics-ps2.json'), []);
const dlpsgame = readJson(path.join(SOURCES, 'dlpsgame-ps2.json'), []);
// download mirrors (vimm's own PS2 file host dl2.vimm.net answers HTTP 500):
//   chdstation  lossless .chd per serial  -> variant "mu" (direct URL), "mn"
//   romsfun     Redump zips per Redump name -> variant "rs" ("slug/gid/n")
const chdstation = readJson(path.join(SOURCES, 'chdstation-ps2.json'), []);
const romsfun = readJson(path.join(SOURCES, 'romsfun-ps2.json'), {});
const fkweb = readJson(path.join(SRC, 'fkweb-ps2.json'), []);
const opl = readJson(path.join(SRC, 'opl-cfg.json'), {});
const playnite = readJson(path.join(SRC, 'playnite-ps2.json'), []);
const launchbox = readJson(path.join(SRC, 'launchbox-ps2.json'), {});
const covers = readJson(path.join(SRC, 'ps2-covers.json'), {});

// ---- genre categories (order == GENRE_NAMES in native/service/ps2d.c) ---------------
const GENRE_DEFS = [
  'Action', 'Adventure', 'Shooter', 'RPG', 'Strategy', 'Puzzle', 'Platform',
  'Racing', 'Sports', 'Simulator', 'Arcade', 'Music', 'Casual',
];
const GBIT = new Map(GENRE_DEFS.map((n, i) => [n, 1 << i]));

function mapGenreToken(tok) {
  const t = tok.trim().toLowerCase();
  if (!t) return [];
  if (/^sports/.test(t)) return ['Sports'];
  if (/^race,?\s*driving$|^racing$|^driving$/.test(t)) return ['Racing'];
  if (/^role playing|^rpg$|^role-playing/.test(t)) return ['RPG'];
  if (/^adventure$|^survival horror$|^point and click$|^visual novel$|^interactive movie$/.test(t)) return ['Adventure'];
  if (/^action\s*\/\s*adventure$/.test(t)) return ['Action', 'Adventure'];
  if (/^action$/.test(t)) return ['Action'];
  if (/^fight$|^fighting$|^fight,? sports$|^beat'?em up$/.test(t)) return ['Action'];
  if (/^platform$/.test(t)) return ['Platform'];
  if (/^strategy$|^tactical/.test(t)) return ['Strategy'];
  if (/^simulation$|^flight simulator$|^virtual life$/.test(t)) return ['Simulator'];
  if (/^music|^dancing$|^sing$|^rhythm$|^singstar$/.test(t)) return ['Music'];
  if (/lightgun|shooter|shoot'?em up|^gun$/.test(t)) return ['Shooter'];
  if (/puzzle|reflexion|réflexion/.test(t)) return ['Puzzle'];
  if (/^casual|gambling|^board|mahjong|^quiz$|^card$|playing cards|^chess$|^shogi$|^party$|educational|^pictures$|^data$|mini games|^flipper$|^pinball$/.test(t)) return ['Casual'];
  if (/^pinball$/.test(t)) return ['Arcade', 'Casual'];
  if (/^arcade$|^breakout$/.test(t)) return ['Arcade'];
  return [];
}

// OPL/ScreenScraper English genre strings: "Sports / Soccer, Sports" etc.
// "Race, Driving" carries a comma inside a single label — protect it first.
function oplGenres(str) {
  const parts = String(str || '').split(',').map((s) => s.trim()).filter(Boolean);
  const cats = new Set();
  for (let i = 0; i < parts.length; i++) {
    const t = parts[i];
    if (/^race$/i.test(t) && parts[i + 1] && /^driving$/i.test(parts[i + 1])) {
      cats.add('Racing');
      i++;
      continue;
    }
    if (/^action\s*\/\s*adventure/i.test(t)) { cats.add('Action'); cats.add('Adventure'); continue; }
    if (/^platform\s*\/\s*(?:shooter|fighter)/i.test(t)) { cats.add('Platform'); continue; }
    if (/^beat'?em\s*up/i.test(t)) { cats.add('Action'); continue; }
    if (/^shoot'?em\s*up/i.test(t)) { cats.add('Shooter'); continue; }
    // subgenre tail: "Sports / Soccer" -> "Sports"
    const head = t.split(/\s*\/\s*/)[0];
    for (const c of mapGenreToken(head)) cats.add(c);
  }
  return cats;
}

function fkwebGenres(str) {
  const cats = new Set();
  for (const part of String(str || '').split(/\s*\/\s*|\s*,\s*/)) {
    const t = part.trim().toLowerCase();
    if (!t) continue;
    if (/^(tennis|football|basketball|boxing|wrestling|hunting and fishing|golf|soccer|baseball|hockey|skating|snowboarding|surfing)$/.test(t)) { cats.add('Sports'); continue; }
    for (const c of mapGenreToken(t)) cats.add(c);
  }
  return cats;
}

// Cross-source clean-up (same idea as the PS3 builder)
function postClean(cats) {
  const S = new Set(cats);
  if (S.has('Simulator')) {
    const others = [...S].filter((c) => c !== 'Simulator' && c !== 'Strategy' && c !== 'Casual');
    if (others.length) S.delete('Simulator');
  }
  if (S.has('Shooter')) { S.delete('Sports'); S.delete('Racing'); }
  if (S.has('Sports') && S.has('Casual')) S.delete('Casual');
  return S;
}
// last-resort rules on canonical key
const TITLE_RULES = [
  [/^fifa|^proevolutionsoccer|^winningeleven|^we\d/, ['Sports']],
  [/^madden|^nfl/, ['Sports']],
  [/^nba|^nhl|^mlb/, ['Sports']],
  [/^granturismo|^needforspeed|^burnout|^ridge?racer|^midnightclub|^wrc|^colinmcrae|^formula1|^f1/, ['Racing']],
  [/^finalfantasy|^dragonquest|^persona|^shinmegamitensei|^suikoden|^wildarms|^talesof|^kingdomhearts/, ['RPG']],
  [/^residentevil|^silenthill|^fatal frame|^forbidden ?siren|^clocktower/, ['Adventure']],
  [/^guitarhero|^rockband|^singstar|^dance ?dance|^buzz|^karaoke/, ['Music']],
  [/^tekken|^streetfighter|^soulcalibur|^mortal?kombat|^kingoffighters|^guiltygear|^dead ?or ?alive|^virtuafighter/, ['Action']],
  [/^callofduty|^medalofhonor|^battlefield|^halo|^doom|^time?splitters|^killzone|^quake/, ['Shooter']],
  [/^crash|^spyro|^rayman|^sonic|^jakanddaxter|^ratchetandclank|^slycooper/, ['Platform']],
  [/^grandtheftauto|^gta|^mafia|^saintsrow/, ['Action', 'Adventure']],
];

// ---- canonicalisation (one card per game) ---------------------------------------------
const ROMAN = { ii: '2', iii: '3', iv: '4', vi: '6', vii: '7', viii: '8', ix: '9', xi: '11', xii: '12', xiii: '13' };
const LOCALE_WORD = /^(?:anz|de|fra|ita|spa|ger|tur|eu|us|uk|en|fr|it|es|pt|nl|ru|pl|se|no|dk|fi|cs|el|he|ar|br|au|jp|kr|as|asia|world|usa|europe|japan|korea|australia|germany|france|italy|spain|russia|portugal|poland|netherlands|china|taiwan|india|scandinavia|sweden|finland|denmark|norway|greece|brazil|canada|mexico|uk|english|french|german|spanish|italian|dutch|polish|portuguese|russian|japanese|korean|multilanguage)$/i;
const EDITION_SUFFIX = /(?:\s*[-–—]\s*|\s*:\s*|\s+)(?:the\s+)?(?:deluxe(?:\s+edition)?|ultimate(?:\s+edition)?|complete\s+(?:edition|collection)|gold\s+edition|special\s+edition|collector'?s?\s+edition|premium\s+edition|game\s+of\s+the\s+year(?:\s+edition)?|goty(?:\s+edition)?|greatest\s+hits|platinum(?:\s+edition)?|director'?s?\s+cut|hd|remastered(?:\s+edition)?|playstation\s?2\s+the\s+best|kadokawa\s+the\s+best|the\s+best|best\s+of|welcome\s+price|nice\s+price|value\s+edition|dx\s+pack|shokai\s+(?:gentei|limited)(?:\s+\w+)*|first\s+press|limited\s+edition|premium\s+box|special\s+pack)$/i;
const SERIAL_IN_TITLE = /\s*\((?:[A-Z]{4}[-_ ]?\d{3}\.?\d{2}(?:\s*(?:,|\/|and)\s*[A-Z]{4}[-_ ]?\d{3}\.?\d{2})*)\)\s*$/i;

function stripParens(s) {
  return s.replace(/\(([^()]*)\)/g, (m, inner) => {
    const t = inner.trim();
    if (/^(?:disc|disk)\s*\d+/i.test(t)) return ' ';
    if (/^(?:usa|europe|japan|asia|korea|australia|canada|brazil|world|en|fr|de|es|it|nl|pt|sv|no|da|fi|pl|ru|ja|ko|zh|taikenban|demo|beta|v[\d.]+|rev\s*\d+|unl|sample|trial|kiosk)$/i.test(t)) return ' ';
    const parts = t.split(/[\s,\/-]+/i).filter(Boolean);
    if (parts.length && parts.every((p) => LOCALE_WORD.test(p) || /^[a-z]{2}$/i.test(p))) return ' ';
    return m;
  });
}
function stripEdition(s) {
  let x = s, prev;
  do { prev = x; x = x.replace(EDITION_SUFFIX, '').trim(); } while (x !== prev);
  x = x.replace(/\s+(?:ps2|playstation\s?2)(?:\s+edition)?\s*$/i, '').trim();
  return x;
}
function canonicalKey(name) {
  let s = String(name || '');
  s = s.replace(SERIAL_IN_TITLE, '');
  // trailing community tags: "[Undub 2021-08-09]", "[English Translation]" ...
  for (let i = 0; i < 3; i++) s = s.replace(/\s*\[[^\[\]]*\]\s*$/, '');
  s = s.toLowerCase();
  s = s.replace(/[\u2122\u00ae\u00a9]/g, ' ').replace(/['\u2019\u2018`]/g, '').replace(/&/g, ' and ');
  try { s = s.normalize('NFKD').replace(/\p{M}+/gu, ''); } catch {}
  s = stripParens(s);
  s = stripEdition(s);
  s = s.replace(/^(.+),\s*(the|a|an)\s*$/i, (m, a, b) => `${b} ${a}`);
  let toks = s.split(/[^\p{L}\p{N}]+/gu).filter(Boolean);
  if (toks.length > 1 && (toks[0] === 'the' || toks[0] === 'a' || toks[0] === 'an')) toks = toks.slice(1);
  toks = toks.map((t) => ROMAN[t] || t);
  if (toks.length && toks[toks.length - 1] === 'v') toks[toks.length - 1] = '5';
  return toks.join('');
}
const norm = (s) => canonicalKey(s);

// ---- metadata index -------------------------------------------------------------------
const normSerial = (s) => {
  const m = String(s || '').toUpperCase().match(/([A-Z]{4})[-_ ]?(\d{3})[-_. ]?(\d{2})/);
  return m ? `${m[1]}-${m[2]}${m[3]}` : '';
};
const serialList = (s) => String(s || '').split(/[,/]/).map(normSerial).filter(Boolean);

const fkBySerial = new Map();
const fkByTitle = new Map();
for (const g of fkweb) {
  const sn = normSerial(g.serial);
  if (sn && !fkBySerial.has(sn)) fkBySerial.set(sn, g);
  const k = norm(g.titulo);
  if (k && !fkByTitle.has(k)) fkByTitle.set(k, g);
}
const oplBySerial = new Map();
for (const [sn, v] of Object.entries(opl)) oplBySerial.set(normSerial(sn), v);

const lbTitleToId = new Map();
const lbMeta = launchbox.meta || {};
for (const [title, id] of Object.entries(launchbox.titles || {})) {
  const k = norm(title);
  if (k && !lbTitleToId.has(k)) lbTitleToId.set(k, String(id));
}
function lbDate(k) {
  const id = lbTitleToId.get(k);
  const m = id && lbMeta[id];
  const d = m && (m.releaseDate || (m.year ? `${m.year}-01-01` : ''));
  return d && /^\d{4}-\d{2}-\d{2}/.test(d) ? d.slice(0, 10) : '';
}
function oplDateToIso(s) {
  const m = String(s || '').match(/^(\d{1,2})-(\d{1,2})-(\d{4})$/);
  if (m) return `${m[3]}-${m[1].padStart(2, '0')}-${m[2].padStart(2, '0')}`;
  const m2 = String(s || '').match(/^(\d{4})-(\d{2})-(\d{2})$/);
  return m2 ? s : '';
}
// playnite-ps2-store (Wikidata): categories + wikidata genre phrases + serials
const pnBySerial = new Map();
const pnByTitle = new Map();
for (const g of playnite) {
  if (!g || !g.Title) continue;
  for (const sn of serialList(g.Serial)) if (!pnBySerial.has(sn)) pnBySerial.set(sn, g);
  const k = norm(g.Title);
  if (k && !pnByTitle.has(k)) pnByTitle.set(k, g);
}
function playniteGenres(g) {
  const cats = new Set();
  if (!g) return cats;
  for (const c of g.Categories || []) {
    const t = String(c).toLowerCase();
    if (t === 'fighting' || t === 'action') cats.add('Action');
    else if (t === 'adventure' || t === 'horror') cats.add('Adventure');
    else if (t === 'rpg') cats.add('RPG');
    else if (t === 'sports') cats.add('Sports');
    else if (t === 'racing') cats.add('Racing');
  }
  for (const x of g.Genres || []) {
    const t = String(x).toLowerCase();
    if (/shooter/.test(t)) cats.add('Shooter');
    else if (/platform/.test(t)) cats.add('Platform');
    else if (/puzzle/.test(t)) cats.add('Puzzle');
    else if (/strategy|tactical/.test(t)) cats.add('Strategy');
    else if (/simulation/.test(t)) cats.add('Simulator');
    else if (/music|rhythm/.test(t)) cats.add('Music');
    else if (/racing|driving/.test(t)) cats.add('Racing');
    else if (/sport/.test(t)) cats.add('Sports');
    else if (/role-playing/.test(t)) cats.add('RPG');
    else if (/fighting|beat '?em|hack and slash/.test(t)) cats.add('Action');
    else if (/adventure|survival horror|visual novel/.test(t)) cats.add('Adventure');
  }
  return cats;
}
const coverUrlFor = (serial) => {
  const f = covers[serial];
  return f ? `https://raw.githubusercontent.com/xlenore/ps2-covers/main/covers/default/${encodeURIComponent(f)}` : '';
};

// ---- region mapping -------------------------------------------------------------------
function regionCode(list, name) {
  const s = (Array.isArray(list) ? list.join(',') : String(list || '')).toLowerCase();
  const n = String(name || '').toLowerCase();
  const all = s + ' ' + n;
  // the listing flags win (they name every region the release covers)
  if (/usa|united states|canada/.test(s)) return 'US';
  if (/japan/.test(s)) return 'JP';
  if (/korea/.test(s)) return 'KR';
  if (/asia|taiwan|china|hong kong|singapore/.test(s)) return 'ASIA';
  if (/europe|uk|united kingdom|germany|france|italy|spain|greece|russia|portugal|poland|netherlands|scandinavia|sweden|finland|denmark|norway|belgium|austria|switzerland|ireland|croatia|czech|turkey|india|south africa|uae|argentina|mexico|latin/.test(s)) return 'EU';
  if (/australia|new zealand/.test(s)) return 'AU';
  if (/brazil/.test(s)) return 'BR';
  if (/\bworld\b/.test(s)) return 'WORLD';
  // no listing flags: read the release name
  if (/usa|united states|canada/.test(n)) return 'US';
  if (/japan/.test(n)) return 'JP';
  if (/korea/.test(n)) return 'KR';
  if (/asia|taiwan|china|hong kong|singapore/.test(n)) return 'ASIA';
  if (/europe|uk|united kingdom|germany|france|italy|spain|greece|russia|portugal|poland|netherlands|scandinavia|sweden|finland|denmark|norway|belgium|austria|switzerland|ireland|croatia|czech|turkey|india|south africa|uae|argentina|mexico|latin/.test(n)) return 'EU';
  if (/australia|new zealand/.test(n)) return 'AU';
  if (/brazil/.test(n)) return 'BR';
  if (/\bworld\b/.test(n)) return 'WORLD';
  return '';
}
const REGION_ORDER = { US: 0, EU: 1, JP: 2, ASIA: 3, KR: 4, AU: 5, BR: 6, WORLD: 9, '': 8 };

// ---- filter out non-games --------------------------------------------------------------
const NON_GAME_PAREN = /\b(?:demo|beta|taikenban|taiken|trial|sample|unl|unlicensed|kiosk|promo|promotional|promotion|prototype|preview|test|alt|bonus|not for resale|nfr|debug|review|press|rental|soundtrack|ost|otameshi|trailer|lineup|catalog|catalogue|movie|dvd video|special demo|playable demo)\b/i;
const NOT_A_GAME_TITLE = /system software update|\bfirmware\b|ps2updat|kiosk|\bdemo disc\b|test disc|renderware platform|dvd test|for use with|action replay|gameshark|codebreaker|swap ?magic|cheat|util ?disc|online start-up|network adapter|broadband navigator|hdd utility|bb unit|bb navigator|bonus demo|promotion disc|promo disc|premiere disc|trailer disc|otameshi|winter lineup|natsu no osusume|osusume soft|title lineup|demo[- ]?disc|preview disc|sample disc|special disc|seizou kensa|kensa-?you|boot disc|egbrowser|\bnetfront\b|\bpsi2\b|playstation bb|utility disc|system software|start-?up disc|online start|browser disc|software disc|demos from|playstation underground|summer sampler|beta release|ps2 linux|989 sports/i;
const SAFE_DEMO_PHRASE = /doko demo/gi; // "Doko Demo Issho" is a real game, not a demo
function isNonGameMedia(name) {
  const s = String(name || '');
  // inspect every parenthesised group for demo/beta/unlicensed markers
  for (const m of s.matchAll(/\(([^()]*)\)/g)) {
    if (NON_GAME_PAREN.test(m[1])) return true;
  }
  // and the un-parenthesised release name: "FIFA 06 - Demo Pre-Release", "EyeToy Special Demo"...
  const plain = s.replace(SAFE_DEMO_PHRASE, ' ');
  if (/\bdemo\b|\btrial\b|\btaikenban\b|\bpre-?release\b|\bnot for resale\b|\bpromo(?:tional)?\b/i.test(plain)) return true;
  return false;
}

// ---- build variants -------------------------------------------------------------------
const fnUsed = new Set(); // lowercase final fn names already handed out
function safeFn(s) {
  const x = String(s || '')
    .replace(/\.(?:iso|bin|cue|img|nrg|mdf|chd|cso|zso|zip|7z|rar)$/i, '')
    .replace(/[\u2122\u00ae\u00a9]/g, '')
    .replace(/[\[\]{}]/g, ' ')
    .replace(/[\\/:*?"<>|\u0000-\u001f]+/g, ' ')
    .replace(/\s+/g, ' ')
    .replace(/^[\s.]+|[\s.]+$/g, '')
    .slice(0, 96)
    .trim() || 'PS2 Game';
  let cand = x;
  let i = 1;
  while (fnUsed.has(cand.toLowerCase())) { i++; cand = `${x} [${i}]`; }
  fnUsed.add(cand.toLowerCase());
  return cand;
}

const DISC_IN_NAME = /\((?:disc|disk)\s*(\d+)\)/i;

// ---- download mirrors -----------------------------------------------------------------
const normNameKey = (s) => String(s || '').toLowerCase().replace(/[^a-z0-9]+/g, '');
const chdBySerial = new Map();
for (const c of Array.isArray(chdstation) ? chdstation : []) {
  if (c && c.serial && c.chd && !chdBySerial.has(String(c.serial).toUpperCase())) chdBySerial.set(String(c.serial).toUpperCase(), c);
}
// canonicalKey() needs the title-normalisation tables declared further down, so
// the romspedia index is built on first use (by then the module is initialised)
let romspediaByKey = null;
function romspediaIndex() {
  if (romspediaByKey) return romspediaByKey;
  romspediaByKey = new Map(); // canonicalKey -> [titles with a resolved direct link]
  for (const r of romspedia) {
    if (!r || !r.dl || !r.dl.url) continue;
    const k = canonicalKey(r.title);
    if (!k) continue;
    if (!romspediaByKey.has(k)) romspediaByKey.set(k, []);
    romspediaByKey.get(k).push(r);
  }
  return romspediaByKey;
}
function romspediaFor(key, region) {
  const list = romspediaIndex().get(key);
  if (!list || !list.length) return null;
  const want = String(region || '').split(' ')[0];
  for (const r of list) {
    const reg = regionCode([], `${r.title} ${r.dl.name || ''}`);
    if (reg && reg === want) return r;
  }
  return regionCode([], `${list[0].title} ${list[0].dl.name || ''}`) === want ? list[0] : null;
}
// mirror preference: CHD Station (serial match, smaller lossless CHD) -> romsfun
// (Redump name match) -> romspedia (direct zip link, when the region fits)
function mirrorFor(name, serials, key, region) {
  for (const sn of serials) {
    const c = chdBySerial.get(sn);
    if (c) return { mu: c.chd, mn: 'chd' };
  }
  const rk = normNameKey(String(name).replace(/\.(?:iso|bin|img|chd|cso|zso)$/i, ''));
  const rs = romsfun[rk];
  if (rs && rs.slug && rs.gid && rs.n) return { rs: `${rs.slug}/${rs.gid}/${rs.n}`, mn: 'romsfun' };
  const rp = romspediaFor(key, region);
  if (rp) return { mu: rp.dl.url, mn: 'romspedia' };
  return null;
}

const stats = { vimmEntries: 0, vimmMedia: 0, skippedNonGame: 0, skippedNoName: 0, skippedNonGameTitle: 0, byRx: {}, covers: 0, noCover: 0, genres: {}, noGenre: 0 };

const flat = []; // every kept variant { entry, media }
for (const e of vimm) {
  stats.vimmEntries++;
  const vaultTitle = String(e.title || '').replace(SERIAL_IN_TITLE, '').trim();
  if (NOT_A_GAME_TITLE.test(vaultTitle)) { stats.skippedNonGameTitle += e.media.length; continue; }
  const entryHasMultiDisc = e.media.length > 1;
  for (const m of e.media) {
    stats.vimmMedia++;
    const good = String(m.name || '').trim();
    if (!good) { stats.skippedNoName++; continue; }
    if (NOT_A_GAME_TITLE.test(good) || isNonGameMedia(good)) { stats.skippedNonGame++; continue; }
    const serials = serialList(m.serial);
    const primarySerial = serials[0] || '';
    let r = regionCode(e.regions, good);
    // multi-disc: tag the disc number into the region chip ("US D2")
    const dm = good.match(DISC_IN_NAME);
    if (dm && (entryHasMultiDisc || /disc\s*\d/i.test(e.title || ''))) {
      r = `${r || 'PS2'} D${dm[1]}`;
    } else if (!r) {
      r = 'PS2';
    }
    flat.push({ e, m, vaultTitle, serials, primarySerial, region: r, good });
  }
}

// romspedia: direct zip links for titles not already in the vimm set
const haveKeys = new Set(flat.map((f) => canonicalKey(f.vaultTitle)));

// per-media metadata
function metaFor(serials, titleKey) {
  let genre = new Set();
  let date = '';
  for (const sn of serials) {
    const o = oplBySerial.get(sn);
    if (o && o.genre) { const g = oplGenres(o.genre); if (g.size) { for (const c of g) genre.add(c); break; } }
  }
  if (!genre.size) {
    for (const sn of serials) {
      const o = oplBySerial.get(sn);
      if (o && o.genre) { for (const c of oplGenres(o.genre)) genre.add(c); }
    }
  }
  if (!genre.size) for (const sn of serials) {
    const f = fkBySerial.get(sn);
    if (f && f.genero) { const g = fkwebGenres(f.genero); if (g.size) { genre = g; break; } }
  }
  if (!genre.size) {
    const f = fkByTitle.get(titleKey);
    if (f && f.genero) genre = fkwebGenres(f.genero);
  }
  if (!genre.size) {
    for (const sn of serials) {
      const p = pnBySerial.get(sn);
      if (p) { const g = playniteGenres(p); if (g.size) { genre = g; break; } }
    }
  }
  if (!genre.size) {
    const p = pnByTitle.get(titleKey);
    if (p) genre = playniteGenres(p);
  }
  if (!genre.size) {
    for (const [re, cats] of TITLE_RULES) if (re.test(titleKey)) { genre = new Set(cats); break; }
  }
  // release date: LaunchBox (per-title, US first) then OPL (per serial) then fkweb
  date = lbDate(titleKey);
  if (!date) for (const sn of serials) {
    const o = oplBySerial.get(sn);
    if (o) { date = oplDateToIso(o.release); if (date) break; }
  }
  if (!date) for (const sn of serials) {
    const f = fkBySerial.get(sn);
    if (f && f.data) { date = String(f.data).slice(0, 10); break; }
  }
  return { genre, date };
}

const groups = new Map(); // key -> { key, variants: [] }
let nextId = 1;
for (const f of flat) {
  const key = canonicalKey(f.vaultTitle) || ('x' + f.e.id);
  const meta = metaFor(f.serials, key);
  const coverSerial = f.serials.find((sn) => covers[sn]) || '';
  const cu = coverSerial ? coverUrlFor(coverSerial) : '';
  const date = meta.date || '';
  const ts = date ? Math.floor(Date.parse(date + 'T00:00:00Z') / 1000) || 0 : 0;
  const v = {
    id: nextId++,
    tid: f.primarySerial,
    r: f.region,
    sz: Math.max(0, (Number(f.m.zippedKB) || 0) * 1024),
    d: date,
    ts,
    u: f.e.url,
    rk: 'none',
    cv: cu ? 1 : 0,
    k: 'disc',
    rx: 'vimm',
    fn: safeFn(f.good),
    _genre: meta.genre,
    _title: f.vaultTitle,
    _name: f.good,
    _ver: f.m.version || '',
    _mid: Number(f.m.mediaId) || 0,
    _mirror: mirrorFor(f.good, f.serials, key, f.region),
  };
  if (cu) v.cu = cu;
  let g = groups.get(key);
  if (!g) { g = { key, variants: [] }; groups.set(key, g); }
  g.variants.push(v);
}

// romspedia extras (titles not present in the vimm set)
let romsAdded = 0;
for (const r of romspedia) {
  if (!r.dl || !r.url || !r.dl.url) continue;
  const key = canonicalKey(r.title);
  if (!key || groups.has(key)) continue;
  const meta = metaFor([], key);
  const fnBase = r.dl.name || r.title;
  const v = {
    id: nextId++,
    tid: '',
    r: regionCode([], fnBase + ' ' + r.title) || 'PS2',
    sz: 0,
    d: meta.date || '',
    ts: meta.date ? Math.floor(Date.parse(meta.date + 'T00:00:00Z') / 1000) || 0 : 0,
    u: r.dl.url,
    rk: 'none',
    cv: 0,
    k: 'disc',
    rx: 'direct',
    fn: safeFn(fnBase),
    _genre: meta.genre,
    _title: r.title,
    _name: fnBase,
    _ver: '',
  };
  groups.set(key, { key, variants: [v] });
  romsAdded++;
}

// PS2 Classics from the PlayStation Store (PS3-Pro/PSN-Content database):
// official .pkg packages + RAP key. The console service downloads the package
// and decrypts the disc image out of it (rx "psn", RAP key in "kl"). They join
// the vimm title they match (same canonical name) or stand as their own card.
let psnAdded = 0;
const PSN_REGION = { US: 'US', EU: 'EU', JP: 'JP', ASIA: 'ASIA' };
for (const p of psnclassics) {
  if (!p || !p.pkg || !p.rap || !p.name) continue;
  const key = canonicalKey(p.name);
  if (!key) continue;
  let g = groups.get(key);
  if (!g) { g = { key, variants: [] }; groups.set(key, g); }
  if (g.variants.length >= 24) continue;
  if (g.variants.some((v) => v.rx === 'psn' && v.tid === p.tid)) continue;
  const meta = metaFor([], key);
  const reg = PSN_REGION[p.region] || p.region || 'PSN';
  const date = meta.date || '';
  const v = {
    id: nextId++,
    tid: p.tid || '',
    r: `${reg} PSN`,
    sz: Number(p.size) || 0,
    d: date,
    ts: date ? Math.floor(Date.parse(date + 'T00:00:00Z') / 1000) || 0 : 0,
    u: p.pkg,
    rk: 'none',
    cv: 0,
    k: 'disc',
    rx: 'psn',
    fn: safeFn(`${p.name} (PSN Classic)`),
    _genre: meta.genre,
    _title: p.name,
    _name: p.name,
    _ver: '',
    _kl: p.rap,
  };
  g.variants.push(v);
  psnAdded++;
}

// ---- per-group output -----------------------------------------------------------------
const MAX_VARS = 24;
const out = [];
let maxVars = 0;
const varSort = (a, b) => {
  const ra = REGION_ORDER[a.r.split(' ')[0]] ?? 9, rb = REGION_ORDER[b.r.split(' ')[0]] ?? 9;
  return ra - rb || a.r.localeCompare(b.r) || a.id - b.id;
};
for (const g of groups.values()) {
  let vars = g.variants.slice().sort(varSort);
  // one variant per games-folder name (two releases that sanitise to the same name)
  const seenFn = new Set();
  vars = vars.filter((v) => { const k = v.fn.toLowerCase(); if (seenFn.has(k)) return false; seenFn.add(k); return true; });
  if (vars.length > MAX_VARS) vars = vars.slice(0, MAX_VARS);
  if (!vars.length) continue;
  // display title: prefer the title of a US/EU variant, shortest clean one
  const titleVote = new Map();
  for (const v of vars) titleVote.set(v._title, (titleVote.get(v._title) || 0) + 1);
  let title = vars[0]._title;
  let best = -Infinity;
  for (const [t] of titleVote) {
    const clean = !/\(\s*(?:disc|disk)\s*\d+\s*\)/i.test(t) && !SERIAL_IN_TITLE.test(t) && !/\[[^\]]*\]/.test(t);
    const us = /\(USA\)|usa/i.test(vars.find((v) => v._title === t)?._name || '') ? 1 : 0;
    const score = (clean ? 1e6 : 0) + us * 1e5 - t.length;
    if (score > best) { best = score; title = t; }
  }
  // drop a trailing "(Subsistence)"-style tag that just repeats a word already in the title
  {
    const m = title.match(/^(.*\S)\s*\(([^()]+)\)\s*$/);
    if (m) {
      const words = m[2].toLowerCase().split(/[^a-z0-9]+/).filter((w) => w.length >= 4);
      const base = m[1].toLowerCase();
      if (words.length && words.every((w) => base.includes(w))) title = m[1].trim();
    }
  }
  // genre mask: union of variant genres, cleaned
  let catSet = new Set();
  for (const v of vars) for (const c of v._genre) catSet.add(c);
  catSet = postClean(catSet);
  let gmask = 0;
  for (const c of catSet) gmask |= GBIT.get(c) || 0;
  if (gmask) {
    for (const c of catSet) stats.genres[c] = (stats.genres[c] || 0) + 1;
  } else stats.noGenre++;

  const entry = {
    id: vars[0].id,
    t: title,
    v: vars.map((v) => {
      const o = { id: v.id, tid: v.tid, r: v.r, sz: v.sz, d: v.d, ts: v.ts, u: v.u, rk: v.rk, cv: v.cv };
      if (v.cu) o.cu = v.cu;
      o.k = v.k; o.rx = v.rx; o.fn = v.fn;
      if (v._ver) o.ver = v._ver;
      if (v._mid) o.mid = v._mid;
      if (v._kl) o.kl = v._kl;
      if (v._mirror) {
        if (v._mirror.mu) o.mu = v._mirror.mu;
        if (v._mirror.rs) o.rs = v._mirror.rs;
        if (v._mirror.mn) o.mn = v._mirror.mn;
      }
      return o;
    }),
  };
  if (gmask) entry.g = gmask;
  out.push(entry);
  if (vars.length > maxVars) maxVars = vars.length;
  stats.byRx[vars[0].rx] = (stats.byRx[vars[0].rx] || 0) + 1;
  for (const v of vars) { if (v.cv) stats.covers++; else stats.noCover++; }
}

out.sort((a, b) => a.t.localeCompare(b.t, 'en', { sensitivity: 'base' }) || a.id - b.id);
fs.mkdirSync(path.dirname(OUT), { recursive: true });
fs.writeFileSync(OUT, out.map((e) => JSON.stringify(e)).join('\n') + '\n');

// ---- dlpsgame gap report (informational) ----------------------------------------------
if (dlpsgame.length) {
  const catKeys = new Set(out.map((e) => canonicalKey(e.t)));
  const gaps = [];
  const seen = new Set();
  for (const p of dlpsgame) {
    const t = String(p.title || '').replace(/\s*\((?:USA|Europe|Japan|PS2|ISO)\)\s*$/i, '').trim();
    const k = canonicalKey(t);
    if (!k || catKeys.has(k) || seen.has(k)) continue;
    seen.add(k);
    gaps.push({ title: t, url: p.url, date: p.date });
  }
  fs.mkdirSync(path.dirname(OUT_GAPS), { recursive: true });
  fs.writeFileSync(OUT_GAPS, JSON.stringify({ generatedAt: new Date().toISOString(), count: gaps.length, gaps }, null, 1));
  stats.dlpsGaps = gaps.length;
}

stats.titles = out.length;
stats.variants = out.reduce((a, e) => a + e.v.length, 0);
stats.mirrorChd = stats.mirrorRomsfun = stats.mirrorRomspedia = stats.noMirror = 0;
for (const e of out) {
  for (const v of e.v) {
    if (v.rx !== 'vimm') continue;
    if (v.mu && v.mn === 'chd') stats.mirrorChd++;
    else if (v.rs) stats.mirrorRomsfun++;
    else if (v.mu) stats.mirrorRomspedia++;
    else stats.noMirror++;
  }
}
stats.romspediaAdded = romsAdded;
stats.psnClassicsAdded = psnAdded;
stats.maxVarsInGroup = maxVars;
console.log(JSON.stringify(stats, null, 1));
console.log(`wrote ${out.length} titles (${stats.variants} variants, max ${maxVars} per title) -> ${path.relative(ROOT, OUT)} (${fs.statSync(OUT).size} bytes)`);
