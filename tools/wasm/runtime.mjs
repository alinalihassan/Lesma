// Runs a Lesma program compiled with `lesma compile --target wasm`, in a browser (a page or a
// worker) or in Node: the module is a "standalone" Emscripten one with a 32-bit memory, whose
// only imports are WASI's (pointers and sizes arrive as numbers, 64-bit values as BigInt),
// `env.emscripten_notify_memory_growth` and the `lesma` module's files, directories, working
// directory, commands and HTTP requests (see syscalls.c).
//
//   const { exitCode } = await runProgram(bytes, { args: ['app'], stdout: (chunk) => ... });

const ERRNO_SUCCESS = 0;
// WASI's numbers, which Emscripten's C library uses, for the error codes a file store may throw
// (Node's `fs` throws these codes too).
const ERRNO = {
  EACCES: 2,
  EAGAIN: 6,
  EBADF: 8,
  EBUSY: 10,
  ECHILD: 12,
  EEXIST: 20,
  EFBIG: 22,
  EINVAL: 28,
  EIO: 29,
  EISDIR: 31,
  ELOOP: 32,
  EMFILE: 33,
  ENAMETOOLONG: 37,
  ENOENT: 44,
  ENOSPC: 51,
  ENOSYS: 52,
  ENOTDIR: 54,
  ENOTEMPTY: 55,
  ENOTSUP: 58,
  EPERM: 63,
  ERANGE: 68,
  EROFS: 69,
  ESPIPE: 70,
  EXDEV: 75,
};

// syscalls.c: how `path_open` is asked to open a path.
const OPEN_READ = 1;
const OPEN_WRITE = 2;
const OPEN_CREATE = 4;
const OPEN_TRUNCATE = 8;
const OPEN_APPEND = 16;
const OPEN_EXCLUSIVE = 32;
const OPEN_DIRECTORY = 64;

// syscalls.c: the kinds `path_stat`, `fd_stat` and `dir_next` report.
const KIND_FILE = 1;
const KIND_DIRECTORY = 2;
const KIND_TERMINAL = 3;
const KIND_PIPE = 4;

/** An error a file store throws: `code` is one of Node's (`ENOENT`, `EEXIST`, ...). */
export function fileError(code, path = '') {
  return Object.assign(new Error(path ? `${code}: ${path}` : code), { code });
}

/** The parts of an absolute path, `.` and `..` resolved. */
function pathParts(path) {
  const parts = [];
  for (const part of path.split('/')) {
    if (part === '..') {
      parts.pop();
    } else if (part !== '' && part !== '.') {
      parts.push(part);
    }
  }
  return parts;
}

/** `path` as an absolute path without `.`, `..` or repeated slashes, relative to `cwd`. */
export function resolvePath(cwd, path) {
  return `/${pathParts(path.startsWith('/') ? path : `${cwd}/${path}`).join('/')}`;
}

/**
 * The JS engine's local time zone (the browser's, or Node's `TZ`) as a time zone file (TZif,
 * RFC 8536, version 2), which the program's C library reads from `/etc/localtime`: its changes of
 * offset from 1970 to 2037, found by asking `Date`, and the rule of the last year for later times.
 */
export function localTimeZoneFile() {
  localTimeZone ??= buildLocalTimeZoneFile();
  return localTimeZone;
}
let localTimeZone;

function buildLocalTimeZoneFile() {
  const offsetAt = (ms) => -new Date(ms).getTimezoneOffset() * 60; // seconds east of UTC
  const nameFormat = new Intl.DateTimeFormat('en-US', { timeZoneName: 'short' });
  const nameAt = (ms, offset) => {
    const name = nameFormat.formatToParts(ms).find((part) => part.type === 'timeZoneName')?.value ?? '';
    if (/^[A-Za-z]{3,6}$/.test(name)) {
      return name;
    }
    const minutes = Math.abs(offset) / 60;
    const hhmm = `${String(Math.floor(minutes / 60)).padStart(2, '0')}${String(minutes % 60).padStart(2, '0')}`;
    return `${offset < 0 ? '-' : '+'}${hhmm.endsWith('00') ? hhmm.slice(0, 2) : hhmm}`;
  };
  // A year's standard offset is the smaller of January's and July's.
  const standardIn = (ms) => {
    const year = new Date(ms).getUTCFullYear();
    return Math.min(offsetAt(Date.UTC(year, 0, 1)), offsetAt(Date.UTC(year, 6, 1)));
  };
  const typeOf = (ms) => {
    const offset = offsetAt(ms);
    return { offset, dst: offset > standardIn(ms), name: nameAt(ms, offset) };
  };

  // Week by week, then to the second where the offset changes.
  const start = Date.UTC(1970, 0, 1);
  const end = Date.UTC(2038, 0, 1);
  const week = 7 * 86400000;
  const changes = [];
  let previous = offsetAt(start);
  for (let t = start + week; t <= end; t += week) {
    if (offsetAt(t) === previous) {
      continue;
    }
    let low = t - week;
    let high = t;
    while (high - low > 1000) {
      const middle = low + Math.floor((high - low) / 2000) * 1000;
      if (offsetAt(middle) === previous) {
        low = middle;
      } else {
        high = middle;
      }
    }
    changes.push({ at: high, before: previous, type: typeOf(high) });
    previous = offsetAt(high);
  }

  const types = [];
  const indexOf = (type) => {
    let i = types.findIndex((t) => t.offset === type.offset && t.dst === type.dst && t.name === type.name);
    if (i < 0) {
      i = types.push(type) - 1;
    }
    return i;
  };
  indexOf(typeOf(start)); // the first type is the one before any change
  const indices = changes.map((change) => indexOf(change.type));
  const names = [...new Set(types.map((type) => type.name))];
  const nameIndex = new Map();
  let chars = '';
  for (const name of names) {
    nameIndex.set(name, chars.length);
    chars += `${name}\0`;
  }

  // The POSIX rule for after 2037: the last year's changes, as "Mmonth.week.weekday/time".
  const posixName = (name) => (/^[A-Za-z]{3,}$/.test(name) ? name : `<${name}>`);
  const posixOffset = (seconds) => {
    const west = -seconds;
    const abs = Math.abs(west);
    const parts = [Math.floor(abs / 3600), Math.floor(abs / 60) % 60, abs % 60];
    const text = parts[2] ? parts.join(':') : parts[1] ? parts.slice(0, 2).join(':') : `${parts[0]}`;
    return `${west < 0 ? '-' : ''}${text}`;
  };
  const posixRule = ({ at, before }) => {
    const local = new Date(at + before * 1000); // read with the UTC getters: local time before the change
    const year = local.getUTCFullYear();
    const month = local.getUTCMonth();
    const day = local.getUTCDate();
    const daysInMonth = new Date(Date.UTC(year, month + 1, 0)).getUTCDate();
    const week = day + 7 > daysInMonth ? 5 : Math.ceil(day / 7);
    const seconds = local.getUTCHours() * 3600 + local.getUTCMinutes() * 60 + local.getUTCSeconds();
    return `M${month + 1}.${week}.${local.getUTCDay()}/${posixOffset(-seconds)}`;
  };
  const lastYear = changes.filter((change) => new Date(change.at).getUTCFullYear() === 2037);
  const into = lastYear.find((change) => change.type.dst);
  const outOf = lastYear.find((change) => !change.type.dst);
  let footer;
  if (lastYear.length === 2 && into && outOf) {
    const standard = outOf.type;
    const daylight = into.type;
    footer =
      `${posixName(standard.name)}${posixOffset(standard.offset)}` +
      `${posixName(daylight.name)}${posixOffset(daylight.offset)},${posixRule(into)},${posixRule(outOf)}`;
  } else {
    const last = typeOf(end);
    footer = `${posixName(last.name)}${posixOffset(last.offset)}`;
  }

  // Version 2: a minimal version 1 block, then the real one with 64-bit times, then the rule.
  const encoder = new TextEncoder();
  const header = (counts) => {
    const out = new Uint8Array(44);
    out.set(encoder.encode('TZif2'));
    const view = new DataView(out.buffer);
    counts.forEach((count, i) => view.setUint32(20 + i * 4, count));
    return out;
  };
  const v1 = [header([0, 0, 0, 0, 1, 1]), new Uint8Array(7)];
  const data = new Uint8Array(changes.length * 9 + types.length * 6 + chars.length);
  const view = new DataView(data.buffer);
  changes.forEach((change, i) => {
    view.setBigInt64(i * 8, BigInt(change.at / 1000));
    data[changes.length * 8 + i] = indices[i];
  });
  types.forEach((type, i) => {
    const at = changes.length * 9 + i * 6;
    view.setInt32(at, type.offset);
    data[at + 4] = type.dst ? 1 : 0;
    data[at + 5] = nameIndex.get(type.name);
  });
  data.set(encoder.encode(chars), changes.length * 9 + types.length * 6);
  const v2 = [header([0, 0, 0, changes.length, types.length, chars.length]), data];
  const parts = [...v1, ...v2, encoder.encode(`\n${footer}\n`)];
  const file = new Uint8Array(parts.reduce((n, part) => n + part.length, 0));
  let at = 0;
  for (const part of parts) {
    file.set(part, at);
    at += part.length;
  }
  return file;
}

/**
 * Files and directories kept in memory, gone with the page: what a program sees when the host
 * gives it no store. `initial` maps paths (relative ones are under `/`) to their contents, bytes or
 * text; the directories they are in exist too, as do `/tmp` and `/etc/localtime` (the local time
 * zone: `localTimeZoneFile()`).
 *
 * A host's own store (`host.files`) has the same methods, which take absolute paths without `.` or
 * `..` and throw `fileError(code)` (Node's `fs` codes: `ENOENT`, `EEXIST`, `ENOTDIR`, `EISDIR`,
 * `ENOTEMPTY`, ...) when they fail, as Node's synchronous `fs` functions do.
 */
export class MemoryFiles {
  constructor(initial = {}) {
    this.root = MemoryFiles.directory();
    this.mkdirs('/tmp');
    this.mkdirs('/etc');
    this.write('/etc/localtime', localTimeZoneFile());
    const encoder = new TextEncoder();
    for (const [path, contents] of Object.entries(initial)) {
      const absolute = resolvePath('/', path);
      this.mkdirs(absolute.slice(0, absolute.lastIndexOf('/')) || '/');
      this.write(absolute, typeof contents === 'string' ? encoder.encode(contents) : contents);
    }
  }

  static directory() {
    return { kind: 'directory', children: new Map(), mtimeMs: Date.now() };
  }

  /** The entry at `path`, or null; throws ENOTDIR when a parent is a file. */
  find(path) {
    let entry = this.root;
    for (const part of pathParts(path)) {
      if (entry.kind !== 'directory') {
        throw fileError('ENOTDIR', path);
      }
      entry = entry.children.get(part);
      if (!entry) {
        return null;
      }
    }
    return entry;
  }

  /** The directory `path` is in, and its last part; throws when that directory does not exist. */
  parentOf(path) {
    const parts = pathParts(path);
    const name = parts.pop();
    if (name === undefined) {
      throw fileError('EBUSY', path); // the root
    }
    const parent = this.find(`/${parts.join('/')}`);
    if (!parent) {
      throw fileError('ENOENT', path);
    }
    if (parent.kind !== 'directory') {
      throw fileError('ENOTDIR', path);
    }
    return { parent, name };
  }

  mkdirs(path) {
    let entry = this.root;
    for (const part of pathParts(path)) {
      let next = entry.children.get(part);
      if (!next) {
        next = MemoryFiles.directory();
        entry.children.set(part, next);
      }
      entry = next;
    }
  }

  /** @returns {{ kind: 'file' | 'directory', size: number, mtimeMs: number } | null} */
  stat(path) {
    const entry = this.find(path);
    if (!entry) {
      return null;
    }
    const size = entry.kind === 'file' ? entry.data.length : 4096;
    return { kind: entry.kind, size, mtimeMs: entry.mtimeMs };
  }

  /** @returns {Uint8Array} */
  read(path) {
    const entry = this.find(path);
    if (!entry) {
      throw fileError('ENOENT', path);
    }
    if (entry.kind !== 'file') {
      throw fileError('EISDIR', path);
    }
    return entry.data;
  }

  /** Creates or replaces the file at `path`; its directory must exist. */
  write(path, bytes) {
    const { parent, name } = this.parentOf(path);
    if (parent.children.get(name)?.kind === 'directory') {
      throw fileError('EISDIR', path);
    }
    parent.children.set(name, { kind: 'file', data: bytes, mtimeMs: Date.now() });
    parent.mtimeMs = Date.now();
  }

  /** @returns {string[]} the names in the directory at `path` */
  list(path) {
    const entry = this.find(path);
    if (!entry) {
      throw fileError('ENOENT', path);
    }
    if (entry.kind !== 'directory') {
      throw fileError('ENOTDIR', path);
    }
    return [...entry.children.keys()];
  }

  mkdir(path) {
    const { parent, name } = this.parentOf(path);
    if (parent.children.has(name)) {
      throw fileError('EEXIST', path);
    }
    parent.children.set(name, MemoryFiles.directory());
    parent.mtimeMs = Date.now();
  }

  rmdir(path) {
    const { parent, name } = this.parentOf(path);
    const entry = parent.children.get(name);
    if (!entry) {
      throw fileError('ENOENT', path);
    }
    if (entry.kind !== 'directory') {
      throw fileError('ENOTDIR', path);
    }
    if (entry.children.size > 0) {
      throw fileError('ENOTEMPTY', path);
    }
    parent.children.delete(name);
    parent.mtimeMs = Date.now();
  }

  unlink(path) {
    const { parent, name } = this.parentOf(path);
    const entry = parent.children.get(name);
    if (!entry) {
      throw fileError('ENOENT', path);
    }
    if (entry.kind === 'directory') {
      throw fileError('EISDIR', path);
    }
    parent.children.delete(name);
    parent.mtimeMs = Date.now();
  }

  /** Moves a file or a directory; replaces a file, or an empty directory, at `to`, as POSIX does. */
  rename(from, to) {
    const source = this.parentOf(from);
    const entry = source.parent.children.get(source.name);
    if (!entry) {
      throw fileError('ENOENT', from);
    }
    const target = this.parentOf(to);
    const existing = target.parent.children.get(target.name);
    if (existing === entry) {
      return;
    }
    if (entry.kind === 'directory' && `${to}/`.startsWith(`${from}/`)) {
      throw fileError('EINVAL', to); // into itself
    }
    if (existing) {
      if (entry.kind === 'directory' && existing.kind !== 'directory') {
        throw fileError('ENOTDIR', to);
      }
      if (entry.kind !== 'directory' && existing.kind === 'directory') {
        throw fileError('EISDIR', to);
      }
      if (existing.kind === 'directory' && existing.children.size > 0) {
        throw fileError('ENOTEMPTY', to);
      }
    }
    source.parent.children.delete(source.name);
    target.parent.children.set(target.name, entry);
    source.parent.mtimeMs = Date.now();
    target.parent.mtimeMs = Date.now();
  }
}

/**
 * Sends an HTTP request with a synchronous XMLHttpRequest: what a program in a browser uses when
 * the host gives no `httpRequest`. Run the program in a worker: a page's main thread blocks on
 * it. The browser decides what it may not: it follows redirects itself, checks every certificate,
 * leaves out the headers a page may not set (`User-Agent`, ...), and lets a page read only the
 * responses of servers that allow it (CORS).
 */
export function xhrRequest({ method, url, headers, body, timeoutMs }) {
  const xhr = new XMLHttpRequest();
  xhr.open(method, url, false);
  // Bytes, not text: each byte becomes one character below 256.
  xhr.overrideMimeType('text/plain; charset=x-user-defined');
  for (const [name, value] of headers) {
    try {
      xhr.setRequestHeader(name, value);
    } catch {
      // A header the browser does not let a page set.
    }
  }
  if (timeoutMs > 0 && typeof WorkerGlobalScope !== 'undefined') {
    xhr.timeout = timeoutMs; // a page's main thread may not time synchronous requests out
  }
  try {
    xhr.send(body);
  } catch (error) {
    throw new Error(error?.name === 'TimeoutError' ? `timed out after ${timeoutMs} ms` : describeXhrFailure());
  }
  if (xhr.status === 0) {
    throw new Error(describeXhrFailure());
  }
  const text = xhr.responseText;
  const bytes = new Uint8Array(text.length);
  for (let i = 0; i < text.length; i++) {
    bytes[i] = text.charCodeAt(i) & 0xff;
  }
  const responseHeaders = [];
  for (const line of xhr.getAllResponseHeaders().split('\r\n')) {
    const colon = line.indexOf(':');
    if (colon > 0) {
      responseHeaders.push([line.slice(0, colon).trim(), line.slice(colon + 1).trim()]);
    }
  }
  return { status: xhr.status, url: xhr.responseURL || url, headers: responseHeaders, body: bytes };
}

function describeXhrFailure() {
  return 'no response (the server could not be reached, or does not let this page read its responses)';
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
 * @param {Record<string, string>} [host.env]  the program's environment variables; default none
 * @param {(chunk: Uint8Array) => void} [host.stdout]
 * @param {(chunk: Uint8Array) => void} [host.stderr]
 * @param {(max: number) => Uint8Array | null} [host.stdin]  up to `max` bytes; null or empty: end of input
 * @param {MemoryFiles} [host.files]  where the program's files live (any object with MemoryFiles'
 *   methods); default: a new MemoryFiles
 * @param {string} [host.cwd]  the absolute path of the working directory to start in; default `/`
 * @param {(fd: number) => boolean} [host.isTerminal]  whether standard stream `fd` (0, 1, 2) is a
 *   terminal, which is what the program's `isatty` (`os.isTerminal`) answers; default: none is
 * @param {(command: string, options: { cwd: string, env: Record<string, string>, capture: boolean })
 *   => { code: number, signal?: number, output?: Uint8Array }} [host.runCommand]  runs a `/bin/sh -c`
 *   command to its end (`os.run`, `os.shell`): with `capture`, returns what it wrote to its standard
 *   output in `output`, else it writes to the program's; `signal` is the number of the signal that
 *   ended it, if one did. Without it, commands cannot be started, as on a system with no shell.
 * @param {(request: { method: string, url: string, headers: [string, string][], body: Uint8Array | null,
 *   timeoutMs: number, followRedirects: boolean, verifyTls: boolean, session: number })
 *   => { status: number, url?: string, headers: [string, string][], body: Uint8Array }} [host.httpRequest]
 *   sends an HTTP request and waits for the response (the `requests` module); throws an Error
 *   whose message says why when no response came. `timeoutMs` 0 is no limit; `session` numbers the
 *   program's `requests.Session` the request is sent through, whose cookies the host keeps (0 for
 *   none). Default: `xhrRequest` where there is an XMLHttpRequest (browsers, which keep cookies
 *   themselves), else requests cannot be sent.
 * @returns {Promise<{ exitCode: number, trap?: string }>} `trap`: why the program stopped, when it
 *   did not exit by itself (stack overflow, an out-of-bounds access, ...); exitCode is then 134.
 */
export async function runProgram(program, host = {}) {
  const module = program instanceof WebAssembly.Module ? program : await WebAssembly.compile(program);
  const encoder = new TextEncoder();
  const args = (host.args ?? ['program']).map((arg) => encoder.encode(`${arg}\0`));
  const environment = Object.entries(host.env ?? {}).map(([name, value]) => encoder.encode(`${name}=${value}\0`));
  const out = { 1: host.stdout ?? (() => {}), 2: host.stderr ?? (() => {}) };
  const stdin = host.stdin ?? (() => null);
  const isTerminal = host.isTerminal ?? (() => false);
  const files = host.files ?? new MemoryFiles();
  let cwd = resolvePath('/', host.cwd ?? '/');
  // Open descriptors (3 and up): a file's whole content, written back when it closes; a
  // directory's names, read one at a time; a command's output.
  const open = new Map();
  let nextFd = 3;
  const text = new TextDecoder();

  // Calls the store, turning what it throws into a negative errno.
  const errnoOf = (error) => {
    if (typeof error?.code === 'string' && error.code in ERRNO) {
      return ERRNO[error.code];
    }
    return ERRNO.EIO;
  };
  const attempt = (fn) => {
    try {
      return fn();
    } catch (error) {
      return -errnoOf(error);
    }
  };
  const statOf = (path) => {
    const info = files.stat(path);
    if (!info) {
      throw fileError('ENOENT', path);
    }
    return info;
  };
  const addDescriptor = (entry) => {
    const fd = nextFd++;
    open.set(fd, entry);
    return fd;
  };
  // Writes a changed file back; false when the store refuses it (no space, no permission, its
  // directory removed meanwhile), which the program sees as a failed close, as a failed write would
  // be natively.
  const closeFile = (fd) => {
    const file = open.get(fd);
    open.delete(fd);
    if (file?.kind !== 'file' || !file.dirty) {
      return true;
    }
    try {
      files.write(file.path, file.data.slice(0, file.size));
      return true;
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
  // A size or a pointer (32 bits), and a 64-bit value (file sizes and offsets, times).
  const setSize = (ptr, value) => view.setUint32(Number(ptr), Number(value), true);
  const setU64 = (ptr, value) => view.setBigUint64(Number(ptr), BigInt(value), true);
  // struct iovec { void* buf; size_t len; }: 8 bytes with 32-bit pointers.
  const forEachIovec = (iovs, count, fn) => {
    for (let i = 0; i < Number(count); i++) {
      const at = Number(iovs) + i * 8;
      if (fn(view.getUint32(at, true), view.getUint32(at + 4, true)) === false) {
        break;
      }
    }
  };
  const writeList = (list, countPtr, sizePtr) => {
    setSize(countPtr, list.length);
    setSize(sizePtr, list.reduce((n, item) => n + item.length, 0));
    return ERRNO_SUCCESS;
  };
  const copyList = (list, pointersPtr, bufPtr) => {
    let at = Number(bufPtr);
    list.forEach((item, i) => {
      setSize(Number(pointersPtr) + i * 4, at);
      bytes(at, item.length).set(item);
      at += item.length;
    });
    return ERRNO_SUCCESS;
  };

  const wasi = {
    args_sizes_get: (countPtr, sizePtr) => writeList(args, countPtr, sizePtr),
    args_get: (argvPtr, bufPtr) => copyList(args, argvPtr, bufPtr),
    environ_sizes_get: (countPtr, sizePtr) => writeList(environment, countPtr, sizePtr),
    environ_get: (environPtr, bufPtr) => copyList(environment, environPtr, bufPtr),
    proc_exit(code) {
      throw new ProgramExit(code);
    },
    clock_time_get(clock, _precision, timePtr) {
      // 0 is the wall clock; the others (monotonic, CPU time) count from the program's start.
      // Whole milliseconds and the rest apart: as nanoseconds, a time since 1970 is past the
      // integers a double holds exactly.
      const now = performance.now();
      const ms = clock === 0 ? performance.timeOrigin + now : now;
      const whole = Math.floor(ms);
      const ns = BigInt(whole) * 1000000n + BigInt(Math.round((ms - whole) * 1e6));
      view.setBigUint64(Number(timePtr), ns, true);
      return ERRNO_SUCCESS;
    },
    fd_write(fd, iovs, count, writtenPtr) {
      const file = open.get(fd);
      if (file) {
        if (file.kind !== 'file' || !file.writable) {
          return ERRNO.EBADF;
        }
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
        return ERRNO.EBADF;
      }
      let written = 0;
      forEachIovec(iovs, count, (ptr, len) => {
        if (len > 0) {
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
        if (file.kind === 'directory') {
          return ERRNO.EISDIR;
        }
        if (!file.readable) {
          return ERRNO.EBADF;
        }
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
        return ERRNO.EBADF;
      }
      let read = 0;
      forEachIovec(iovs, count, (ptr, len) => {
        const chunk = len > 0 ? stdin(Number(len)) : null;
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
      if (fd <= 2) {
        return ERRNO_SUCCESS;
      }
      if (!open.has(fd)) {
        return ERRNO.EBADF;
      }
      return closeFile(fd) ? ERRNO_SUCCESS : ERRNO.EIO;
    },
    fd_seek(fd, offset, whence, positionPtr) {
      const file = open.get(fd);
      if (!file || file.kind === 'directory') {
        return fd <= 2 ? ERRNO.ESPIPE : file ? ERRNO.EISDIR : ERRNO.EBADF;
      }
      const from = whence === 0 ? 0 : whence === 1 ? file.position : file.size;
      const position = from + Number(offset);
      if (position < 0) {
        return ERRNO.EINVAL;
      }
      file.position = position;
      setU64(positionPtr, position);
      return ERRNO_SUCCESS;
    },
    fd_fdstat_get(fd, statPtr) {
      // A standard stream is a character device when it is a terminal (libc's isatty asks for
      // one), else of unknown type (a pipe, a file, a page).
      bytes(statPtr, 24).fill(0);
      const CHARACTER_DEVICE = 2;
      const DIRECTORY = 3;
      const REGULAR_FILE = 4;
      const entry = open.get(fd);
      let type = 0;
      if (fd <= 2) {
        type = isTerminal(fd) ? CHARACTER_DEVICE : 0;
      } else if (entry) {
        type = entry.kind === 'directory' ? DIRECTORY : REGULAR_FILE;
      } else {
        return ERRNO.EBADF;
      }
      view.setUint8(Number(statPtr), type);
      return ERRNO_SUCCESS;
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
  const stringAt = (ptr, len) => text.decode(bytes(ptr, len));
  const pathAt = (ptr, len) => {
    const path = stringAt(ptr, len);
    if (path === '') {
      throw fileError('ENOENT');
    }
    return resolvePath(cwd, path);
  };
  // struct LesmaStat { uint8_t kind; uint64_t size; uint64_t mtimeNs; } (syscalls.c).
  const writeStat = (ptr, kind, size, mtimeMs) => {
    bytes(ptr, 24).fill(0);
    view.setUint8(Number(ptr), kind);
    setU64(Number(ptr) + 8, size);
    view.setBigUint64(Number(ptr) + 16, BigInt(Math.round(mtimeMs)) * 1000000n, true);
  };
  // syscalls.c's environment block: "NAME=value" strings each ended by a 0 byte.
  const environmentAt = (ptr, len) => {
    const variables = {};
    for (const entry of stringAt(ptr, len).split('\0')) {
      const equals = entry.indexOf('=');
      if (equals > 0) {
        variables[entry.slice(0, equals)] = entry.slice(equals + 1);
      }
    }
    return variables;
  };
  // Runs a command through the host; its wait status as `waitpid` reports it.
  const runCommand = (commandPtr, commandLen, envPtr, envLen, capture) => {
    if (!host.runCommand) {
      throw fileError('ENOSYS');
    }
    const result = host.runCommand(stringAt(commandPtr, commandLen), {
      cwd,
      env: environmentAt(envPtr, envLen),
      capture,
    });
    const status = result.signal ? result.signal & 127 : ((result.code ?? 0) & 255) << 8;
    return { status, output: result.output ?? new Uint8Array(0) };
  };

  const httpRequest = host.httpRequest ?? (typeof XMLHttpRequest === 'undefined' ? null : xhrRequest);
  const outputDescriptor = (data) =>
    addDescriptor({ kind: 'output', data, size: data.length, position: 0, readable: true, writable: false });
  // syscalls.c's __lesma_http_send: the outcome as a stream, "ok <status> <seconds>\n<final url>\n
  // <name>: <value>\n...\n\n<body>" or "error\n<reason>".
  const sendRequest = (request, savePath, savePathAsWritten) => {
    const started = performance.now();
    let response;
    try {
      response = httpRequest(request);
    } catch (error) {
      return encoder.encode(`error\n${error?.message ?? error}`);
    }
    const seconds = ((performance.now() - started) / 1000).toFixed(6);
    let head = `ok ${response.status} ${seconds}\n${response.url || request.url}\n`;
    for (const [name, value] of response.headers ?? []) {
      head += `${name}: ${String(value).replace(/[\r\n]+/g, ' ')}\n`;
    }
    let body = response.body ?? new Uint8Array(0);
    if (savePath !== null) {
      try {
        files.write(savePath, body);
      } catch {
        return encoder.encode(`error\ncannot write ${savePathAsWritten}`);
      }
      body = new Uint8Array(0);
    }
    const encodedHead = encoder.encode(`${head}\n`);
    const record = new Uint8Array(encodedHead.length + body.length);
    record.set(encodedHead);
    record.set(body, encodedHead.length);
    return record;
  };

  // syscalls.c: each returns a negative errno on failure.
  const lesma = {
    path_open: (pathPtr, pathLen, mode) =>
      attempt(() => {
        const path = pathAt(pathPtr, pathLen);
        const info = files.stat(path);
        const writing = Boolean(mode & OPEN_WRITE);
        if (info?.kind === 'directory') {
          // Opening a directory for reading gives a descriptor to list it with (`opendir`); what
          // reads it as a file gets EISDIR, as on Linux.
          if (writing || mode & OPEN_CREATE) {
            throw fileError(mode & OPEN_EXCLUSIVE ? 'EEXIST' : 'EISDIR', path);
          }
          return addDescriptor({ kind: 'directory', path, names: files.list(path), next: 0 });
        }
        if (mode & OPEN_DIRECTORY) {
          throw fileError(info ? 'ENOTDIR' : 'ENOENT', path);
        }
        if (!info && !(mode & OPEN_CREATE)) {
          throw fileError('ENOENT', path);
        }
        if (info && mode & OPEN_CREATE && mode & OPEN_EXCLUSIVE) {
          throw fileError('EEXIST', path);
        }
        const keep = info !== null && !(mode & OPEN_TRUNCATE);
        const data = keep ? files.read(path).slice() : new Uint8Array(0);
        if (!keep && writing) {
          // A created or emptied file exists from here on, and a missing directory is reported
          // now rather than when the file is closed.
          files.write(path, data);
        }
        return addDescriptor({
          kind: 'file',
          path,
          data,
          size: data.length,
          position: 0,
          readable: Boolean(mode & OPEN_READ),
          writable: writing,
          append: Boolean(mode & OPEN_APPEND),
          dirty: false,
        });
      }),
    path_stat: (pathPtr, pathLen, outPtr) =>
      attempt(() => {
        const path = pathAt(pathPtr, pathLen);
        const info = statOf(path);
        // A file being written shows the size it has so far.
        let size = info.size;
        for (const entry of open.values()) {
          if (entry.kind === 'file' && entry.dirty && entry.path === path) {
            size = entry.size;
          }
        }
        writeStat(outPtr, info.kind === 'directory' ? KIND_DIRECTORY : KIND_FILE, size, info.mtimeMs);
        return 0;
      }),
    fd_stat: (fd, outPtr) =>
      attempt(() => {
        if (fd <= 2) {
          writeStat(outPtr, isTerminal(fd) ? KIND_TERMINAL : KIND_PIPE, 0, Date.now());
          return 0;
        }
        const entry = open.get(fd);
        if (!entry) {
          throw fileError('EBADF');
        }
        if (entry.kind === 'directory') {
          writeStat(outPtr, KIND_DIRECTORY, 4096, statOf(entry.path).mtimeMs);
        } else {
          writeStat(outPtr, KIND_FILE, entry.size, Date.now());
        }
        return 0;
      }),
    path_mkdir: (pathPtr, pathLen) => attempt(() => (files.mkdir(pathAt(pathPtr, pathLen)), 0)),
    path_rmdir: (pathPtr, pathLen) =>
      attempt(() => {
        const path = pathAt(pathPtr, pathLen);
        if (path === cwd) {
          throw fileError('EBUSY', path);
        }
        files.rmdir(path);
        return 0;
      }),
    path_unlink: (pathPtr, pathLen) => attempt(() => (files.unlink(pathAt(pathPtr, pathLen)), 0)),
    path_rename: (fromPtr, fromLen, toPtr, toLen) =>
      attempt(() => (files.rename(pathAt(fromPtr, fromLen), pathAt(toPtr, toLen)), 0)),
    dir_next: (fd, namePtr, capacity, kindPtr) =>
      attempt(() => {
        const entry = open.get(fd);
        if (!entry) {
          throw fileError('EBADF');
        }
        if (entry.kind !== 'directory') {
          throw fileError('ENOTDIR');
        }
        // A name removed since the directory was opened is skipped.
        while (entry.next < entry.names.length) {
          const name = entry.names[entry.next++];
          const info = attempt(() => files.stat(`${entry.path === '/' ? '' : entry.path}/${name}`));
          if (!info || typeof info === 'number') {
            continue;
          }
          const encoded = encoder.encode(name);
          if (encoded.length > Number(capacity)) {
            throw fileError('ENAMETOOLONG');
          }
          bytes(namePtr, encoded.length).set(encoded);
          view.setUint8(Number(kindPtr), info.kind === 'directory' ? KIND_DIRECTORY : KIND_FILE);
          return encoded.length;
        }
        return 0;
      }),
    cwd_get: (bufPtr, size) =>
      attempt(() => {
        const encoded = encoder.encode(`${cwd}\0`);
        if (encoded.length > Number(size)) {
          throw fileError('ERANGE');
        }
        bytes(bufPtr, encoded.length).set(encoded);
        return encoded.length;
      }),
    cwd_set: (pathPtr, pathLen) =>
      attempt(() => {
        const path = pathAt(pathPtr, pathLen);
        if (statOf(path).kind !== 'directory') {
          throw fileError('ENOTDIR', path);
        }
        cwd = path;
        return 0;
      }),
    process_run: (commandPtr, commandLen, envPtr, envLen, statusPtr) =>
      attempt(() => {
        const { status, output } = runCommand(commandPtr, commandLen, envPtr, envLen, true);
        view.setInt32(Number(statusPtr), status, true);
        return outputDescriptor(output);
      }),
    process_shell: (commandPtr, commandLen, envPtr, envLen) =>
      attempt(() => {
        if (commandPtr === 0) {
          if (!host.runCommand) {
            throw fileError('ENOSYS');
          }
          return 0;
        }
        return runCommand(commandPtr, commandLen, envPtr, envLen, false).status;
      }),
    http_request: (...parts) =>
      attempt(() => {
        const [methodPtr, methodLen, urlPtr, urlLen, headersPtr, headersLen, credentialsPtr, credentialsLen] = parts;
        const [bodyPtr, bodyLen, timeoutMs, flags, savePathPtr, savePathLen, session] = parts.slice(8);
        if (!httpRequest) {
          throw fileError('ENOSYS');
        }
        const headers = [];
        for (const line of stringAt(headersPtr, headersLen).split('\n')) {
          const colon = line.indexOf(':');
          if (colon > 0) {
            headers.push([line.slice(0, colon).trim(), line.slice(colon + 1).trim()]);
          }
        }
        const credentials = encoder.encode(stringAt(credentialsPtr, credentialsLen));
        if (credentials.length > 0) {
          headers.push(['Authorization', `Basic ${btoa(String.fromCharCode(...credentials))}`]);
        }
        const request = {
          method: stringAt(methodPtr, methodLen),
          url: stringAt(urlPtr, urlLen),
          headers,
          body: bodyLen < 0n ? null : bytes(bodyPtr, bodyLen).slice(),
          timeoutMs: Number(timeoutMs),
          followRedirects: Boolean(flags & 1),
          verifyTls: Boolean(flags & 2),
          session: Number(session),
        };
        const saving = Number(savePathLen) > 0;
        const savePath = saving ? pathAt(savePathPtr, savePathLen) : null;
        return outputDescriptor(sendRequest(request, savePath, saving ? stringAt(savePathPtr, savePathLen) : ''));
      }),
  };

  // Anything else the C library imports is something this host does not have (sockets).
  const imports = { wasi_snapshot_preview1: wasi, env, lesma };
  for (const { module: from, name, kind } of WebAssembly.Module.imports(module)) {
    imports[from] ??= {};
    if (kind === 'function' && !(name in imports[from])) {
      imports[from][name] = () => ERRNO.ENOSYS;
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
