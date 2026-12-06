// Files for Lesma's WebAssembly programs. Emscripten's standalone C library only has the three
// standard streams: its `open` refuses everything else and it leaves the other path calls
// undefined. These definitions (linked into every program, see Codegen::linkWasmExecutable)
// take their place and ask the host instead, through four imports of the `lesma` module that
// tools/wasm/runtime.mjs implements. Reading, writing, seeking and closing a file then go through
// the same WASI calls (`fd_read`, `fd_write`, `fd_seek`, `fd_close`) as the standard streams.
//
// Built by scripts/build-wasm-runtime.sh.
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#define LESMA_IMPORT(name) __attribute__((import_module("lesma"), import_name(name)))

// How a file is opened, as bits the host does not need libc's headers to read.
enum {
  LESMA_OPEN_READ = 1,
  LESMA_OPEN_WRITE = 2,
  LESMA_OPEN_CREATE = 4,
  LESMA_OPEN_TRUNCATE = 8,
  LESMA_OPEN_APPEND = 16,
  LESMA_OPEN_EXCLUSIVE = 32,
};

// Each returns a negative errno on failure; file_open a file descriptor (3 and up) otherwise.
LESMA_IMPORT("file_open") int lesma_file_open(const char* path, size_t length, int mode);
LESMA_IMPORT("file_remove") int lesma_file_remove(const char* path, size_t length);
LESMA_IMPORT("file_rename")
int lesma_file_rename(const char* from, size_t fromLength, const char* to, size_t toLength);
LESMA_IMPORT("file_exists") int lesma_file_exists(const char* path, size_t length);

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
  return lesma_file_open(path, strlen(path), mode);
}

int __syscall_unlinkat(int dirfd, const char* path, int flags) {
  return lesma_file_remove(path, strlen(path));
}

// There are no directories to remove (`remove` tries this when unlinking reports one).
int __syscall_rmdir(const char* path) { return -ENOTDIR; }

int __syscall_renameat(int fromDirfd, const char* from, int toDirfd, const char* to) {
  return lesma_file_rename(from, strlen(from), to, strlen(to));
}

int __syscall_faccessat(int dirfd, const char* path, int mode, int flags) {
  return lesma_file_exists(path, strlen(path)) ? 0 : -ENOENT;
}
