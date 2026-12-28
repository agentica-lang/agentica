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
#include <time.h>
#include <unistd.h>
#include <uv.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach/kern_return.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#else
#include <sys/auxv.h>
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
  if (err) pthread_cond_destroy(c);
  return -err;
}

void agc_sys_cond_destroy(agc_sys_cond *c) {
  if (pthread_cond_destroy(c)) abort();
}

void agc_sys_cond_wait(agc_sys_cond *c, agc_sys_mutex *m) {
  if (pthread_cond_wait(c, m)) abort();
}

bool agc_sys_cond_timedwait(agc_sys_cond *c, agc_sys_mutex *m, uint64_t ns) {
  uint64_t now = agc_sys_hrtime_ns(), at = ns > UINT64_MAX - now ? UINT64_MAX : now + ns;
  struct timespec ts = {(time_t)(at / 1000000000u), (long)(at % 1000000000u)};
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

#if defined(__linux__)
int agc_sys_exepath(char *buffer, size_t *size) {
  if (!buffer || !size || !*size) return -EINVAL;
  ssize_t n = (ssize_t)*size - 1;
  if (n > 0) n = readlink("/proc/self/exe", buffer, (size_t)n);
  if (n == -1) return -errno;
  buffer[n] = '\0';
  *size = (size_t)n;
  return 0;
}
#else
#error "agc_sys_exepath: unsupported system"
#endif
#endif

int agc_sys_rwlock_init(agc_sys_rwlock *l) { return -pthread_rwlock_init(l, NULL); }

/* As libuv: the size rounded up to the page, then to PTHREAD_STACK_MIN (128 KiB with glibc on aarch64). */
int agc_sys_thread_start(agc_sys_thread *t, size_t stack, void (*fn)(void *arg), void *arg) {
  if (stack == 0) return -EINVAL;
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  stack = (stack + page - 1) & ~(page - 1);
  if (stack < (size_t)PTHREAD_STACK_MIN) stack = (size_t)PTHREAD_STACK_MIN;
  pthread_attr_t attr;
  if (pthread_attr_init(&attr)) abort();
  if (pthread_attr_setstacksize(&attr, stack)) abort();
  /* pthread_create wants void *(*)(void *); the union keeps -Wcast-function-type quiet, as in libuv. */
  union {
    void (*in)(void *);
    void *(*out)(void *);
  } f = {.in = fn};
  int err = pthread_create(t, &attr, f.out, arg);
  pthread_attr_destroy(&attr);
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

bool agc_sys_privileged(void) {
#ifdef __APPLE__
  return issetugid() != 0;
#else
  return getauxval(AT_SECURE) != 0;
#endif
}

/* The arguments and the environment lie at the top of the same stack, at most a quarter of the limit (execve). */
size_t agc_sys_main_stack(void) {
  struct rlimit limit;
  if (getrlimit(RLIMIT_STACK, &limit) != 0) return 0;
  if (limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur > SIZE_MAX) return SIZE_MAX;
  return (size_t)limit.rlim_cur - (size_t)limit.rlim_cur / 4;
}

const char *agc_sys_strerror(int err) { return uv_strerror(err); }

/* The one POSIX caller asks for a terminal (agc_launch_stderr_tty): a TTY is what uv_guess_handle says first. */
agc_sys_handle_kind agc_sys_guess_handle(int fd) {
  return fd >= 0 && isatty(fd) ? AGC_SYS_HANDLE_TTY : AGC_SYS_HANDLE_UNKNOWN;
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
