// The Lesma compiler in a browser (a page or, better, a worker) or in Node, with no server:
// `lesma.wasm` is the same command-line compiler as the native one, built by Emscripten
// (scripts/build-web.sh). It compiles to WebAssembly only; runtime.mjs runs what it produces.
//
//   const compiler = await loadCompiler();                  // files next to this module
//   const { ok, wasm, output } = await compiler.compile('print("hi")');
//   if (ok) await runProgram(wasm, { stdout: ... });
//
// Every call runs in a new instance of the module (cheap: the module is compiled once), so a
// crash or a leak in one compile cannot reach the next. The language server is the exception:
// `compiler.startLanguageServer(onMessage)` keeps one instance, as an editor keeps `lesma lsp`.

const WORK_DIR = '/work';

/**
 * @param {object} [options]
 * @param {string | URL} [options.baseUrl]  where lesma.js, lesma.wasm and lesma-sysroot.* are;
 *   default: beside this module
 * @param {(name: string) => Promise<Uint8Array>} [options.read]  how to read one of those files;
 *   default: fetch from baseUrl
 * @param {boolean} [options.eagerSysroot]  read the compiler's virtual disk now, beside the
 *   compiler itself, instead of when something is first compiled (the language server needs
 *   none of it)
 * @returns {Promise<Compiler>}
 */
export async function loadCompiler(options = {}) {
  const baseUrl = new URL(options.baseUrl ?? './', import.meta.url);
  // The four files are one build and must not be mixed with another's: a browser that kept
  // yesterday's lesma.wasm beside today's sysroot fails every compile. The (small) index is
  // always asked for again and names the build; the rest is fetched under that name, so a
  // cached copy is used exactly as long as it belongs to the same build.
  const request = async (name, init) => {
    const response = await fetch(new URL(name, baseUrl), init);
    if (!response.ok) {
      throw new Error(`Could not load ${name}: ${response.status}`);
    }
    return response;
  };
  const fetchFile = async (name, init) => new Uint8Array(await (await request(name, init)).arrayBuffer());
  const read = options.read ?? ((name) => fetchFile(name, { cache: 'no-cache' }));
  const manifest = JSON.parse(new TextDecoder().decode(await read('lesma-sysroot.json')));
  const version = manifest.build ? `?v=${manifest.build}` : '';
  const readBuild = options.read ?? ((name) => fetchFile(`${name}${version}`));
  // The index names the compiler file: `lesma.wasm.gz` (gzipped) since the sysroot recorded it.
  const compiler = manifest.compiler ?? 'lesma.wasm';
  // Fetched files are compiled as they arrive (and are unpacked), not after the last byte.
  const compiled = options.read
    ? options.read(compiler).then(gunzip).then((binary) => WebAssembly.compile(binary))
    : request(`${compiler}${version}`).then(compileStreaming);
  // Read when something is first compiled, unless asked for now.
  let sysrootFiles;
  const sysroot = () =>
    (sysrootFiles ??= readBuild('lesma-sysroot.bin').then((data) =>
      manifest.files.map(({ path, offset, size }) => ({
        path,
        bytes: data.subarray(offset, offset + size),
      })),
    ));
  if (options.eagerSysroot) {
    sysroot().catch(() => {}); // reported by the compile that needs it
  }
  const [{ default: createLesma }, module] = await Promise.all([
    import(/* @vite-ignore */ new URL(`lesma.js${version}`, baseUrl).href),
    compiled,
  ]);
  return new Compiler(createLesma, module, sysroot);
}

/**
 * Compiles `lesma.wasm` from a response while it downloads, unpacking it on the way when it is
 * still gzipped (`lesma.wasm.gz`).
 */
async function compileStreaming(response) {
  if (!response.body || typeof WebAssembly.compileStreaming !== 'function') {
    return WebAssembly.compile(await gunzip(new Uint8Array(await response.arrayBuffer())));
  }
  // A server may have said `Content-Encoding: gzip` for a `.gz` file (Vite's dev server does),
  // and then the browser has unpacked it already: look at the first bytes.
  const reader = response.body.getReader();
  let head = new Uint8Array(0);
  let ended = false;
  while (head.length < 2 && !ended) {
    const { done, value } = await reader.read();
    ended = done;
    if (value) {
      const joined = new Uint8Array(head.length + value.length);
      joined.set(head);
      joined.set(value, head.length);
      head = joined;
    }
  }
  const bytes = new ReadableStream({
    start(controller) {
      controller.enqueue(head);
      if (ended) {
        controller.close();
      }
    },
    async pull(controller) {
      const { done, value } = await reader.read();
      if (done) {
        controller.close();
      } else {
        controller.enqueue(value);
      }
    },
    cancel(reason) {
      return reader.cancel(reason);
    },
  });
  const gzipped = head[0] === 0x1f && head[1] === 0x8b;
  const wasm = gzipped ? bytes.pipeThrough(new DecompressionStream('gzip')) : bytes;
  return WebAssembly.compileStreaming(
    new Response(wasm, { headers: { 'Content-Type': 'application/wasm' } }),
  );
}

/** Unpacks `lesma.wasm.gz`; bytes that are not gzip are returned as they are. */
async function gunzip(bytes) {
  // A server may have said `Content-Encoding: gzip` for a `.gz` file (Vite's dev server does),
  // and then the browser has unpacked it already.
  if (bytes[0] !== 0x1f || bytes[1] !== 0x8b) {
    return bytes;
  }
  const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

export class Compiler {
  /**
   * @param {Function} createLesma  the factory `lesma.js` exports
   * @param {WebAssembly.Module} module  `lesma.wasm`, compiled
   * @param {() => Promise<{ path: string, bytes: Uint8Array }[]>} loadSysroot  the files of the
   *   compiler's virtual disk; called once, when something is first compiled
   */
  constructor(createLesma, module, loadSysroot) {
    this.createLesma = createLesma;
    this.module = module;
    this.loadSysroot = loadSysroot;
    this.sysroot = null;
  }

  /** A new instance of the compiler, its `main` not called. */
  instantiate(print) {
    return this.createLesma({
      noInitialRun: true,
      print,
      printErr: print,
      // The compiled module is shared by every instance.
      instantiateWasm: (imports, done) => {
        WebAssembly.instantiate(this.module, imports).then((made) => done(made, this.module));
        return {};
      },
      preRun: [
        (module) => {
          // Nothing outlives the instance: an object cache would only cost time.
          module.ENV.LESMA_NO_CACHE = '1';
        },
      ],
    });
  }

  /**
   * Run the compiler's command line once.
   * @param {string[]} args  as for the `lesma` executable, e.g. `['compile', '/work/main.les']`
   * @param {object} [options]
   * @param {(fs: object, instance: object) => void} [options.before]  prepare the virtual disk
   * @param {(fs: object) => T} [options.after]  read results from it; its value is `result`
   * @returns {Promise<{ exitCode: number, output: string, result?: T }>} `output`: what the
   *   compiler printed (diagnostics, with ANSI colors), stdout and stderr in order
   * @template T
   */
  async run(args, { before, after } = {}) {
    const lines = [];
    try {
      this.sysroot ??= this.loadSysroot();
      const [instance, sysroot] = await Promise.all([
        this.instantiate((line) => lines.push(line)),
        this.sysroot,
      ]);
      const fs = instance.FS;
      for (const { path, bytes } of sysroot) {
        fs.mkdirTree(path.slice(0, path.lastIndexOf('/')));
        fs.writeFile(path, bytes);
      }
      fs.mkdirTree(WORK_DIR);
      fs.chdir(WORK_DIR);
      before?.(fs, instance);
      const exitCode = instance.callMain(args);
      return { exitCode, output: lines.join('\n'), result: exitCode === 0 ? after?.(fs) : undefined };
    } catch (error) {
      // The compiler itself failed (an abort inside LLVM, out of memory): report it as output.
      lines.push(`The compiler stopped unexpectedly: ${error?.message ?? error}`);
      return { exitCode: 70, output: lines.join('\n') };
    }
  }

  /**
   * Compile a program to a WebAssembly module for runProgram (runtime.mjs).
   * @param {string} source  the program
   * @param {object} [options]
   * @param {boolean} [options.release]  optimize (slower to compile, faster to run)
   * @param {Record<string, string>} [options.files]  other source files the program imports, by
   *   path relative to it (`{ 'shapes.les': '...' }`)
   * @param {string} [options.name]  the program's file name in diagnostics; default `main.les`
   * @param {string[]} [options.flags]  more `lesma compile` options (`['-d', 'ir']`, `['-t']`)
   * @returns {Promise<{ ok: boolean, wasm?: Uint8Array, output: string }>}
   */
  async compile(source, { release = false, files = {}, name = 'main.les', flags = [] } = {}) {
    const input = `${WORK_DIR}/${name}`;
    const output = '/tmp/program.wasm';
    // The input comes last: `-d` takes any number of values.
    const args = ['compile', ...(release ? ['--release'] : []), '-o', output, ...flags, '--', input];
    const { exitCode, output: text, result } = await this.run(args, {
      before: (fs) => {
        writeSources(fs, { ...files, [name]: source });
      },
      after: (fs) => fs.readFile(output),
    });
    return { ok: exitCode === 0, wasm: result, output: text };
  }

  /**
   * Format a source file as `lesma fmt` does.
   * @returns {Promise<{ ok: boolean, source?: string, output: string }>}
   */
  async format(source, { width } = {}) {
    const input = `${WORK_DIR}/main.les`;
    const args = ['fmt', ...(width ? ['--width', String(width)] : []), input];
    const { exitCode, output, result } = await this.run(args, {
      before: (fs) => fs.writeFile(input, source),
      after: (fs) => fs.readFile(input, { encoding: 'utf8' }),
    });
    return { ok: exitCode === 0, source: result, output };
  }

  /**
   * Start the language server (`lesma lsp`, src/lsp/LspWeb.cpp) in an instance of its own.
   * @param {(json: string) => void} onMessage  called with each message from the server (answers
   *   and notifications, without the protocol's headers), during the `send` that caused it
   * @param {object} [options]
   * @param {(line: string) => void} [options.log]  what the server prints; default `console.warn`
   * @returns {Promise<LanguageServer>}
   */
  async startLanguageServer(onMessage, { log = (line) => console.warn(line) } = {}) {
    const instance = await this.instantiate(log);
    instance.onLspMessage = onMessage;
    return new LanguageServer(instance);
  }
}

/** A running language server. Documents it is not told about are read from its virtual disk. */
export class LanguageServer {
  constructor(instance) {
    this.instance = instance;
    this.encoder = new TextEncoder();
    /** What `setFiles` wrote, by directory. */
    this.written = new Map();
  }

  /**
   * Hand the server one message (a JSON-RPC request or notification, as JSON). Its answers reach
   * `onMessage` before this returns. Throws if the server itself failed (a trap): start another.
   */
  send(json) {
    const bytes = this.encoder.encode(json);
    const pointer = this.instance._lesmaLspInput(bytes.length);
    // Read after the call: growing the memory replaces the view.
    this.instance.HEAPU8.set(bytes, pointer);
    this.instance._lesmaLspMessage();
  }

  /**
   * Make `directory` hold exactly `files` (text by relative path), so the server finds the
   * modules a document imports: `file:///workspace/main.les` is `/workspace/main.les` here.
   */
  setFiles(directory, files) {
    const fs = this.instance.FS;
    const before = this.written.get(directory) ?? new Map();
    const now = new Map(Object.entries(files));
    for (const name of before.keys()) {
      if (!now.has(name)) {
        fs.unlink(`${directory}/${name}`);
      }
    }
    for (const [name, text] of now) {
      if (before.get(name) !== text) {
        const path = `${directory}/${name}`;
        fs.mkdirTree(path.slice(0, path.lastIndexOf('/')));
        fs.writeFile(path, text);
      }
    }
    this.written.set(directory, now);
  }

  /** The text of a file on the server's disk (a stdlib module a definition points at), or null. */
  readFile(path) {
    try {
      return this.instance.FS.readFile(path, { encoding: 'utf8' });
    } catch {
      return null;
    }
  }
}

function writeSources(fs, files) {
  for (const [name, text] of Object.entries(files)) {
    const path = `${WORK_DIR}/${name}`;
    fs.mkdirTree(path.slice(0, path.lastIndexOf('/')));
    fs.writeFile(path, text);
  }
}
