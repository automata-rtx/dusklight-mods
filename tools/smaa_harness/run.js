// Drives page.html in headless Chromium (software WebGPU) and writes PNGs plus metrics.
//
//   NODE_PATH=$(npm root -g) node tools/smaa_harness/run.js <out-dir> [key=value ...]
//
// Serves the repo root from a throwaway local server (the page needs a secure context, which
// localhost is, and fetches the real shaders from mods/smaa/res), then shuts it down.
// Options (defaults are the mod's defaults): threshold=0.20 localContrast=2.0 blendStrength=1.0
// maxSteps=16 normalThreshold=0.05 depthThreshold=0.02.
const { chromium } = require('playwright');
const fs = require('fs');
const path = require('path');
const http = require('http');

const repoRoot = path.resolve(__dirname, '..', '..');
const server = http.createServer((req, res) => {
  const file = path.join(repoRoot, decodeURIComponent(req.url.split('?')[0]));
  if (!file.startsWith(repoRoot) || !fs.existsSync(file) || fs.statSync(file).isDirectory()) { res.writeHead(404); res.end(); return; }
  res.writeHead(200, { 'Content-Type': file.endsWith('.html') ? 'text/html' : 'text/plain' });
  fs.createReadStream(file).pipe(res);
});

(async () => {
  const outDir = process.argv[2];
  if (!outDir) { console.error('usage: run.js <out-dir> [key=value ...]'); process.exit(2); }
  const opts = { threshold: 0.20, localContrast: 2.0, blendStrength: 1.0, maxSteps: 16, normalThreshold: 0.05, depthThreshold: 0.02 };
  for (const kv of process.argv.slice(3)) { const [k, v] = kv.split('='); opts[k] = Number(v); }
  fs.mkdirSync(outDir, { recursive: true });

  const browser = await chromium.launch({ args: ['--no-sandbox', '--enable-unsafe-webgpu', '--enable-features=Vulkan,WebGPU',
    '--use-angle=swiftshader', '--use-webgpu-adapter=swiftshader', '--ignore-gpu-blocklist', '--enable-unsafe-swiftshader'] });
  const page = await browser.newPage();
  page.on('console', (m) => console.log('[page]', m.text()));
  page.on('pageerror', (e) => console.log('[pageerror]', e.message));
  await new Promise((ok) => server.listen(0, '127.0.0.1', ok));
  await page.goto('http://localhost:' + server.address().port + '/tools/smaa_harness/page.html');
  const r = await page.evaluate((o) => window.run(o), opts);
  for (const [name, url] of Object.entries(r.files)) {
    fs.writeFileSync(path.join(outDir, name), Buffer.from(url.split(',')[1], 'base64'));
  }
  if (r.errors.length) console.log('GPU errors:', r.errors);
  console.log('options', JSON.stringify(opts));
  console.log('MAE vs the 8x8 supersampled reference (lower is better); bad = pixels off by more than 20 levels');
  console.log('panel                      MAE: aliased   luma  +geo     bad: aliased   luma   +geo');
  for (const m of r.metrics) {
    const f = (v) => v.toFixed(2).padStart(6);
    const i = (v) => String(v).padStart(6);
    console.log(m.panel.padEnd(26) + '     ' + f(m.aliased.mae) + f(m.luma.mae) + f(m.geo.mae) + '          ' +
      i(m.aliased.bad) + i(m.luma.bad) + i(m.geo.bad));
  }
  await browser.close();
  server.close();
})();
