#!/usr/bin/env node
// The virtual disk of the compiler built for the web, as two files next to it:
// `lesma-sysroot.bin` (every file's bytes) and `lesma-sysroot.json` (their paths and offsets).
// It holds what the native compiler finds beside its executable: the C runtime programs link
// (lesma-runtime/wasm) and the stdlib's objects, which are compiled here by the web compiler
// itself, so they are exactly what it would build.
//
//   node build-sysroot.mjs <dist directory with lesma.js and lesma.wasm> <wasm runtime directory>
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import zlib from 'node:zlib';
import { Compiler } from './compiler.mjs';

const [dist, runtimeDir] = process.argv.slice(2);
if (!dist || !runtimeDir) {
  console.error('usage: build-sysroot.mjs <dist> <wasm runtime directory>');
  process.exit(2);
}
const RUNTIME = '/lesma/lesma-runtime/wasm';
const OBJECTS = '/lesma/stdlib-objects';

const files = fs
  .readdirSync(runtimeDir)
  .sort()
  .map((name) => ({ path: `${RUNTIME}/${name}`, bytes: new Uint8Array(fs.readFileSync(path.join(runtimeDir, name))) }));

const { default: createLesma } = await import(pathToFileURL(path.resolve(dist, 'lesma.js')).href);
const module = await WebAssembly.compile(fs.readFileSync(path.join(dist, 'lesma.wasm')));
const compiler = new Compiler(createLesma, module, async () => files);
const { exitCode, output, result } = await compiler.run(['build-stdlib-objects', OBJECTS], {
  after: (disk) =>
    disk
      .readdir(OBJECTS)
      .filter((name) => !name.startsWith('.'))
      .sort()
      .map((name) => ({ path: `${OBJECTS}/${name}`, bytes: disk.readFile(`${OBJECTS}/${name}`) })),
});
if (output) {
  console.error(output);
}
if (exitCode !== 0) {
  console.error(`build-stdlib-objects failed (exit ${exitCode})`);
  process.exit(1);
}
files.push(...result);

let offset = 0;
const index = files.map(({ path: file, bytes }) => {
  const entry = { path: file, offset, size: bytes.length };
  offset += bytes.length;
  return entry;
});
const data = Buffer.concat(files.map(({ bytes }) => bytes));
// Names this build (compiler.mjs fetches the other files under it, so caches never mix builds).
const build = crypto
  .createHash('sha256')
  .update(fs.readFileSync(path.join(dist, 'lesma.wasm')))
  .update(data)
  .digest('hex')
  .slice(0, 16);
fs.writeFileSync(path.join(dist, 'lesma-sysroot.bin'), data);
// Pages load the compiler gzipped (compiler.mjs decompresses it): a quarter of the size, and under
// the 25 MiB a file may have on Cloudflare's static hosting, which the plain one nearly reaches.
const compilerFile = 'lesma.wasm.gz';
fs.writeFileSync(
  path.join(dist, compilerFile),
  zlib.gzipSync(fs.readFileSync(path.join(dist, 'lesma.wasm')), { level: 9 }),
);
fs.writeFileSync(
  path.join(dist, 'lesma-sysroot.json'),
  JSON.stringify({ build, compiler: compilerFile, files: index }),
);
console.log(`lesma-sysroot: ${files.length} files, ${(offset / 1048576).toFixed(1)} MB`);
