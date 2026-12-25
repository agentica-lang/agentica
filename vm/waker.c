/*
 * Native.Waker (site/content/library/io-and-system/native/modules.md): what the C code of a native module wakes from
 * any thread, with no call of the module running, to resume the tasks that wait on it. Core layer: a wait is a job on
 * the loop (docs/vm/16-architecture.md §16.9, "Waker"). No GC pointer is in it.
 */
#include "agentica_native.h"
#include "core.h"
#include "sys.h"

#include <stdatomic.h>
#include <stdlib.h>

/* The way from any thread to the loop of one run, in malloc memory, counted by the run and by each waker, so it
   outlives the loop. `inbox` is made by the first wait; NULL before it and once the loop closes. */
struct agc_waker_hub {
  _Atomic size_t refs;
  agc_sys_mutex lock;
  agc_inbox *inbox;
};

/* `ops` first is the contract (agentica_native.h). A value, a wait, a posted wake and C each count in `refs`. `woken`
   is the wake that no wait has taken yet. `waited` says that `waits`, which belongs to the loop's thread, has some: it
   is set before that thread reads `woken`, and a wake reads it after setting `woken`, so one of the two sees the
   other. */
typedef struct {
  an_waker base;
  _Atomic size_t refs;
  _Atomic bool woken, waited;
  struct agc_waker_hub *hub;
  struct waker_wait *waits;
} waker;

/* One Waker#wait. `took` is set when a wake ended it. All on the loop's thread but `done`, which comes after the job's
   outcome. */
typedef struct waker_wait {
  agc_vm *vm;
  waker *of;
  agc_io_job *job;
  struct waker_wait *next, **at;
  bool took;
} waker_wait;

CC_ACQUIRES(hub->lock) CC_ASSUME_SHORT static void hub_lock(struct agc_waker_hub *hub) {
  agc_sys_mutex_lock(&hub->lock);
}
CC_RELEASES(hub->lock) static void hub_unlock(struct agc_waker_hub *hub) { agc_sys_mutex_unlock(&hub->lock); }

static void hub_release(struct agc_waker_hub *hub) {
  if (atomic_fetch_sub(&hub->refs, 1) != 1) return;
  agc_sys_mutex_destroy(&hub->lock);
  free(hub);
}

static void waker_retain(an_waker *base) { atomic_fetch_add(&((waker *)base)->refs, 1); }

static void waker_release(an_waker *base) {
  waker *w = (waker *)base;
  if (atomic_fetch_sub(&w->refs, 1) != 1) return;
  hub_release(w->hub);
  free(w);
}

/* Gives a kept wake to every wait there is now. The loop's thread. */
static void deliver(waker *w) {
  if (!w->waits || !atomic_exchange(&w->woken, false)) return;
  waker_wait *list = w->waits;
  w->waits = NULL;
  atomic_store(&w->waited, false);
  while (list) {
    waker_wait *one = list;
    list = one->next;
    one->next = NULL;
    one->at = NULL;
    one->took = true;
    agc_io_ready(one->job);
  }
}

static void handle_wakes(void *owner, agc_request *list) {
  (void)owner;
  while (list) {
    agc_request *next = list->next;
    deliver(list->subject);
    waker_release(list->subject);
    free(list);
    list = next;
  }
}

static void waker_wake(an_waker *base) {
  waker *w = (waker *)base;
  if (atomic_exchange(&w->woken, true) || !atomic_load(&w->waited)) return;
  agc_request *wake = malloc(sizeof *wake);
  if (!wake) agc_out_of_memory();
  *wake = (agc_request){.subject = w};
  hub_lock(w->hub);
  bool open = w->hub->inbox != NULL;
  if (open) {
    waker_retain(base);
    agc_inbox_post(w->hub->inbox, wake);
  }
  hub_unlock(w->hub);
  if (!open) free(wake);
}

static const an_waker_ops OPS = {waker_retain, waker_release, waker_wake};

/* The wait is over for its job or its task. A wake that it took and that no task will see is kept for the others. */
static void leave(waker_wait *one) {
  if (one->at) {
    *one->at = one->next;
    if (one->next) one->next->at = one->at;
    one->at = NULL;
    if (!one->of->waits) atomic_store(&one->of->waited, false);
  }
  if (!one->took) return;
  one->took = false;
  atomic_store(&one->of->woken, true);
  deliver(one->of);
}

static bool wait_begin(void *data, agc_io_job *job) {
  waker_wait *one = data;
  waker *w = one->of;
  if (!w->hub->inbox) {
    agc_inbox *inbox = agc_inbox_open(agc_io_uv(one->vm), handle_wakes, NULL);
    if (!inbox) agc_internal_abort("cannot start the inbox of the wakers");
    /* The timer of each wait keeps the loop alive. */
    agc_inbox_keep(inbox, false);
    hub_lock(w->hub);
    w->hub->inbox = inbox;
    hub_unlock(w->hub);
  }
  one->job = job;
  one->next = w->waits;
  one->at = &w->waits;
  if (one->next) one->next->at = &one->next;
  w->waits = one;
  atomic_store(&w->waited, true);
  deliver(w);
  return true;
}

static void wait_free(waker_wait *one) {
  waker_release(&one->of->base);
  free(one);
}

/* A task cancelled since the wake takes nothing (agc_read_cancelled): it ends at the end of this turn. */
static agc_value wait_done(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  waker_wait *one = data;
  agc_value refused;
  bool cancelled = agc_read_cancelled(vm, &refused);
  if (cancelled) waker_wake(&one->of->base);
  wait_free(one);
  if (cancelled) return refused;
  return agc_result_value(true, agc_void());
}

static agc_value wait_expired(agc_vm *vm, void *data, agc_value context) {
  (void)data;
  (void)context;
  return agc_error(vm, AGC_KIND_NATIVE_TIMEOUT, "native: timed out");
}

static void wait_drop(void *data) {
  leave(data);
  wait_free(data);
}

static void wait_pause(void *data) { leave(data); }

/* Always the drop then, never `done`: that one would lose a wake that the cancelled task did not see. */
static bool wait_cancel(agc_vm *vm, void *data, agc_value context, bool deadline) {
  (void)vm;
  (void)context;
  (void)deadline;
  leave(data);
  return true;
}

static const agc_io_kind waker_io = {NULL, wait_done, wait_expired, wait_drop, true, "waker", wait_cancel, false,
                                     wait_pause};

static void value_gone(void *w) { waker_release(w); }

/* Native.waker(), under rt->sync, which guards the run's hub. */
static agc_value builtin_waker(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  struct agc_waker_hub *hub = vm->rt->wakers;
  if (!hub) {
    hub = calloc(1, sizeof *hub);
    if (!hub || agc_sys_mutex_init(&hub->lock) != 0) agc_out_of_memory();
    atomic_init(&hub->refs, 1);
    vm->rt->wakers = hub;
  }
  waker *w = calloc(1, sizeof *w);
  if (!w) agc_out_of_memory();
  w->base.ops = &OPS;
  atomic_init(&w->refs, 1);
  w->hub = hub;
  atomic_fetch_add(&hub->refs, 1);
  return agc_waker_value(w, value_gone);
}

/* waker.wait(timeout_ms): the timeout and its errors are those of Native.wait_readable (vm/ffi.c). */
static agc_value builtin_waker_wait(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  waker *w = agc_as_waker(vm, args[0]);
  int64_t timeout = agc_as_int(vm, args[1]);
  if (timeout <= 0) return agc_error(vm, AGC_KIND_ARGUMENT, "native: timeout must be positive milliseconds");
  agc_task_check_wait(vm);
  waker_wait *one = malloc(sizeof *one);
  if (!one) agc_out_of_memory();
  waker_retain(&w->base);
  *one = (waker_wait){.vm = vm, .of = w};
  agc_io_start_then(vm, &waker_io, one, agc_void(), timeout, wait_begin);
  return agc_void();
}

/* The loop closes, on its thread: a later wake finds no inbox. */
void agc_wakers_close(agc_vm *vm) {
  struct agc_waker_hub *hub = vm->rt->wakers;
  if (!hub) return;
  vm->rt->wakers = NULL;
  hub_lock(hub);
  agc_inbox *inbox = hub->inbox;
  hub->inbox = NULL;
  hub_unlock(hub);
  if (inbox) agc_inbox_close(inbox);
  hub_release(hub);
}

const agc_builtin agc_waker_builtins[] = {
  {"Native.waker", 0, builtin_waker, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.Waker.wait", 2, builtin_waker_wait, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, true},
};

const size_t agc_waker_builtin_count = sizeof agc_waker_builtins / sizeof agc_waker_builtins[0];
