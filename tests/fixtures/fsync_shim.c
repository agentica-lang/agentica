/* A counting fdatasync and fsync for File.sync (tests/test_filesystem.py), loaded with LD_PRELOAD on Linux. Each call
   on a regular file appends "<call> <path> <size>\n" to the file FSYNC_SHIM_LOG, the size being the file's at the
   call, so a test sees which file was synced and that the buffered bytes were written first; then the real call
   runs. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static void note(const char *call, int fd) {
  const char *log = getenv("FSYNC_SHIM_LOG");
  struct stat info;
  if (!log || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) return;
  char link[64], path[4096];
  snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(link, path, sizeof path - 1);
  if (n < 0) return;
  path[n] = '\0';
  char line[4200];
  int len = snprintf(line, sizeof line, "%s %s %lld\n", call, path, (long long)info.st_size);
  int out = open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
  if (out < 0) return;
  /* One write per line: O_APPEND keeps lines of two pool threads whole. */
  (void)!write(out, line, (size_t)len);
  close(out);
}

int fdatasync(int fd) {
  note("fdatasync", fd);
  return ((int (*)(int))dlsym(RTLD_NEXT, "fdatasync"))(fd);
}

int fsync(int fd) {
  note("fsync", fd);
  return ((int (*)(int))dlsym(RTLD_NEXT, "fsync"))(fd);
}
