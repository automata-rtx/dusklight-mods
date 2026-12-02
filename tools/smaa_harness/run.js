// Runs SMAA (the mod's real shaders) on both harness scenes in headless Chromium (software WebGPU),
// scores it against the ground truth and writes collages.
//
//   NODE_PATH=$(npm root -g) node tools/smaa_harness/run.js <out-dir> [key=value ...] [crop=Scene:name:x,y,w,h,zoom ...]
//
// Every collage is 2x2: aliased | ground truth, SMAA with colour edges | the same plus thin-line and diagonal handling.
// Serves the repo root from a throwaway local server (the page needs a secure context, which
// localhost is, and fetches the real shaders from mods/smaa/res), then shuts it down.
// Options default to SMAA's reference values: threshold=0.10 localContrast=2.0 maxSteps=16, and
// blendStrength=1.0; normalThreshold=0.05 and depthThreshold=0.02 only matter with geometric edges.
const { chromium } = require('playwright');
const fs = require('fs');
const path = require('path');
const http = require('http');
const { sceneA, sceneB, render } = require('./scenes');
const synth = require('./synth');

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
  let synthZones = null;
  if (opts.synth) {
    // Synthetic edge patterns with an exact truth (see synth.js), instead of the two scenes.
    // Four sub-pixel phases (S0..S3); their rows are averaged into one "S" table below.
    for (const [i, ph] of [0, 0.25, 0.5, 0.75].entries()) {
      const sy = synth.build(ph); synthZones = sy.zones;
      data['S' + i] = { colour: b64(sy.colour), nrm: b64(sy.nrm), depth: b64(sy.depth), truth: b64(sy.truth) };
    }
  }
  if (!opts.synth) for (const [name, mk] of [['A', sceneA], ['B', sceneB]]) {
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
  const zones = {
    A: [['light wall', [0, 0, 170, 384]], ['grey wall', [170, 0, 340, 230]], ['black wall', [170, 230, 340, 384]], ['green wall', [340, 0, 512, 384]]],
    // Approximate horizontal bands: sky/hills/tree top, house/fence/grass band, receding ground.
    B: [['top (sky, hills, wires)', [0, 0, 512, 165]], ['middle (house, fence, grass)', [0, 165, 512, 265]], ['bottom (ground, path)', [0, 265, 512, 384]]],
  };
  if (synthZones) for (const k of Object.keys(data)) zones[k] = synthZones;
  const r = await page.evaluate(([d, o, c, z]) => window.run(d, o, c, z), [data, opts, crops, zones]);
  for (const [name, url] of Object.entries(r.files)) {
    if (name.endsWith('.raw')) { for (const [k, v] of Object.entries(url)) fs.writeFileSync(path.join(outDir, name.replace('.raw', '') + '-' + k + '.rgba'), Buffer.from(v, 'base64')); }
    else fs.writeFileSync(path.join(outDir, name), Buffer.from(url.split(',')[1], 'base64'));
  }
  if (r.errors.length) console.log('GPU errors:', r.errors);
  console.log('options', JSON.stringify(opts));
  if (synthZones) { // average the phases
    const agg = new Map();
    for (const m of r.metrics) {
      const a = agg.get(m.zone) || { scene: 'S', zone: m.zone, n: 0 };
      for (const k of Object.keys(m)) if (m[k] && typeof m[k] === 'object') { a[k] = a[k] || { mae: 0, over8: 0, over32: 0 }; for (const f of ['mae', 'over8', 'over32']) a[k][f] += m[k][f]; }
      a.n++; agg.set(m.zone, a);
    }
    r.metrics = [...agg.values()].map((a) => { for (const k of Object.keys(a)) if (a[k] && typeof a[k] === 'object') for (const f of ['mae', 'over8', 'over32']) a[k][f] /= a.n; return a; });
  }
  const lines = [];
  lines.push('options ' + JSON.stringify(opts));
  lines.push('error vs the 16x16 ground truth. Each cell: mean error (0-255) / % of pixels off by >8 / % off by >32. Lower is better.');
  const cols = opts.geo ? [['aliased', 'aliased'], ['smaa', 'luma'], ['both', '+normal+depth'], ['csmaa', '+normal'], ['cboth', '+depth']]
    : [['aliased', 'aliased'], ['smaa', 'luma'], ['both', 'luma+fixes'], ['csmaa', 'colour'], ['cboth', 'colour+fixes']];
  lines.push('zone'.padEnd(34) + cols.map(([, l]) => l.padStart(19)).join(''));
  for (const m of r.metrics) {
    lines.push((m.scene + ' ' + m.zone).padEnd(34) + cols.map(([k]) => (m[k].mae.toFixed(2) + ' / ' + m[k].over8.toFixed(1) + ' / ' + m[k].over32.toFixed(1)).padStart(19)).join(''));
  }
  console.log(lines.join('\n'));
  fs.writeFileSync(path.join(outDir, 'scores.txt'), lines.join('\n') + '\n');
  await browser.close();
  server.close();
})();
