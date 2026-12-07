// The Lesma compiler in a browser (a page or, better, a worker) or in Node, with no server:
// `lesma.wasm` is the same command-line compiler as the native one, built by Emscripten
// (scripts/build-web.sh). It compiles to WebAssembly only; runtime.mjs runs what it produces.
//
//   const compiler = await loadCompiler();                  // files next to this module
//   const { ok, wasm, output } = await compiler.compile('print("hi")');
//   if (ok) await runProgram(wasm, { stdout: ... });
//
// Every call runs in a new instance of the module (cheap: the module is compiled once), so a
// crash or a leak in one compile cannot reach the next.

const WORK_DIR = '/work';

/**
 * @param {object} [options]
 * @param {string | URL} [options.baseUrl]  where lesma.js, lesma.wasm and lesma-sysroot.* are;
 *   default: beside this module
 * @param {(name: string) => Promise<Uint8Array>} [options.read]  how to read one of those files;
 *   default: fetch from baseUrl
 * @returns {Promise<Compiler>}
 */
export async function loadCompiler(options = {}) {
  const baseUrl = new URL(options.baseUrl ?? './', import.meta.url);
  // The four files are one build and must not be mixed with another's: a browser that kept
  // yesterday's lesma.wasm beside today's sysroot fails every compile. The (small) index is
  // always asked for again and names the build; the rest is fetched under that name, so a
  // cached copy is used exactly as long as it belongs to the same build.
  const fetchFile = async (name, init) => {
    const response = await fetch(new URL(name, baseUrl), init);
    if (!response.ok) {
      throw new Error(`Could not load ${name}: ${response.status}`);
    }
    return new Uint8Array(await response.arrayBuffer());
  };
  const read = options.read ?? ((name) => fetchFile(name, { cache: 'no-cache' }));
  const manifest = JSON.parse(new TextDecoder().decode(await read('lesma-sysroot.json')));
  const version = manifest.build ? `?v=${manifest.build}` : '';
  const readBuild = options.read ?? ((name) => fetchFile(`${name}${version}`));
  // The index names the compiler file: `lesma.wasm.gz` (gzipped) since the sysroot recorded it.
  const compiler = manifest.compiler ?? 'lesma.wasm';
  const [{ default: createLesma }, binary, data] = await Promise.all([
    import(/* @vite-ignore */ new URL(`lesma.js${version}`, baseUrl).href),
    readBuild(compiler).then((bytes) => (compiler.endsWith('.gz') ? gunzip(bytes) : bytes)),
    readBuild('lesma-sysroot.bin'),
  ]);
  const sysroot = manifest.files.map(({ path, offset, size }) => ({
    path,
    bytes: data.subarray(offset, offset + size),
  }));
  return new Compiler(createLesma, await WebAssembly.compile(binary), sysroot);
}

async function gunzip(bytes) {
  const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

export class Compiler {
  constructor(createLesma, module, sysroot) {
    this.createLesma = createLesma;
    this.module = module;
    this.sysroot = sysroot;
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
    let instance;
    try {
      instance = await this.createLesma({
        noInitialRun: true,
        print: (line) => lines.push(line),
        printErr: (line) => lines.push(line),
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
      const fs = instance.FS;
      for (const { path, bytes } of this.sysroot) {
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
}

function writeSources(fs, files) {
  for (const [name, text] of Object.entries(files)) {
    const path = `${WORK_DIR}/${name}`;
    fs.mkdirTree(path.slice(0, path.lastIndexOf('/')));
    fs.writeFile(path, text);
  }
}
