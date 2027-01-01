/* Takes the screenshots in docs/screenshots from main/web/index.html, with made-up data instead of a device.
 *   npm install playwright && npx playwright install chromium && node tools/screenshots.cjs
 * CHROME=/path/to/chrome and PLAYWRIGHT=/path/to/playwright-core use what is there already. */
const { chromium } = require(process.env.PLAYWRIGHT || 'playwright'), fs = require('fs'), path = require('path');
const root = path.join(__dirname, '..'), out = process.argv[2] || path.join(root, 'docs/screenshots');
const html = fs.readFileSync(path.join(root, 'main/web/index.html'), 'utf8');
const SHOW = ['overview', 'watch', 'notifications', 'webhooks'];      /* the others are only checked for errors */
const now = Math.floor(Date.UTC(2027, 0, 9, 2, 42, 10) / 1000), tz = 36000, day = Math.floor((now + tz) / 86400);
const A = 1234567890, B = 2345678901;
const link = { paired: true, connected: true, ready: true, need_pin: false, syncing: false, notifications: true, can_alert: true, buttons: 'named' };
const watches = [
  { serial: A, product: 2691, model: 'Forerunner 935', address: 'c0:11:22:33:44:55', ...link, tz, last_sync: now - 130, steps: { value: 8432, at: now - 130, day }, heart_rate: { value: 62, at: now - 130 } },
  { serial: B, product: 3869, model: 'Forerunner 55', address: 'd0:66:77:88:99:aa', ...link, syncing: true, tz, last_sync: now - 710, steps: { value: 11207, at: now - 710, day }, heart_rate: { value: 78, at: now - 710 } },
];
const hex = n => n.toString(16).padStart(8, '0'), t0 = now - 631065600;
const files = []; for (let i = 0; i < 9; i++) for (const [serial, product, k] of [[A, 2691, 0], [B, 3869, 900]])
  files.push({ name: `${'amsmmfmam'[i]}_${hex(t0 - i * 21000 - k)}_${(0x90 - i).toString(16).padStart(4, '0')}.fit`, size: [48210, 2211, 8120, 940, 1822, 377, 3015, 91377, 760][i] + k, product, serial });
const hook = (kind, serial, mode, url = '') => ({ kind, serial, mode, url, signed: mode === 'own', history: true, state: true, gone: false });
const answer = { '/api/status': { fw: 'v0.7.0', uptime: 1216800, heap: 74000, heap_min: 31000, watches: { paired: 2, connected: 2, ready: 2, need_pin: false },
    sync: { running: true, ok: 1, fail: 0, skip: 84, file: files[1].name, off: 31200, size: 49110, last: now - 130 }, uploads_failing_h: 0,
    cfg: { health: true, alltypes: true, autoupdate: true, autodump: false, archive: false, netdebug: false, legacy: false }, time: { set: true, unix: now, tz },
    wifi: { state: 'connected', ssid: 'Home', ip: '192.168.1.50', rssi: -47, reason: 0, saved: true, ap: false, ap_ssid: '', ap_clients: 0 }, storage: { total: 888791, used: 431000 } },
  '/api/watches': watches, '/api/files': files, '/api/oauth': { pending: false }, '/api/proxy': { log: [], now: 1216800 },
  '/api/watch/nearby': [{ addr: 'e0:12:34:56:78:9a', name: 'Forerunner', rssi: -58, age: 1 }],
  '/api/notify': { watches: watches.map(w => ({ watch: w.serial, connected: true, ready: true, buttons: 'named', can_alert: true })) },
  '/api/webhooks': { watches: watches.map(({ serial, product, model }) => ({ serial, product, model })), waiting: 0, dropped: 0, now: 1216800,
    hooks: [hook('files', 0, 'own', 'https://example.net/garmin/files'), hook('files', A, 'global'), hook('files', B, 'global'), hook('health', 0, 'own', 'https://example.net/garmin/health'), hook('health', A, 'global'), hook('health', B, 'global')],
    log: [['state', A, 40], ['file ' + files[0].name, A, 130], ['history ' + files[2].name, A, 134], ['state', B, 620], ['file ' + files[3].name, B, 660]].map(([what, serial, ago]) => ({ what, serial, t: 1216800 - ago, http: 200, ms: 2800 + ago })) },
  '/api/update': { running: 'v0.7.0', state: 'idle', percent: 0, latest: 'v0.7.0', kind: 'none', rolled_back: false, error: '', age: 3600 },
  '/api/wifi/scan': { scanning: false, age: 5, networks: [{ ssid: 'Home', rssi: -47, secure: true }, { ssid: 'Guest', rssi: -52, secure: true }] } };
(async () => {
  const b = await chromium.launch(process.env.CHROME ? { executablePath: process.env.CHROME } : {}); let bad = 0;
  const open = async (opt, tab) => {
    const p = await b.newPage({ deviceScaleFactor: 2, ...opt });
    p.on('pageerror', e => { console.log('PAGE ERROR', tab, e.message); bad++; });
    await p.clock.install({ time: now * 1000 });
    await p.route('http://garmin-esp.local/**', r => { const u = new URL(r.request().url());
      if (u.pathname === '/') return r.fulfill({ contentType: 'text/html', body: html });
      if (!(u.pathname in answer)) { console.log('NO ANSWER FOR', u.pathname); bad++; }
      return r.fulfill({ json: r.request().method() === 'GET' ? answer[u.pathname] ?? {} : { ok: true, msg: '' } }); });
    await p.goto('http://garmin-esp.local/#' + tab); await p.clock.runFor(3500); await p.waitForTimeout(250);
    return p; };
  for (const tab of ['overview', 'files', 'watch', 'notifications', 'webhooks', 'wifi', 'settings']) {
    const p = await open({ viewport: { width: 800, height: 700 } }, tab);
    if (tab === 'files') for (const d of await p.$$('details')) await d.evaluate((e, i) => { e.open = true; });
    if (tab === 'notifications') { await p.selectOption('#nWatch', String(A)); await p.clock.runFor(2500); await p.waitForTimeout(150); }
    const end = await p.evaluate(t => Math.ceil(document.getElementById(t).getBoundingClientRect().bottom) + 24, tab);
    if (SHOW.includes(tab)) await p.screenshot({ path: `${out}/${tab}.png`, fullPage: true, clip: { x: 0, y: 0, width: 800, height: Math.min(end, { notifications: 655, webhooks: 672 }[tab] ?? 900) } });
    const wide = await p.evaluate(() => document.documentElement.scrollWidth - innerWidth); if (wide > 0) { console.log('TOO WIDE', tab, wide); bad++; }
    await p.close();
  }
  const p = await open({ viewport: { width: 390, height: 780 }, colorScheme: 'dark' }, 'overview');
  await p.screenshot({ path: `${out}/phone-dark.png` });
  await b.close(); process.exit(bad ? 1 : 0);
})();
