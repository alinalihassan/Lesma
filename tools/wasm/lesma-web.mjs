#!/usr/bin/env node
// The compiler built for the web, run from a terminal: the same command line as `lesma`, on this
// machine's files. For testing that build (`LESMA_TEST_WASM=1 scripts/run_tests.sh
// tools/wasm/lesma-web.mjs`); the native compiler is the one to use otherwise.
//
//   node tools/wasm/lesma-web.mjs compile app.les -o app.wasm
//
// The distribution is build/Web/dist (scripts/build-web.sh), or $LESMA_WEB_DIST.
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { loadCompilerFrom } from './node-loader.mjs';

const dist =
  process.env.LESMA_WEB_DIST ?? fileURLToPath(new URL('../../build/Web/dist', import.meta.url));
// This machine's disk is mounted at /host on the compiler's virtual one.
const HOST = '/host';
const onHost = (file) => HOST + path.resolve(file);

const args = process.argv.slice(2);
for (let i = 0; i < args.length; i++) {
  if (args[i - 1] === '-o' || args[i - 1] === '--output' || fs.existsSync(args[i])) {
    args[i] = onHost(args[i]);
  }
}
const compiler = await loadCompilerFrom(dist);
const { exitCode, output } = await compiler.run(args, {
  before: (disk, instance) => {
    disk.mkdirTree(HOST);
    disk.mount(instance.NODEFS, { root: '/' }, HOST);
    disk.chdir(onHost('.'));
  },
});
if (output) {
  console.error(output);
}
process.exitCode = exitCode;
