/*
 * The Windows side of sys.h: each call is libuv's own (critical sections, condition variables, SRW locks, its threads,
 * QueryPerformanceCounter, UTF-16 to UTF-8 for names and paths), so Windows behaves as it did when the callers used
 * libuv directly. The POSIX side is sys_posix.c. Layer: sys (docs/vm/15-layers.md §15.1).
 */
#ifdef _WIN32
#include "sys.h"

#include <uv.h>

#define FITS(ours, theirs) \
  _Static_assert(sizeof(ours) >= sizeof(theirs) && _Alignof(ours) >= _Alignof(theirs), #ours " holds " #theirs)
FITS(agc_sys_mutex, uv_mutex_t);
FITS(agc_sys_cond, uv_cond_t);
FITS(agc_sys_rwlock, uv_rwlock_t);
_Static_assert(sizeof(agc_sys_thread) == sizeof(uv_thread_t), "agc_sys_thread is a uv_thread_t");
_Static_assert(AGC_SYS_ENOBUFS == UV_ENOBUFS, "AGC_SYS_ENOBUFS is UV_ENOBUFS");

static uv_mutex_t *mutex(agc_sys_mutex *m) { return (uv_mutex_t *)(void *)m; }
static uv_cond_t *cond(agc_sys_cond *c) { return (uv_cond_t *)(void *)c; }
static uv_rwlock_t *rwlock(agc_sys_rwlock *l) { return (uv_rwlock_t *)(void *)l; }

int agc_sys_mutex_init(agc_sys_mutex *m) { return uv_mutex_init(mutex(m)); }
void agc_sys_mutex_destroy(agc_sys_mutex *m) { uv_mutex_destroy(mutex(m)); }
void agc_sys_mutex_lock(agc_sys_mutex *m) { uv_mutex_lock(mutex(m)); }
int agc_sys_mutex_trylock(agc_sys_mutex *m) { return uv_mutex_trylock(mutex(m)); }
void agc_sys_mutex_unlock(agc_sys_mutex *m) { uv_mutex_unlock(mutex(m)); }

int agc_sys_cond_init(agc_sys_cond *c) { return uv_cond_init(cond(c)); }
void agc_sys_cond_destroy(agc_sys_cond *c) { uv_cond_destroy(cond(c)); }
void agc_sys_cond_signal(agc_sys_cond *c) { uv_cond_signal(cond(c)); }
void agc_sys_cond_broadcast(agc_sys_cond *c) { uv_cond_broadcast(cond(c)); }
void agc_sys_cond_wait(agc_sys_cond *c, agc_sys_mutex *m) { uv_cond_wait(cond(c), mutex(m)); }
/* SleepConditionVariableCS counts its time-out in ticks of the system clock, so it can time out up to a tick before
   the time asked for, and uv_cond_timedwait rounds the nanoseconds down to milliseconds. The wait goes on for the rest,
   by the clock, so false always means that NS passed (#2187). */
bool agc_sys_cond_timedwait(agc_sys_cond *c, agc_sys_mutex *m, uint64_t ns) {
  uint64_t start = agc_sys_hrtime_ns(), deadline = ns > UINT64_MAX - start ? UINT64_MAX : start + ns;
  for (uint64_t now = agc_sys_hrtime_ns(); now < deadline; now = agc_sys_hrtime_ns())
    if (uv_cond_timedwait(cond(c), mutex(m), agc_sys_wait_ms(deadline - now) * 1000000u) == 0) return true;
  return false;
}

int agc_sys_rwlock_init(agc_sys_rwlock *l) { return uv_rwlock_init(rwlock(l)); }
void agc_sys_rwlock_rdlock(agc_sys_rwlock *l) { uv_rwlock_rdlock(rwlock(l)); }
int agc_sys_rwlock_tryrdlock(agc_sys_rwlock *l) { return uv_rwlock_tryrdlock(rwlock(l)); }
void agc_sys_rwlock_rdunlock(agc_sys_rwlock *l) { uv_rwlock_rdunlock(rwlock(l)); }
void agc_sys_rwlock_wrlock(agc_sys_rwlock *l) { uv_rwlock_wrlock(rwlock(l)); }
int agc_sys_rwlock_trywrlock(agc_sys_rwlock *l) { return uv_rwlock_trywrlock(rwlock(l)); }
void agc_sys_rwlock_wrunlock(agc_sys_rwlock *l) { uv_rwlock_wrunlock(rwlock(l)); }

int agc_sys_thread_start(agc_sys_thread *t, size_t stack, void (*fn)(void *arg), void *arg) {
  uv_thread_options_t options = {stack ? UV_THREAD_HAS_STACK_SIZE : UV_THREAD_NO_FLAGS, stack};
  return uv_thread_create_ex((uv_thread_t *)t, &options, fn, arg);
}

int agc_sys_thread_join(agc_sys_thread *t) { return uv_thread_join((uv_thread_t *)t); }
int agc_sys_thread_detach(agc_sys_thread *t) { return uv_thread_detach((uv_thread_t *)t); }
agc_sys_thread agc_sys_thread_self(void) { return uv_thread_self(); }
bool agc_sys_thread_equal(agc_sys_thread a, agc_sys_thread b) { return uv_thread_equal(&a, &b) != 0; }

uint64_t agc_sys_hrtime_ns(void) { return uv_hrtime(); }
void agc_sys_sleep_ms(unsigned ms) { uv_sleep(ms); }
unsigned agc_sys_parallelism(void) { return uv_available_parallelism(); }

bool agc_sys_privileged(void) { return false; }

/* The whole stack of a thread is one reservation, which grows down to its base. */
size_t agc_sys_main_stack(void) {
  MEMORY_BASIC_INFORMATION here = {0};
  if (!VirtualQuery(&here, &here, sizeof here)) return 0;
  return (size_t)((uintptr_t)&here - (uintptr_t)here.AllocationBase);
}
const char *agc_sys_strerror(int err) { return uv_strerror(err); }

agc_sys_handle_kind agc_sys_guess_handle(int fd) {
  switch (uv_guess_handle(fd)) {
    case UV_FILE: return AGC_SYS_HANDLE_FILE;
    case UV_TTY: return AGC_SYS_HANDLE_TTY;
    case UV_NAMED_PIPE: return AGC_SYS_HANDLE_PIPE;
    case UV_TCP:
    case UV_UDP: return AGC_SYS_HANDLE_SOCKET;
    default: return AGC_SYS_HANDLE_UNKNOWN;
  }
}

int64_t agc_sys_getpid(void) { return (int64_t)uv_os_getpid(); }

/* uv_os_getppid calls NtQueryInformationProcess, which libuv looks up in ntdll when it starts its first loop: a loop
   made and closed here does that. -1 when it cannot. */
int64_t agc_sys_getppid(void) {
  uv_loop_t loop;
  if (uv_loop_init(&loop) != 0) return -1;
  uv_pid_t parent = uv_os_getppid();
  if (uv_loop_close(&loop) != 0) return -1;
  return (int64_t)parent;
}

int agc_sys_exepath(char *buffer, size_t *size) { return uv_exepath(buffer, size); }
int agc_sys_hostname(char *buffer, size_t *size) { return uv_os_gethostname(buffer, size); }
int agc_sys_getenv(const char *name, char *buffer, size_t *size) { return uv_os_getenv(name, buffer, size); }
#endif
