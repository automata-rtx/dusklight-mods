// Runs SMAA (the mod's real shaders) on both harness scenes in headless Chromium (software WebGPU),
// scores it against the ground truth and writes collages.
//
//   NODE_PATH=$(npm root -g) node tools/smaa_harness/run.js <out-dir> [key=value ...] [crop=Scene:name:x,y,w,h,zoom ...]
//
// Every collage is 2x2: aliased (top left), ground truth (top right), SMAA (bottom left), SMAA + geometric edges (bottom right).
// Serves the repo root from a throwaway local server (the page needs a secure context, which
// localhost is, and fetches the real shaders from mods/smaa/res), then shuts it down.
// Options default to SMAA's reference values: threshold=0.10 localContrast=2.0 maxSteps=16, and
// blendStrength=1.0; normalThreshold=0.05 and depthThreshold=0.02 only matter with geometric edges.
const { chromium } = require('playwright');
const fs = require('fs');
const path = require('path');
const http = require('http');
const { sceneA, sceneB, render } = require('./scenes');

const repoRoot = path.resolve(__dirname, '..', '..');
const server = http.createServer((req, res) => {
  const file = path.join(repoRoot, decodeURIComponent(req.url.split('?')[0]));
  if (!file.startsWith(repoRoot) || !fs.existsSync(file) || fs.statSync(file).isDirectory()) { res.writeHead(404); res.end(); return; }
  const type = file.endsWith('.html') ? 'text/html' : file.endsWith('.png') ? 'image/png' : 'text/plain';
  res.writeHead(200, { 'Content-Type': type });
  fs.createReadStream(file).pipe(res);
});

(async () => {
  const outDir = process.argv[2];
  if (!outDir) { console.error('usage: run.js <out-dir> [key=value ...]'); process.exit(2); }
  const opts = { threshold: 0.10, localContrast: 2.0, blendStrength: 1.0, maxSteps: 16, normalThreshold: 0.05, depthThreshold: 0.02 };
  const crops = {};
  for (const kv of process.argv.slice(3)) {
    const [k, v] = kv.split('=');
    if (k === 'crop') { const [s, n, r] = v.split(':'); const p = r.split(',').map(Number); (crops[s] = crops[s] || []).push([n, p.slice(0, 4), p[4]]); }
    else opts[k] = Number(v);
  }
  fs.mkdirSync(outDir, { recursive: true });

  const b64 = (ta) => Buffer.from(ta.buffer, ta.byteOffset, ta.byteLength).toString('base64');
  const data = {};
  for (const [name, mk] of [['A', sceneA], ['B', sceneB]]) {
    const r = render(mk());
    if (r.backfacing) throw new Error('scene ' + name + ' has back-facing normals: ' + r.backfacing);
    data[name] = { colour: b64(r.colour), nrm: b64(r.nrm), depth: b64(r.depth) };
  }

  const browser = await chromium.launch({ args: ['--no-sandbox', '--enable-unsafe-webgpu', '--enable-features=Vulkan,WebGPU',
    '--use-angle=swiftshader', '--use-webgpu-adapter=swiftshader', '--ignore-gpu-blocklist', '--enable-unsafe-swiftshader'] });
  const page = await browser.newPage();
  page.on('console', (m) => console.log('[page]', m.text()));
  page.on('pageerror', (e) => console.log('[pageerror]', e.message));
  await new Promise((ok) => server.listen(0, '127.0.0.1', ok));
  await page.goto('http://localhost:' + server.address().port + '/tools/smaa_harness/page.html');
  const r = await page.evaluate(([d, o, c]) => window.run(d, o, c), [data, opts, crops]);
  for (const [name, url] of Object.entries(r.files)) fs.writeFileSync(path.join(outDir, name), Buffer.from(url.split(',')[1], 'base64'));
  if (r.errors.length) console.log('GPU errors:', r.errors);
  console.log('options', JSON.stringify(opts));
  console.log('error vs the 16x16 ground truth: mean (0-255 levels); pixels off by >8 / >32 levels');
  console.log('scene            mean      >8     >32');
  for (const m of r.metrics) for (const [label, s] of [['aliased', m.aliased], ['SMAA', m.smaa], ['SMAA+geometric', m.geo]]) {
    console.log((m.scene + ' ' + label).padEnd(18) + s.mae.toFixed(3).padStart(6) + String(s.over8).padStart(8) + String(s.over32).padStart(8));
  }
  await browser.close();
  server.close();
})();
