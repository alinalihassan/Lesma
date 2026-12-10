// What Lesma's WebAssembly programs ask of their host beyond WASI: files and directories, the
// working directory, mapping files, other programs and HTTP requests. Emscripten's standalone C
// library only has the three standard streams: its `open` refuses everything else and its path,
// directory, `mmap` and process calls fail. These definitions (linked into every program, see
// linkWasmExecutable in Backend/Linker.cpp) take their place and ask the host instead, through the
// imports of the `lesma` module that tools/wasm/runtime.mjs implements. The host resolves relative
// paths against the working directory it keeps, so the C side passes paths as the program wrote
// them. Reading, writing, seeking and closing then go through the same WASI calls (`fd_read`,
// `fd_write`, `fd_seek`, `fd_close`) as the standard streams.
//
// Built by scripts/build-wasm-runtime.sh.
#include <dirent.h>
#include <emscripten/heap.h>
#include <emscripten/syscalls.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define LESMA_IMPORT(name) __attribute__((import_module("lesma"), import_name(name)))

// How a path is opened, as bits the host does not need libc's headers to read.
enum {
  LESMA_OPEN_READ = 1,
  LESMA_OPEN_WRITE = 2,
  LESMA_OPEN_CREATE = 4,
  LESMA_OPEN_TRUNCATE = 8,
  LESMA_OPEN_APPEND = 16,
  LESMA_OPEN_EXCLUSIVE = 32,
  LESMA_OPEN_DIRECTORY = 64,
};

// What `path_stat` and `fd_stat` write: the kind (1 a file, 2 a directory, 3 a terminal, 4 a pipe),
// the size in bytes and the modification time in nanoseconds since the epoch.
struct LesmaStat {
  uint8_t kind;
  uint64_t size;
  uint64_t mtimeNs;
};

enum { LESMA_KIND_FILE = 1, LESMA_KIND_DIRECTORY = 2, LESMA_KIND_TERMINAL = 3, LESMA_KIND_PIPE = 4 };

// Each returns a negative errno on failure.
LESMA_IMPORT("path_open") int lesma_path_open(const char* path, size_t length, int mode);
LESMA_IMPORT("path_stat") int lesma_path_stat(const char* path, size_t length, struct LesmaStat* out);
LESMA_IMPORT("fd_stat") int lesma_fd_stat(int fd, struct LesmaStat* out);
LESMA_IMPORT("path_mkdir") int lesma_path_mkdir(const char* path, size_t length);
LESMA_IMPORT("path_rmdir") int lesma_path_rmdir(const char* path, size_t length);
LESMA_IMPORT("path_unlink") int lesma_path_unlink(const char* path, size_t length);
LESMA_IMPORT("path_rename")
int lesma_path_rename(const char* from, size_t fromLength, const char* to, size_t toLength);
// The next name in a directory opened with LESMA_OPEN_DIRECTORY: its length (0 at the end), the
// name in `name` (not terminated) and its kind in `kind`.
LESMA_IMPORT("dir_next") int lesma_dir_next(int fd, char* name, size_t capacity, uint8_t* kind);
// The working directory, terminated: its length with the 0 byte.
LESMA_IMPORT("cwd_get") int lesma_cwd_get(char* buffer, size_t size);
LESMA_IMPORT("cwd_set") int lesma_cwd_set(const char* path, size_t length);
// Runs a `/bin/sh -c` command to its end with the program's input and error streams: `run` returns
// a descriptor to read its output from and stores its wait status, `shell` gives it the program's
// output too and returns the wait status. `environment` is the program's, "NAME=value" strings
// each ended by a 0 byte.
LESMA_IMPORT("process_run")
int lesma_process_run(const char* command, size_t length, const char* environment,
                      size_t environmentLength, int* status);
LESMA_IMPORT("process_shell")
int lesma_process_shell(const char* command, size_t length, const char* environment,
                        size_t environmentLength);
// Sends an HTTP request (the `requests` module): returns a descriptor to read the outcome from
// (see `__lesma_http_send`). `bodyLength` -1 is no body; flags: 1 follow redirects, 2 verify TLS.
// With a `savePath`, the host writes the body there instead. `session` numbers the requests.Session
// whose cookies the host keeps (0: none).
LESMA_IMPORT("http_request")
int lesma_http_request(const char* method, size_t methodLength, const char* url, size_t urlLength,
                       const char* headers, size_t headersLength, const char* credentials,
                       size_t credentialsLength, const char* body, int64_t bodyLength,
                       int64_t timeoutMs, int flags, const char* savePath, size_t savePathLength,
                       int64_t session);

static int openMode(int flags) {
  int mode = 0;
  switch (flags & O_ACCMODE) {
  case O_RDONLY:
    mode = LESMA_OPEN_READ;
    break;
  case O_WRONLY:
    mode = LESMA_OPEN_WRITE;
    break;
  default:
    mode = LESMA_OPEN_READ | LESMA_OPEN_WRITE;
    break;
  }
  mode |= (flags & O_CREAT) ? LESMA_OPEN_CREATE : 0;
  mode |= (flags & O_TRUNC) ? LESMA_OPEN_TRUNCATE : 0;
  mode |= (flags & O_APPEND) ? LESMA_OPEN_APPEND : 0;
  mode |= (flags & O_EXCL) ? LESMA_OPEN_EXCLUSIVE : 0;
  mode |= (flags & O_DIRECTORY) ? LESMA_OPEN_DIRECTORY : 0;
  return mode;
}

int __syscall_openat(int dirfd, const char* path, int flags, ...) {
  if (!strcmp(path, "/dev/stdin")) {
    return STDIN_FILENO;
  }
  if (!strcmp(path, "/dev/stdout")) {
    return STDOUT_FILENO;
  }
  if (!strcmp(path, "/dev/stderr")) {
    return STDERR_FILENO;
  }
  return lesma_path_open(path, strlen(path), openMode(flags));
}

static void fillStat(const struct LesmaStat* from, struct stat* to) {
  memset(to, 0, sizeof *to);
  switch (from->kind) {
  case LESMA_KIND_DIRECTORY:
    to->st_mode = S_IFDIR | 0755;
    to->st_nlink = 2;
    break;
  case LESMA_KIND_TERMINAL:
    to->st_mode = S_IFCHR | 0620;
    to->st_nlink = 1;
    break;
  case LESMA_KIND_PIPE:
    to->st_mode = S_IFIFO | 0600;
    to->st_nlink = 1;
    break;
  default:
    to->st_mode = S_IFREG | 0644;
    to->st_nlink = 1;
    break;
  }
  to->st_size = (off_t) from->size;
  to->st_blksize = 4096;
  to->st_blocks = (blkcnt_t) ((from->size + 511) / 512);
  const struct timespec time = {(time_t) (from->mtimeNs / 1000000000U),
                                (long) (from->mtimeNs % 1000000000U)};
  to->st_atim = time;
  to->st_mtim = time;
  to->st_ctim = time;
}

static int statPath(const char* path, struct stat* buf) {
  struct LesmaStat info;
  const int result = lesma_path_stat(path, strlen(path), &info);
  if (result < 0) {
    return result;
  }
  fillStat(&info, buf);
  return 0;
}

int __syscall_stat64(const char* path, struct stat* buf) { return statPath(path, buf); }

// There are no symbolic links: lstat is stat.
int __syscall_lstat64(const char* path, struct stat* buf) { return statPath(path, buf); }

int __syscall_fstat64(int fd, struct stat* buf) {
  struct LesmaStat info;
  const int result = lesma_fd_stat(fd, &info);
  if (result < 0) {
    return result;
  }
  fillStat(&info, buf);
  return 0;
}

int __syscall_newfstatat(int dirfd, const char* path, struct stat* buf, int flags) {
  if (*path == '\0' && (flags & AT_EMPTY_PATH)) {
    return __syscall_fstat64(dirfd, buf);
  }
  return statPath(path, buf);
}

int __syscall_mkdirat(int dirfd, const char* path, mode_t mode) {
  return lesma_path_mkdir(path, strlen(path));
}

int __syscall_rmdir(const char* path) { return lesma_path_rmdir(path, strlen(path)); }

int __syscall_unlinkat(int dirfd, const char* path, int flags) {
  if (flags & AT_REMOVEDIR) {
    return lesma_path_rmdir(path, strlen(path));
  }
  return lesma_path_unlink(path, strlen(path));
}

int __syscall_renameat(int fromDirfd, const char* from, int toDirfd, const char* to) {
  return lesma_path_rename(from, strlen(from), to, strlen(to));
}

int __syscall_faccessat(int dirfd, const char* path, int mode, int flags) {
  struct LesmaStat info;
  const int result = lesma_path_stat(path, strlen(path), &info);
  return result < 0 ? result : 0;
}

// Fills `dirp` with `struct dirent` records, one per name the host gives; 0 at the end.
int __syscall_getdents64(int fd, void* dirp, size_t count) {
  char* out = dirp;
  size_t used = 0;
  for (;;) {
    char name[256];
    uint8_t kind = 0;
    const size_t fixed = offsetof(struct dirent, d_name);
    // Records are 8-byte aligned; stop before a name that might not fit.
    if (used + ((fixed + sizeof name + 7) & ~(size_t) 7) > count) {
      if (used == 0) {
        return -EINVAL;
      }
      break;
    }
    const int length = lesma_dir_next(fd, name, sizeof name - 1, &kind);
    if (length < 0) {
      return used > 0 ? (int) used : length;
    }
    if (length == 0) {
      break;
    }
    struct dirent* entry = (struct dirent*) (out + used);
    const size_t size = (fixed + (size_t) length + 1 + 7) & ~(size_t) 7;
    entry->d_ino = 1;
    entry->d_off = (off_t) (used + size);
    entry->d_reclen = (unsigned short) size;
    entry->d_type = kind == LESMA_KIND_DIRECTORY ? DT_DIR : DT_REG;
    memcpy(entry->d_name, name, (size_t) length);
    entry->d_name[length] = '\0';
    used += size;
  }
  return (int) used;
}

// Mapping a file reads it into memory (musl maps the time zone's file, /etc/localtime, this way).
// A shared writable mapping would not reach the file, so it is refused. The C library frees the
// copy when it is unmapped (`allocated`).
int _mmap_js(size_t length, int prot, int flags, int fd, off_t offset, int* allocated,
             void** addr) {
  if ((prot & PROT_WRITE) && (flags & MAP_SHARED)) {
    return -ENOTSUP;
  }
  char* memory = emscripten_builtin_malloc(length);
  if (memory == NULL) {
    return -ENOMEM;
  }
  memset(memory, 0, length);
  if (lseek(fd, offset, SEEK_SET) < 0) {
    const int error = errno;
    emscripten_builtin_free(memory);
    return -error;
  }
  size_t done = 0;
  while (done < length) {
    const ssize_t got = read(fd, memory + done, length - done);
    if (got < 0) {
      const int error = errno;
      emscripten_builtin_free(memory);
      return -error;
    }
    if (got == 0) {
      break; // past the end of the file: zeros, as a mapping has
    }
    done += (size_t) got;
  }
  *allocated = 1;
  *addr = memory;
  return 0;
}

int _munmap_js(void* addr, size_t length, int prot, int flags, int fd, off_t offset) { return 0; }

int __syscall_getcwd(char* buf, size_t size) { return lesma_cwd_get(buf, size); }

int __syscall_chdir(const char* path) { return lesma_cwd_set(path, strlen(path)); }

extern char** __environ;

// The program's environment as the host takes it (see process_run); free it after the call.
static char* environmentBlock(size_t* length) {
  size_t total = 0;
  for (char** entry = __environ; entry && *entry; ++entry) {
    total += strlen(*entry) + 1;
  }
  char* block = malloc(total + 1);
  if (!block) {
    *length = 0;
    return NULL;
  }
  size_t at = 0;
  for (char** entry = __environ; entry && *entry; ++entry) {
    const size_t n = strlen(*entry) + 1;
    memcpy(block + at, *entry, n);
    at += n;
  }
  *length = total;
  return block;
}

// `system(NULL)` asks whether there is a shell: whether the host runs commands.
int _emscripten_system(const char* command) {
  if (command == NULL) {
    return lesma_process_shell(NULL, 0, NULL, 0) == -ENOSYS ? 0 : 1;
  }
  size_t environmentLength = 0;
  char* environment = environmentBlock(&environmentLength);
  const int status = lesma_process_shell(command, strlen(command), environment, environmentLength);
  free(environment);
  return status;
}

// The wait status of each stream popen opened (a program has few open at once).
enum { MAX_PROCESSES = 64 };
static struct {
  FILE* stream;
  int status;
} processes[MAX_PROCESSES];

// Only reading a command's output is supported: the host runs the command to its end first.
FILE* popen(const char* command, const char* type) {
  if (type == NULL || type[0] != 'r') {
    errno = EINVAL;
    return NULL;
  }
  int slot = 0;
  while (slot < MAX_PROCESSES && processes[slot].stream != NULL) {
    ++slot;
  }
  if (slot == MAX_PROCESSES) {
    errno = EMFILE;
    return NULL;
  }
  size_t environmentLength = 0;
  char* environment = environmentBlock(&environmentLength);
  int status = 0;
  const int fd =
      lesma_process_run(command, strlen(command), environment, environmentLength, &status);
  free(environment);
  if (fd < 0) {
    errno = -fd;
    return NULL;
  }
  FILE* stream = fdopen(fd, "r");
  if (stream == NULL) {
    close(fd);
    return NULL;
  }
  processes[slot].stream = stream;
  processes[slot].status = status;
  return stream;
}

int pclose(FILE* stream) {
  for (int slot = 0; slot < MAX_PROCESSES; ++slot) {
    if (processes[slot].stream == stream) {
      processes[slot].stream = NULL;
      fclose(stream);
      return processes[slot].status;
    }
  }
  errno = ECHILD;
  return -1;
}

// What src/stdlib/requests.les calls on WebAssembly, which has no libcurl: the host sends the
// request, and the stream holds "ok <status> <seconds>\n<final url>\n<header lines>\n\n<body>" or
// "error\n<reason>". Null when the host cannot send requests. "" is no credentials and no save path.
FILE* __lesma_http_send(const char* method, const char* url, const char* headers,
                        const char* credentials, const char* body, int64_t bodyLength,
                        int64_t timeoutMs, int32_t flags, const char* savePath, int64_t session) {
  const int fd = lesma_http_request(method, strlen(method), url, strlen(url), headers,
                                    strlen(headers), credentials, strlen(credentials), body,
                                    bodyLength, timeoutMs, flags, savePath, strlen(savePath),
                                    session);
  if (fd < 0) {
    errno = -fd;
    return NULL;
  }
  FILE* stream = fdopen(fd, "rb");
  if (stream == NULL) {
    close(fd);
  }
  return stream;
}
