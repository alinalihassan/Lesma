#!/usr/bin/env node
// Checks what tools/wasm/runtime.mjs gives a WebAssembly program beyond the standard streams:
//
// - the Node host (run.mjs): HTTP requests against a server started here
//   (tests/lesma/wasm-host/requests_client.les), and the success tests that use files,
//   directories, the working directory, commands and the time zone;
// - the host a browser gets (MemoryFiles, no commands, the time zone from `Date`): the same file and
//   time zone tests, with every file in memory.
//
//   node tools/wasm/test-host.mjs [path/to/lesma]
//
// Needs Node 20+ and a compiler with the WebAssembly runtime (scripts/build-wasm-runtime.sh).
import { execFileSync, spawn } from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { MemoryFiles, runProgram } from './runtime.mjs';

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, '../..');
const lesma = path.resolve(process.argv[2] ?? path.join(root, 'build/Debug/lesma'));
const work = fs.mkdtempSync(path.join(os.tmpdir(), 'lesma-wasm-host-'));
let failures = 0;

// LESMA_TEST_RELEASE=1 compiles with --release, as scripts/run_tests.sh does.
const profile = process.env.LESMA_TEST_RELEASE === '1' ? ['--release'] : [];

function compile(source) {
  const output = path.join(work, `${path.basename(source, '.les')}.wasm`);
  execFileSync(lesma, ['compile', '--target', 'wasm', ...profile, source, '-o', output], { stdio: 'inherit' });
  return output;
}

function report(name, ok, detail = '') {
  console.log(`${ok ? 'ok  ' : 'FAIL'} ${name}${detail ? `: ${detail}` : ''}`);
  if (!ok) {
    failures++;
  }
}

// The endpoints of the server in tests/lesma/success/stdlib_requests_local.les.
const BINARY = Buffer.from([0, 1, 2, 255, 0, 65]);
function serve(request, response, body) {
  const url = new URL(request.url, 'http://localhost');
  const send = (status, headers, text) => {
    const bytes = Buffer.from(text);
    response.writeHead(status, { ...headers, 'Content-Length': bytes.length, Connection: 'close' });
    response.end(request.method === 'HEAD' ? undefined : bytes);
  };
  switch (url.pathname) {
    case '/hello':
      return send(200, { 'X-Test': ['one', 'two'], 'Content-Type': 'text/plain' }, 'hello');
    case '/echo':
      return send(
        201,
        { 'X-Method': request.method, 'X-Content-Type': request.headers['content-type'] ?? '' },
        body.toString('latin1'),
      );
    case '/json':
      return send(200, { 'Content-Type': 'application/json' }, '{"name":"Lesma","tags":[1,2,3]}');
    case '/redirect':
      return send(302, { Location: '/hello' }, '');
    case '/missing':
      return send(404, {}, 'nope');
    case '/query':
      return send(200, {}, url.search.slice(1));
    case '/auth':
      return send(200, {}, `${request.headers.authorization ?? '-'}|${request.headers['x-api-key'] ?? '-'}`);
    case '/setcookie':
      return send(200, { 'Set-Cookie': 'sid=abc123; Path=/' }, 'set');
    case '/cookie':
      return send(200, {}, request.headers.cookie ?? '-');
    case '/slow':
      return setTimeout(() => send(200, {}, 'late'), 400);
    case '/binary':
      response.writeHead(200, { 'Content-Length': BINARY.length, Connection: 'close' });
      return response.end(BINARY);
    case '/upload':
      return send(200, {}, `n=${body.length} sum=${body.reduce((sum, b) => sum + b, 0)}`);
    default:
      return send(500, {}, `${request.method} ${url.pathname}`);
  }
}

function runThroughNode(wasm, ...programArgs) {
  const child = spawn(process.execPath, [path.join(here, 'run.mjs'), wasm, ...programArgs], {
    cwd: work,
    stdio: 'inherit',
  });
  return new Promise((resolve) => child.on('exit', resolve));
}

async function checkRequests() {
  const server = http.createServer((request, response) => {
    const chunks = [];
    request.on('data', (chunk) => chunks.push(chunk));
    request.on('end', () => serve(request, response, Buffer.concat(chunks)));
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const wasm = compile(path.join(root, 'tests/lesma/wasm-host/requests_client.les'));
  // The program waits for each response while this process serves it: a process of its own.
  const code = await runThroughNode(wasm, `http://127.0.0.1:${server.address().port}`);
  report('requests through run.mjs', code === 0, code === 0 ? '' : `exit code ${code}`);
  server.close();
}

// Programs that use files, the working directory, commands and the time zone.
const PROGRAMS = [
  'stdlib_fs_files',
  'stdlib_fs_paths',
  'fs_async',
  'stdlib_os',
  'stdlib_datetime_now',
  'stdlib_time_clocks',
];

async function checkNodeHost(wasm, name) {
  const code = await runThroughNode(wasm);
  report(`${name} through run.mjs`, code === 0, code === 0 ? '' : `exit code ${code}`);
}

async function checkMemoryHost(wasm, name) {
  const stderr = [];
  const files = new MemoryFiles();
  const { exitCode, trap } = await runProgram(fs.readFileSync(wasm), {
    args: [name],
    files,
    stderr: (chunk) => stderr.push(Buffer.from(chunk)),
  });
  const detail = trap ?? (exitCode === 0 ? '' : `exit code ${exitCode}: ${Buffer.concat(stderr).toString()}`);
  report(`${name} in memory`, exitCode === 0 && !trap, detail);
}

// The in-memory store on its own: the errors POSIX gives.
function checkMemoryFiles() {
  const files = new MemoryFiles({ 'a/b.txt': 'b' });
  const code = (fn) => {
    try {
      fn();
      return 'ok';
    } catch (error) {
      return error.code;
    }
  };
  const cases = [
    [code(() => files.mkdir('/a')), 'EEXIST'],
    [code(() => files.mkdir('/x/y')), 'ENOENT'],
    [code(() => files.rmdir('/a')), 'ENOTEMPTY'],
    [code(() => files.rmdir('/a/b.txt')), 'ENOTDIR'],
    [code(() => files.unlink('/a')), 'EISDIR'],
    [code(() => files.read('/a/b.txt/c')), 'ENOTDIR'],
    [code(() => files.rename('/a', '/a/c')), 'EINVAL'],
    [code(() => files.rename('/a', '/tmp')), 'ok'],
    [files.list('/tmp').join(','), 'b.txt'],
    [String(files.stat('/a')), 'null'],
    [files.stat('/etc/localtime')?.kind, 'file'],
  ];
  const wrong = cases.filter(([got, want]) => got !== want);
  report('MemoryFiles', wrong.length === 0, wrong.map(([got, want]) => `${got} (expected ${want})`).join(', '));
}

try {
  checkMemoryFiles();
  await checkRequests();
  for (const name of PROGRAMS) {
    const wasm = compile(path.join(root, 'tests/lesma/success', `${name}.les`));
    await checkNodeHost(wasm, name);
    // Commands need a shell, which a browser does not have.
    if (name !== 'stdlib_os') {
      await checkMemoryHost(wasm, name);
    }
  }
} finally {
  fs.rmSync(work, { recursive: true, force: true });
}
if (failures > 0) {
  console.error(`${failures} check(s) failed`);
  process.exit(1);
}
