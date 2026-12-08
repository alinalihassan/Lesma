#!/usr/bin/env node
// Run a Lesma WebAssembly module in Node: `node tools/wasm/run.mjs app.wasm [arguments...]`.
// Needs a Node with 64-bit WebAssembly memories (Node 24+).
import fs from 'node:fs';
import tty from 'node:tty';
import { runProgram } from './runtime.mjs';

const [file, ...programArgs] = process.argv.slice(2);
if (!file) {
  console.error('usage: run.mjs <program.wasm> [arguments...]');
  process.exit(2);
}
// The program's files are this machine's (paths relative to the current directory).
const files = {
  read: (path) => {
    try {
      return new Uint8Array(fs.readFileSync(path));
    } catch {
      return null;
    }
  },
  write: (path, bytes) => fs.writeFileSync(path, bytes),
  exists: (path) => fs.existsSync(path),
  remove: (path) => {
    try {
      fs.unlinkSync(path);
      return true;
    } catch {
      return false;
    }
  },
  rename: (from, to) => {
    try {
      fs.renameSync(from, to);
      return true;
    } catch {
      return false;
    }
  },
};
const { exitCode, trap } = await runProgram(fs.readFileSync(file), {
  files,
  args: [file, ...programArgs],
  stdout: (chunk) => fs.writeSync(1, chunk),
  stderr: (chunk) => fs.writeSync(2, chunk),
  isTerminal: (fd) => tty.isatty(fd),
  stdin: (max) => {
    const buffer = Buffer.alloc(max);
    try {
      return buffer.subarray(0, fs.readSync(0, buffer, 0, max, null));
    } catch (error) {
      if (error.code === 'EAGAIN' || error.code === 'EOF') {
        return null;
      }
      throw error;
    }
  },
});
if (trap) {
  console.error(`Program stopped: ${trap}`);
}
process.exitCode = exitCode;
