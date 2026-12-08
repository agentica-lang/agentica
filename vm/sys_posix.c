/*
 * The Linux and macOS side of sys.h: pthreads and POSIX calls, each a copy of what libuv v1.53 does in src/unix
 * (thread.c, core.c, tty.c, linux.c, darwin.c, procfs-exepath.c), so the behaviour stays libuv's. Two calls still go
 * through libuv: uv_available_parallelism, which also reads the cgroup CPU quota on Linux, and uv_strerror, its message
 * table. The Windows side is sys_windows.c. Layer: sys (docs/vm/15-layers.md §15.1).
 */
#ifndef _WIN32
/* macOS declares mach_continuous_time and MAXHOSTNAMELEN only for _DARWIN_C_SOURCE under _POSIX_C_SOURCE. */
#define _DARWIN_C_SOURCE
#include "sys.h"

#include <limits.h>
#include <string.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <uv.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach/kern_return.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#endif

#ifdef MAXHOSTNAMELEN
#define HOSTNAME_SIZE (MAXHOSTNAMELEN + 1)
#else
#define HOSTNAME_SIZE 256
#endif

/* libuv is built without NDEBUG, so it makes error-checking mutexes where PTHREAD_MUTEX_ERRORCHECK is a macro (macOS;
   glibc has it as an enum constant only). */
int agc_sys_mutex_init(agc_sys_mutex *m) {
#ifndef PTHREAD_MUTEX_ERRORCHECK
  return -pthread_mutex_init(m, NULL);
#else
  pthread_mutexattr_t attr;
  if (pthread_mutexattr_init(&attr)) abort();
  if (pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK)) abort();
  int err = pthread_mutex_init(m, &attr);
  if (pthread_mutexattr_destroy(&attr)) abort();
  return -err;
#endif
}

void agc_sys_mutex_destroy(agc_sys_mutex *m) {
  if (pthread_mutex_destroy(m)) abort();
}

#ifdef __APPLE__
int agc_sys_cond_init(agc_sys_cond *c) { return -pthread_cond_init(c, NULL); }

/* Destroying a condition variable that was signalled and never waited on can crash on macOS
   (codereview.chromium.org/1323293005): a short wait first, as libuv does. */
void agc_sys_cond_destroy(agc_sys_cond *c) {
  pthread_mutex_t mutex;
  struct timespec ts = {0, 1};
  if (pthread_mutex_init(&mutex, NULL)) abort();
  if (pthread_mutex_lock(&mutex)) abort();
  int err = pthread_cond_timedwait_relative_np(c, &mutex, &ts);
  if (err != 0 && err != ETIMEDOUT) abort();
  if (pthread_mutex_unlock(&mutex)) abort();
  if (pthread_mutex_destroy(&mutex)) abort();
  if (pthread_cond_destroy(c)) abort();
}

/* EINVAL with errno EBUSY is a spurious wake on macOS up to 13.6 (libuv#4165). */
void agc_sys_cond_wait(agc_sys_cond *c, agc_sys_mutex *m) {
  errno = 0;
  int r = pthread_cond_wait(c, m);
  if (r == EINVAL && errno == EBUSY) return;
  if (r) abort();
}

bool agc_sys_cond_timedwait(agc_sys_cond *c, agc_sys_mutex *m, uint64_t ns) {
  struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
  int r = pthread_cond_timedwait_relative_np(c, m, &ts);
  if (r == 0) return true;
  if (r == ETIMEDOUT) return false;
  abort();
}

uint64_t agc_sys_hrtime_ns(void) {
  static _Atomic uint32_t numer, denom;
  uint32_t d = atomic_load_explicit(&denom, memory_order_acquire);
  if (!d) {
    mach_timebase_info_data_t base;
    if (mach_timebase_info(&base) != KERN_SUCCESS) abort();
    atomic_store_explicit(&numer, base.numer, memory_order_relaxed);
    atomic_store_explicit(&denom, base.denom, memory_order_release);
    d = base.denom;
  }
  return mach_continuous_time() * atomic_load_explicit(&numer, memory_order_relaxed) / d;
}

int agc_sys_exepath(char *buffer, size_t *size) {
  char abspath[PATH_MAX * 2 + 1], exepath[PATH_MAX + 1];
  uint32_t exepath_size = sizeof exepath;
  if (!buffer || !size || !*size) return -EINVAL;
  if (_NSGetExecutablePath(exepath, &exepath_size)) return -EIO;
  if (realpath(exepath, abspath) != abspath) return -errno;
  size_t abspath_size = strlen(abspath);
  if (!abspath_size) return -EIO;
  *size -= 1;
  if (*size > abspath_size) *size = abspath_size;
  memcpy(buffer, abspath, *size);
  buffer[*size] = '\0';
  return 0;
}
#else
int agc_sys_cond_init(agc_sys_cond *c) {
  pthread_condattr_t attr;
  int err = pthread_condattr_init(&attr);
  if (err) return -err;
  err = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  if (!err) err = pthread_cond_init(c, &attr);
  if (err) {
    pthread_condattr_destroy(&attr);
    return -err;
  }
  err = pthread_condattr_destroy(&attr);
  if (err) {
    pthread_cond_destroy(c);
    pthread_condattr_destroy(&attr);
  }
  return -err;
}

void agc_sys_cond_destroy(agc_sys_cond *c) {
  if (pthread_cond_destroy(c)) abort();
}

void agc_sys_cond_wait(agc_sys_cond *c, agc_sys_mutex *m) {
  if (pthread_cond_wait(c, m)) abort();
}

bool agc_sys_cond_timedwait(agc_sys_cond *c, agc_sys_mutex *m, uint64_t ns) {
  ns += agc_sys_hrtime_ns();
  struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
  int r = pthread_cond_timedwait(c, m, &ts);
  if (r == 0) return true;
  if (r == ETIMEDOUT) return false;
  abort();
}

/* uv_hrtime on Linux: CLOCK_MONOTONIC, the clock of the condition variables above. */
uint64_t agc_sys_hrtime_ns(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
  return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

int agc_sys_exepath(char *buffer, size_t *size) {
  if (!buffer || !size || !*size) return -EINVAL;
  ssize_t n = (ssize_t)*size - 1;
  if (n > 0) n = readlink("/proc/self/exe", buffer, (size_t)n);
  if (n == -1) return -errno;
  buffer[n] = '\0';
  *size = (size_t)n;
  return 0;
}
#endif

int agc_sys_rwlock_init(agc_sys_rwlock *l) { return -pthread_rwlock_init(l, NULL); }

static size_t min_stack(void) {
#ifdef PTHREAD_STACK_MIN
  if ((size_t)8192 < (size_t)PTHREAD_STACK_MIN) return PTHREAD_STACK_MIN;
#endif
  return 8192;
}

/* libuv's default: glibc's on Linux when the soft RLIMIT_STACK is unlimited or too small, else that limit. */
static size_t default_stack(void) {
#ifdef __linux__
  size_t fallback = (size_t)2 << 20;
#else
  size_t fallback = 0;
#endif
  struct rlimit lim;
  if (getrlimit(RLIMIT_STACK, &lim) || lim.rlim_cur == RLIM_INFINITY) return fallback;
  lim.rlim_cur -= lim.rlim_cur % (rlim_t)sysconf(_SC_PAGESIZE);
  return lim.rlim_cur >= (rlim_t)min_stack() ? (size_t)lim.rlim_cur : fallback;
}

int agc_sys_thread_start(agc_sys_thread *t, size_t stack, void (*fn)(void *arg), void *arg) {
  if (stack == 0) {
    stack = default_stack();
  } else {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    stack = (stack + page - 1) & ~(page - 1);
    if (stack < min_stack()) stack = min_stack();
  }
  pthread_attr_t attr_storage, *attr = NULL;
  if (stack > 0) {
    attr = &attr_storage;
    if (pthread_attr_init(attr)) abort();
    if (pthread_attr_setstacksize(attr, stack)) abort();
  }
  /* pthread_create wants void *(*)(void *); the union keeps -Wcast-function-type quiet, as in libuv. */
  union {
    void (*in)(void *);
    void *(*out)(void *);
  } f = {.in = fn};
  int err = pthread_create(t, attr, f.out, arg);
  if (attr) pthread_attr_destroy(attr);
  return -err;
}

int agc_sys_thread_join(agc_sys_thread *t) { return -pthread_join(*t, NULL); }

int agc_sys_thread_detach(agc_sys_thread *t) { return -pthread_detach(*t); }

void agc_sys_sleep_ms(unsigned ms) {
  struct timespec timeout = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000 * 1000};
  int rc;
  do rc = nanosleep(&timeout, &timeout);
  while (rc == -1 && errno == EINTR);
  if (rc != 0) abort();
}

unsigned agc_sys_parallelism(void) { return uv_available_parallelism(); }

const char *agc_sys_strerror(int err) { return uv_strerror(err); }

agc_sys_handle_kind agc_sys_guess_handle(int fd) {
  if (fd < 0) return AGC_SYS_HANDLE_UNKNOWN;
  if (isatty(fd)) return AGC_SYS_HANDLE_TTY;
  struct stat s;
  if (fstat(fd, &s)) return AGC_SYS_HANDLE_UNKNOWN;
  if (S_ISREG(s.st_mode) || S_ISCHR(s.st_mode)) return AGC_SYS_HANDLE_FILE;
  if (S_ISFIFO(s.st_mode)) return AGC_SYS_HANDLE_PIPE;
  if (!S_ISSOCK(s.st_mode)) return AGC_SYS_HANDLE_UNKNOWN;
  struct sockaddr_storage ss;
  socklen_t len = sizeof ss;
  if (getsockname(fd, (struct sockaddr *)&ss, &len)) return AGC_SYS_HANDLE_UNKNOWN;
  int type;
  len = sizeof type;
  if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len)) return AGC_SYS_HANDLE_UNKNOWN;
  bool inet = ss.ss_family == AF_INET || ss.ss_family == AF_INET6;
  if (inet && (type == SOCK_DGRAM || type == SOCK_STREAM)) return AGC_SYS_HANDLE_SOCKET;
  if (type == SOCK_STREAM && ss.ss_family == AF_UNIX) return AGC_SYS_HANDLE_PIPE;
  return AGC_SYS_HANDLE_UNKNOWN;
}

int64_t agc_sys_getpid(void) { return (int64_t)getpid(); }

int64_t agc_sys_getppid(void) { return (int64_t)getppid(); }

int agc_sys_hostname(char *buffer, size_t *size) {
  char buf[HOSTNAME_SIZE];
  if (!buffer || !size || !*size) return -EINVAL;
  if (gethostname(buf, sizeof buf) != 0) return -errno;
  buf[sizeof buf - 1] = '\0';
  size_t len = strlen(buf);
  if (len >= *size) {
    *size = len + 1;
    return AGC_SYS_ENOBUFS;
  }
  memcpy(buffer, buf, len + 1);
  *size = len;
  return 0;
}

int agc_sys_getenv(const char *name, char *buffer, size_t *size) {
  if (!name || !buffer || !size || !*size) return -EINVAL;
  const char *var = getenv(name);
  if (!var) return -ENOENT;
  size_t len = strlen(var);
  if (len >= *size) {
    *size = len + 1;
    return AGC_SYS_ENOBUFS;
  }
  memcpy(buffer, var, len + 1);
  *size = len;
  return 0;
}
#endif
