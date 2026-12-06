// Compiles every published track exactly as re/rare2win/sim/run.mjs does and
// writes the geometry + car/surface choice to a flat binary the C++ solver
// reads. Keeping the exporter in JS guarantees the C++ port is fed the same
// doubles the reference report was produced from.
//
//   node sim/export-fixture.mjs
//
// Output: test/fixture/tracks.bin, test/fixture/manifest.json

import { readFileSync, writeFileSync, mkdirSync } from 'node:fs';
import { createHash } from 'node:crypto';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { compileTrack } from '../../rare2win/sim/track.mjs';

// FNV-1a 64 over the exact record bytes, mirrored by src/fixture.cpp. A derived
// preset row carries this digest as `geo=`, so regenerating tracks.bin cannot
// leave a window calling itself derived from geometry that no longer exists.
function fnv1a64(buf) {
  let h = 0xcbf29ce484222325n;
  for (const b of buf) {
    h ^= BigInt(b);
    h = (h * 0x100000001b3n) & 0xffffffffffffffffn;
  }
  return h.toString(16).padStart(16, '0');
}

const here = dirname(fileURLToPath(import.meta.url));
const root = join(here, '..', '..', 'rare2win');
const outDir = join(here, '..', 'test', 'fixture');

const cars = JSON.parse(readFileSync(join(root, 'data/cars.json'), 'utf8'));
const tracks = JSON.parse(readFileSync(join(root, 'data/tracks.json'), 'utf8'));

// Mirrors run.mjs surfaceFor()/carFor() so the fixture carries the same inputs.
function surfaceFor(def) {
  const type = def.type ?? '';
  if (type === 'dirt-oval') return { name: 'dirt', grip: 1, drag: 0.5, topMul: 0.98, dirt: true };
  if (type === 'ice-oval') return { name: 'ice', grip: 0.35, drag: 0.3, topMul: 0.95, dirt: false };
  return { name: 'asphalt', grip: 1, drag: 0, topMul: 1, dirt: false };
}

function carFor(track, surface) {
  if (surface.name === 'dirt') return 'dirt-car';
  if (track.type === 'paved-oval' || track.type === 'ice-oval') return 'stock-car';
  if (/kart/.test(track.id)) return 'go-kart';
  if (track.family === 'gp-modern') return 'formula-a';
  return 'gt-class-a';
}

const parts = [];
const manifest = [];

const head = Buffer.alloc(12);
head.write('R2WTRK1\0', 0, 'latin1');
head.writeInt32LE(tracks.length, 8);
parts.push(head);

for (const def of tracks) {
  const track = compileTrack(def, { ds: 0.5 });
  const surface = surfaceFor(def);
  const carId = carFor(def, surface);  // run.mjs passes the raw def (it carries `type`)
  const car = cars[carId];
  const n = track.n;

  const buf = Buffer.alloc(64 + 4 + 8 + 8 + 8 * 8 + 4 * 8 + n * 8 * 4);
  let o = 0;
  buf.fill(0, 0, 64);
  buf.write(def.id, 0, 63, 'latin1');
  o = 64;
  buf.writeInt32LE(n, o); o += 4;
  buf.writeDoubleLE(track.ds, o); o += 8;
  buf.writeDoubleLE(track.length, o); o += 8;

  const carVals = [
    car.topSpeed,
    car.launchAccel,
    car.brakeDecel,
    car.maxSteerDeg,
    car.latGrip,
    car.dirtGrip ?? 1,
    car.accelFadeStart ?? 0.7,
    car.boostDuration ?? 5,
  ];
  for (const v of carVals) { buf.writeDoubleLE(v, o); o += 8; }

  const surfVals = [surface.grip, surface.drag, surface.topMul, surface.dirt ? 1 : 0];
  for (const v of surfVals) { buf.writeDoubleLE(v, o); o += 8; }

  for (const arr of [track.x, track.y, track.width, track.kappa]) {
    for (let i = 0; i < n; i++) { buf.writeDoubleLE(arr[i], o); o += 8; }
  }
  if (o !== buf.length) throw new Error(`size mismatch for ${def.id}: ${o} vs ${buf.length}`);

  parts.push(buf);
  manifest.push({ id: def.id, n, car: carId, surface: surface.name, geo: fnv1a64(buf) });
}

mkdirSync(outDir, { recursive: true });
const blob = Buffer.concat(parts);
writeFileSync(join(outDir, 'tracks.bin'), blob);
// The source digests name the data the geometry was compiled from; `geo` is the
// per-record digest a preset row copies, and `digest` covers the whole file.
const sha256 = (p) => createHash('sha256').update(readFileSync(p)).digest('hex');
writeFileSync(
  join(outDir, 'manifest.json'),
  JSON.stringify(
    {
      tracks: tracks.length,
      digest: fnv1a64(blob),
      source: {
        tracks: sha256(join(root, 'data/tracks.json')),
        cars: sha256(join(root, 'data/cars.json')),
      },
      nodeCounts: manifest.map((m) => m.n),
      manifest,
    },
    null,
    1,
  ),
);
console.log(
  `fixture: ${tracks.length} tracks, ${blob.length} bytes, digest ${fnv1a64(blob)} -> ${join(outDir, 'tracks.bin')}`,
);
