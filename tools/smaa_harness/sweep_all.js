// Parameter sweep over the harness scenes. Stage 1 grids edge kind, luma/colour threshold, local contrast
// and depth threshold; stage 2 takes the best of those and grids blend strength and search steps.
// Writes <out>/sweep.json and prints the leaders. node tools/smaa_harness/sweep_all.js <out-dir>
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
const OFF = 9;
const base = { threshold: 0.10, localContrast: 2.0, blendStrength: 1.0, maxSteps: 16, normalThreshold: OFF, depthThreshold: OFF };
const mk = (label, kind, flags, over) => ({ label, kind, flags, over: { ...base, ...over }, params: { kind, flags, ...base, ...over } });
(async () => {
  const outDir = process.argv[2]; fs.mkdirSync(outDir, { recursive: true });
  const b64 = (ta) => Buffer.from(ta.buffer, ta.byteOffset, ta.byteLength).toString('base64');
  const data = {};
  for (const [n, f] of [['A', sceneA], ['B', sceneB]]) { const r = render(f()); data[n] = { colour: b64(r.colour), nrm: b64(r.nrm), depth: b64(r.depth) }; }
  const zones = {
    A: [['light', [0, 0, 170, 384]], ['grey', [170, 0, 340, 230]], ['black', [170, 230, 340, 384]], ['green', [340, 0, 512, 384]]],
    B: [['top', [0, 0, 512, 165]], ['middle', [0, 165, 512, 265]], ['bottom', [0, 265, 512, 384]]],
  };
  const browser = await chromium.launch({ args: ['--no-sandbox', '--enable-unsafe-webgpu', '--enable-features=Vulkan,WebGPU', '--use-angle=swiftshader', '--use-webgpu-adapter=swiftshader', '--ignore-gpu-blocklist', '--enable-unsafe-swiftshader'] });
  const page = await browser.newPage();
  page.on('pageerror', (e) => console.log('[pageerror]', e.message));
  await new Promise((ok) => server.listen(0, '127.0.0.1', ok));
  await page.goto('http://localhost:' + server.address().port + '/tools/smaa_harness/page.html');
  const evalCfgs = (cfgs) => page.evaluate(([d, o, c, z]) => window.sweep(d, o, c, z), [data, base, cfgs, zones]);
  const all = [];
  const run = async (cfgs) => { const rows = await evalCfgs(cfgs); rows.forEach((r, i) => all.push({ ...cfgs[i].params, label: cfgs[i].label, ms: r.ms, scores: r.scores })); return rows.map((r, i) => ({ ...cfgs[i].params, label: cfgs[i].label, ms: r.ms, scores: r.scores })); };
  const avg = (r) => (r.scores['A whole'] + r.scores['B whole']) / 2;

  // Reference points.
  const refs = [
    mk('unprocessed', 'luma', 0, {}), // placeholder replaced below
  ];
  refs.length = 0;
  refs.push(mk('SMAA reference (luma 0.10, no fixes, no geometric)', 'luma', 0, {}));
  refs.push(mk('mod today (luma 0.20, geometric: normal 5% + depth 2%)', 'luma', 1, { threshold: 0.20, normalThreshold: 0.05, depthThreshold: 0.02 }));
  refs.push(mk('mod today + thin/diagonal fixes', 'luma', 7, { threshold: 0.20, normalThreshold: 0.05, depthThreshold: 0.02 }));
  const refRows = await run(refs);

  // Stage 1.
  const s1 = [];
  for (const kind of ['luma', 'colour']) for (const threshold of [0.05, 0.08, 0.10, 0.15, 0.20]) for (const localContrast of [1.5, 2, 3, 4]) for (const depth of [OFF, 0.02, 0.05]) {
    s1.push(mk(kind + ' t' + threshold + ' lc' + localContrast + (depth === OFF ? ' nodepth' : ' d' + depth), kind, depth === OFF ? 6 : 7, { threshold, localContrast, depthThreshold: depth }));
  }
  console.log('stage 1: ' + s1.length + ' configs'); const t0 = Date.now();
  const r1 = await run(s1);
  console.log('stage 1 took ' + ((Date.now() - t0) / 1000).toFixed(0) + 's');
  r1.sort((a, b) => avg(a) - avg(b));
  // Stage 2 on the 6 best distinct stage-1 results.
  const s2 = [];
  for (const b of r1.slice(0, 6)) for (const blendStrength of [0.75, 1.0, 1.25, 1.5]) for (const maxSteps of [8, 16, 32]) {
    if (blendStrength === 1.0 && maxSteps === 16) continue;
    s2.push(mk(b.label + ' bs' + blendStrength + ' st' + maxSteps, b.kind, b.flags, { threshold: b.threshold, localContrast: b.localContrast, depthThreshold: b.depthThreshold, blendStrength, maxSteps }));
  }
  console.log('stage 2: ' + s2.length + ' configs');
  const r2 = await run(s2);
  fs.writeFileSync(path.join(outDir, 'sweep.json'), JSON.stringify({ refs: refRows, all }, null, 1));
  const line = (r) => (r.label.padEnd(58) + 'A ' + r.scores['A whole'].toFixed(3) + '  B ' + r.scores['B whole'].toFixed(3) + '  avg ' + avg(r).toFixed(3) + '  ms ' + r.ms.toFixed(0));
  console.log('\nreferences'); refRows.forEach((r) => console.log(line(r)));
  const pool = [...r1, ...r2].sort((a, b) => avg(a) - avg(b));
  console.log('\ntop 12 overall'); pool.slice(0, 12).forEach((r) => console.log(line(r)));
  await browser.close(); server.close();
})();
