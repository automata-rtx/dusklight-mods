// Decodes the PNGs png_test wrote (with Node's own zlib, so this is an independent decoder) and
// compares every pixel with the raw file next to it.   node png_verify.js <out-dir>
const fs = require('fs');
const zlib = require('zlib');
const path = require('path');
const dir = process.argv[2];
let failed = 0;
for (const f of fs.readdirSync(dir).filter((n) => n.endsWith('.png'))) {
  const png = fs.readFileSync(path.join(dir, f));
  const raw = fs.readFileSync(path.join(dir, f.replace('.png', '.raw')));
  const sig = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a];
  if (!sig.every((b, i) => png[i] === b)) { console.log(f, 'BAD SIGNATURE'); failed++; continue; }
  let pos = 8, w = 0, h = 0, ch = 0; const idat = [];
  while (pos < png.length) {
    const len = png.readUInt32BE(pos), type = png.toString('latin1', pos + 4, pos + 8);
    const data = png.subarray(pos + 8, pos + 8 + len);
    const crc = png.readUInt32BE(pos + 8 + len);
    const calc = zlib.crc32 ? zlib.crc32(png.subarray(pos + 4, pos + 8 + len)) : crc;
    if (calc !== crc) { console.log(f, 'BAD CRC in', type); failed++; }
    if (type === 'IHDR') { w = data.readUInt32BE(0); h = data.readUInt32BE(4); ch = data[9] === 6 ? 4 : 3; }
    if (type === 'IDAT') idat.push(data);
    pos += 12 + len;
  }
  const inflated = zlib.inflateSync(Buffer.concat(idat));
  const rowBytes = w * ch;
  if (inflated.length !== h * (rowBytes + 1)) { console.log(f, 'BAD LENGTH', inflated.length); failed++; continue; }
  const out = Buffer.alloc(h * rowBytes);
  for (let y = 0; y < h; y++) {
    const ft = inflated[y * (rowBytes + 1)];
    for (let x = 0; x < rowBytes; x++) {
      const cur = inflated[y * (rowBytes + 1) + 1 + x];
      const a = x >= ch ? out[y * rowBytes + x - ch] : 0;
      const b = y > 0 ? out[(y - 1) * rowBytes + x] : 0;
      const c = x >= ch && y > 0 ? out[(y - 1) * rowBytes + x - ch] : 0;
      let v;
      switch (ft) {
        case 0: v = cur; break;
        case 1: v = cur + a; break;
        case 2: v = cur + b; break;
        case 3: v = cur + ((a + b) >> 1); break;
        case 4: { const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
          v = cur + (pa <= pb && pa <= pc ? a : pb <= pc ? b : c); break; }
        default: throw new Error('filter ' + ft);
      }
      out[y * rowBytes + x] = v & 255;
    }
  }
  const same = Buffer.compare(out, raw) === 0;
  console.log(f.padEnd(12), same ? 'PIXELS MATCH' : 'PIXELS DIFFER', `${w}x${h} ch${ch}`);
  if (!same) failed++;
}
console.log(failed ? failed + ' FAILED' : 'all ok');
process.exit(failed ? 1 : 0);
