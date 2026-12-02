'use strict';
// Renders the antialiasing ground truth for both scenes at several sample counts and reports how
// far each is from the densest one (i.e. how converged it is).
//
//   node tools/smaa_harness/reference.js <out-dir> [densest=16]
//
// Writes <scene>-ref<N>.rgba (raw RGBA8, kept for later comparisons) and a 2x PNG of the densest.
const fs = require('fs');
const path = require('path');
const { W, H, sceneA, sceneB, render, renderReference, png, zoomed } = require('./scenes');

const out = process.argv[2];
const densest = Number(process.argv[3] || 16);
if (!out) { console.error('usage: reference.js <out-dir> [densest]'); process.exit(2); }
fs.mkdirSync(out, { recursive: true });

const stats = (a, b) => {
  let sum = 0, max = 0, over2 = 0, over8 = 0, edge = 0;
  for (let i = 0; i < W * H; i++) {
    const o = i * 4, d = (Math.abs(a[o] - b[o]) + Math.abs(a[o + 1] - b[o + 1]) + Math.abs(a[o + 2] - b[o + 2])) / 3;
    sum += d; if (d > max) max = d; if (d > 2) over2++; if (d > 8) over8++;
  }
  return { mae: sum / (W * H), max, over2, over8 };
};

for (const [name, mk] of [['A', sceneA], ['B', sceneB]]) {
  const scene = mk(), counts = [1, 2, 4, 8, densest].filter((v, i, arr) => arr.indexOf(v) === i);
  const refs = {};
  for (const n of counts) {
    const t0 = Date.now();
    refs[n] = n === 1 ? render(scene).colour : renderReference(scene, n);
    fs.writeFileSync(path.join(out, name + '-ref' + n + '.rgba'), refs[n]);
    console.log(name + ' ' + n + 'x' + n + ' samples/pixel: ' + ((Date.now() - t0) / 1000).toFixed(0) + 's');
  }
  fs.writeFileSync(path.join(out, name + '-ref' + densest + '.png'), png(W * 2, H * 2, zoomed(refs[densest], 2)));
  console.log('  distance from the ' + densest + 'x' + densest + ' reference (mean error in 0-255 levels; pixels off by >2 / >8 levels)');
  for (const n of counts.filter((c) => c !== densest)) {
    const s = stats(refs[n], refs[densest]);
    console.log('  ' + (n === 1 ? 'no AA (1x1)' : n + 'x' + n).padEnd(12) + ' mean ' + s.mae.toFixed(3).padStart(7) + '  max ' + s.max.toFixed(0).padStart(3) +
      '  >2: ' + String(s.over2).padStart(6) + '  >8: ' + String(s.over8).padStart(6));
  }
}
