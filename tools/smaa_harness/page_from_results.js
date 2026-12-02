// Builds one self-contained HTML page from a results folder written by run.js (collage PNGs plus
// scores.txt), for publishing as a private artifact. The PNGs are embedded byte-for-byte as data
// URIs, so a phone browser shows exact pixels. Nothing is written into the repo.
//
//   node tools/smaa_harness/page_from_results.js <results-dir> <out.html> "<page title>"
const fs = require('fs');
const path = require('path');
const [dir, out, title] = process.argv.slice(2);
if (!dir || !out || !title) { console.error('usage: page_from_results.js <results-dir> <out.html> <title>'); process.exit(2); }
const esc = (s) => s.replace(/&/g, '&amp;').replace(/</g, '&lt;');
const pngs = fs.readdirSync(dir).filter((f) => f.endsWith('.png')).sort((a, b) => (a.includes('full') ? -1 : 0) - (b.includes('full') ? -1 : 0) || a.localeCompare(b));
const scores = fs.existsSync(path.join(dir, 'scores.txt')) ? fs.readFileSync(path.join(dir, 'scores.txt'), 'utf8') : '';
const figs = pngs.map((f) => '<figure><figcaption>' + esc(f.replace('.png', '')) + '</figcaption><div class="scroll"><img alt="' + esc(f) +
  '" src="data:image/png;base64,' + fs.readFileSync(path.join(dir, f)).toString('base64') + '"></div></figure>').join('\n');
const html = `<title>${esc(title)}</title>
<meta name="claude:viewport-fit-sides" content="cover">
<style>
/* Layout: a plain column. Each collage is shown at native pixel size in its own horizontal scroller. */
:root { --bg: #f4f5f6; --fg: #1b1f23; --muted: #5d6670; --rule: #d3d8dd; --panel: #ffffff; --mono: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; }
@media (prefers-color-scheme: dark) { :root:not([data-theme="light"]) { --bg: #14171a; --fg: #e6e9ec; --muted: #9aa4ae; --rule: #2d343b; --panel: #1c2024; color-scheme: dark; } }
:root[data-theme="dark"] { --bg: #14171a; --fg: #e6e9ec; --muted: #9aa4ae; --rule: #2d343b; --panel: #1c2024; color-scheme: dark; }
body { background: var(--bg); color: var(--fg); font: 15px/1.5 system-ui, sans-serif; padding-block: 20px; padding-left: max(16px, env(safe-area-inset-left, 0px)); padding-right: max(16px, env(safe-area-inset-right, 0px)); }
main { max-width: 900px; margin: 0 auto; display: flex; flex-direction: column; gap: 24px; }
h1 { font-size: 1.3rem; margin: 0; text-wrap: balance; }
p { margin: 0; color: var(--muted); max-width: 65ch; }
figure { margin: 0; display: flex; flex-direction: column; gap: 6px; min-width: 0; }
figcaption { font: 13px var(--mono); color: var(--muted); }
.scroll { overflow-x: auto; border: 1px solid var(--rule); background: var(--panel); min-width: 0; }
.scroll img { display: block; max-width: none; image-rendering: pixelated; }
pre { margin: 0; padding: 12px; overflow-x: auto; font: 12px/1.45 var(--mono); background: var(--panel); border: 1px solid var(--rule); }
</style>
<main>
<h1>${esc(title)}</h1>
<p>Lossless PNGs at native size. Swipe sideways inside an image to see all of it. Collage layout: aliased and ground truth on top, SMAA and SMAA with geometric edges in the middle, then colour edges and luma plus strict colour edges.</p>
${scores ? '<pre>' + esc(scores) + '</pre>' : ''}
${figs}
</main>
`;
fs.writeFileSync(out, html);
console.log(out + ': ' + (html.length / 1e6).toFixed(2) + ' MB, ' + pngs.length + ' images');
