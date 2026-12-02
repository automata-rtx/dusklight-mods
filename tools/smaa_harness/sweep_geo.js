// Sweeps the geometric-edge thresholds (with the thin-line and diagonal fixes on) and prints mean
// error per zone. node tools/smaa_harness/sweep_geo.js
const { chromium } = require('playwright');
const fs = require('fs'), path = require('path'), http = require('http');
const { sceneA, sceneB, render } = require('./scenes');
const repoRoot = path.resolve(__dirname, '..', '..');
const server = http.createServer((req, res) => {
  const file = path.join(repoRoot, decodeURIComponent(req.url.split('?')[0]));
  if (!file.startsWith(repoRoot) || !fs.existsSync(file) || fs.statSync(file).isDirectory()) { res.writeHead(404); res.end(); return; }
  res.writeHead(200, { 'Content-Type': file.endsWith('.html') ? 'text/html' : file.endsWith('.png') ? 'image/png' : 'text/plain' });
  fs.createReadStream(file).pipe(res);
});
(async () => {
  const b64 = (ta) => Buffer.from(ta.buffer, ta.byteOffset, ta.byteLength).toString('base64');
  const data = {};
  for (const [n, mk] of [['A', sceneA], ['B', sceneB]]) { const r = render(mk()); data[n] = { colour: b64(r.colour), nrm: b64(r.nrm), depth: b64(r.depth) }; }
  const zones = {
    A: [['light', [0, 0, 170, 384]], ['grey', [170, 0, 340, 230]], ['black', [170, 230, 340, 384]], ['green', [340, 0, 512, 384]]],
    B: [['top', [0, 0, 512, 165]], ['middle', [0, 165, 512, 265]], ['bottom', [0, 265, 512, 384]]],
  };
  const OFF = 9; // above any possible step: switches that test off
  const cfgs = [{ label: 'no geometric edges', flags: 6 }];
  if (process.argv[2] === 'colour') {
    const N = (label, kind, flags, n, d) => cfgs.push({ label, kind, flags, over: { normalThreshold: n, depthThreshold: d } });
    N('luma + depth 0.02', 'luma', 7, OFF, 0.02);
    N('colour (no geometric)', 'colour', 6, OFF, OFF);
    N('colour + depth 0.01', 'colour', 7, OFF, 0.01);
    N('colour + depth 0.02', 'colour', 7, OFF, 0.02);
    N('colour + depth 0.05', 'colour', 7, OFF, 0.05);
    N('colour + depth 0.02 + normal 0.05', 'colour', 7, 0.05, 0.02);
  } else if (process.argv[2] === 'variants') {
    const N = (label, kind, n, d) => cfgs.push({ label, kind, flags: 7, over: { normalThreshold: n, depthThreshold: d } });
    N('depth 0.02 only', 'luma', OFF, 0.02);
    N('normal 0.05 only (as now)', 'luma', 0.05, OFF);
    N('normal 0.05, local contrast', 'geoLC', 0.05, OFF);
    N('normal 0.10, local contrast', 'geoLC', 0.10, OFF);
    N('normal 0.05, luma gate 0.03', 'geoGate', 0.05, OFF);
    N('depth + normal 0.05 (as now)', 'luma', 0.05, 0.02);
    N('depth + normal 0.05, loc. contrast', 'geoLC', 0.05, 0.02);
    N('depth + normal 0.10, loc. contrast', 'geoLC', 0.10, 0.02);
    N('depth + normal 0.05, luma gate', 'geoGate', 0.05, 0.02);
  } else for (const n of [0.02, 0.05, 0.1, 0.2, 0.35, 0.5]) cfgs.push({ label: 'normal ' + n + ' only', flags: 7, over: { normalThreshold: n, depthThreshold: OFF } });
  if (process.argv[2] !== 'variants') for (const d of [0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2]) cfgs.push({ label: 'depth ' + d + ' only', flags: 7, over: { normalThreshold: OFF, depthThreshold: d } });
  const browser = await chromium.launch({ args: ['--no-sandbox', '--enable-unsafe-webgpu', '--enable-features=Vulkan,WebGPU', '--use-angle=swiftshader', '--use-webgpu-adapter=swiftshader', '--ignore-gpu-blocklist', '--enable-unsafe-swiftshader'] });
  const page = await browser.newPage();
  await new Promise((ok) => server.listen(0, '127.0.0.1', ok));
  await page.goto('http://localhost:' + server.address().port + '/tools/smaa_harness/page.html');
  const opts = { threshold: 0.10, localContrast: 2.0, blendStrength: 1.0, maxSteps: 16, normalThreshold: 0.05, depthThreshold: 0.02 };
  const rows = await page.evaluate(([d, o, c, z]) => window.sweep(d, o, c, z), [data, opts, cfgs, zones]);
  const keys = Object.keys(rows[0].scores);
  console.log('mean error vs ground truth (0-255), thin-line and diagonal fixes on');
  console.log('config'.padEnd(26) + keys.map((k) => k.replace(' whole', ' all').padStart(9)).join(''));
  for (const r of rows) console.log(r.label.padEnd(26) + keys.map((k) => r.scores[k].toFixed(2).padStart(9)).join(''));
  await browser.close(); server.close();
})();
