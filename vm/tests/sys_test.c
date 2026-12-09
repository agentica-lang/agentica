/*
 * vm/sys.h: the timed wait and its signal, trylock on a held and a free mutex, a thread with a small stack, and the
 * size protocol of getenv, hostname and exepath (AGC_SYS_ENOBUFS with the size needed, then a fit).
 */
#include "../sys.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SMALL_STACK ((size_t)64 << 10)

typedef struct {
  agc_sys_mutex lock;
  agc_sys_cond wake;
  bool ready;
} gate;

static void signal_later(void *arg) {
  gate *g = arg;
  agc_sys_sleep_ms(5);
  agc_sys_mutex_lock(&g->lock);
  g->ready = true;
  agc_sys_cond_signal(&g->wake);
  agc_sys_mutex_unlock(&g->lock);
}

static void test_wait_ms(void) {
  assert(agc_sys_wait_ms(0) == 0 && agc_sys_wait_ms(1) == 1 && agc_sys_wait_ms(1000000) == 1);
  assert(agc_sys_wait_ms(1500000) == 2 && agc_sys_wait_ms(UINT64_C(20000000)) == 20);
  assert(agc_sys_wait_ms(UINT64_MAX) == UINT32_MAX - 1);
}

static void test_timed_wait(void) {
  gate g = {.ready = false};
  assert(agc_sys_mutex_init(&g.lock) == 0 && agc_sys_cond_init(&g.wake) == 0);
  agc_sys_mutex_lock(&g.lock);
  /* A timed out wait lasts at least its time, by the clock, also when it is not a whole number of milliseconds or of
     the ticks of the Windows clock (15.6 ms by default). A spurious wake would return true early; none is expected
     with nobody signalling. */
  static const uint64_t waits[] = {UINT64_C(1500000), UINT64_C(20000000), UINT64_C(20000000), UINT64_C(25300000)};
  for (size_t k = 0; k < sizeof waits / sizeof waits[0]; k++) {
    uint64_t start = agc_sys_hrtime_ns();
    bool woken = agc_sys_cond_timedwait(&g.wake, &g.lock, waits[k]);
    assert(!woken && agc_sys_hrtime_ns() - start >= waits[k]);
  }
  assert(!agc_sys_cond_timedwait(&g.wake, &g.lock, 0));
  agc_sys_mutex_unlock(&g.lock);

  agc_sys_thread t;
  assert(agc_sys_thread_start(&t, SMALL_STACK, signal_later, &g) == 0);
  agc_sys_mutex_lock(&g.lock);
  while (!g.ready) assert(agc_sys_cond_timedwait(&g.wake, &g.lock, UINT64_C(10000000000)));
  agc_sys_mutex_unlock(&g.lock);
  assert(agc_sys_thread_join(&t) == 0);
  agc_sys_cond_destroy(&g.wake);
  agc_sys_mutex_destroy(&g.lock);
}

static void try_held(void *arg) { assert(agc_sys_mutex_trylock(arg) != 0); }

static void test_trylock(void) {
  agc_sys_mutex m;
  assert(agc_sys_mutex_init(&m) == 0);
  agc_sys_mutex_lock(&m);
  agc_sys_thread t;
  assert(agc_sys_thread_start(&t, SMALL_STACK, try_held, &m) == 0);
  assert(agc_sys_thread_join(&t) == 0);
  agc_sys_mutex_unlock(&m);
  assert(agc_sys_mutex_trylock(&m) == 0);
  agc_sys_mutex_unlock(&m);
  agc_sys_mutex_destroy(&m);
}

static void count(void *arg) { atomic_fetch_add((_Atomic int *)arg, 1); }

static void test_small_stack(void) {
  _Atomic int ran = 0;
  agc_sys_thread t;
  assert(agc_sys_thread_start(&t, SMALL_STACK, count, &ran) == 0);
  assert(agc_sys_thread_join(&t) == 0);
  assert(atomic_load(&ran) == 1);
}

static void test_sizes(void) {
  char one[1], big[4096];
  size_t size = sizeof one;
#ifdef _WIN32
  assert(_putenv("AGC_SYS_TEST=twelve chars") == 0);
#else
  assert(setenv("AGC_SYS_TEST", "twelve chars", 1) == 0);
#endif
  assert(agc_sys_getenv("AGC_SYS_TEST", one, &size) == AGC_SYS_ENOBUFS && size == 13);
  assert(agc_sys_getenv("AGC_SYS_TEST", big, &size) == 0 && size == 12 && strcmp(big, "twelve chars") == 0);

  size = sizeof one;
  int rc = agc_sys_hostname(one, &size);
  /* An empty host name fits one byte. */
  assert(rc == AGC_SYS_ENOBUFS || (rc == 0 && size == 0));
  size_t needed = rc ? size : 1;
  size = sizeof big;
  assert(agc_sys_hostname(big, &size) == 0 && size + 1 == needed && strlen(big) == size);

  size = sizeof big;
  assert(agc_sys_exepath(big, &size) == 0 && size > 0 && size < sizeof big && strlen(big) == size);
  assert(strstr(big, "sys-test") != NULL);
}

int main(void) {
  test_wait_ms();
  test_timed_wait();
  test_trylock();
  test_small_stack();
  test_sizes();
  puts("sys tests passed");
  return 0;
}
