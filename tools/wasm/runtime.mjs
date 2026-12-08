// Runs a Lesma program compiled with `lesma compile --target wasm`, in a browser (a page or a
// worker) or in Node: the module is a "standalone" Emscripten one with a 64-bit memory, whose
// only imports are WASI's (pointers and sizes are 64-bit, so they arrive as BigInt),
// `env.emscripten_notify_memory_growth` and, when it uses files, four functions of the `lesma`
// module (see syscalls.c).
//
//   const { exitCode } = await runProgram(bytes, { args: ['app'], stdout: (chunk) => ... });

const ERRNO_SUCCESS = 0;
const ERRNO_BADF = 8;
const ERRNO_EXIST = 20;
const ERRNO_INVAL = 28;
const ERRNO_IO = 29;
const ERRNO_NOENT = 44;
const ERRNO_NOSYS = 52;
const ERRNO_SPIPE = 70;

// syscalls.c: how `file_open` is asked to open a file.
const OPEN_WRITE = 2;
const OPEN_CREATE = 4;
const OPEN_TRUNCATE = 8;
const OPEN_APPEND = 16;
const OPEN_EXCLUSIVE = 32;

/**
 * The files a program sees when the host gives it none: kept in memory, gone with the page.
 * A host's own store (`host.files`) has the same five methods; files are read and written whole,
 * and `write` may throw (or return false) when the file cannot be stored.
 */
export class MemoryFiles {
  constructor(initial = {}) {
    this.entries = new Map(Object.entries(initial));
  }
  /** @returns {Uint8Array | null} */
  read(path) {
    return this.entries.get(path) ?? null;
  }
  write(path, bytes) {
    this.entries.set(path, bytes);
  }
  exists(path) {
    return this.entries.has(path);
  }
  /** @returns {boolean} whether there was such a file */
  remove(path) {
    return this.entries.delete(path);
  }
  /** @returns {boolean} whether there was such a file */
  rename(from, to) {
    const bytes = this.entries.get(from);
    if (bytes === undefined) {
      return false;
    }
    this.entries.delete(from);
    this.entries.set(to, bytes);
    return true;
  }
}

/** Thrown through the program's frames by `proc_exit`; never reaches the caller. */
class ProgramExit extends Error {
  constructor(code) {
    super(`exit(${code})`);
    this.code = code;
  }
}

/**
 * @param {BufferSource | WebAssembly.Module} program  the `.wasm` file
 * @param {object} [host]
 * @param {string[]} [host.args]    argv (argv[0] first); default `['program']`
 * @param {(chunk: Uint8Array) => void} [host.stdout]
 * @param {(chunk: Uint8Array) => void} [host.stderr]
 * @param {(max: number) => Uint8Array | null} [host.stdin]  up to `max` bytes; null or empty: end of input
 * @param {MemoryFiles} [host.files]  where the program's files live; default: a new MemoryFiles
 * @param {(fd: number) => boolean} [host.isTerminal]  whether standard stream `fd` (0, 1, 2) is a
 *   terminal, which is what the program's `isatty` (`os.isTerminal`) answers; default: none is
 * @returns {Promise<{ exitCode: number, trap?: string }>} `trap`: why the program stopped, when it
 *   did not exit by itself (stack overflow, an out-of-bounds access, ...); exitCode is then 134.
 */
export async function runProgram(program, host = {}) {
  const module = program instanceof WebAssembly.Module ? program : await WebAssembly.compile(program);
  const args = (host.args ?? ['program']).map((arg) => new TextEncoder().encode(`${arg}\0`));
  const out = { 1: host.stdout ?? (() => {}), 2: host.stderr ?? (() => {}) };
  const stdin = host.stdin ?? (() => null);
  const isTerminal = host.isTerminal ?? (() => false);
  const files = host.files ?? new MemoryFiles();
  // Open files by descriptor (3 and up): the whole content, written back when the file closes.
  const open = new Map();
  let nextFd = 3;
  const text = new TextDecoder();
  // Writes a changed file back; false when the store refuses it (a directory that does not exist,
  // no permission), which the program sees as a failed close, as a failed write would be natively.
  const closeFile = (fd) => {
    const file = open.get(fd);
    open.delete(fd);
    if (!file?.dirty) {
      return true;
    }
    try {
      return files.write(file.path, file.data.slice(0, file.size)) !== false;
    } catch {
      return false;
    }
  };

  let memory;
  let view;
  const refresh = () => {
    view = new DataView(memory.buffer);
  };
  const bytes = (ptr, len) => new Uint8Array(memory.buffer, Number(ptr), Number(len));
  const setSize = (ptr, value) => view.setBigUint64(Number(ptr), BigInt(value), true);
  // struct iovec { void* buf; size_t len; }: 16 bytes with 64-bit pointers.
  const forEachIovec = (iovs, count, fn) => {
    for (let i = 0; i < Number(count); i++) {
      const at = Number(iovs) + i * 16;
      if (fn(view.getBigUint64(at, true), view.getBigUint64(at + 8, true)) === false) {
        break;
      }
    }
  };

  const wasi = {
    args_sizes_get(argcPtr, sizePtr) {
      setSize(argcPtr, args.length);
      setSize(sizePtr, args.reduce((n, arg) => n + arg.length, 0));
      return ERRNO_SUCCESS;
    },
    args_get(argvPtr, bufPtr) {
      let at = Number(bufPtr);
      args.forEach((arg, i) => {
        setSize(Number(argvPtr) + i * 8, at);
        bytes(at, arg.length).set(arg);
        at += arg.length;
      });
      return ERRNO_SUCCESS;
    },
    environ_sizes_get(countPtr, sizePtr) {
      setSize(countPtr, 0);
      setSize(sizePtr, 0);
      return ERRNO_SUCCESS;
    },
    environ_get() {
      return ERRNO_SUCCESS;
    },
    proc_exit(code) {
      throw new ProgramExit(code);
    },
    clock_time_get(clock, _precision, timePtr) {
      // 0 is the wall clock; the others (monotonic, CPU time) count from the program's start.
      const ms = clock === 0 ? Date.now() : performance.now();
      view.setBigUint64(Number(timePtr), BigInt(Math.round(ms * 1e6)), true);
      return ERRNO_SUCCESS;
    },
    fd_write(fd, iovs, count, writtenPtr) {
      const file = open.get(fd);
      if (file) {
        let written = 0;
        forEachIovec(iovs, count, (ptr, len) => {
          const at = file.append ? file.size : file.position;
          const end = at + Number(len);
          if (end > file.data.length) {
            const grown = new Uint8Array(Math.max(end, file.data.length * 2, 256));
            grown.set(file.data.subarray(0, file.size));
            file.data = grown;
          }
          file.data.set(bytes(ptr, len), at);
          file.size = Math.max(file.size, end);
          file.position = end;
          file.dirty = true;
          written += Number(len);
        });
        setSize(writtenPtr, written);
        return ERRNO_SUCCESS;
      }
      const write = out[fd];
      if (!write) {
        return ERRNO_BADF;
      }
      let written = 0;
      forEachIovec(iovs, count, (ptr, len) => {
        if (len > 0n) {
          write(bytes(ptr, len).slice());
          written += Number(len);
        }
      });
      setSize(writtenPtr, written);
      return ERRNO_SUCCESS;
    },
    fd_read(fd, iovs, count, readPtr) {
      const file = open.get(fd);
      if (file) {
        let read = 0;
        forEachIovec(iovs, count, (ptr, len) => {
          const chunk = file.data.subarray(file.position, Math.min(file.size, file.position + Number(len)));
          bytes(ptr, chunk.length).set(chunk);
          file.position += chunk.length;
          read += chunk.length;
        });
        setSize(readPtr, read);
        return ERRNO_SUCCESS;
      }
      if (fd !== 0) {
        return ERRNO_BADF;
      }
      let read = 0;
      forEachIovec(iovs, count, (ptr, len) => {
        const chunk = len > 0n ? stdin(Number(len)) : null;
        if (!chunk || chunk.length === 0) {
          return false;
        }
        bytes(ptr, chunk.length).set(chunk);
        read += chunk.length;
        return chunk.length === Number(len);
      });
      setSize(readPtr, read);
      return ERRNO_SUCCESS;
    },
    fd_close(fd) {
      return closeFile(fd) ? ERRNO_SUCCESS : ERRNO_IO;
    },
    fd_seek(fd, offset, whence, positionPtr) {
      const file = open.get(fd);
      if (!file) {
        return fd <= 2 ? ERRNO_SPIPE : ERRNO_BADF;
      }
      const from = whence === 0 ? 0 : whence === 1 ? file.position : file.size;
      const position = from + Number(offset);
      if (position < 0) {
        return ERRNO_INVAL;
      }
      file.position = position;
      setSize(positionPtr, position);
      return ERRNO_SUCCESS;
    },
    fd_fdstat_get(fd, statPtr) {
      // A standard stream is a character device when it is a terminal (libc's isatty asks for
      // one), else of unknown type (a pipe, a file, a page); the rest are regular files.
      bytes(statPtr, 24).fill(0);
      const CHARACTER_DEVICE = 2;
      const REGULAR_FILE = 4;
      const type = fd > 2 ? REGULAR_FILE : isTerminal(fd) ? CHARACTER_DEVICE : 0;
      view.setUint8(Number(statPtr), type);
      return fd <= 2 || open.has(fd) ? ERRNO_SUCCESS : ERRNO_BADF;
    },
    random_get(ptr, len) {
      const target = bytes(ptr, len);
      for (let at = 0; at < target.length; at += 65536) {
        crypto.getRandomValues(target.subarray(at, Math.min(at + 65536, target.length)));
      }
      return ERRNO_SUCCESS;
    },
  };
  const env = {
    emscripten_notify_memory_growth: refresh,
  };
  const pathAt = (ptr, len) => text.decode(bytes(ptr, len));
  // syscalls.c: a negative errno on failure.
  const lesma = {
    file_open(pathPtr, pathLen, mode) {
      const path = pathAt(pathPtr, pathLen);
      const existing = files.read(path);
      if (existing === null && !(mode & OPEN_CREATE)) {
        return -ERRNO_NOENT;
      }
      if (existing !== null && mode & OPEN_CREATE && mode & OPEN_EXCLUSIVE) {
        return -ERRNO_EXIST;
      }
      const keep = existing !== null && !(mode & OPEN_TRUNCATE);
      const data = keep ? existing.slice() : new Uint8Array(0);
      const fd = nextFd++;
      open.set(fd, {
        path,
        data,
        size: data.length,
        position: 0,
        append: Boolean(mode & OPEN_APPEND),
        // A created or emptied file exists from here on, even if nothing is written to it.
        dirty: Boolean(mode & OPEN_WRITE) && !keep,
      });
      return fd;
    },
    file_remove(pathPtr, pathLen) {
      return files.remove(pathAt(pathPtr, pathLen)) ? 0 : -ERRNO_NOENT;
    },
    file_rename(fromPtr, fromLen, toPtr, toLen) {
      return files.rename(pathAt(fromPtr, fromLen), pathAt(toPtr, toLen)) ? 0 : -ERRNO_NOENT;
    },
    file_exists(pathPtr, pathLen) {
      return files.exists(pathAt(pathPtr, pathLen)) ? 1 : 0;
    },
  };

  // Anything else the C library imports is something this host does not have (files, sockets).
  const imports = { wasi_snapshot_preview1: wasi, env, lesma };
  for (const { module: from, name, kind } of WebAssembly.Module.imports(module)) {
    imports[from] ??= {};
    if (kind === 'function' && !(name in imports[from])) {
      imports[from][name] = () => ERRNO_NOSYS;
    }
  }

  const instance = await WebAssembly.instantiate(module, imports);
  memory = instance.exports.memory;
  refresh();
  // Files the program left open are written too (the C library flushed them when it exited).
  const closeAll = () => [...open.keys()].forEach(closeFile);
  try {
    instance.exports._start();
    closeAll();
    return { exitCode: 0 };
  } catch (error) {
    closeAll();
    if (error instanceof ProgramExit) {
      return { exitCode: error.code };
    }
    if (error instanceof WebAssembly.RuntimeError || error instanceof RangeError) {
      return { exitCode: 134, trap: describeTrap(error) };
    }
    throw error;
  }
}

function describeTrap(error) {
  const message = String(error.message ?? error);
  if (error instanceof RangeError || /call stack|stack overflow/i.test(message)) {
    return 'stack overflow';
  }
  if (/out of bounds/i.test(message)) {
    return 'memory access out of bounds (a stack overflow or an invalid pointer)';
  }
  return message;
}
