/*
 * The machine under every layer of the VM: locks, condition variables, threads, the monotonic clock and a few system
 * calls, for any thread. POSIX: pthreads, with libuv's Unix rules copied (abort on a lock error, the condition
 * variable's timed wait on CLOCK_MONOTONIC, the thread stack rounded to the page); the hot calls are static inline.
 * Windows: libuv's own calls, out of line in sys_windows.c. Implemented by sys_posix.c and sys_windows.c; it uses no
 * VM symbol. Design: docs/vm/15-layers.md §15.1.
 */
#ifndef AGC_SYS_H
#define AGC_SYS_H

#include "cchecker.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
/* Storage for libuv's Windows types (CRITICAL_SECTION, its cond union, its SRWLOCK struct, a HANDLE), so this header
   needs no <windows.h>; sys_windows.c checks the sizes. */
typedef union { void *align; unsigned char bytes[40]; } agc_sys_mutex;
typedef union { void *align; unsigned char bytes[64]; } agc_sys_cond;
typedef union { void *align; unsigned char bytes[80]; } agc_sys_rwlock;
typedef void *agc_sys_thread;
/* libuv's UV_ENOBUFS on Windows. */
#define AGC_SYS_ENOBUFS (-4060)
#else
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
typedef pthread_mutex_t agc_sys_mutex;
typedef pthread_cond_t agc_sys_cond;
typedef pthread_rwlock_t agc_sys_rwlock;
typedef pthread_t agc_sys_thread;
#define AGC_SYS_ENOBUFS (-ENOBUFS)
#endif

/* What a descriptor is, as uv_guess_handle sorts it on Windows; POSIX tells only a TTY from the rest. */
typedef enum {
  AGC_SYS_HANDLE_UNKNOWN,
  AGC_SYS_HANDLE_FILE,
  AGC_SYS_HANDLE_TTY,
  AGC_SYS_HANDLE_PIPE,
  AGC_SYS_HANDLE_SOCKET,
} agc_sys_handle_kind;

/* Results are 0 or a negative error code: -errno on POSIX, libuv's code on Windows. A trylock gives 0 when it took the
   lock. */
int agc_sys_mutex_init(agc_sys_mutex *m);
void agc_sys_mutex_destroy(agc_sys_mutex *m);
int agc_sys_cond_init(agc_sys_cond *c);
void agc_sys_cond_destroy(agc_sys_cond *c);
void agc_sys_cond_wait(agc_sys_cond *c, agc_sys_mutex *m);
/* False when NS nanoseconds passed first; true may also be a spurious wake. A wait of 0 returns at once, and only POSIX
   releases M meanwhile. */
bool agc_sys_cond_timedwait(agc_sys_cond *c, agc_sys_mutex *m, uint64_t ns);
/* The whole milliseconds of a wait of NS nanoseconds, rounded up and kept below INFINITE (0xFFFFFFFF), the Windows
   wait that never ends: the step of the Windows timed wait, here so that the tests check it on every system. */
static inline uint64_t agc_sys_wait_ms(uint64_t ns) {
  uint64_t ms = ns / 1000000u + (ns % 1000000u != 0);
  return ms < UINT32_MAX ? ms : UINT32_MAX - 1;
}
int agc_sys_rwlock_init(agc_sys_rwlock *l);

/* STACK is rounded up to the page, and on POSIX to PTHREAD_STACK_MIN. POSIX needs a size (0 is -EINVAL); on Windows 0
   is libuv's default. */
int agc_sys_thread_start(agc_sys_thread *t, size_t stack, void (*fn)(void *arg), void *arg);
int agc_sys_thread_join(agc_sys_thread *t);
int agc_sys_thread_detach(agc_sys_thread *t);

uint64_t agc_sys_hrtime_ns(void);
void agc_sys_sleep_ms(unsigned ms);
/* The CPUs this process may run on, at least 1. */
unsigned agc_sys_parallelism(void);

/* The bytes of C stack that the main thread, which calls it near its start, may still use; SIZE_MAX without a limit. */
size_t agc_sys_main_stack(void);
/* Whether the process has more rights than who started it (a setuid or setgid program), so it cannot trust what the
   environment names. */
bool agc_sys_privileged(void);
agc_sys_handle_kind agc_sys_guess_handle(int fd);
int64_t agc_sys_getpid(void);
/* Windows: it makes and closes a libuv loop (libuv loads the call it needs then), and gives -1 when that fails. */
int64_t agc_sys_getppid(void);
/* libuv's text for an error code. */
const char *agc_sys_strerror(int err);
/* As uv_exepath, uv_os_gethostname and uv_os_getenv: *SIZE is the buffer's size in and the length out, or the size
   needed with AGC_SYS_ENOBUFS. */
int agc_sys_exepath(char *buffer, size_t *size);
int agc_sys_hostname(char *buffer, size_t *size);
int agc_sys_getenv(const char *name, char *buffer, size_t *size);

#ifdef _WIN32
CC_ACQUIRES(*m) void agc_sys_mutex_lock(agc_sys_mutex *m);
CC_TRIES(*m) int agc_sys_mutex_trylock(agc_sys_mutex *m);
CC_RELEASES(*m) void agc_sys_mutex_unlock(agc_sys_mutex *m);
void agc_sys_cond_signal(agc_sys_cond *c);
void agc_sys_cond_broadcast(agc_sys_cond *c);
CC_ACQUIRES(*l) void agc_sys_rwlock_rdlock(agc_sys_rwlock *l);
CC_TRIES(*l) int agc_sys_rwlock_tryrdlock(agc_sys_rwlock *l);
CC_RELEASES(*l) void agc_sys_rwlock_rdunlock(agc_sys_rwlock *l);
CC_ACQUIRES(*l) void agc_sys_rwlock_wrlock(agc_sys_rwlock *l);
CC_TRIES(*l) int agc_sys_rwlock_trywrlock(agc_sys_rwlock *l);
CC_RELEASES(*l) void agc_sys_rwlock_wrunlock(agc_sys_rwlock *l);
agc_sys_thread agc_sys_thread_self(void);
bool agc_sys_thread_equal(agc_sys_thread a, agc_sys_thread b);
#else
CC_ACQUIRES(*m) static inline void agc_sys_mutex_lock(agc_sys_mutex *m) {
  if (pthread_mutex_lock(m)) abort();
}

CC_TRIES(*m) static inline int agc_sys_mutex_trylock(agc_sys_mutex *m) {
  int err = pthread_mutex_trylock(m);
  if (err && err != EBUSY && err != EAGAIN) abort();
  return err ? -EBUSY : 0;
}

CC_RELEASES(*m) static inline void agc_sys_mutex_unlock(agc_sys_mutex *m) {
  if (pthread_mutex_unlock(m)) abort();
}

static inline void agc_sys_cond_signal(agc_sys_cond *c) {
  if (pthread_cond_signal(c)) abort();
}

static inline void agc_sys_cond_broadcast(agc_sys_cond *c) {
  if (pthread_cond_broadcast(c)) abort();
}

CC_ACQUIRES(*l) static inline void agc_sys_rwlock_rdlock(agc_sys_rwlock *l) {
  if (pthread_rwlock_rdlock(l)) abort();
}

CC_TRIES(*l) static inline int agc_sys_rwlock_tryrdlock(agc_sys_rwlock *l) {
  int err = pthread_rwlock_tryrdlock(l);
  if (err && err != EBUSY && err != EAGAIN) abort();
  return err ? -EBUSY : 0;
}

CC_RELEASES(*l) static inline void agc_sys_rwlock_rdunlock(agc_sys_rwlock *l) {
  if (pthread_rwlock_unlock(l)) abort();
}

CC_ACQUIRES(*l) static inline void agc_sys_rwlock_wrlock(agc_sys_rwlock *l) {
  if (pthread_rwlock_wrlock(l)) abort();
}

CC_TRIES(*l) static inline int agc_sys_rwlock_trywrlock(agc_sys_rwlock *l) {
  int err = pthread_rwlock_trywrlock(l);
  if (err && err != EBUSY && err != EAGAIN) abort();
  return err ? -EBUSY : 0;
}

CC_RELEASES(*l) static inline void agc_sys_rwlock_wrunlock(agc_sys_rwlock *l) {
  if (pthread_rwlock_unlock(l)) abort();
}

static inline agc_sys_thread agc_sys_thread_self(void) { return pthread_self(); }

static inline bool agc_sys_thread_equal(agc_sys_thread a, agc_sys_thread b) { return pthread_equal(a, b) != 0; }
#endif

#endif
