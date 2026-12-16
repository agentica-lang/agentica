/* A counting fdatasync and fsync for File.sync, Dir.sync and Path.replace (tests/test_filesystem.py), loaded with
   LD_PRELOAD on Linux. Each call on a regular file appends "<call> <path> <size>\n" to the file FSYNC_SHIM_LOG, the
   size being the file's at the call, so a test sees which file was synced and that the buffered bytes were written
   first; a call on a directory appends "<call> <path> dir\n". Then the real call runs, except that with
   FSYNC_SHIM_FAIL_DIR set an fsync of a directory fails with EIO instead. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

/* Whether fd is a directory, after its line went to the log. */
static bool note(const char *call, int fd) {
  const char *log = getenv("FSYNC_SHIM_LOG");
  struct stat info;
  if (fstat(fd, &info) != 0) return false;
  bool dir = S_ISDIR(info.st_mode);
  if (!log || (!dir && !S_ISREG(info.st_mode))) return dir;
  char link[64], path[4096];
  snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(link, path, sizeof path - 1);
  if (n < 0) return dir;
  path[n] = '\0';
  char line[4200];
  int len = dir ? snprintf(line, sizeof line, "%s %s dir\n", call, path)
                : snprintf(line, sizeof line, "%s %s %lld\n", call, path, (long long)info.st_size);
  int out = open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
  if (out < 0) return dir;
  /* One write per line: O_APPEND keeps lines of two pool threads whole. */
  (void)!write(out, line, (size_t)len);
  close(out);
  return dir;
}

int fdatasync(int fd) {
  note("fdatasync", fd);
  return ((int (*)(int))dlsym(RTLD_NEXT, "fdatasync"))(fd);
}

int fsync(int fd) {
  if (note("fsync", fd) && getenv("FSYNC_SHIM_FAIL_DIR")) {
    errno = EIO;
    return -1;
  }
  return ((int (*)(int))dlsym(RTLD_NEXT, "fsync"))(fd);
}
