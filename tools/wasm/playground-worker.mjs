// The playground's back end, in the page: a module worker that compiles a workspace with the
// compiler built for the web (compiler.mjs) and runs the result (runtime.mjs). Served from the
// same directory as those and the files they load.
//
//   to the worker:   { id, type: 'run', files: { 'main.les': '...' }, debug?: string[], timer?: boolean,
//                      release?: boolean }
//                    { type: 'warm' }   load the compiler now, so the first run does not wait for it
//   from the worker: { id, type: 'output', kind: 'stdout' | 'stderr', text }   (any number, in order)
//                    { id, type: 'done', exitCode }
//                    { id, type: 'unavailable', reason }   the compiler's files could not be loaded
//
// A program runs to completion on this thread; whoever owns the worker ends a program that does
// not finish by terminating the worker.
// Loaded with this script's own `?v=...` (the page names the build it wants), so the two
// modules are never an older copy from the browser's cache than the worker itself.
// Not awaited here: a message that arrives before a module worker has finished evaluating its
// script is lost, so the handler below must be in place at once.
const version = new URL(import.meta.url).search;
const modules = Promise.all([import(`./compiler.mjs${version}`), import(`./runtime.mjs${version}`)]);

let compiler;

/** The compiler, loaded once: its files are read and compiled side by side. */
function load() {
  compiler ??= modules.then(([{ loadCompiler }]) => loadCompiler({ eagerSysroot: true }));
  // A failed load is tried again by the next message.
  compiler.catch(() => {
    compiler = undefined;
  });
  return compiler;
}

let warm;

/**
 * Does now what the first run would otherwise wait for: load the compiler, then compile and run
 * a one-line program twice. The engine compiles the compiler's own code as it is first used,
 * and it took two programs until one took as long as every later one (about 125, 85, then
 * 30 ms).
 */
async function warmUp() {
  const [, { runProgram }] = await modules;
  const loaded = await load();
  for (let round = 0; round < 2; round++) {
    const { ok, wasm } = await loaded.compile('print("")');
    if (ok) {
      await runProgram(wasm, { stdout: () => {}, stderr: () => {} });
    }
  }
}

/** The entry file of a workspace: `main.les`, else the first `.les` file by name. */
function entryOf(files) {
  const sources = Object.keys(files).filter((name) => name.toLowerCase().endsWith('.les'));
  return sources.find((name) => name.split('/').pop() === 'main.les') ?? sources.sort()[0];
}

/** Posts a program's output in batches: a loop that prints must not flood the page. */
class OutputBatcher {
  constructor(id) {
    this.id = id;
    this.kind = null;
    this.parts = [];
    this.size = 0;
    this.since = performance.now();
    this.decoders = { stdout: new TextDecoder(), stderr: new TextDecoder() };
  }
  write(kind, chunk) {
    if (this.kind !== kind) {
      this.flush();
      this.kind = kind;
    }
    const text = this.decoders[kind].decode(chunk, { stream: true });
    this.parts.push(text);
    this.size += text.length;
    if (this.size > 32768 || performance.now() - this.since > 30) {
      this.flush();
    }
  }
  flush() {
    if (this.size > 0) {
      self.postMessage({ id: this.id, type: 'output', kind: this.kind, text: this.parts.join('') });
    }
    this.parts = [];
    this.size = 0;
    this.since = performance.now();
  }
}

async function run({ id, files, debug = [], timer = false, release = false }) {
  let runProgram;
  let MemoryFiles;
  let loaded;
  try {
    ({ runProgram, MemoryFiles } = (await modules)[1]);
    loaded = await load();
  } catch (error) {
    self.postMessage({ id, type: 'unavailable', reason: String(error?.message ?? error) });
    return;
  }
  const entry = entryOf(files);
  if (!entry) {
    self.postMessage({ id, type: 'output', kind: 'stderr', text: 'no .les files in workspace\n' });
    self.postMessage({ id, type: 'done', exitCode: 1 });
    return;
  }
  const { [entry]: source, ...others } = files;
  const flags = [...(debug.length > 0 ? ['-d', ...debug] : []), ...(timer ? ['-t'] : [])];
  const { ok, wasm, output } = await loaded.compile(source, { files: others, name: entry, flags, release });
  if (output) {
    self.postMessage({ id, type: 'output', kind: 'stderr', text: `${output}\n` });
  }
  if (!ok) {
    self.postMessage({ id, type: 'done', exitCode: 1 });
    return;
  }
  const batcher = new OutputBatcher(id);
  // The workspace's other files are the program's files too (`file("data.txt")`).
  const encoder = new TextEncoder();
  const disk = new MemoryFiles(
    Object.fromEntries(Object.entries(files).map(([name, text]) => [name, encoder.encode(text)])),
  );
  const { exitCode, trap } = await runProgram(wasm, {
    args: [entry],
    files: disk,
    stdout: (chunk) => batcher.write('stdout', chunk),
    stderr: (chunk) => batcher.write('stderr', chunk),
  });
  batcher.flush();
  if (trap) {
    self.postMessage({ id, type: 'output', kind: 'stderr', text: `Program stopped: ${trap}\n` });
  } else if (exitCode !== 0) {
    self.postMessage({ id, type: 'output', kind: 'stderr', text: `Program exited with code ${exitCode}\n` });
  }
  self.postMessage({ id, type: 'done', exitCode });
}

self.onmessage = ({ data }) => {
  if (data?.type === 'warm') {
    // Failures are the first run's to report.
    warm ??= warmUp().catch(() => {});
    return;
  }
  if (data?.type === 'run') {
    run(data).catch((error) => {
      self.postMessage({ id: data.id, type: 'output', kind: 'stderr', text: `${error?.stack ?? error}\n` });
      self.postMessage({ id: data.id, type: 'done', exitCode: 70 });
    });
  }
};
