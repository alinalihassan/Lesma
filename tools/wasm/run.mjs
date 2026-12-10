#!/usr/bin/env node
// Run a Lesma WebAssembly module in Node: `node tools/wasm/run.mjs app.wasm [arguments...]`.
// Needs Node 20+. The program sees this machine as a native one would: its files, the current
// directory, the environment, the local time zone, commands run by the shell, and the network
// through HTTP requests.
import { spawnSync } from 'node:child_process';
import fs from 'node:fs';
import { constants } from 'node:os';
import tty from 'node:tty';
import { MessageChannel, receiveMessageOnPort, Worker } from 'node:worker_threads';
import { runProgram } from './runtime.mjs';

const [file, ...programArgs] = process.argv.slice(2);
if (!file) {
  console.error('usage: run.mjs <program.wasm> [arguments...]');
  process.exit(2);
}
// The store runtime.mjs asks for: absolute paths, and Node's errors (their codes are what the
// program's errno becomes).
const files = {
  stat(path) {
    const info = fs.statSync(path, { throwIfNoEntry: false });
    if (!info) {
      return null;
    }
    return { kind: info.isDirectory() ? 'directory' : 'file', size: info.size, mtimeMs: info.mtimeMs };
  },
  read: (path) => new Uint8Array(fs.readFileSync(path)),
  write: (path, bytes) => fs.writeFileSync(path, bytes),
  list: (path) => fs.readdirSync(path),
  mkdir: (path) => fs.mkdirSync(path),
  rmdir: (path) => fs.rmdirSync(path),
  unlink: (path) => fs.unlinkSync(path),
  rename: (from, to) => fs.renameSync(from, to),
};
// HTTP requests are `fetch`es, which are asynchronous, while the program waits for each: a worker
// thread fetches, and this thread sleeps on a shared word until the response is posted back.
const fetcherSource = `
const { parentPort } = require('node:worker_threads');
// Without certificate checks Node warns on stderr, which is the program's.
process.removeAllListeners('warning');

// Each requests.Session's cookies, by name: what a server set, for the host it set them for (and
// its subdomains, with a Domain attribute).
const jars = new Map();
function keepCookies(session, url, response) {
  if (session === 0) {
    return;
  }
  const jar = jars.get(session) ?? new Map();
  jars.set(session, jar);
  for (const line of response.headers.getSetCookie()) {
    const [pair, ...attributes] = line.split(';');
    const equals = pair.indexOf('=');
    if (equals <= 0) {
      continue;
    }
    const name = pair.slice(0, equals).trim();
    let domain = url.hostname;
    let subdomains = false;
    let expired = false;
    for (const attribute of attributes) {
      const [key, value = ''] = attribute.split('=').map((part) => part.trim());
      if (/^domain$/i.test(key) && value) {
        domain = value.replace(/^\\./, '').toLowerCase();
        subdomains = true;
      } else if (/^max-age$/i.test(key)) {
        expired ||= Number(value) <= 0;
      } else if (/^expires$/i.test(key)) {
        expired ||= Date.parse(value) <= Date.now();
      }
    }
    if (expired) {
      jar.delete(name);
    } else {
      jar.set(name, { value: pair.slice(equals + 1).trim(), domain, subdomains });
    }
  }
}
function cookiesFor(session, url) {
  const host = url.hostname;
  return [...(jars.get(session) ?? [])]
    .filter(([, c]) => host === c.domain || (c.subdomains && host.endsWith('.' + c.domain)))
    .map(([name, c]) => name + '=' + c.value);
}

// Redirects are followed here (at most 10, as libcurl is told to), so the cookies set on the way
// are kept: a 303, or a 301 or 302 answering a POST, continues as a GET without a body.
async function send(request) {
  let url = new URL(request.url);
  let method = request.method;
  let body = request.body;
  const signal = request.timeoutMs > 0 ? AbortSignal.timeout(request.timeoutMs) : undefined;
  for (let redirects = 0; ; redirects++) {
    const headers = new Headers(request.headers);
    const cookies = cookiesFor(request.session, url);
    if (cookies.length > 0) {
      headers.set('Cookie', [headers.get('Cookie'), ...cookies].filter(Boolean).join('; '));
    }
    const response = await fetch(url, { method, headers, body, redirect: 'manual', signal });
    keepCookies(request.session, url, response);
    const location = response.headers.get('location');
    if (!request.followRedirects || !location || ![301, 302, 303, 307, 308].includes(response.status)) {
      const content = new Uint8Array(await response.arrayBuffer());
      return { status: response.status, url: url.href, headers: [...response.headers], body: content };
    }
    if (redirects === 10) {
      throw new Error('Maximum (10) redirects followed');
    }
    await response.arrayBuffer();
    url = new URL(location, url);
    if (response.status === 303 ? method !== 'HEAD' : response.status <= 302 && method === 'POST') {
      method = 'GET';
      body = null;
    }
  }
}

parentPort.on('message', async ({ request, port, done }) => {
  let reply;
  const insecure = !request.verifyTls;
  if (insecure) {
    process.env.NODE_TLS_REJECT_UNAUTHORIZED = '0';
  }
  try {
    reply = await send(request);
  } catch (error) {
    const reason = error?.name === 'TimeoutError'
      ? 'timed out after ' + request.timeoutMs + ' ms'
      : (error?.cause?.message ?? error?.message ?? String(error));
    reply = { error: reason };
  } finally {
    if (insecure) {
      delete process.env.NODE_TLS_REJECT_UNAUTHORIZED;
    }
  }
  port.postMessage(reply);
  port.close();
  Atomics.store(done, 0, 1);
  Atomics.notify(done, 0);
});
`;
let fetcher;
const httpRequest = (request) => {
  if (!fetcher) {
    fetcher = new Worker(fetcherSource, { eval: true });
    fetcher.unref();
  }
  const { port1, port2 } = new MessageChannel();
  const done = new Int32Array(new SharedArrayBuffer(4));
  fetcher.postMessage({ request, port: port2, done }, [port2]);
  Atomics.wait(done, 0, 0);
  const { message } = receiveMessageOnPort(port1);
  port1.close();
  if (message.error !== undefined) {
    throw new Error(message.error);
  }
  return message;
};

const { exitCode, trap } = await runProgram(fs.readFileSync(file), {
  files,
  cwd: process.cwd(),
  env: process.env,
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
  httpRequest,
  runCommand(command, { cwd, env, capture }) {
    const result = spawnSync('/bin/sh', ['-c', command], {
      cwd,
      env,
      stdio: ['inherit', capture ? 'pipe' : 'inherit', 'inherit'],
      maxBuffer: Infinity,
    });
    if (result.error) {
      throw result.error;
    }
    return {
      code: result.status ?? 0,
      signal: result.signal ? constants.signals[result.signal] : 0,
      output: result.stdout ? new Uint8Array(result.stdout) : undefined,
    };
  },
});
if (trap) {
  console.error(`Program stopped: ${trap}`);
}
process.exitCode = exitCode;
