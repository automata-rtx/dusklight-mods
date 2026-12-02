'use strict';
// Two synthetic test scenes for the SMAA harness, ray-traced from real 3D shapes so that colour,
// normal and depth always describe the same surface: all three come from the same ray hit.
//
// Output per scene, in the formats Dusklight gives SMAA (docs/normal_buffer_portability.md):
//   colour  RGBA8, gamma-encoded, lit, ONE sample per pixel (no antialiasing, as the game renders)
//   normal  RGB10A2 words, view space, n*0.5+0.5, alpha 3 (=1.0) valid / 0 none (sky)
//   depth   Float32, raw reversed-Z: NEAR / view-z, sky = 0
//
// View space: +X right, +Y up, the camera at the origin looks down -Z. A surface facing the camera
// has normal (0,0,1). Invented here: the depth mapping (NEAR / z) and the lighting.
//
//   node tools/smaa_harness/scenes.js <out-dir>    writes the colour / normal / depth PNGs
const zlib = require('zlib');
const fs = require('fs');
const path = require('path');

const W = 512, H = 384, F = 400, NEAR = 10;
const rad = (d) => d * Math.PI / 180;
const cl = (x, a, b) => (x < a ? a : x > b ? b : x);
const LIGHT = (() => { const v = [-0.4, 0.6, 0.7], l = Math.hypot(...v); return v.map((x) => x / l); })();

// ---------------------------------------------------------------- distance functions ------
const sdSphere = (x, y, z, cx, cy, cz, r) => Math.sqrt((x - cx) ** 2 + (y - cy) ** 2 + (z - cz) ** 2) - r;
function sdCapsule(x, y, z, ax, ay, az, bx, by, bz, r) {
  const pax = x - ax, pay = y - ay, paz = z - az, bax = bx - ax, bay = by - ay, baz = bz - az;
  const h = cl((pax * bax + pay * bay + paz * baz) / (bax * bax + bay * bay + baz * baz), 0, 1);
  const dx = pax - bax * h, dy = pay - bay * h, dz = paz - baz * h;
  return Math.sqrt(dx * dx + dy * dy + dz * dz) - r;
}
function sdBox(x, y, z, hx, hy, hz) {
  const qx = Math.abs(x) - hx, qy = Math.abs(y) - hy, qz = Math.abs(z) - hz;
  const ox = Math.max(qx, 0), oy = Math.max(qy, 0), oz = Math.max(qz, 0);
  return Math.sqrt(ox * ox + oy * oy + oz * oz) + Math.min(Math.max(qx, qy, qz), 0);
}
function sdTriangle(px, py, p0x, p0y, p1x, p1y, p2x, p2y) { // 2D, signed
  const e0x = p1x - p0x, e0y = p1y - p0y, e1x = p2x - p1x, e1y = p2y - p1y, e2x = p0x - p2x, e2y = p0y - p2y;
  const v0x = px - p0x, v0y = py - p0y, v1x = px - p1x, v1y = py - p1y, v2x = px - p2x, v2y = py - p2y;
  const t0 = cl((v0x * e0x + v0y * e0y) / (e0x * e0x + e0y * e0y), 0, 1);
  const t1 = cl((v1x * e1x + v1y * e1y) / (e1x * e1x + e1y * e1y), 0, 1);
  const t2 = cl((v2x * e2x + v2y * e2y) / (e2x * e2x + e2y * e2y), 0, 1);
  const q0x = v0x - e0x * t0, q0y = v0y - e0y * t0, q1x = v1x - e1x * t1, q1y = v1y - e1y * t1, q2x = v2x - e2x * t2, q2y = v2y - e2y * t2;
  const s = Math.sign(e0x * e2y - e0y * e2x);
  // The reference takes the component-wise minimum: the smallest squared distance, and separately
  // the smallest signed cross term (negative anywhere inside the triangle).
  const dist2 = Math.min(q0x * q0x + q0y * q0y, q1x * q1x + q1y * q1y, q2x * q2x + q2y * q2y);
  const side = Math.min(s * (v0x * e0y - v0y * e0x), s * (v1x * e1y - v1y * e1x), s * (v2x * e2y - v2y * e2x));
  return -Math.sqrt(dist2) * Math.sign(side);
}

// A rotation about Y (yaw) then X (pitch), as a world -> local transform about centre c.
function frame(c, yawDeg, pitchDeg) {
  const cy = Math.cos(rad(yawDeg)), sy = Math.sin(rad(yawDeg)), cp = Math.cos(rad(pitchDeg)), sp = Math.sin(rad(pitchDeg));
  const dir = (x, y, z) => { const x1 = x * cy - z * sy, z1 = x * sy + z * cy; return [x1, y * cp + z1 * sp, -y * sp + z1 * cp]; };
  return { pos: (x, y, z) => dir(x - c[0], y - c[1], z - c[2]), dir };
}

// ---------------------------------------------------------------- primitives --------------
// prim = { bc, br: bounding sphere, sdf(x,y,z), albedo: [r,g,b] | (x,y,z,nx,ny,nz) => [r,g,b] }
const capsule = (a, b, r, albedo) => ({
  bc: [(a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2],
  br: Math.hypot(b[0] - a[0], b[1] - a[1], b[2] - a[2]) / 2 + r + 0.5,
  sdf: (x, y, z) => sdCapsule(x, y, z, a[0], a[1], a[2], b[0], b[1], b[2], r), albedo });
const sphere = (c, r, albedo) => ({ bc: c, br: r + 0.5, sdf: (x, y, z) => sdSphere(x, y, z, c[0], c[1], c[2], r), albedo });
// A ring facing the camera (axis along Z): ring radius R, tube radius r.
const torus = (c, R, r, albedo) => ({ bc: c, br: R + r + 0.5,
  sdf: (x, y, z) => Math.hypot(Math.hypot(x - c[0], y - c[1]) - R, z - c[2]) - r, albedo });
const box = (c, half, yaw, pitch, albedo) => {
  const fr = frame(c, yaw, pitch);
  return { bc: c, br: Math.hypot(...half) + 0.5, sdf: (x, y, z) => { const l = fr.pos(x, y, z); return sdBox(l[0], l[1], l[2], half[0], half[1], half[2]); },
    albedo, frame: fr };
};
// A wire sagging between two points (parabola in y), approximate distance field.
const wire = (a, b, sag, r, albedo) => {
  const bx = b[0] - a[0], by = b[1] - a[1], bz = b[2] - a[2], bb = bx * bx + by * by + bz * bz;
  return { bc: [(a[0] + b[0]) / 2, (a[1] + b[1]) / 2 - sag / 2, (a[2] + b[2]) / 2], br: Math.sqrt(bb) / 2 + sag + r + 1,
    sdf: (x, y, z) => {
      const u = cl(((x - a[0]) * bx + (y - a[1]) * by + (z - a[2]) * bz) / bb, 0, 1);
      const wx = a[0] + bx * u, wy = a[1] + by * u - sag * 4 * u * (1 - u), wz = a[2] + bz * u;
      return Math.sqrt((x - wx) ** 2 + (y - wy) ** 2 + (z - wz) ** 2) - r;
    }, albedo };
};
// A sine wire in the plane z = zw (world units).
// Near the curve the distance is found by Newton iteration on the nearest point (accurate, so the
// normals are right). Farther away that search can land on a non-nearest point and overestimate,
// which lets the ray marcher step through the surface; there a guaranteed lower bound is used
// instead: every curve point (u, f(u)) is at least |y - f(x)| / sqrt(1 + maxSlope^2) away.
const sineWire = (x0, y0, zw, amp, period, xa, xb, r, albedo) => {
  const k = 2 * Math.PI / period, maxSlope = amp * k, lower = 1 / Math.sqrt(1 + maxSlope * maxSlope);
  // The nearest point is unique within the minimum radius of curvature. The accurate search is used
  // out to 0.9 of it (a tube's surface is well inside that) and fades into the lower bound by 2.0
  // of it, so the field stays continuous.
  const rho = 1 / (amp * k * k), g0 = 0.9 * rho, g1 = 2.0 * rho;
  const f = (u) => y0 + amp * Math.sin(k * (u - x0)), fp = (u) => amp * k * Math.cos(k * (u - x0)), fpp = (u) => -amp * k * k * Math.sin(k * (u - x0));
  return {
    bc: [(xa + xb) / 2, y0, zw], br: (xb - xa) / 2 + amp + r + 1, step: 0.6,
    sdf: (x, y, z) => {
      let u = cl(x, xa, xb);
      const gap = Math.abs(y - f(u));
      let planar = gap * lower;
      if (gap < g1) {
        // Every candidate is a real curve point, so its distance is an upper bound on the true one;
        // keep the smallest. The curvature term is floored: beyond the centre of curvature (below a
        // crest) it goes negative and an unguarded Newton step runs away from the curve.
        let exact = Math.hypot(u - x, f(u) - y);
        for (let i = 0; i < 6; i++) {
          const e = f(u) - y, g = (u - x) + e * fp(u), gp = Math.max(1 + fp(u) ** 2 + e * fpp(u), 0.25);
          u = cl(u - g / gp, xa, xb);
          exact = Math.min(exact, Math.hypot(u - x, f(u) - y));
        }
        const t = cl((gap - g0) / (g1 - g0), 0, 1), w = t * t * (3 - 2 * t);
        planar = exact * (1 - w) + planar * w;
      }
      return Math.hypot(planar, z - zw) - r;
    }, albedo };
};

// ---------------------------------------------------------------- ray tracer --------------
const q10 = (v) => cl(Math.round((v * 0.5 + 0.5) * 1023), 0, 1023);
const col = (a, x, y, z, nx, ny, nz) => (typeof a === 'function' ? a(x, y, z, nx, ny, nz) : a);

// Trace one ray through the sample position (sx, sy), in pixel units (a pixel centre is
// (px + 0.5, py + 0.5)). Returns { sky, c: lit colour 0..1, n, z: view-space depth (0 for sky) }.
function trace(scene, sx, sy) {
    const rx = (sx - scene.cx) / F, ry = -(sy - scene.cy) / F;
    const inv = 1 / Math.sqrt(rx * rx + ry * ry + 1), dx = rx * inv, dy = ry * inv, dz = -inv;
    const pixPerS = inv / F; // world size of one pixel per unit of ray distance
    let best = Infinity, hitPlane = null, hitPrim = null;
    for (const pl of scene.planes) {
      const den = pl.n[0] * dx + pl.n[1] * dy + pl.n[2] * dz;
      if (den < -1e-9) { const s = pl.d / den; if (s > 0 && s < best) { best = s; hitPlane = pl; hitPrim = null; } }
    }
    for (const pr of scene.prims) {
      const b = pr.bc[0] * dx + pr.bc[1] * dy + pr.bc[2] * dz;
      const c2 = pr.bc[0] ** 2 + pr.bc[1] ** 2 + pr.bc[2] ** 2 - pr.br * pr.br, disc = b * b - c2;
      if (disc < 0) continue;
      const sq = Math.sqrt(disc), s1 = b + sq;
      let s = Math.max(b - sq, 0);
      if (s1 < 0 || s >= best) continue;
      const end = Math.min(s1, best);
      // A hit must land on the surface (within a thousandth of a pixel). A looser tolerance counts
      // rays that pass just outside a sharp edge as hits, and the field's gradient there points
      // diagonally off the edge instead of along a face.
      for (let it = 0; it < 400 && s < end; it++) {
        const d = pr.sdf(dx * s, dy * s, dz * s), pix = s * pixPerS;
        if (d < 0.001 * pix) { if (s < best) { best = s; hitPlane = null; hitPrim = pr; } break; }
        s += d * (pr.step || 0.95);
      }
    }
    if (!isFinite(best)) return { sky: true, c: scene.sky(sx - 0.5, sy - 0.5), n: null, z: 0 };
    const x = dx * best, y = dy * best, z = dz * best;
    let n;
    if (hitPlane) n = hitPlane.n;
    else {
      // Central differences over a step much smaller than a pixel: a hit within the tolerance of a
      // sharp edge (a cube's) would otherwise straddle it and shade the pixel with a blended normal.
      const h = Math.max(0.01 * best * pixPerS, 1e-5), f = hitPrim.sdf;
      n = [f(x + h, y, z) - f(x - h, y, z), f(x, y + h, z) - f(x, y - h, z), f(x, y, z + h) - f(x, y, z - h)];
      const l = Math.hypot(...n) || 1; n = [n[0] / l, n[1] / l, n[2] / l];
    }
    const alb = col((hitPlane || hitPrim).albedo, x, y, z, n[0], n[1], n[2]);
    const k = 0.45 + 0.55 * Math.max(0, n[0] * LIGHT[0] + n[1] * LIGHT[1] + n[2] * LIGHT[2]);
    return { sky: false, c: [cl(alb[0] * k, 0, 1), cl(alb[1] * k, 0, 1), cl(alb[2] * k, 0, 1)], n, z: -z };
}

const byte = (v) => Math.round(cl(v, 0, 1) * 255);

// The game's frame: one sample per pixel, at the pixel centre. No antialiasing.
function render(scene) {
  const colour = new Uint8Array(W * H * 4), nrm = new Uint32Array(W * H), depth = new Float32Array(W * H);
  let backfacing = 0; // hits whose normal faces away from the camera: a sign the marcher tunnelled
  for (let py = 0; py < H; py++) for (let px = 0; px < W; px++) {
    const t = trace(scene, px + 0.5, py + 0.5), o = py * W + px;
    colour.set([byte(t.c[0]), byte(t.c[1]), byte(t.c[2]), 255], o * 4);
    if (t.sky) { nrm[o] = 0; depth[o] = 0; continue; }
    { const rx = (px + 0.5 - scene.cx) / F, ry = -(py + 0.5 - scene.cy) / F, inv = 1 / Math.sqrt(rx * rx + ry * ry + 1);
      if (t.n[0] * rx * inv + t.n[1] * ry * inv - t.n[2] * inv > 1e-3) backfacing++; }
    nrm[o] = (q10(t.n[0]) | (q10(t.n[1]) << 10) | (q10(t.n[2]) << 20) | (3 << 30)) >>> 0;
    depth[o] = NEAR / t.z; // reversed-Z: view-space distance along -Z, near = large
  }
  return { colour, nrm, depth, backfacing };
}

// Ground truth for antialiasing: each pixel is the plain average of an ss x ss regular grid of
// samples inside it (a box filter over the pixel's area, in gamma space, which is the space the
// game and SMAA blend in). Returns RGBA8 at the original resolution; ss = 1 equals render().
// Optional region [x0, y0, x1, y1) renders only those pixels, into `into` if given (an earlier
// full result to patch); every pixel is computed independently, so a patched region is identical
// to the same region of a full render.
function renderReference(scene, ss, region, into) {
  const out = into || new Uint8Array(W * H * 4), n = ss * ss;
  const [x0, y0, x1, y1] = region || [0, 0, W, H];
  for (let py = y0; py < y1; py++) for (let px = x0; px < x1; px++) {
    let r = 0, g = 0, b = 0;
    for (let j = 0; j < ss; j++) for (let i = 0; i < ss; i++) {
      const c = trace(scene, px + (i + 0.5) / ss, py + (j + 0.5) / ss).c;
      r += c[0]; g += c[1]; b += c[2];
    }
    out.set([byte(r / n), byte(g / n), byte(b / n), 255], (py * W + px) * 4);
  }
  return out;
}

// ---------------------------------------------------------------- scene A: the chart ------
function sceneA() {
  const cx = W / 2, cy = H / 2, tilt = rad(8);
  const wn = [Math.sin(tilt), 0, Math.cos(tilt)], wd = -400 * Math.cos(tilt); // wall plane n.P = wd
  const ray = (px, py) => [(px - cx) / F, -(py - cy) / F, -1];
  const wallS = (px, py) => { const r = ray(px, py); return wd / (wn[0] * r[0] + wn[1] * r[1] + wn[2] * r[2]); };
  // A point on the wall under pixel (px,py), pulled `off` view-units toward the camera.
  const onWall = (px, py, off) => { const s = wallS(px, py) - off, r = ray(px, py); return { p: [r[0] * s, r[1] * s, r[2] * s], z: s }; };

  const LIGHTWALL = [0.88, 0.88, 0.88], MID = [0.50, 0.50, 0.50], BLACKW = [0.04, 0.04, 0.04], GREENW = [0.10, 0.40, 0.10];
  const wallAlbedo = (x, y, z) => {
    const px = cx + F * x / -z, py = cy - F * y / -z;
    if (px < 170) return LIGHTWALL;
    if (px < 340) return py < 230 ? MID : BLACKW;
    return GREENW;
  };
  const prims = [];
  const rod = (p0, p1, wpx, off, alb) => {
    const a = onWall(p0[0], p0[1], off), b = onWall(p1[0], p1[1], off);
    prims.push(capsule(a.p, b.p, (wpx / 2) * ((a.z + b.z) / 2) / F, alb));
  };
  const fan = (ox, oy, r0, r1, angles, wpx, off, alb) => angles.forEach((a) =>
    rod([ox + r0 * Math.cos(rad(a)), oy - r0 * Math.sin(rad(a))], [ox + r1 * Math.cos(rad(a)), oy - r1 * Math.sin(rad(a))], wpx, off, alb));
  const ball = (px, py, rpx, off, alb) => { const c = onWall(px, py, off); prims.push(sphere(c.p, rpx * c.z / F, alb)); };
  const ring = (px, py, Rpx, wpx, off, alb) => { const c = onWall(px, py, off); prims.push(torus(c.p, Rpx * c.z / F, (wpx / 2) * c.z / F, alb)); };
  const ALL10 = [0, 10, 20, 30, 40, 50, 60, 70, 80, 90], ALL7 = [0, 15, 30, 45, 60, 75, 90];
  const DARK = [0.05, 0.05, 0.05], WHITE = [0.96, 0.96, 0.96], RED = [0.80, 0.20, 0.20];

  // Zone 1 (light wall): black rod fans, 1px and 3px wide.
  fan(8, 186, 14, 150, ALL10, 1, 30, DARK);
  fan(8, 378, 14, 150, ALL10, 3, 30, DARK);
  // Zone 2 top (mid-grey wall): a dome on the wall, floating spheres, a cube, a low-contrast ring.
  ball(225, 72, 50, 0, [0.55, 0.55, 0.55]);
  ball(306, 62, 28, 40, [0.62, 0.62, 0.62]);
  ball(332, 125, 12, 30, [0.62, 0.62, 0.62]);
  ball(192, 150, 6, 25, [0.62, 0.62, 0.62]);
  ball(212, 150, 3.5, 25, [0.62, 0.62, 0.62]);
  { const c = onWall(250, 178, 60); prims.push(box(c.p, [28 * c.z / F, 28 * c.z / F, 28 * c.z / F], 30, 20, [0.62, 0.62, 0.62])); }
  ring(310, 180, 26, 3, 25, [0.64, 0.64, 0.64]); // luma step ~0.14 against the wall: under the default threshold
  // Zone 2 bottom (black wall): white rods of several lengths, at about 6 and 45 degrees, and rings.
  [6, 12, 24, 48, 96].forEach((L, i) => rod([176, 244 + i * 14], [176 + L * Math.cos(rad(6)), 244 + i * 14 - L * Math.sin(rad(6))], 1.5, 30, WHITE));
  [[180, 12], [202, 24], [234, 40], [272, 60]].forEach(([x, L]) => rod([x, 378], [x + L * 0.7071, 378 - L * 0.7071], 1.5, 30, WHITE));
  ring(308, 262, 18, 1, 25, WHITE);
  ring(308, 312, 18, 3, 25, WHITE);
  // Zone 3 (isoluminant green wall): red fan, sphere, ring, a sine wire.
  fan(348, 378, 14, 150, ALL7, 3, 30, RED);
  ball(440, 45, 22, 40, RED);
  ring(448, 118, 28, 3, 30, RED);
  { const c = onWall(430, 190, 45); const k = c.z / F;
    prims.push(sineWire(0, c.p[1], c.p[2], 12 * k, 40 * k, (345 - cx) * k * 1, (510 - cx) * k, 1.0 * k, RED)); }

  return { cx, cy, planes: [{ n: wn, d: wd, albedo: wallAlbedo }], prims, sky: () => [0, 0, 0] };
}

// ---------------------------------------------------------------- scene B: the scene ------
function sceneB() {
  const cx = W / 2, cy = 170, GY = -80; // ground plane y = GY
  const prims = [];
  const grnd = (x, y, z) => {
    if (x > 20 && x < 90) return [0.64, 0.52, 0.36];                          // dirt path
    return ((Math.floor(x / 60) + Math.floor(z / 60)) & 1) ? [0.28, 0.52, 0.20] : [0.33, 0.58, 0.24];
  };
  // House: walls + gabled roof + chimney, turned to the camera.
  const hc = [190, GY + 45, -560], fr = frame(hc, -50, 0), HX = 110, HY = 45, HZ = 60;
  const painted = (x, y, z, nx, ny, nz) => {
    const l = fr.pos(x, y, z), ln = fr.dir(nx, ny, nz);
    if (ln[2] > 0.9) { // the long wall facing local +Z
      if (Math.abs(l[0] + 55) < 18 && Math.abs(l[1] - 6) < 14) return [0.20, 0.30, 0.50];
      if (Math.abs(l[0] - 55) < 18 && Math.abs(l[1] - 6) < 14) return [0.20, 0.30, 0.50];
      if (Math.abs(l[0]) < 14 && l[1] < 12) return [0.40, 0.22, 0.10];
    }
    if (ln[0] > 0.9 && Math.hypot(l[2], l[1] - 8) < 13) return [0.20, 0.30, 0.50]; // round window on the gable end
    return [0.80, 0.74, 0.62];
  };
  prims.push({ bc: hc, br: 250, albedo: painted, sdf: (x, y, z) => {
    const l = fr.pos(x, y, z);
    const wall = sdBox(l[0], l[1], l[2], HX, HY, HZ);
    // Roof: a triangle in (z, y) extruded along the ridge (x).
    const t = sdTriangle(l[2], l[1], -(HZ + 12), HY, HZ + 12, HY, 0, HY + 44);
    const wx = Math.abs(l[0]) - (HX + 14);
    const roof = Math.min(Math.max(t, wx), 0) + Math.hypot(Math.max(t, 0), Math.max(wx, 0));
    return Math.min(wall, roof);
  } });
  // Different colours for walls and roof: the roof is whatever lies above the wall box.
  prims[0].albedo = (x, y, z, nx, ny, nz) => { const l = fr.pos(x, y, z); return l[1] > HY + 0.5 ? [0.45, 0.18, 0.15] : painted(x, y, z, nx, ny, nz); };
  { const ch = frame([hc[0], hc[1], hc[2]], -50, 0);
    prims.push({ bc: hc, br: 250, albedo: [0.55, 0.30, 0.25], sdf: (x, y, z) => { const l = ch.pos(x, y, z); return sdBox(l[0] - 60, l[1] - (HY + 34), l[2] + 12, 8, 22, 8); } }); }
  // Tree
  prims.push(capsule([-150, GY, -420], [-150, 10, -420], 7, [0.35, 0.22, 0.12]));
  [[-150, 45, -420, 38], [-180, 30, -410, 28], [-120, 32, -430, 30]].forEach(([x, y, z, r]) => prims.push(sphere([x, y, z], r, [0.12, 0.35, 0.12])));
  // Fence receding on the left: posts and two rails
  const FENCE = [-260, -340, -430, -540, -680, -860, -1100], fx = (z) => -90 - 0.08 * (z + 260);
  FENCE.forEach((z) => prims.push(box([fx(z), GY + 30, z], [2.5, 30, 2.5], 0, 0, [0.55, 0.42, 0.28])));
  [22, 48].forEach((h) => prims.push(capsule([fx(FENCE[0]), GY + h, FENCE[0]], [fx(FENCE[6]), GY + h, FENCE[6]], 1.4, [0.55, 0.42, 0.28])));
  // Pole in front of the tree and two sagging wires to a second pole
  prims.push(capsule([-130, GY, -300], [-130, 55, -300], 2.5, [0.30, 0.22, 0.15]));
  prims.push(capsule([200, GY, -900], [200, 55, -900], 3, [0.30, 0.22, 0.15]));
  [0, -10].forEach((dy) => prims.push(wire([-130, 55 + dy, -300], [200, 55 + dy, -900], 14, 0.9, [0.10, 0.10, 0.10])));
  // Rocks
  prims.push(sphere([60, GY + 8, -300], 20, [0.50, 0.48, 0.45]));
  prims.push(sphere([-30, GY + 6, -380], 14, [0.46, 0.44, 0.42]));
  // Grass blades (seeded)
  let seed = 7; const rnd = () => { seed = (seed * 1664525 + 1013904223) >>> 0; return seed / 4294967296; };
  for (let i = 0; i < 28; i++) {
    const x = -140 + rnd() * 300, z = -250 - rnd() * 80, dx = (rnd() - 0.5) * 28, dy = 24 + rnd() * 20;
    prims.push(capsule([x, GY, z], [x + dx, GY + dy, z], 0.7, [0.10, 0.30, 0.08]));
  }
  // Far hills
  prims.push(sphere([-700, -380, -4800], 1000, [0.40, 0.52, 0.60]));
  prims.push(sphere([1100, -560, -5200], 1100, [0.45, 0.56, 0.64]));
  return { cx, cy, planes: [{ n: [0, 1, 0], d: GY, albedo: grnd }], prims,
    sky: (px, py) => { const t = cl(py / cy, 0, 1); return [0.30 + 0.42 * t, 0.50 + 0.34 * t, 0.90 + 0.06 * t]; } };
}

// ---------------------------------------------------------------- png ---------------------
const crcTable = (() => { const t = new Uint32Array(256); for (let n = 0; n < 256; n++) { let c = n; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; t[n] = c >>> 0; } return t; })();
const crc32 = (buf) => { let c = 0xffffffff; for (const b of buf) c = crcTable[(c ^ b) & 255] ^ (c >>> 8); return (c ^ 0xffffffff) >>> 0; };
function png(w, h, rgba) {
  const raw = Buffer.alloc((w * 4 + 1) * h);
  for (let y = 0; y < h; y++) { raw[y * (w * 4 + 1)] = 0; Buffer.from(rgba.buffer, rgba.byteOffset + y * w * 4, w * 4).copy(raw, y * (w * 4 + 1) + 1); }
  const chunk = (type, data) => { const len = Buffer.alloc(4); len.writeUInt32BE(data.length); const td = Buffer.concat([Buffer.from(type), data]); const crc = Buffer.alloc(4); crc.writeUInt32BE(crc32(td)); return Buffer.concat([len, td, crc]); };
  const ihdr = Buffer.alloc(13); ihdr.writeUInt32BE(w, 0); ihdr.writeUInt32BE(h, 4); ihdr[8] = 8; ihdr[9] = 6;
  return Buffer.concat([Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]), chunk('IHDR', ihdr), chunk('IDAT', zlib.deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}
const zoomed = (rgba, z) => { const o = new Uint8Array(W * z * H * z * 4); for (let y = 0; y < H * z; y++) for (let x = 0; x < W * z; x++) { const s = ((y / z | 0) * W + (x / z | 0)) * 4, d = (y * W * z + x) * 4; o[d] = rgba[s]; o[d + 1] = rgba[s + 1]; o[d + 2] = rgba[s + 2]; o[d + 3] = 255; } return o; };

function visuals(r) {
  const nv = new Uint8Array(W * H * 4), dv = new Uint8Array(W * H * 4);
  let zmin = Infinity, zmax = 0;
  for (let i = 0; i < W * H; i++) if (r.depth[i] > 0) { const z = NEAR / r.depth[i]; zmin = Math.min(zmin, z); zmax = Math.max(zmax, z); }
  for (let i = 0; i < W * H; i++) {
    const v = r.nrm[i];
    nv[i * 4] = ((v & 1023) / 1023) * 255; nv[i * 4 + 1] = (((v >> 10) & 1023) / 1023) * 255; nv[i * 4 + 2] = (((v >> 20) & 1023) / 1023) * 255; nv[i * 4 + 3] = 255;
    const g = r.depth[i] > 0 ? 255 * (1 - Math.log((NEAR / r.depth[i]) / zmin) / Math.log(zmax / zmin)) : 0;
    dv[i * 4] = dv[i * 4 + 1] = dv[i * 4 + 2] = Math.max(0, g); dv[i * 4 + 3] = 255;
  }
  return { nv, dv, zmin, zmax };
}

module.exports = { W, H, NEAR, sceneA, sceneB, render, renderReference, visuals, png, zoomed, sineWire, trace };

if (require.main === module) {
  const out = process.argv[2];
  if (!out) { console.error('usage: scenes.js <out-dir>'); process.exit(2); }
  fs.mkdirSync(out, { recursive: true });
  for (const [name, mk] of [['A', sceneA], ['B', sceneB]]) {
    const t0 = Date.now(), r = render(mk()), v = visuals(r);
    for (const [kind, data] of [['colour', r.colour], ['normals', v.nv], ['depth', v.dv]]) fs.writeFileSync(path.join(out, name + '-' + kind + '.png'), png(W * 2, H * 2, zoomed(data, 2)));
    let sky = 0; for (let i = 0; i < W * H; i++) if (!r.depth[i]) sky++;
    console.log(name, (Date.now() - t0) + 'ms', 'sky ' + (100 * sky / (W * H)).toFixed(1) + '%', 'view-z ' + v.zmin.toFixed(0) + '..' + v.zmax.toFixed(0),
      'back-facing hits: ' + r.backfacing);
  }
}
