'use strict';
// Synthetic edge-pattern scene with an exact ground truth, for diagnosing the blend stage. A grid of
// 64x48 panels, 8 slopes across, 8 patterns down. Each panel: black background, white shape, drawn
// with 16x16 samples per pixel for the truth and one centre sample for the aliased image.
// Rows: for horizontal-ish (4) then vertical-ish (4): [bright below a line (its top edge),
// bright above a line (its bottom edge), a 1px line, a 2px line].
const W = 512, H = 384, PW = 64, PH = 48, MARGIN = 3;
const SLOPES = [2, 4, 8, 12, 18, 25, 35, 45];
const ROWS = ['top edge', 'bottom edge', '1px line', '2px line'];
const BG = 0.04, FG = 0.96;
const inShape = (row, tanA, u, v) => {
  // u along the line, v across it (both relative to the panel centre); line is v = tanA * u.
  const d = (v - tanA * u) / Math.sqrt(1 + tanA * tanA); // signed distance, + = below/right of the line
  switch (row) { case 0: return d >= 0; case 1: return d <= 0; case 2: return Math.abs(d) <= 0.5; default: return Math.abs(d) <= 1; }
};
function build(phase) {
  phase = phase || 0; // sub-pixel shift of every shape, so diagonal staircases are tested at several phases
  const colour = new Uint8Array(W * H * 4), truth = new Uint8Array(W * H * 4);
  const sample = (x, y) => {
    // (v is shifted by phase below)
    const col = Math.floor(x / PW), row = Math.floor(y / PH);
    if (col < 0 || col >= 8 || row < 0 || row >= 8) return BG;
    const px = x - col * PW, py = y - row * PH;
    if (px < MARGIN || px > PW - MARGIN || py < MARGIN || py > PH - MARGIN) return BG;
    const vertical = row >= 4, pat = row % 4, t = Math.tan(SLOPES[col] * Math.PI / 180);
    const u = vertical ? py - PH / 2 : px - PW / 2, v = (vertical ? px - PW / 2 : py - PH / 2) - phase;
    return inShape(pat, t, u, v) ? FG : BG;
  };
  const u8 = (v) => Math.round(Math.min(1, Math.max(0, v)) * 255);
  const SS = 16;
  for (let y = 0; y < H; y++) for (let x = 0; x < W; x++) {
    const o = (y * W + x) * 4;
    const c = u8(sample(x + 0.5, y + 0.5));
    colour[o] = colour[o + 1] = colour[o + 2] = c; colour[o + 3] = 255;
    let s = 0;
    for (let j = 0; j < SS; j++) for (let i = 0; i < SS; i++) s += sample(x + (i + 0.5) / SS, y + (j + 0.5) / SS);
    const t = u8(s / (SS * SS));
    truth[o] = truth[o + 1] = truth[o + 2] = t; truth[o + 3] = 255;
  }
  const nrm = new Uint32Array(W * H), depth = new Float32Array(W * H);
  const zones = [];
  ROWS.forEach((n, i) => zones.push([n + ' (near-horizontal)', [0, i * PH + 8, W, (i + 1) * PH - 8 + 8 - 8]]));
  ROWS.forEach((n, i) => zones.push([n + ' (near-vertical)', [0, (4 + i) * PH + 8, W, (5 + i) * PH - 8]]));
  SLOPES.forEach((a, c) => zones.push(['slope ' + a + ' deg', [c * PW + 8, 8, (c + 1) * PW - 8, H - 8]]));
  return { colour, truth, nrm, depth, zones };
}
module.exports = { build, W, H, PW, PH, SLOPES, ROWS };
