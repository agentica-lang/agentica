/*
 * The event loop and the resource registry: the libuv loop that the scheduler
 * runs, jobs on the thread pool with their timeouts, GC resources that own
 * malloc'd memory, and the close and stop paths. Core layer. Design:
 * docs/vm/10-io-scheduler.md §10.2.2 and docs/vm/14-core-invariants.md.
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "core.h"
#include "sys.h"

#include <assert.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <uv.h>
#include <signal.h>
#ifdef __APPLE__
#include <poll.h>
#include <sys/stat.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#endif

/* Every resource of the run, in an array that the scheduler and the I/O role both reach. `lock` protects the array and
   the ids (a leaf lock: no other lock is taken while it is held, though agc_alloc may run under it; solo until
   agc_share). A job keeps its own resource in `res`, so the I/O role never looks a job up by slot, which unregister
   moves. */
struct agc_registry {
  agc_lock *lock;
  size_t count, cap;
  uint64_t next_id;
  agc_resource **items;
};

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
typedef struct agc_io_job job;

/* The libuv steps a scheduler asks of the I/O thread (§16.4): start the pieces of a job, move its timer, close its
   timer, give back a reference, run the cancel half of a job its task gave up (DETACH) or whose deadline passed while
   detached (EXPIRE_CANCEL), end the wait of a job whose result the scheduler found itself (WAIT_DONE), and run a call
   that has no job (CALL, agc_io_call). Cancel halves and waits run there because they stop pollers and streams. A
   direct compute job (start_direct) asks two more: READY puts it on the ready list (its task was detached when its
   work ended), and DEAD puts it on the dead list once another thread dropped its last reference. */
typedef enum {
  REQ_START, REQ_CLOSE_TIMER, REQ_RELEASE, REQ_DETACH, REQ_EXPIRE_CANCEL, REQ_WAIT_DONE, REQ_CALL, REQ_READY, REQ_DEAD
} request_kind;

/* What the trace line of a finished job needs, copied before the owner's reference goes: the job may be freed by the
   I/O thread as soon as the release is posted. */
typedef struct {
  uint64_t id, started_ns, ended_ns;
  const agc_io_kind *kind;
} job_trace;

/* `subscribed` (AGC_SIGNAL_* bits) is written by the schedulers (agc_io_signals_set) and read by the handler;
   `pending` is set by the handler and taken by a scheduler (agc_io_signals_take); `ignored` is written once, by
   agc_io_watch_stop before any subscription. */
typedef struct {
  atomic_int signal, now;
  atomic_bool held;
  atomic_uint subscribed, pending, ignored;
#if defined(_WIN32)
  HANDLE driver;
  /* The loop of the run has its Winch timer (watch_winch), so Winch can be subscribed to. */
  atomic_bool winch;
#else
  pid_t driver;
  uv_async_t *wake;
#endif
#if defined(__APPLE__)
  /* agc_io_die_by has begun: agc_io_relay_stop begins no other look, which could take the signal it raises. */
  atomic_bool dying;
#endif
} stop_state;

/* The signal mask that pool_enter saves (nothing on Windows). */
#if defined(_WIN32)
typedef int pool_mask;
#else
typedef sigset_t pool_mask;
#endif

struct agc_loop {
  uv_loop_t uv;
  uv_timer_t bound;
  uv_async_t wake;
#if defined(_WIN32)
  uv_signal_t stop_signals[3];
  /* The poll of the console size while Winch is subscribed, and the size it saw last. */
  uv_timer_t winch;
  int64_t winch_rows, winch_cols;
  uv_timer_t stop_grace, parent_check;
  HANDLE driver;
  size_t stop_signal_count;
  bool stop_grace_init, parent_check_init, winch_init;
#else
  uv_timer_t stop_grace;
  bool stop_grace_init;
#if defined(__APPLE__)
  uv_timer_t parent_check;
  bool parent_check_init;
#endif
#if defined(AGC_TSAN)
  uv_prepare_t reopen;
  uv_timer_t reopen_tick;
  bool reopen_init, reopen_tick_init;
#endif
#endif
  /* The Native.wait_* pollers that poll now, linked by `next_wait`, where a descriptor takes one wait at a time
     (agc_poll_one_wait). I/O role only. */
  struct agc_poller *waits;
  job *ready, *ready_tail;
  /* Detached jobs that the drain found ready while a second thread runs the schedulers: the I/O role must not run
     their `done` (it builds values and may close handles), so it queues them here for a scheduler (agc_io_service). The
     list holds the reference that the ready list held. A leaf mutex protects it; it lives in this malloc block,
     which holds no GC pointer. */
  job *service, *service_tail;
  /* Direct compute jobs whose work ended (compute_ended), for a scheduler (agc_io_service) to wake their task: the
     list holds the wait piece's reference. Under service_lock too. */
  job *finished, *finished_tail;
  agc_sys_mutex service_lock;
  /* Jobs whose count reached zero, pushed by the holder that dropped the last reference. I/O role only: every
     reference is given back on the I/O thread (a scheduler posts a RELEASE), so the list needs no lock. */
  job *dead;
  bool bound_init;
  /* The vm that owns the loop: the I/O role reads its registry and wakes its tasks. NULL inbox: one thread plays both
     roles (N = 1) and every request runs where it is posted. The inbox is made by agc_io_share, before a second thread
     posts, and `owner` is then the thread that runs the loop. It is atomic because a poster on another thread reads it,
     while the loop's thread clears it at the close. */
  agc_vm *vm;
  agc_inbox *_Atomic inbox;
  /* Set by agc_io_share and never cleared: the loop has an owner thread from then on, also after the inbox is closed.
     `closed` is set by agc_io_close once no thread posts any more, so a post after it is a bug that must be loud. */
  bool shared;
  _Atomic bool closed;
  agc_sys_thread owner;
  /* agc_io_hand_off: the drain gives detached jobs to the schedulers. */
  bool hand_off;
  /* The compute pool (vm/compute.c), made by agc_io_share or else by the first compute job's START. Set before the
     schedulers start when the loop is shared; I/O role only, but atomic, as a scheduler reads it to see the pool's
     threads (agc_io_compute_pool) while a START may make it. `direct` is the same pool when agc_io_share made it: set
     before the schedulers start and cleared only after they have ended, so they read it to submit directly. */
  agc_compute *_Atomic compute;
  agc_compute *direct;
  /* The main pool, an external pool that the main thread serves in UI mode (agc_io_open_main), else NULL. Set before
     the VM thread starts and cleared at the close, so every thread of the run reads it. */
  agc_compute *main;
  /* agc_io_compute_spin at N = 1: `spin_set` once it has set up the queue's spin (none on one CPU: `spin_off`), and
     `spin_missed`, the agc_sys_hrtime_ns of a spin that found no end, which the next end compares with the longest
     spin. */
  bool spin_set, spin_off;
  uint64_t spin_missed;
};

/* A job is malloc memory with up to three libuv pieces (pool work or a wait on the loop, the one timer) and its
   holders, counted in `refs` (docs/vm/16-architecture.md §16.5): the owner (the task until agc_io_finish, or the
   detached ending), the wait piece (while `busy`), the ready list, and each request in flight. The holder that drops
   the last reference puts the job on the loop's dead list, and `sweep` frees what is on it once the timer has closed.
   The fields a scheduler and the I/O thread both touch are atomic: `outcome` (set once by CAS, read by the task at
   its next turn), `refs`, `busy`, `detached`, `ended` (the owner is done with the job: a START that finds it set
   does nothing), `start_failed`, `timer_fired`, `dropping` and `on_loop`. The other fields belong to the I/O role
   (`flush` and `detached` are set before the START is posted). */
struct agc_io_job {
  uv_work_t work;
  uv_timer_t timer;
  const agc_io_kind *kind;
  /* The job's data, which kind->drop or kind->done frees: agc_io_start hands it to the job. */
  CC_OWNS void *data;
  agc_more_fn more;
  /* agc_io_start_give_back: set before the START is posted, read only by the detached end. */
  void (*give_back)(void *data);
  agc_loop *loop;
  job *ready_next, *service_next, *finished_next;
  /* A GC pointer in malloc memory, which the collector does not scan: the registry keeps the resource alive until
     sweep frees the job, so a job's resource must never be unregistered before that. */
  agc_resource *res;
  uint64_t started_ns;
  job *dead_next;
  _Atomic uint64_t ended_ns;
  _Atomic int refs, outcome;
  _Atomic bool busy, detached, ended, start_failed, timer_fired, dropping, on_loop;
  /* `compute`: the work goes to the compute pool, not the libuv pool (agc_io_compute); set before the START. `timed`:
     the job was given a timeout, so it may have a timer to close. `direct`: a scheduler gave the work to the pool
     itself (start_direct), and its end and its references bypass the I/O thread. All three are set before the start. */
  bool timer_open, timer_live, queued, dead, flush, compute, timed, direct;
  /* A compute job whose work goes to the main pool (agc_io_main), and one whose work is never skipped
     (agc_io_main_always); set before the start. */
  bool main, always;
  /* I/O role only: the job has no task for the I/O role any more (started detached, or its DETACH request ran), so the
     drain may end it; until then a ready detached job waits for its DETACH, which reads `data`. */
  bool detach_seen;
  /* On loop->service; read and written only under service_lock. */
  bool in_service;
};

struct agc_poller {
  uv_poll_t handle;
  /* The loop of the poller. The open runs on its thread; a scheduler's wait, pause or close is a call request to that
     thread (agc_io_call). */
  agc_loop *loop;
#ifdef __APPLE__
  uv_timer_t timer;
  bool timed, writing, named;
#endif
  /* On Windows a Winsock SOCKET (only Native.wait_* polls there). The poller closes it (agc_poll_close). */
  int fd;
  /* A Native.wait_*'s poller: the native code's descriptor (-1 for other pollers), whether the poller is on
     loop->waits, and the next poller of that list. */
  int given;
  bool waiting;
  struct agc_poller *next_wait;
  void (*ready)(void *data, int status);
  void *data;
};

/* A wait asked by a scheduler: its arguments travel in the request, since the poller's own fields belong to the loop's
   thread (a callback of the last wait may be reading them). */
typedef struct {
  agc_poller *p;
  bool writing;
  void (*ready)(void *data, int status);
  void *data;
} poller_wait_call;

/* A call of agc_io_run_aside: `done` is set on the loop's thread when the pool gives the item back. */
typedef struct {
  void (*fn)(void *data);
  void *data;
  bool done;
} aside_call;

/* The walks of the whole registry at the end of the run work on a copy taken under its lock: they run on the I/O
   thread once the scheduler threads have joined, and a release, a close or a sweep they cause unregisters entries
   (which moves the last one into the gap), so an entry of the copy that is gone is skipped by its slot. The copy is
   GC memory and keeps its resources alive meanwhile. */
typedef struct {
  agc_resource **items;
  size_t count;
} snapshot;

static stop_state *stop_status(void) {
  static stop_state state;
  return &state;
}
#endif

static agc_registry *registry_of(agc_vm *vm) {
  if (!vm->rt->registry) {
    agc_registry *reg = agc_alloc(sizeof(agc_registry));
    reg->lock = agc_lock_new("registry");
    vm->rt->registry = reg;
  }
  return vm->rt->registry;
}

/* Made before the first second thread, so that no thread creates it. */
void agc_registry_share(agc_vm *vm) { agc_lock_share(registry_of(vm)->lock); }

uint64_t agc_resource_id(agc_vm *vm) {
  agc_registry *reg = registry_of(vm);
  agc_lock_take(reg->lock);
  uint64_t id = ++reg->next_id;
  agc_lock_drop(reg->lock);
  return id;
}

agc_resource *agc_register(agc_vm *vm, void *native, agc_release_fn release) {
  agc_registry *reg = registry_of(vm);
  agc_lock_take(reg->lock);
  if (reg->count == reg->cap) {
    size_t cap = reg->cap ? agc_size_mul(reg->cap, 2) : 16;
    agc_resource **items = agc_alloc(agc_size_mul(cap, sizeof(agc_resource *)));
    if (reg->count) memcpy(items, reg->items, reg->count * sizeof(agc_resource *));
    reg->items = items;
    reg->cap = cap;
  }
  agc_resource *r = agc_alloc(sizeof(agc_resource));
  r->kind = AGC_RESOURCE_NATIVE;
  r->native = native;
  r->release = release;
  r->context = agc_void();
  r->task = NULL;
  r->holder = NULL;
  r->next_owner = NULL;
  r->waiters = r->waiters_tail = NULL;
  r->id = ++reg->next_id;
  r->slot = reg->count;
  reg->items[reg->count++] = r;
  agc_lock_drop(reg->lock);
  return r;
}

static void owned_add(agc_task *t, agc_resource *r) {
  r->owner = t;
  r->owned_prev = NULL;
  r->owned_next = t->owned;
  if (t->owned) t->owned->owned_prev = r;
  t->owned = r;
}

static void owned_remove(agc_resource *r) {
  agc_task *t = r->owner;
  if (!t) return;
  if (r->owned_prev)
    r->owned_prev->owned_next = r->owned_next;
  else
    t->owned = r->owned_next;
  if (r->owned_next) r->owned_next->owned_prev = r->owned_prev;
  r->owner = NULL;
  r->owned_prev = r->owned_next = NULL;
}

void agc_own(agc_vm *vm, agc_resource *r, agc_close_fn close) {
  owned_remove(r);
  r->close = close;
  if (vm->in_turn) owned_add(vm->task, r);
}

void agc_disown(agc_resource *r) { owned_remove(r); }

agc_resource *agc_owned_of(agc_vm *vm, agc_value v) {
  if (agc_is(v, AGC_T_HANDLE)) return agc_as_handle(vm, v);
  if (agc_is(v, AGC_T_SOCKET)) return agc_as_socket(vm, v)->state;
  if (agc_is(v, AGC_T_LISTENER)) return agc_as_listener(vm, v)->state;
  if (agc_is(v, AGC_T_UDP)) return agc_as_udp(vm, v)->state;
  if (agc_is(v, AGC_T_PROCESS)) return agc_as_process(vm, v)->state;
  if (agc_is(v, AGC_T_HTTP_SERVER)) return agc_as_http_server(vm, v)->state;
  if (agc_is(v, AGC_T_C_RESOURCE)) return agc_as_c_resource(vm, v)->state;
  return NULL;
}

void agc_hand_over(agc_resource *r, agc_task *to) {
  owned_remove(r);
  owned_add(to, r);
}

void agc_close_owned(agc_vm *vm, agc_task *t) {
  while (t->owned) {
    agc_resource *r = t->owned;
    owned_remove(r);
    r->close(vm, r, t);
  }
}

/* The one place that takes a task off a handle's waiters; they change under rt->sync like every shared list. */
static void unwait(agc_vm *vm, agc_resource *handle, agc_task *t) {
  agc_sync_assert(vm);
  agc_task_remove(&handle->waiters, &handle->waiters_tail, t);
}

static void hand_on(agc_vm *vm, agc_resource *handle) {
  agc_sync_assert(vm);
  agc_task *next = handle->waiters;
  if (!next) return;
  unwait(vm, handle, next);
  handle->next_owner = next;
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "lock_handoff handle=%" PRIu64 " task=%" PRIu64, handle->id, next->id);
  agc_task_wake(vm, next, "lock");
}

void agc_handle_leave(agc_vm *vm, agc_task *t) {
  agc_sync_assert(vm);
  agc_resource *handle = t->lock_wait;
  t->lock_wait = NULL;
  t->lock_deadline = 0;
  unwait(vm, handle, t);
  if (handle->next_owner == t) {
    handle->next_owner = NULL;
    hand_on(vm, handle);
  }
}

/* The hold names the handle itself as its holder: no job's resource is the handle, so take_context leaves it. Only for
   the unregistered stream locks (agc_new_lock): held() would read a registered handle's holder as a job. The task took
   the handle just now (agc_handle_wait), so nobody holds it and it goes to nobody. */
void agc_handle_hold(agc_vm *vm, agc_resource *handle) {
  agc_sync_assert(vm);
  if (handle->slot != SIZE_MAX || handle->holder || handle->next_owner)
    agc_internal_abort("agc_handle_hold: a registered handle, or one that is held or handed on");
  handle->holder = handle;
}

void agc_handle_let_go(agc_vm *vm, agc_resource *handle) {
  agc_sync_assert(vm);
  if (handle->holder != handle) return;
  handle->holder = NULL;
  hand_on(vm, handle);
}

void agc_unregister(agc_vm *vm, agc_resource *r) {
  owned_remove(r);
  agc_registry *reg = vm->rt->registry;
  if (!reg) return;
  agc_lock_take(reg->lock);
  if (r->slot >= reg->count || reg->items[r->slot] != r) {
    agc_lock_drop(reg->lock);
    return;
  }
  agc_resource *last = reg->items[--reg->count];
  reg->items[r->slot] = last;
  last->slot = r->slot;
  reg->items[reg->count] = NULL;
  r->slot = SIZE_MAX;
  agc_lock_drop(reg->lock);
}

agc_resource **agc_registry_copy(agc_vm *vm, size_t *count) {
  agc_registry *reg = vm->rt->registry;
  *count = 0;
  if (!reg) return NULL;
  agc_lock_take(reg->lock);
  agc_resource **items = NULL;
  *count = reg->count;
  if (reg->count) {
    items = agc_alloc(agc_size_mul(reg->count, sizeof(agc_resource *)));
    memcpy(items, reg->items, reg->count * sizeof(agc_resource *));
  }
  agc_lock_drop(reg->lock);
  return items;
}

/* The job takes DATA (CC_OWNS in port.h), so a start that fails before the job exists drops it first. `drop` runs on
   the I/O thread once a job holds the data (§16.5); here no job was posted, so the I/O thread has never seen DATA and
   the caller's thread drops it. The callers check agc_task_check_park or agc_task_check_wait before they make their
   data; one that did not could reach job_parking with data whose drop touches the loop (a process request with
   `holds_resource`, vm/process.c). */
// cchecker: ignore CC-OWN-LEAK: kind->drop frees data, through a pointer that the rules do not follow
static _Noreturn void job_refused(agc_vm *vm, const agc_io_kind *kind, CC_FREES void *data, const char *message) {
  if (data) kind->drop(data);
  agc_fail(vm, "RUNTIME-INTERNAL", message, 0);
}

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
static job *timer_job(uv_handle_t *handle) { return (job *)(void *)((char *)handle - offsetof(job, timer)); }

static void run_work(uv_work_t *req) {
  job *j = (job *)(void *)req;
  j->kind->work(j->data);
}

/* The ready list is the I/O role's hand-over to the scheduler role (§16.9): a callback or a service marks the job, and
   drain wakes the task (or ends the detached job) after the loop step, so a woken task queues behind the one whose
   turn just ended. The list holds a reference. */
static void mark_ready(job *j) {
  if (j->queued) return;
  j->queued = true;
  agc_job_ref(&j->refs);
  j->ready_next = NULL;
  agc_loop *loop = j->loop;
  if (loop->ready_tail)
    loop->ready_tail->ready_next = j;
  else
    loop->ready = j;
  loop->ready_tail = j;
}

/* The I/O thread writes the end time once; the task reads it for the trace line after it was woken (`ended_ns` is
   atomic because the two sides are different threads). */
static void note_end(job *j) {
  if (j->started_ns && !atomic_load_explicit(&j->ended_ns, memory_order_relaxed))
    atomic_store_explicit(&j->ended_ns, agc_trace_now(), memory_order_relaxed);
}

static void push_dead(job *j) {
  if (j->dead) return;
  j->dead = true;
  j->dead_next = j->loop->dead;
  j->loop->dead = j;
}

/* The I/O role drops a reference. The job at zero goes on the dead list and is freed by the next sweep, never here: a
   libuv callback must not change the registry that a caller is walking. */
static void drop_ref(job *j) {
  if (agc_job_unref(&j->refs)) push_dead(j);
}

/* Whoever clears `busy` ends the wait piece (pool work or a wait on the loop) and owns its reference, so a late
   completion after a give-up drops nothing twice. */
static bool leave_wait(job *j) { return atomic_exchange_explicit(&j->busy, false, memory_order_acq_rel); }

/* The wait ended with a result: the first outcome to be set stands (§16.5, rule 3), and the task finds it at its
   next turn. A late end changes only the piece. */
static void end_wait(job *j, agc_job_outcome outcome) {
  if (!leave_wait(j)) return;
  note_end(j);
  (void)agc_job_settle(&j->outcome, outcome);
  mark_ready(j);
  drop_ref(j);
}

/* A job's `more` step (agc_io_start_then) may keep it waiting on the loop after its pool work (a descriptor that can
   wait forever); agc_io_ready ends it. A job that has an outcome already, or no task, does not start another wait. */
static void work_finished(uv_work_t *req, int status) {
  (void)status;
  job *j = (job *)(void *)req;
  if (agc_job_outcome_of(&j->outcome) == AGC_JOB_PENDING && !atomic_load(&j->detached) && j->more &&
      j->more(j->data, j)) {
    atomic_store(&j->on_loop, true);
    return;
  }
  end_wait(j, AGC_JOB_DONE);
}

/* Every submit to the libuv pool goes through pool_enter and pool_leave: the pool's threads start at the first submit,
   whichever it is, and take the signal mask of the thread that submits, so they keep the stop signals blocked and a
   stop signal is handled on the loop's thread only (unwatch_stop). Nothing to block on Windows. */
#if !defined(_WIN32)
static void pool_enter(pool_mask *saved) { agc_io_block_stop(saved); }
static void pool_leave(const pool_mask *saved) { pthread_sigmask(SIG_SETMASK, saved, NULL); }
#else
static void pool_enter(pool_mask *saved) { *saved = 0; }
static void pool_leave(const pool_mask *saved) { (void)saved; }
#endif

#if !defined(_WIN32) && !defined(AGC_FUZZ)
/* libuv starts its pool at the first submit to libuv's pool (uv_queue_work or uv_getaddrinfo, the only two ways in),
   and calls abort() when it cannot (a thread or its 8 MiB stack refused, as under a low ulimit -v): a bare SIGABRT.
   So that first submit catches SIGABRT and, on the submitting thread, ends with agc_thread_start_failed's line
   instead; an abort on another thread meanwhile gets the action it had. pool_state goes 0 (not started), 1 (one
   thread's first submit runs; only it touches abort_action), 2 (started): another thread that submits meanwhile passes
   through as before. The compute pool (vm/compute.c) starts its own threads and sees their failures. Not in a fuzz
   build, where an abort is the crash libFuzzer keeps. */
#define POOL_IDLE 0
#define POOL_STARTING 1
#define POOL_STARTED 2
static _Thread_local volatile sig_atomic_t starting_pool; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
static _Atomic int pool_state;                             // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
static struct sigaction abort_action;                      // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

static void pool_start_aborted(int sig) {
  if (starting_pool) agc_thread_start_failed("the I/O thread pool", 0, "set UV_THREADPOOL_SIZE=1");
  /* Blocked while this handler runs, so it comes back with the old action once the handler returns. */
  (void)sigaction(sig, &abort_action, NULL);
  (void)raise(sig);
}

static void catch_pool_start(void) {
  int idle = POOL_IDLE;
  if (atomic_load_explicit(&pool_state, memory_order_acquire) != POOL_IDLE ||
      !atomic_compare_exchange_strong(&pool_state, &idle, POOL_STARTING))
    return;
  struct sigaction catch_abort;
  memset(&catch_abort, 0, sizeof catch_abort);
  catch_abort.sa_handler = pool_start_aborted;
  sigemptyset(&catch_abort.sa_mask);
  if (sigaction(SIGABRT, &catch_abort, &abort_action) == 0) starting_pool = 1;
}

static void pool_start_caught(void) {
  if (!starting_pool) return;
  starting_pool = 0;
  (void)sigaction(SIGABRT, &abort_action, NULL);
  atomic_store_explicit(&pool_state, POOL_STARTED, memory_order_release);
}
#else
static void catch_pool_start(void) {}
static void pool_start_caught(void) {}
#endif

int agc_io_queue_work(struct uv_loop_s *uv, struct uv_work_s *work, void (*run)(struct uv_work_s *work),
                      void (*after)(struct uv_work_s *work, int status)) {
  pool_mask saved;
  pool_enter(&saved);
  catch_pool_start();
  int rc = uv_queue_work(uv, work, run, after);
  pool_start_caught();
  pool_leave(&saved);
  return rc;
}

int agc_io_getaddrinfo(struct uv_loop_s *uv, struct uv_getaddrinfo_s *req,
                       void (*done)(struct uv_getaddrinfo_s *req, int status, struct addrinfo *res), const char *node,
                       const char *service, const struct addrinfo *hints) {
  pool_mask saved;
  pool_enter(&saved);
  catch_pool_start();
  int rc = uv_getaddrinfo(uv, req, done, node, service, hints);
  pool_start_caught();
  pool_leave(&saved);
  return rc;
}

static int queue_work(agc_loop *loop, job *j) { return agc_io_queue_work(&loop->uv, &j->work, run_work, work_finished); }

/* The compute pool's half of a job, as libuv's run_work and work_finished are the pool's: the work on a pool thread,
   then its end on the loop's thread. A job whose task was cancelled while it waited in the pool's queue skips its work
   (a native call not made, so none of its effects happen); its `done` then sees that the work did not run, builds no
   result from it, and the detached end drops what it gives. Once the run is over no job's work starts either, as in
   start_pieces: no task takes a value any more, and the work (a scrypt of up to 1 GiB) would only hold a core and its
   memory while the end's steps run, until the exit; drain wakes no task then, so no `done` of a skipped work gives a
   task its value. A compute call of vm/ffi.c skipped so stays QUEUED, which agc_ffi_stop_queued then makes
   ABANDONED. A work already running runs to its end. The pool thread reads j->loop->vm->rt, which is GC memory:
   Boehm does not move objects, and the runtime stays reachable from the loop's thread for the whole run, so the
   pointer holds; only the atomic `over` is read through it. */
static void run_compute(void *item) {
  job *j = item;
  if (j->always || (!atomic_load(&j->detached) && !atomic_load_explicit(&j->loop->vm->rt->over, memory_order_acquire)))
    j->kind->work(j->data);
}

/* At N = 1 an end that comes within the longest spin after a spin that missed it raises the scheduler's level, as one
   that the spin caught does (agc_io_compute_spin); a later one lowers it. */
static void compute_finished(void *item) {
  job *j = item;
  agc_loop *loop = j->loop;
  if (loop->spin_missed) {
    agc_runq_adapt(&loop->vm->spin_level,
                   agc_sys_hrtime_ns() - loop->spin_missed < AGC_SPIN_BUDGET_NS << AGC_SPIN_LEVEL_MAX);
    loop->spin_missed = 0;
  }
  work_finished(&j->work, 0);
}

static void main_finished(void *item) { work_finished(&((job *)item)->work, 0); }

/* The end of a direct compute job's work, on the pool thread under the pool's lock: the wait ends there (what end_wait
   does, without the ready list, which is the I/O thread's), and the job goes on loop->finished with the wait piece's
   reference for a scheduler, which a nudge wakes (end_finished). The wait piece is cleared and `detached` read by
   end_finished in sequentially consistent order against agc_io_detach and detach_job, so a job whose task is detached
   at that moment is put on the ready list by at least one of the two. The pool thread touches malloc memory, atomics
   and the run queue, which lives as long as the runtime (as run_compute reads rt->over), and stores no GC pointer. */
static void compute_ended(void *item) {
  job *j = item;
  if (!atomic_exchange(&j->busy, false)) return;
  note_end(j);
  (void)agc_job_settle(&j->outcome, AGC_JOB_DONE);
  agc_loop *loop = j->loop;
  agc_sys_mutex_lock(&loop->service_lock);
  j->finished_next = NULL;
  if (loop->finished_tail)
    loop->finished_tail->finished_next = j;
  else
    loop->finished = j;
  loop->finished_tail = j;
  agc_sys_mutex_unlock(&loop->service_lock);
  agc_runq_nudge(loop->vm->rt->runq);
}

/* One thread per scheduler, started as the work needs them. Loop's thread. */
static bool open_compute(agc_loop *loop) {
  if (loop->compute) return true;
  int64_t n = loop->vm->rt->schedulers;
  loop->compute =
      agc_compute_open(&loop->uv, n < 1 ? 1u : n > 1024 ? 1024u : (uint32_t)n, compute_finished, compute_ended);
  return loop->compute != NULL;
}

/* The pool is made at its first job unless agc_io_share made it, and its threads start under pool_enter like the
   libuv pool's, so they keep the stop signals blocked. */
static int submit_compute(agc_loop *loop, job *j) {
  if (j->main) {
    if (!agc_compute_submit(loop->main, run_compute, j)) return -1;
    agc_io_wake_main(loop->vm);
    return 0;
  }
  if (!open_compute(loop)) return -1;
  if (!agc_compute_may_grow(loop->compute)) return agc_compute_submit(loop->compute, run_compute, j) ? 0 : -1;
  pool_mask saved;
  pool_enter(&saved);
  bool queued = agc_compute_submit(loop->compute, run_compute, j);
  pool_leave(&saved);
  return queued ? 0 : -1;
}

/* The deadline of the job's work or wait has passed: the job has timed out. */
static void timer_fired(uv_timer_t *timer) {
  job *j = timer_job((uv_handle_t *)timer);
  /* The loop's time, which reached the deadline (timer_length), raises the floor of Time.monotonic_ms before the task
     wakes, so the wait it measures is never shorter than its timeout. */
  agc_clock_note_ms(uv_now(timer->loop));
  atomic_store(&j->timer_fired, true);
  /* The wait stops here, before EXPIRED is published, so `expired` never runs beside one of its callbacks. Only while
     the job still waits for its task: its data is then the job's (the task frees it only after an outcome, and a
     detached job is ended only after its DETACH request, both on this thread after this call). */
  if (j->kind->pause && atomic_load(&j->busy) && !atomic_load(&j->detached) &&
      agc_job_outcome_of(&j->outcome) == AGC_JOB_PENDING)
    j->kind->pause(j->data);
  note_end(j);
  (void)agc_job_settle(&j->outcome, AGC_JOB_EXPIRED);
  mark_ready(j);
}

/* The job may have been waiting for this close to be freed: put it back on the dead list if nobody holds it. */
static void timer_closed(uv_handle_t *handle) {
  job *j = timer_job(handle);
  j->timer_open = false;
  if (atomic_load_explicit(&j->refs, memory_order_acquire) == 0) push_dead(j);
}

static void close_timer(job *j) {
  if (!j->timer_live) return;
  j->timer_live = false;
  uv_timer_stop(&j->timer);
  uv_close((uv_handle_t *)&j->timer, timer_closed);
}

/* The libuv steps of agc_io_start: the timer, then the pool work. The counts were taken when the job was made. A START
   can sit in the inbox while the owner already ended the job (a task woken by something else, a detach, the end of
   the run): the owner's CLOSE_TIMER and RELEASE may then have run before it, so starting a timer here would leak the
   timer and the job. `ended` is set before those requests are posted, and the I/O thread runs requests one at a time,
   so a START that reads it clear runs before any of them. The wait piece was never started: give its count back.
   A uv_queue_work that fails is known only here, on the I/O thread, after the task was parked: the outcome becomes
   EXPIRED with `start_failed` set, the task then fails in agc_io_finish ("cannot queue pool work"), and a detached
   job drops its data in end_detached, or a compute job ends there through `done` (with a trace line, since nobody
   else would hear of it). A wait on the loop
   (no pool work) with a `more` step starts its wait here, before the timer is armed, so the deadline always finds
   the wait started and `pause` can stop it; posted as a second request, the wait could start after the deadline.
   Once the run is over no task's job starts: agc_io_goodbye and the end's flushes run what is left in the inbox, and a
   task's START there (a cancelled or abandoned task) would begin work after main returned, such as an open that
   truncates a file. `detach_seen` is clear only on a task's job before its DETACH runs, which comes after the START;
   output and flush jobs have no task and still start. The skipped job is `dropping`, so a detached end drops its data
   instead of running `done` on work that never ran. */
/* The length to give a job's timer of TIMEOUT_MS. libuv counts it from the loop's time, as of its last update: the
   poll that delivered this START at N > 1, or the scheduler's last run of the loop at N = 1, where the request runs
   inline and the time may be far behind. A timer counted from a stale time fires early, so the time is updated here.
   The time is in whole ms, rounded down, so it lags the exact time by up to a ms: the timer gets a ms on top. Where
   the loop's clock is the coarse one (agc_loop_clock_tick_ms, Linux where an exact read is a system call), whose read
   costs no clock source, its lag at the start may be larger than at the fire by its swing, a tick and the delay of a
   late step (agc_coarse_clock_ms): the timer gets the tick and a ms more. So it never fires early; with the coarse
   clock it fires when the loop's time reaches its due time, up to about two ticks after the exact time does. A
   timeout of 0 is due at the next timer run whatever the time. */
static uint64_t timer_length(agc_loop *loop, int64_t timeout_ms) {
  if (timeout_ms == 0) return 0;
  uv_update_time(&loop->uv);
  uint64_t tick = agc_loop_clock_tick_ms();
  return (uint64_t)timeout_ms + 1 + (tick ? tick + 1 : 0);
}

static void start_pieces(job *j, int64_t timeout_ms) {
  agc_loop *loop = j->loop;
  bool late = !j->detach_seen && atomic_load_explicit(&loop->vm->rt->over, memory_order_acquire);
  if (late) atomic_store(&j->dropping, true);
  if (late || atomic_load(&j->ended)) {
    if (leave_wait(j)) drop_ref(j);
    return;
  }
  if (!j->kind->work && j->more) (void)j->more(j->data, (agc_io_job *)j);
  if (timeout_ms >= 0) {
    uv_timer_init(&loop->uv, &j->timer);
    uv_timer_start(&j->timer, timer_fired, timer_length(loop, timeout_ms), 0);
    j->timer_open = j->timer_live = true;
  }
  if (j->kind->work && (j->compute ? submit_compute(loop, j) : queue_work(loop, j)) != 0) {
    atomic_store(&j->start_failed, true);
    end_wait(j, AGC_JOB_EXPIRED);
  }
}

/* Only a loop wait can be cancelled: a pool job's work runs to its end
   (docs/vm/14-core-invariants.md, 14.3). */
static bool cancellable(const job *j) { return j->kind->cancel && (!j->kind->work || atomic_load(&j->on_loop)); }

/* The task gave its job up (agc_io_detach). Here, on the I/O thread, the job loses its task and the cancel half runs,
   since it stops pollers and streams; the job then goes to the ready list once there is nothing left to wait for.
   Until this runs the drain does not end the job (`detach_seen`), so nothing frees `data` under the cancel. */
static void detach_job(job *j) {
  agc_resource *r = j->res;
  r->task = NULL;
  j->detach_seen = true;
  if (atomic_load(&j->ended)) return;
  if (cancellable(j) && j->kind->cancel(j->loop->vm, j->data, r->context, false)) atomic_store(&j->dropping, true);
  if (atomic_load(&j->dropping) || !atomic_load(&j->busy) || atomic_load(&j->timer_fired)) mark_ready(j);
}

/* The deadline of a detached job passed while it still waits (end_detached): its cancel half runs here, and when it
   stops the wait the job is dropped. POSTED: the ending scheduler has gone on, so the job goes back on the ready list
   for its end. A job whose wait is over or that is dropping already needs nothing: it is on its way to its end, which
   may be running on a scheduler now, so its `data` is not read. */
static void expire_cancel(job *j, bool posted) {
  if (atomic_load(&j->ended) || atomic_load(&j->dropping) || !atomic_load(&j->busy)) return;
  if (!j->kind->cancel(j->loop->vm, j->data, j->res->context, true)) return;
  atomic_store(&j->dropping, true);
  if (posted) mark_ready(j);
}

static void handle_request(const agc_request *req) {
  job *j = req->subject;
  switch ((request_kind)req->kind) {
  case REQ_START:
    start_pieces(j, req->arg);
    break;
  case REQ_CLOSE_TIMER:
    close_timer(j);
    break;
  case REQ_RELEASE:
    drop_ref(j);
    break;
  case REQ_DETACH:
    detach_job(j);
    break;
  case REQ_EXPIRE_CANCEL:
    expire_cancel(j, req->arg != 0);
    break;
  case REQ_WAIT_DONE:
    end_wait(j, AGC_JOB_DONE);
    break;
  case REQ_CALL:
    req->call(req->subject);
    break;
  case REQ_READY:
    mark_ready(j);
    break;
  case REQ_DEAD:
    push_dead(j);
    break;
  }
}

static size_t registry_count(const agc_vm *vm) { return vm->rt->registry ? vm->rt->registry->count : 0; }

/* Frees the jobs on the dead list: the ones whose last holder is gone. The data goes to `drop` as soon as no holder is
   left, which is after the pool work or the wait is over, never while a piece could still use it. The job itself waits
   for its timer to finish closing (timer_closed puts it back on the list). The cost is the number of jobs that ended,
   not the number of jobs alive. I/O role only. */
static void sweep(agc_vm *vm) {
  agc_loop *loop = vm->rt->loop;
  job *list = loop->dead;
  loop->dead = NULL;
  for (job *next; list; list = next) {
    job *j = list;
    next = j->dead_next;
    j->dead = false;
    j->dead_next = NULL;
    if (atomic_load_explicit(&j->refs, memory_order_acquire) != 0) continue;
    /* A holder is gone only after it took itself off: a queued job or a live wait with no count is a double drop, and
       freeing it would leave a dangling pointer on the ready list. Fail with a diagnostic, not a bare abort. */
    if (j->queued || atomic_load(&j->busy)) agc_fail(vm, "RUNTIME-INTERNAL", "a job was freed while held", 0);
    if (j->data) {
      j->kind->drop(j->data);
      j->data = NULL;
    }
    if (j->timer_open) continue;
    agc_resource *r = j->res;
    free(j);
    r->native = NULL;
    agc_unregister(vm, r);
  }
}

/* The inbox handler, on the loop's thread: the requests of every scheduler in posting order. A request that is not a
   RELEASE or a DEAD carries a reference that the poster took, and the handler gives it back last. */
static void run_inbox(void *owner, agc_request *list) {
  agc_loop *loop = owner;
  while (list) {
    agc_request *next = list->next;
    job *j = list->kind == REQ_CALL ? NULL : list->subject;
    handle_request(list);
    if (j && list->kind != REQ_RELEASE && list->kind != REQ_DEAD) drop_ref(j);
    free(list);
    list = next;
  }
  sweep(loop->vm);
}

/* True where the loop's thread is the caller: always while the loop is not shared (one thread plays both roles). */
static bool on_io_thread(const agc_loop *loop) {
  if (!loop->shared) return true;
  return agc_sys_thread_equal(agc_sys_thread_self(), loop->owner);
}

/* Nothing posts after the inbox is closed: the schedulers have ended. A request from another thread now would have no
   consumer and would leak a reference, so it ends the process with a message instead of running or vanishing. */
static _Noreturn void post_after_close(void) {
  agc_internal_abort("a request was posted to the I/O thread after the loop closed");
}

/* A malloc'd copy of R in the inbox of LOOP, from a thread other than the loop's. */
static void enqueue_request(agc_loop *loop, agc_request r) {
  agc_inbox *inbox = loop->inbox;
  if (atomic_load(&loop->closed) || !inbox) post_after_close();
  agc_request *req = malloc(sizeof *req);
  if (!req) agc_out_of_memory();
  *req = r;
  agc_inbox_post(inbox, req);
}

/* A libuv step on a job, asked of the I/O role (§16.4). On the loop's thread it runs at once, with no entry and no
   extra reference: the caller holds one. From another thread it is a malloc'd entry in the inbox, with a reference
   taken first and given back by the handler (a RELEASE carries the caller's own reference instead). The check for a
   closed loop is best effort: it catches a post that comes after the close, not one that races with it. */
static void post(job *j, request_kind kind, int64_t arg) {
  agc_loop *loop = j->loop;
  if (on_io_thread(loop)) {
    agc_request req = {NULL, (int)kind, j, arg, NULL};
    handle_request(&req);
    return;
  }
  if (kind != REQ_RELEASE && kind != REQ_DEAD) agc_job_ref(&j->refs);
  enqueue_request(loop, (agc_request){NULL, (int)kind, j, arg, NULL});
}

/* agc_io_call for a loop: the same rule as post, for a step with no job. */
static void call_on(agc_loop *loop, void (*fn)(void *data), void *data) {
  if (on_io_thread(loop)) {
    fn(data);
    return;
  }
  enqueue_request(loop, (agc_request){NULL, REQ_CALL, data, 0, fn});
}

/* A reference of a direct compute job given back off the I/O thread: only the last one is posted, as a DEAD. Such a
   job has no timer, no cancel half and no wait on the loop, and the I/O thread takes a reference only while it handles
   a request, which holds one, or a ready-list entry, which does: so no thread takes a reference from zero, and the
   count reaching zero here means that nothing else names the job. The dead list and `drop` stay the I/O thread's. */
static void drop_direct(job *j) {
  if (agc_job_unref(&j->refs)) post(j, REQ_DEAD, 0);
}

/* Gives back a reference from any thread. A scheduler posts a RELEASE and the I/O thread drops it, so the count reaches
   zero (and the job goes on the dead list) only on the I/O thread, where `drop` may call libuv; a direct compute job
   posts only its last one (drop_direct), which saves a wake of the I/O thread per call. */
static void release(job *j) {
  if (j->direct && !on_io_thread(j->loop)) {
    drop_direct(j);
    return;
  }
  post(j, REQ_RELEASE, 0);
}

/* The owner's request to close the timer, for a job that may have one. */
static void close_timer_of(job *j) {
  if (j->timed) post(j, REQ_CLOSE_TIMER, 0);
}

static void abandon_wait(job *j) {
  if (leave_wait(j)) release(j);
}

/* sweep frees registry entries, which the I/O role owns: a scheduler leaves the dead list to run_inbox (when there is
   an inbox, the loop's thread is the only one that sweeps). */
static void sweep_here(agc_vm *vm) {
  if (on_io_thread(vm->rt->loop)) sweep(vm);
}

static agc_loop *new_loop(agc_vm *vm) {
  if (vm->rt->loop) return vm->rt->loop;
  agc_loop *loop = malloc(sizeof(agc_loop));
  if (!loop) agc_out_of_memory();
  loop->ready = loop->ready_tail = NULL;
  loop->service = loop->service_tail = NULL;
  loop->finished = loop->finished_tail = NULL;
  loop->dead = NULL;
  loop->bound_init = false;
  loop->vm = vm;
  loop->inbox = NULL;
  loop->shared = false;
  loop->hand_off = false;
  loop->compute = loop->direct = loop->main = NULL;
  loop->spin_set = loop->spin_off = false;
  loop->spin_missed = 0;
  loop->waits = NULL;
  atomic_init(&loop->closed, false);
  loop->owner = agc_sys_thread_self();
#if defined(_WIN32)
  loop->driver = NULL;
  loop->stop_signal_count = 0;
  loop->stop_grace_init = loop->parent_check_init = loop->winch_init = false;
#else
  loop->stop_grace_init = false;
#if defined(__APPLE__)
  loop->parent_check_init = false;
#endif
#if defined(AGC_TSAN)
  loop->reopen_init = loop->reopen_tick_init = false;
#endif
#endif
  if (agc_sys_mutex_init(&loop->service_lock) != 0) {
    free(loop);
    return NULL;
  }
  if (uv_loop_init(&loop->uv) != 0) {
    agc_sys_mutex_destroy(&loop->service_lock);
    free(loop);
    return NULL;
  }
  vm->rt->loop = loop;
  return loop;
}

static agc_loop *loop_of(agc_vm *vm) {
  agc_loop *loop = new_loop(vm);
  if (!loop) agc_fail(vm, "RUNTIME-INTERNAL", "cannot start the event loop", 0);
  return loop;
}

static job_trace trace_of(const agc_resource *r, const job *j) {
  return (job_trace){r->id, j->started_ns, atomic_load_explicit(&j->ended_ns, memory_order_relaxed), j->kind};
}

static void trace_finish(agc_vm *vm, const job_trace *job, bool done, agc_value result) {
  const agc_trace *tr = &vm->rt->trace;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_IO) || !job->started_ns) return;
  uint64_t end = job->ended_ns ? job->ended_ns : agc_trace_now();
  uint64_t us = end > job->started_ns ? (end - job->started_ns) / 1000u : 0;
  const char *outcome = !agc_is(result, AGC_T_RESULT) ? "value" : agc_as_result(vm, result)->ok ? "ok" : "error";
  AGC_TRACE(tr, AGC_TRACE_IO, "%s job=%" PRIu64 " kind=%s us=%" PRIu64 " result=%s", done ? "done" : "timeout", job->id,
            job->kind->name, us, outcome);
}

static agc_value take_context(agc_vm *vm, agc_resource *r) {
  agc_value context = r->context;
  r->context = agc_void();
  if (agc_is(context, AGC_T_HANDLE)) {
    agc_resource *handle = agc_as_handle(vm, context);
    agc_sync_take(vm);
    if (handle->holder == r) {
      handle->holder = NULL;
      hand_on(vm, handle);
    }
    agc_sync_drop(vm);
  }
  return context;
}

static void close_pending(agc_vm *vm, agc_value context) {
  if (!agc_is(context, AGC_T_HANDLE)) return;
  agc_resource *handle = agc_as_handle(vm, context);
  agc_sync_take(vm);
  if (handle->closing && handle->native && !handle->holder) handle->close(vm, handle, NULL);
  agc_sync_drop(vm);
}

/* A half of a job. A kind whose halves change shared lists (stdin's waiters, a handle's FIFO, a service's state) is
   marked `locked`, and its halves run with rt->sync held; the others (a file read, the drain of a stream) run unlocked,
   so a megabyte of text is built beside the other schedulers. */
static agc_value run_half(agc_vm *vm, const agc_io_kind *kind, bool done, void *data, agc_value context) {
  agc_value (*half)(agc_vm *, void *, agc_value) = done ? kind->done : kind->expired;
  if (!kind->locked) return half(vm, data, context);
  agc_sync_take(vm);
  agc_value result = half(vm, data, context);
  agc_sync_drop(vm);
  return result;
}

static void discard(agc_vm *vm, agc_value result) {
  if (!agc_is(result, AGC_T_RESULT) || !agc_as_result(vm, result)->ok) return;
  agc_resource *r = agc_owned_of(vm, agc_as_result(vm, result)->value);
  if (!r || !r->native || r->holder || r->keep_detached) return;
  r->release(r->native);
  r->native = NULL;
  agc_unregister(vm, r);
}

/* A detached job (its task was cancelled) ends here, between turns: its
   result is dropped, its `expired` half never runs, so it never closes a
   task's handle, and the turn cost of `done` is not charged to the current
   task. The owner's reference goes at the end, as the task's does in agc_io_finish,
   but before `done` runs when `done` is called: a `done` that raises must not leak the job. It runs where the ready
   list is drained while one thread plays both roles, and on a scheduler (agc_io_service) once the loop is shared
   (docs/vm/16-architecture.md §16.9). A compute job whose work could not start ends through `done` too, as one whose
   work was skipped does (run_compute): that half knows the work did not run, and it gives back what the job holds
   (vm/ffi.c: the resources and the Native.Mutex lease of a compute call, which `drop` cannot reach off rt->sync). */
static void end_detached(agc_vm *vm, agc_resource *r) {
  job *j = r->native;
  if (atomic_load(&j->start_failed) && !j->compute) atomic_store(&j->dropping, true);
  if (!atomic_load(&j->dropping) && atomic_load(&j->busy)) {
    if (!atomic_load(&j->timer_fired) || !cancellable(j)) return;
    /* The cancel half runs on the I/O thread: at once while one thread plays both roles, else later, and then the job
       comes back through the ready list once it is dropping. */
    post(j, REQ_EXPIRE_CANCEL, on_io_thread(j->loop) ? 0 : 1);
    if (!atomic_load(&j->dropping)) return;
  }
  atomic_store(&j->ended, true);
  close_timer_of(j);
  /* Before the context's lock goes on, so no other call of the handle has taken input since the work. */
  if (j->give_back && j->data && !atomic_load(&j->start_failed)) j->give_back(j->data);
  agc_value context = take_context(vm, r);
  void *data = j->data;
  j->data = NULL;
  if (atomic_load(&j->start_failed))
    AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "start_failed job=%" PRIu64 " kind=%s detached", r->id, j->kind->name);
  if (atomic_load(&j->dropping)) {
    abandon_wait(j);
    /* `drop` runs on the I/O thread (§16.5), which owns what a service's data reaches; at N = 1 that is here. */
    if (data) call_on(j->loop, j->kind->drop, data);
    close_pending(vm, context);
    release(j);
  } else {
    job_trace trace = trace_of(r, j);
    release(j);
    int64_t cost = vm->task->turn_cost;
    agc_value result = run_half(vm, trace.kind, true, data, context);
    vm->task->turn_cost = cost;
    trace_finish(vm, &trace, true, result);
    discard(vm, result);
    close_pending(vm, context);
  }
  sweep_here(vm);
}

/* The I/O role queues the detached job for a scheduler and keeps its ready-list reference on it; the nudge comes after
   the unlock, so the scheduler that wakes finds the job. A job can be ready twice before a scheduler takes it (its
   timer fires, then its work ends): it is listed once, and false tells the caller to give back the second ready-list
   reference, since the one listing already holds one. The service reads the job's state when it runs, so it sees the
   second event too. */
static bool hand_to_scheduler(agc_vm *vm, job *j) {
  agc_loop *loop = vm->rt->loop;
  agc_sys_mutex_lock(&loop->service_lock);
  bool listed = j->in_service;
  if (!listed) {
    j->in_service = true;
    j->service_next = NULL;
    if (loop->service_tail)
      loop->service_tail->service_next = j;
    else
      loop->service = j;
    loop->service_tail = j;
  }
  agc_sys_mutex_unlock(&loop->service_lock);
  if (listed) return false;
  agc_runq_nudge(vm->rt->runq);
  return true;
}

/* Wakes the task of a job whose wait ended. Once the run is over no task is woken, whatever the job's kind (file,
   socket, process, compute): it would take a value after main returned, in the turn that a scheduler may still run
   before agc_runq_end, and a compute job that run_compute skipped has none. Its task stays parked with its job, as at
   any end of the run. The pool thread that skipped the work read rt->over before it posted the end that put the job on
   the ready list (or on loop->finished), so this load sees it. */
static void wake_owner(agc_vm *vm, agc_resource *r) {
  bool over = atomic_load_explicit(&vm->rt->over, memory_order_acquire);
  agc_task *t = over ? NULL : atomic_exchange(&r->task, NULL);
  if (t) agc_task_wake(vm, t, "job");
}

static void drain(agc_vm *vm) {
  agc_loop *loop = vm->rt->loop;
  size_t batch = 0;
  for (const job *k = loop->ready; k; k = k->ready_next) batch++;
  while (batch-- && loop->ready) {
    job *j = loop->ready;
    loop->ready = j->ready_next;
    if (!loop->ready) loop->ready_tail = NULL;
    j->ready_next = NULL;
    j->queued = false;
    if (!atomic_load(&j->ended) && j->res->native == j) {
      agc_resource *r = j->res;
      if (!atomic_load(&j->detached)) {
        wake_owner(vm, r);
      } else if (j->detach_seen) {
        /* A job whose DETACH request has not run yet is left alone: that request puts it back on this list. */
        if (loop->hand_off) {
          if (hand_to_scheduler(vm, j)) continue;
        } else {
          end_detached(vm, r);
        }
      }
    }
    drop_ref(j);
  }
}

/* A scheduler wakes the tasks of the direct compute jobs whose work ended, as the drain does for the others: into its
   own runnext slot first, so the task runs next on this core (wake_owner). A job
   whose task was detached goes to the I/O thread's ready list instead (READY), where its detached end starts as
   usual; detach_job may put it there too, which mark_ready makes one entry. The list's reference goes last. */
static bool end_finished(agc_vm *vm, agc_loop *loop) {
  bool ran = false;
  for (;;) {
    agc_sys_mutex_lock(&loop->service_lock);
    job *j = loop->finished;
    if (j) {
      loop->finished = j->finished_next;
      if (!loop->finished) loop->finished_tail = NULL;
      j->finished_next = NULL;
    }
    agc_sys_mutex_unlock(&loop->service_lock);
    if (!j) return ran;
    ran = true;
    if (!atomic_load(&j->ended) && j->res->native == j) {
      if (!atomic_load(&j->detached))
        wake_owner(vm, j->res);
      else
        post(j, REQ_READY, 0);
    }
    drop_direct(j);
  }
}

/* A scheduler runs the work that the I/O role left for it: the end of each detached job, with rt->sync held like the
   other endings of a task. Jobs leave the list one at a time, so a `done` that raises (agc_fail ends the run) leaves
   the rest on the list, where close_all gives their counts back. The ready-list reference goes back first, by a
   RELEASE request (only the I/O thread may drop a count to zero); the owner's reference keeps the job alive, and
   end_detached gives it back before `done`, so a `done` that raises leaks nothing. No task is current: a scratch task
   in GC memory takes the turn cost of `done`, which end_detached saves and restores, and it stays valid if `done`
   raises. Returns whether it ended any job. */
bool agc_io_service(agc_vm *vm) {
  agc_loop *loop = vm->rt->loop;
  if (!loop) return false;
  bool ran = end_finished(vm, loop);
  agc_task *saved = vm->task;
  agc_task *scratch = NULL;
  vm->service_saved = saved;
  vm->servicing = true;
  for (;;) {
    agc_sys_mutex_lock(&loop->service_lock);
    job *j = loop->service;
    if (j) {
      loop->service = j->service_next;
      if (!loop->service) loop->service_tail = NULL;
      j->service_next = NULL;
      j->in_service = false;
    }
    agc_sys_mutex_unlock(&loop->service_lock);
    if (!j) break;
    if (!scratch) vm->task = scratch = agc_alloc(sizeof(agc_task));
    ran = true;
    agc_sync_take(vm);
    bool live = !atomic_load(&j->ended) && j->res->native == j;
    /* A job that is not ended still has its owner's reference, so this release cannot free it; one that is ended may
       be freed by the I/O thread right after, so it is not read again. */
    release(j);
    if (live) end_detached(vm, j->res);
    agc_sync_drop(vm);
  }
  vm->task = saved;
  vm->servicing = false;
  vm->service_saved = NULL;
  return ran;
}

/* The failure target of a scheduler: a `done` half that raised inside agc_io_service left the scratch task current. */
void agc_io_service_reset(agc_vm *vm) {
  if (!vm->servicing) return;
  vm->task = vm->service_saved;
  vm->servicing = false;
  vm->service_saved = NULL;
}

/* Off once the schedulers have ended: the direct compute calls still running then end through the pool's inbox, as
   the loop's own, since the end of the run waits for them on this loop and no scheduler takes loop->finished any more
   (agc_io_service still empties it on this thread). */
void agc_io_hand_off(agc_vm *vm, bool on) {
  agc_loop *loop = vm->rt->loop;
  if (!loop) return;
  /* The main pool stays, so only the first call counts its direct items. */
  bool ended = !on && loop->hand_off;
  loop->hand_off = on;
  if (!on && loop->direct) {
    agc_compute_end_direct(loop->direct);
    loop->direct = NULL;
  }
  if (ended && loop->main) agc_compute_end_direct(loop->main);
}

void agc_io_wake(agc_vm *vm) {
  agc_loop *loop = vm->rt->loop;
  agc_inbox *inbox = loop ? loop->inbox : NULL;
  if (inbox) agc_inbox_wake(inbox);
}

void agc_io_wake_idle(void *vm) { agc_io_wake(vm); }

void agc_io_call(agc_vm *vm, void (*fn)(void *data), void *data) { call_on(loop_of(vm), fn, data); }

void agc_loop_call(agc_loop *loop, void (*fn)(void *data), void *data) { call_on(loop, fn, data); }

agc_loop *agc_io_loop(agc_vm *vm) { return loop_of(vm); }

struct uv_loop_s *agc_loop_uv(agc_loop *loop) {
  if (!on_io_thread(loop)) agc_internal_abort("a scheduler thread reached the libuv loop");
  return &loop->uv;
}

agc_loop *agc_loop_of_uv(struct uv_loop_s *uv) { return (agc_loop *)(void *)((char *)uv - offsetof(agc_loop, uv)); }

bool agc_io_here(agc_vm *vm) { return !vm->rt->loop || on_io_thread(vm->rt->loop); }

#if !defined(_WIN32)
#define STOP_SIGNALS 6
#define STOP_GRACE_SECONDS 3
#define RELAY_PAUSE_MS 1

static const int stop_signals[STOP_SIGNALS] = {SIGINT, SIGTERM, SIGHUP, SIGUSR1, SIGUSR2, SIGQUIT};

/* The OS number of each System.Signal variant, by AGC_SIGNAL_* index. */
static const int signal_numbers[AGC_SIGNAL_COUNT] = {SIGTERM, SIGINT,   SIGHUP,  SIGUSR1,
                                                     SIGUSR2, SIGWINCH, SIGQUIT, SIGKILL};

#define WINCH_BIT (1u << AGC_SIGNAL_WINCH)

/* The AGC_SIGNAL_* bit of an OS signal, 0 for one outside the enum. Async-signal-safe: the handler calls it. */
static unsigned signal_bit(int sig) {
  for (unsigned k = 0; k < AGC_SIGNAL_COUNT; k++)
    if (signal_numbers[k] == sig) return 1u << k;
  return 0;
}

/* The signals that only the loop's thread handles: the stop signals, and a terminal resize, when subscribed, so it
   interrupts no other thread. */
static sigset_t loop_signals(void) {
  sigset_t set;
  sigemptyset(&set);
  for (size_t k = 0; k < STOP_SIGNALS; k++) sigaddset(&set, stop_signals[k]);
  sigaddset(&set, SIGWINCH);
  return set;
}

void agc_io_block_stop(sigset_t *saved) {
  sigset_t block = loop_signals();
  pthread_sigmask(SIG_BLOCK, &block, saved);
}

/* A signal handler gets no context, so the stop state is the one
   process-wide variable. `held` is true until the children are stopped:
   till then a second signal is only recorded in `now`. */
_Static_assert(ATOMIC_INT_LOCK_FREE == 2 && ATOMIC_BOOL_LOCK_FREE == 2, "the stop state is read in a signal handler");

/* Dies by SIG now: the default action, raised in this thread with SIG unblocked here (the caller may have blocked
   it). A signal sent to the whole process may be taken later by another thread, and on macOS the _exit(128 + sig)
   that follows a call would then win. */
void agc_io_die_by(int sig) {
#if defined(__APPLE__)
  atomic_store(&stop_status()->dying, true);
#endif
  agc_tty_restore();
  /* Quit is the force stop of the VM (Ctrl-backslash): its end is _exit(131) without a core dump. */
  if (sig == SIGQUIT) _exit(128 + SIGQUIT);
  signal(sig, SIG_DFL);
  sigset_t one;
  sigemptyset(&one);
  sigaddset(&one, sig);
  pthread_sigmask(SIG_UNBLOCK, &one, NULL);
  raise(sig);
#if defined(__APPLE__)
  /* Only here when agc_io_relay_stop took the first one, in a look that began before `dying`. It takes no second. */
  raise(sig);
#endif
}

#if defined(__APPLE__)
/* macOS keeps no signal pending on the process. One that every thread blocks (the loop's thread does while its handler
   runs) stays on the first thread, which in UI mode never opens it. This thread waits for such a signal and sends it
   to the loop's thread, where it stays until that thread opens it. sigwait also takes what is pending on another
   thread, the loop's own too, so the pause lets that thread handle one before the next look, and no look begins once
   the process dies by a signal (agc_io_die_by). Two signals at once may count as one, but only when the second ends the
   run: sigwait then gives no signal (0) and the second is found by the next look. */
_Noreturn void agc_io_relay_stop(void *to) {
  agc_sys_thread loop = *(const agc_sys_thread *)to;
  sigset_t set = loop_signals();
  for (;;) {
    int sig = 0;
    if (!atomic_load(&stop_status()->dying) && sigwait(&set, &sig) == 0 && sig) (void)pthread_kill(loop, sig);
    agc_sys_sleep_ms(RELAY_PAUSE_MS);
  }
}
#endif

static void stop_overdue(uv_timer_t *timer) {
  (void)timer;
  int now = atomic_load(&stop_status()->now);
  if (now) agc_io_die_by(now);
}

/* The handler of the stop signals: async-signal-safe, so it only reads and writes the atomics of stop_status, calls
   getppid and uv_async_send (which libuv documents as async-signal-safe), or ends with _exit. A subscribed signal
   (System.subscribe) is only recorded in `pending` and wakes the loop, while no stop has begun and the driver, if any,
   lives (a driven VM whose driver is gone takes the stop path, PR_SET_PDEATHSIG's signal included). SIGWINCH, which
   only a subscription watches, never takes the stop path: one that comes after the stop began is dropped. */
static void stop_requested(int sig) {
  int saved = errno;
  bool orphan = stop_status()->driver && getppid() != stop_status()->driver;
  unsigned bit = signal_bit(sig);
  if (bit == WINCH_BIT) {
    if (stop_status()->wake && !atomic_load(&stop_status()->signal) && (atomic_load(&stop_status()->subscribed) & bit)) {
      atomic_fetch_or(&stop_status()->pending, bit);
      uv_async_send(stop_status()->wake);
    }
    errno = saved;
    return;
  }
  if (!orphan && stop_status()->wake && !atomic_load(&stop_status()->signal) &&
      (atomic_load(&stop_status()->subscribed) & bit)) {
    atomic_fetch_or(&stop_status()->pending, bit);
    uv_async_send(stop_status()->wake);
    errno = saved;
    return;
  }
  int none = 0;
  bool first = atomic_compare_exchange_strong(&stop_status()->signal, &none, sig);
  if (first && !orphan) {
    if (stop_status()->wake)
      uv_async_send(stop_status()->wake);
    else
      _exit(128 + sig);
  } else if (atomic_load(&stop_status()->held)) {
    none = 0;
    if (atomic_compare_exchange_strong(&stop_status()->now, &none, sig)) {
      if (stop_status()->wake)
        uv_async_send(stop_status()->wake);
      else
        _exit(128 + sig);
    }
  } else {
    none = 0;
    if (atomic_compare_exchange_strong(&stop_status()->now, &none, sig) && stop_status()->wake)
      uv_async_send(stop_status()->wake);
    else if (!stop_status()->wake)
      _exit(128 + sig);
  }
  errno = saved;
}

static void stop_woken(uv_async_t *wake) {
  agc_loop *loop = wake->data;
  int sig = atomic_load(&stop_status()->now);
  if (!sig) return;
  if (!atomic_load(&stop_status()->held) || !loop->stop_grace_init) {
    agc_io_die_by(sig);
    _exit(128 + sig);
  }
  if (uv_timer_start(&loop->stop_grace, stop_overdue, (uint64_t)STOP_GRACE_SECONDS * 1000, 0) != 0) {
    agc_io_die_by(sig);
    _exit(128 + sig);
  }
}

#if defined(__APPLE__)
static void stop_parent_check(uv_timer_t *timer) {
  (void)timer;
  if (stop_status()->driver <= 0 || getppid() == stop_status()->driver) return;
  int none = 0;
  if (atomic_compare_exchange_strong(&stop_status()->signal, &none, SIGTERM) && stop_status()->wake) uv_async_send(stop_status()->wake);
}
#endif

/* TSan before LLVM 21 keeps one saved signal mask per thread while it runs the handlers it held back. A second signal
   that lands as that begins is run from inside the first handler (at the end of uv_async_send's write), which saves
   "all blocked" over the saved mask, and the thread keeps every signal blocked from then on: the loop's thread takes
   no stop signal any more. So a TSan build opens the stop signals that were open at the first watch, before each poll
   and, for a mask lost between that and the poll, every REOPEN_MS while the loop sleeps. The first watch runs on the
   loop's thread, before any signal is handled: its mask is the one to keep. */
#if defined(AGC_TSAN)
#define REOPEN_MS 100

static sigset_t stop_open;
static bool stop_open_known;

static void reopen_stop(uv_prepare_t *prepare) {
  (void)prepare;
  pthread_sigmask(SIG_UNBLOCK, &stop_open, NULL);
}

static void reopen_tick(uv_timer_t *timer) {
  (void)timer;
  pthread_sigmask(SIG_UNBLOCK, &stop_open, NULL);
}

static void reopen_start(agc_loop *loop) {
  if (!stop_open_known) {
    sigset_t now;
    pthread_sigmask(SIG_BLOCK, NULL, &now);
    sigemptyset(&stop_open);
    for (size_t k = 0; k < STOP_SIGNALS; k++)
      if (!sigismember(&now, stop_signals[k])) sigaddset(&stop_open, stop_signals[k]);
    if (!sigismember(&now, SIGWINCH)) sigaddset(&stop_open, SIGWINCH);
    stop_open_known = true;
  }
  if (!loop->reopen_init && uv_prepare_init(&loop->uv, &loop->reopen) == 0) {
    loop->reopen_init = true;
    uv_prepare_start(&loop->reopen, reopen_stop);
    uv_unref((uv_handle_t *)&loop->reopen);
  }
  if (!loop->reopen_tick_init && uv_timer_init(&loop->uv, &loop->reopen_tick) == 0) {
    loop->reopen_tick_init = true;
    uv_timer_start(&loop->reopen_tick, reopen_tick, REOPEN_MS, REOPEN_MS);
    uv_unref((uv_handle_t *)&loop->reopen_tick);
  }
}

static void reopen_end(agc_loop *loop) {
  if (loop->reopen_init) uv_close((uv_handle_t *)&loop->reopen, NULL);
  if (loop->reopen_tick_init) uv_close((uv_handle_t *)&loop->reopen_tick, NULL);
  loop->reopen_init = loop->reopen_tick_init = false;
}
#else
static void reopen_start(agc_loop *loop) { (void)loop; }
static void reopen_end(agc_loop *loop) { (void)loop; }
#endif

/* The action of the stop signals (and of a subscribed SIGWINCH): the handler, with the stop signals blocked while it
   runs. */
static struct sigaction stop_action(void) {
  struct sigaction act;
  memset(&act, 0, sizeof act);
  act.sa_handler = stop_requested;
  sigemptyset(&act.sa_mask);
  for (size_t k = 0; k < STOP_SIGNALS; k++) sigaddset(&act.sa_mask, stop_signals[k]);
  return act;
}

void agc_io_watch_stop(agc_vm *vm, int64_t driver) {
  agc_loop *loop = new_loop(vm);
  if (loop && uv_async_init(&loop->uv, &loop->wake, stop_woken) == 0) {
    uv_unref((uv_handle_t *)&loop->wake);
    loop->wake.data = loop;
    stop_status()->wake = &loop->wake;
  }
  if (loop) reopen_start(loop);
  stop_status()->driver = (pid_t)driver;
  atomic_store(&stop_status()->held, true);
  if (loop && uv_timer_init(&loop->uv, &loop->stop_grace) == 0) {
    loop->stop_grace.data = loop;
    loop->stop_grace_init = true;
  }
#if defined(__APPLE__)
  if (loop && driver > 0 && uv_timer_init(&loop->uv, &loop->parent_check) == 0) {
    loop->parent_check_init = true;
    uv_timer_start(&loop->parent_check, stop_parent_check, 250, 250);
  }
#endif
  struct sigaction act = stop_action();
  unsigned ignored = 0;
  for (size_t k = 0; k < STOP_SIGNALS; k++) {
    struct sigaction now;
    if (sigaction(stop_signals[k], NULL, &now) != 0) continue;
    if (now.sa_handler == SIG_IGN)
      ignored |= signal_bit(stop_signals[k]);
    else
      sigaction(stop_signals[k], &act, NULL);
  }
  atomic_store(&stop_status()->ignored, ignored);
}

int agc_io_stop_signal(void) { return atomic_load(&stop_status()->signal); }

void agc_io_children_stopped(void) {
  atomic_store(&stop_status()->held, false);
  int now = atomic_load(&stop_status()->now);
  if (!now) return;
  agc_io_die_by(now);
  _exit(128 + now);
}

/* A thread other than the loop's (a scheduler) keeps the stop signals blocked: the loop's thread handles them. */
void agc_io_thread_signals(void) {
  sigset_t saved;
  agc_io_block_stop(&saved);
}

/* On the loop's thread: the wake handle keeps the loop alive while a signal is subscribed, so a run whose tasks all
   wait for a signal sleeps in the loop instead of reporting a stall; unreferenced otherwise, as before. */
static void keep_wake(void *data) {
  agc_loop *loop = data;
  if (stop_status()->wake != &loop->wake) return;
  if (atomic_load(&stop_status()->subscribed))
    uv_ref((uv_handle_t *)&loop->wake);
  else
    uv_unref((uv_handle_t *)&loop->wake);
}

/* A subscribed signal does not stop the run, so the system calls it interrupts restart (SA_RESTART): a blocking write
   of the FILE fallback goes on instead of failing with EINTR, and glibc empties a FILE's buffer on a failed write, so
   a retry of the rest would lose bytes. A signal that is not subscribed keeps no SA_RESTART: its EINTR still ends such
   a write at once on the stop path. Only a handler of ours is changed (an ignored signal has none). */
static void restart_subscribed(unsigned mask) {
  for (unsigned k = 0; k < AGC_SIGNAL_DELIVERED; k++) {
    struct sigaction now;
    if (k == AGC_SIGNAL_WINCH) continue;
    if (sigaction(signal_numbers[k], NULL, &now) != 0 || now.sa_handler != stop_requested) continue;
    int flags = (mask >> k) & 1u ? SA_RESTART : 0;
    if ((now.sa_flags & SA_RESTART) == flags) continue;
    now.sa_flags = (now.sa_flags & ~SA_RESTART) | flags;
    (void)sigaction(signal_numbers[k], &now, NULL);
  }
}

/* SIGWINCH has the handler of the stop signals only while it is subscribed; the action it had before (the default,
   nothing, unless an embedder set one) is kept at the subscribe and put back after. Under rt->sync, as its caller. */
static void watch_winch(bool on) {
  static struct sigaction before;
  if (!on) {
    (void)sigaction(SIGWINCH, &before, NULL);
    return;
  }
  struct sigaction act = stop_action();
  act.sa_flags = SA_RESTART;
  if (sigaction(SIGWINCH, &act, &before) != 0) {
    memset(&before, 0, sizeof before);
    before.sa_handler = SIG_DFL;
  }
}

/* Under rt->sync (the subscribe and the close of a signal channel), or on the one thread of the end of the run. A
   signal has SA_RESTART before it is subscribed and keeps it until it is not, so a subscribed signal never gives an
   EINTR. */
void agc_io_signals_set(agc_vm *vm, unsigned mask) {
  unsigned before = atomic_load(&stop_status()->subscribed);
  restart_subscribed(mask | before);
  atomic_store(&stop_status()->subscribed, mask);
  restart_subscribed(mask);
  if ((mask ^ before) & WINCH_BIT) watch_winch(mask & WINCH_BIT);
  if (vm->rt->loop) call_on(vm->rt->loop, keep_wake, vm->rt->loop);
}

/* A signal that a scheduler took from `pending` but that no channel wants any more (its last subscription ended in
   between): the handler's stop path, run from the scheduler (it only uses atomics and uv_async_send). */
void agc_io_signals_stop(unsigned index) {
  if (index < AGC_SIGNAL_COUNT && index != AGC_SIGNAL_WINCH) stop_requested(signal_numbers[index]);
}

unsigned agc_io_signals_supported(void) { return stop_status()->wake ? (1u << AGC_SIGNAL_DELIVERED) - 1 : 0; }

int agc_io_signal_number(unsigned index) { return index < AGC_SIGNAL_COUNT ? signal_numbers[index] : 0; }
#else
static const int stop_signal_numbers[] = {SIGINT, SIGBREAK, SIGHUP};

static void stop_force_exit(uv_timer_t *timer) {
  (void)timer;
  int sig = atomic_load(&stop_status()->now);
  if (sig) agc_exit_now((unsigned)(128 + sig));
}

static void stop_parent_check(uv_timer_t *timer) {
  agc_loop *loop = timer->data;
  if (!loop->driver) return;
  DWORD result = WaitForSingleObject(loop->driver, 0);
  if (result != WAIT_OBJECT_0) return;
  int none = 0;
  atomic_compare_exchange_strong(&stop_status()->signal, &none, SIGTERM);
  uv_timer_stop(timer);
}

static void stop_received(uv_signal_t *handle, int sig) {
  agc_loop *loop = handle->data;
  int none = 0;
  if (atomic_compare_exchange_strong(&stop_status()->signal, &none, sig)) return;
  if (!atomic_load(&stop_status()->held)) agc_exit_now((unsigned)(128 + sig));
  none = 0;
  if (atomic_compare_exchange_strong(&stop_status()->now, &none, sig) && loop->stop_grace_init)
    uv_timer_start(&loop->stop_grace, stop_force_exit, 3000, 0);
  else if (!loop->stop_grace_init)
    agc_exit_now((unsigned)(128 + sig));
}

/* Only Winch can be subscribed to on Windows (System.subscribe refuses the rest): Ctrl-C, Ctrl-Break and the console
   close keep the stop path. The numbers are Linux's, so 128 + System.signal_number gives the same exit codes
   everywhere. */
static const int signal_numbers[AGC_SIGNAL_COUNT] = {15, 2, 1, 10, 12, 28, 3, 9};

#define WINCH_BIT (1u << AGC_SIGNAL_WINCH)

/* No Windows event reports a resize in every console (a pseudo console sends none to libuv's watch), so while Winch is
   subscribed the loop reads the console's size every WINCH_POLL_MS, as Terminal.size does, and a size other than the
   last one is a Winch. */
#define WINCH_POLL_MS 250

static void winch_tick(uv_timer_t *timer) {
  agc_loop *loop = timer->data;
  int64_t rows = 0, cols = 0;
  if (agc_tty_size(&rows, &cols) != 0 || (rows == loop->winch_rows && cols == loop->winch_cols)) return;
  loop->winch_rows = rows;
  loop->winch_cols = cols;
  if (!atomic_load(&stop_status()->signal) && (atomic_load(&stop_status()->subscribed) & WINCH_BIT))
    atomic_fetch_or(&stop_status()->pending, WINCH_BIT);
}

/* A loop whose timer cannot be made leaves `winch` false, and System.subscribe refuses Winch. */
static void watch_winch(agc_loop *loop) {
  if (uv_timer_init(&loop->uv, &loop->winch) != 0) return;
  loop->winch.data = loop;
  loop->winch_init = true;
  atomic_store(&stop_status()->winch, true);
}

/* On the loop's thread: the poll runs, and keeps the loop alive, only while Winch is subscribed. */
static void keep_winch(void *data) {
  agc_loop *loop = data;
  if (!loop->winch_init) return;
  bool on = atomic_load(&stop_status()->subscribed) & WINCH_BIT;
  bool running = uv_is_active((uv_handle_t *)&loop->winch);
  if (on && !running) {
    loop->winch_rows = loop->winch_cols = 0;
    (void)agc_tty_size(&loop->winch_rows, &loop->winch_cols);
    uv_timer_start(&loop->winch, winch_tick, WINCH_POLL_MS, WINCH_POLL_MS);
  } else if (!on && running) {
    uv_timer_stop(&loop->winch);
  }
}

void agc_io_signals_set(agc_vm *vm, unsigned mask) {
  atomic_store(&stop_status()->subscribed, mask);
  if (vm->rt->loop) call_on(vm->rt->loop, keep_winch, vm->rt->loop);
}

void agc_io_watch_stop(agc_vm *vm, int64_t driver) {
  agc_loop *loop = new_loop(vm);
  if (!loop) return;
  atomic_store(&stop_status()->signal, 0);
  atomic_store(&stop_status()->now, 0);
  atomic_store(&stop_status()->held, true);
  loop->stop_signal_count = 0;
  for (size_t k = 0; k < sizeof stop_signal_numbers / sizeof stop_signal_numbers[0]; k++) {
    uv_signal_t *handle = &loop->stop_signals[k];
    if (uv_signal_init(&loop->uv, handle) != 0) break;
    handle->data = loop;
    if (uv_signal_start(handle, stop_received, stop_signal_numbers[k]) != 0) {
      uv_close((uv_handle_t *)handle, NULL);
      break;
    }
    loop->stop_signal_count++;
  }
  if (uv_timer_init(&loop->uv, &loop->stop_grace) == 0) {
    loop->stop_grace.data = loop;
    loop->stop_grace_init = true;
  }
  watch_winch(loop);
  if (driver > 0) {
    loop->driver = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)driver);
    if (!loop->driver) atomic_store(&stop_status()->signal, SIGTERM);
    if (loop->driver && uv_timer_init(&loop->uv, &loop->parent_check) == 0) {
      loop->parent_check.data = loop;
      loop->parent_check_init = true;
      uv_timer_start(&loop->parent_check, stop_parent_check, 250, 250);
    }
  }
}

int agc_io_stop_signal(void) { return atomic_load(&stop_status()->signal); }

void agc_io_children_stopped(void) {
  atomic_store(&stop_status()->held, false);
  int sig = atomic_load(&stop_status()->now);
  if (sig) agc_exit_now((unsigned)(128 + sig));
}

/* Windows has no signal mask: a console control event is handled where libuv delivers it. */
void agc_io_thread_signals(void) {}

void agc_io_signals_stop(unsigned index) { (void)index; }

unsigned agc_io_signals_supported(void) { return atomic_load(&stop_status()->winch) ? WINCH_BIT : 0; }

int agc_io_signal_number(unsigned index) { return index < AGC_SIGNAL_COUNT ? signal_numbers[index] : 0; }
#endif

bool agc_io_signals_pending(void) { return atomic_load_explicit(&stop_status()->pending, memory_order_relaxed) != 0; }

unsigned agc_io_signals_take(void) { return atomic_exchange(&stop_status()->pending, 0); }

unsigned agc_io_signals_ignored(void) { return atomic_load(&stop_status()->ignored); }

void agc_io_signals_end(agc_vm *vm) {
  agc_io_signals_set(vm, 0);
  atomic_store(&stop_status()->pending, 0);
}

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
static void poll_ready(uv_poll_t *handle, int status, int events) {
  (void)events;
  agc_poller *p = (agc_poller *)(void *)handle;
  p->ready(p->data, status);
}

static void poller_closed(uv_handle_t *handle) {
  agc_poller *p = handle->data;
  agc_poll_close(p->fd);
  free(p);
}

#ifdef __APPLE__
static void poll_tick(uv_timer_t *timer) {
  agc_poller *p = timer->data;
  struct pollfd fd = {.fd = p->fd, .events = p->writing ? POLLOUT : POLLIN};
  int rc = poll(&fd, 1, 0);
  if (rc < 0 && errno != EINTR) p->ready(p->data, -errno);
  else if (rc > 0 || (rc == 0 && p->named))
    p->ready(p->data, fd.revents & POLLNVAL ? UV_EBADF : 0);
}
#endif

#if defined(__linux__) || defined(__APPLE__)
int agc_fd_reopen(int fd, int access) {
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0) return -1;
  int given = flags & O_ACCMODE, wanted = access & O_ACCMODE;
  if ((given == O_RDONLY && wanted != O_RDONLY) || (given == O_WRONLY && wanted != O_WRONLY)) {
    errno = EBADF;
    return -1;
  }
#ifdef __APPLE__
  struct stat info;
  if (fstat(fd, &info) != 0) return -1;
  if (S_ISFIFO(info.st_mode)) return fcntl(fd, F_DUPFD_CLOEXEC, 3);
  char path[1024];
  if (fcntl(fd, F_GETPATH, path) != 0) return -1;
#else
  char path[32];
  snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
#endif
  return open(path, access | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
}
#endif

/* The libuv half of an open, on the loop's thread. 0 or a libuv error. PROBE: a named FIFO on macOS also reports
   ready when poll(2) says nothing, so a file stream reads its end (kqueue misses it); a plain wait leaves it off. */
static int poller_init(agc_poller *p, bool probe) {
  int rc;
#ifdef __APPLE__
  struct stat info;
  p->timed = fstat(p->fd, &info) == 0 && S_ISFIFO(info.st_mode);
  if (p->timed) {
    char path[1024];
    p->named = probe && fcntl(p->fd, F_GETPATH, path) == 0;
    rc = uv_timer_init(&p->loop->uv, &p->timer);
    p->timer.data = p;
  } else
#else
  (void)probe;
#endif
  {
    /* On Unix the same as uv_poll_init; on Windows only a socket can be polled. */
    rc = uv_poll_init_socket(&p->loop->uv, &p->handle, (uv_os_sock_t)(uintptr_t)(unsigned)p->fd);
    p->handle.data = p;
  }
  return rc;
}

static void poller_unmade(uv_handle_t *handle) { free(handle->data); }

/* Only on the loop's thread, so that its caller learns of a failure at once (a failed open returns NULL with ERR set)
   and can fall back: a file's `more` step, the stdin poller set up before the schedulers start, and the standard
   streams at launch. */
static agc_poller *poller_open(agc_vm *vm, int fd, bool probe, int *err) {
  agc_loop *loop = loop_of(vm);
  if (!on_io_thread(loop)) agc_internal_abort("a scheduler thread opened a poller");
  agc_poller *p = calloc(1, sizeof(agc_poller));
  if (!p) agc_out_of_memory();
  p->fd = fd;
  p->given = -1;
  p->loop = loop;
  int rc = poller_init(p, probe);
  if (rc != 0) {
    *err = -rc;
    /* libuv's Windows init can fail after it has put the handle in the loop: close it there, and leave the descriptor
       to the caller. libuv's Unix init fails before that. */
    if (p->handle.type == UV_POLL) {
      uv_close((uv_handle_t *)&p->handle, poller_unmade);
      return NULL;
    }
    free(p);
    return NULL;
  }
  return p;
}

agc_poller *agc_poller_open(agc_vm *vm, int fd, int *err) { return poller_open(vm, fd, true, err); }

/* Where a descriptor takes one wait at a time (agc_poll_one_wait), the poller of the wait on GIVEN that polls now, or
   the end of loop->waits. On Windows libuv's fast poll of a socket is exclusive and a duplicate shares the endpoint of
   the socket: two live polls of one socket would cancel each other in a loop. */
static agc_poller **wait_of(agc_loop *loop, int given) {
  agc_poller **at = &loop->waits;
  while (*at && (*at)->given != given) at = &(*at)->next_wait;
  return at;
}

/* The poll of P stopped: its descriptor can be waited on again. */
static void wait_ended(agc_poller *p) {
  if (!p->waiting) return;
  agc_poller **at = &p->loop->waits;
  while (*at != p) at = &(*at)->next_wait;
  *at = p->next_wait;
  p->waiting = false;
}

/* The poller polls a copy of FD from the OS side (agc_poll_copy_open), which it owns, so the native code keeps FD. A
   second wait on a descriptor that takes one wait at a time while one polls is refused (EBUSY). ERR is libuv's code
   negated. */
agc_poller *agc_poller_open_copy(agc_vm *vm, int fd, int *err) {
  agc_loop *loop = loop_of(vm);
  if (!on_io_thread(loop)) agc_internal_abort("a scheduler thread opened a poller");
  if (agc_poll_one_wait() && *wait_of(loop, fd)) {
    *err = -UV_EBUSY;
    return NULL;
  }
  agc_poll_copy copy;
  int rc = agc_poll_copy_open(fd, &copy);
  if (rc != 0) {
    *err = -rc;
    return NULL;
  }
  agc_poller *p = poller_open(vm, copy.fd, false, err);
  agc_poll_copied(&copy);
  if (!p) {
    agc_poll_close(copy.fd);
    return NULL;
  }
  p->given = fd;
  return p;
}

static void poller_start(agc_poller *p, bool writing, void (*ready)(void *data, int status), void *data) {
  p->ready = ready;
  p->data = data;
  if (p->given >= 0 && !p->waiting && agc_poll_one_wait()) {
    /* Unreachable today: ffi.c starts each wait once, and agc_poller_open_copy already refused a busy socket. A caller
       that restarts a paused poller must read STATUS, as wait_ready in ffi.c does not. */
    if (*wait_of(p->loop, p->given)) {
      ready(data, UV_EBUSY);
      return;
    }
    p->waiting = true;
    p->next_wait = p->loop->waits;
    p->loop->waits = p;
  }
#ifdef __APPLE__
  if (p->timed) {
    p->writing = writing;
    if (uv_timer_start(&p->timer, poll_tick, 0, 1) != 0) ready(data, UV_EBADF);
    return;
  }
#endif
  if (uv_poll_start(&p->handle, writing ? UV_WRITABLE : UV_READABLE, poll_ready) != 0) ready(data, UV_EBADF);
}

static void poller_wait_run(void *data) {
  poller_wait_call *c = data;
  poller_start(c->p, c->writing, c->ready, c->data);
  free(c);
}

/* READY runs on the loop's thread. */
void agc_poller_wait(agc_poller *p, bool writing, void (*ready)(void *data, int status), void *data) {
  if (on_io_thread(p->loop)) {
    poller_start(p, writing, ready, data);
    return;
  }
  poller_wait_call *c = malloc(sizeof *c);
  if (!c) agc_out_of_memory();
  *c = (poller_wait_call){p, writing, ready, data};
  call_on(p->loop, poller_wait_run, c);
}

static void poller_pause_run(void *data) {
  agc_poller *p = data;
  wait_ended(p);
#ifdef __APPLE__
  if (p->timed) {
    uv_timer_stop(&p->timer);
    return;
  }
#endif
  uv_poll_stop(&p->handle);
}

/* From a scheduler the pause is a request: a callback of the wait may still run until it is handled. A caller that
   frees what the callback reads must have the wait stopped on the loop's thread (the kind's `pause` or `cancel`). */
void agc_poller_pause(agc_poller *p) { call_on(p->loop, poller_pause_run, p); }

static void poller_close_run(void *data) {
  agc_poller *p = data;
  wait_ended(p);
#ifdef __APPLE__
  if (p->timed) {
    uv_close((uv_handle_t *)&p->timer, poller_closed);
    return;
  }
#endif
  uv_close((uv_handle_t *)&p->handle, poller_closed);
}

void agc_poller_close(agc_poller *p) { call_on(p->loop, poller_close_run, p); }
#endif

bool agc_io_init(void) {
#ifdef __linux__
  if (getenv("UV_USE_IO_URING")) return false;
  setenv("UV_USE_IO_URING", "0", 1);
  return true;
#else
  return false;
#endif
}

const char *agc_uv_version(void) { return uv_version_string(); }

/* From here on the loop belongs to the calling thread, and a request posted by another thread goes through the inbox
   (§16.4). Call it on the thread that will run the loop, before a second thread posts anything. The inbox keeps the
   loop alive while KEEP is true, so an idle I/O thread blocks in the loop (§10.2.3). False when libuv cannot make it. */
bool agc_io_share(agc_vm *vm, bool keep) {
  agc_loop *loop = loop_of(vm);
  if (!loop->inbox) {
    loop->inbox = agc_inbox_open(&loop->uv, run_inbox, loop);
    if (!loop->inbox) return false;
    loop->owner = agc_sys_thread_self();
    loop->shared = true;
    loop->hand_off = true;
    /* The compute pool exists before the schedulers, so they give it their compute calls themselves (start_direct). A
       pool that cannot be made now is made by the first START, and those calls go through this thread. */
    if (open_compute(loop)) loop->direct = loop->compute;
  }
  agc_inbox_keep(loop->inbox, keep);
  return true;
}

agc_compute *agc_io_open_main(agc_vm *vm) {
  agc_loop *loop = new_loop(vm);
  if (loop) loop->main = agc_compute_open_external(&loop->uv, main_finished, compute_ended);
  return loop ? loop->main : NULL;
}

static void quit_main(void *pool) { agc_compute_quit(pool); }

void agc_io_quit_main(agc_vm *vm) {
  if (!vm->rt->loop || !vm->rt->loop->main) return;
  uint64_t limit = vm->rt->flush_timeout > 1000 ? (uint64_t)vm->rt->flush_timeout : 1000;
  (void)agc_io_run_aside(vm, quit_main, vm->rt->loop->main, agc_clock_ms() + limit);
}

void agc_io_wake_main(agc_vm *vm) {
  vm->wake_owed = vm->sync_depth != 0;
  if (!vm->wake_owed) agc_compute_wake(vm->rt->loop->main);
}

bool agc_io_main_here(const agc_vm *vm) { return agc_compute_serving(vm->rt->loop->main); }

agc_attach_result agc_io_main_attach(const agc_vm *vm, void (*wake)(void *ctx), void (*quit)(void *ctx), void *ctx) {
  return agc_compute_attach(vm->rt->loop->main, wake, quit, ctx);
}

bool agc_io_main_drain(const agc_vm *vm) { return agc_compute_drain(vm->rt->loop->main); }

bool agc_io_main_attached(const agc_vm *vm) {
  return vm->rt->loop && vm->rt->loop->main && agc_compute_attached(vm->rt->loop->main);
}

/* The libuv loop for code on the I/O thread (agc_loop_uv aborts on any other thread, since only the I/O thread may
   call libuv). */
struct uv_loop_s *agc_io_uv(agc_vm *vm) { return agc_loop_uv(loop_of(vm)); }

/* The pool that a scheduler gives J to itself, or NULL. */
static agc_compute *direct_pool(const job *j) { return j->main ? j->loop->main : j->loop->direct; }

/* A compute job of a scheduler thread goes to the pool from that thread, with no START (docs/vm/16-architecture.md
   §16.9, "Compute pool"): its wait piece's reference travels with the item, and compute_ended ends the wait on the
   pool thread. The rest of a START has nothing to do for it: a compute job has no timer and no wait on the loop. The
   builtin that starts it holds rt->sync, so the job waits in vm->direct for the end of the turn (agc_io_submit_direct);
   the owner cannot end it before, since it ends a job only at its next turn or from that turn's end. A free
   (agc_io_main_always) has no owner and may start outside a turn, so it does not wait. */
static bool start_direct(agc_vm *vm, agc_loop *loop, job *j) {
  if (!j->compute || !direct_pool(j) || on_io_thread(loop)) return false;
  if (atomic_load_explicit(&loop->vm->rt->over, memory_order_acquire)) return false;
  agc_io_submit_direct(vm);
  j->direct = true;
  vm->direct = j;
  if (j->always) agc_io_submit_direct(vm);
  return true;
}

/* A job made once the run is over, or that the pool refuses, takes the START, which drops it or fails it as before.
   Its `direct` mark goes first: nothing else has seen the job yet. */
void agc_io_submit_direct(agc_vm *vm) {
  job *j = vm->direct;
  if (!j) return;
  vm->direct = NULL;
  /* Once it is given, J is not read: it may have ended. */
  bool main = j->main;
  if (!atomic_load_explicit(&vm->rt->over, memory_order_acquire) &&
      agc_compute_submit_direct(direct_pool(j), run_compute, j)) {
    if (main) agc_io_wake_main(vm);
    return;
  }
  j->direct = false;
  post(j, REQ_START, -1);
}

/* agc_task_parking refuses a wait in a callback of native code: DATA is dropped before that refusal, on this thread
   for the reason job_refused gives. */
static void job_parking(agc_vm *vm, const agc_io_kind *kind, void *data) {
  if (vm->task->callbacks) {
    if (data) kind->drop(data);
    agc_task_refuse_wait(vm);
  }
  agc_task_parking(vm);
}

/* Returns the job without reading r->native after the START is posted: a detached job may be swept by then. */
static job *start_job(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context, int64_t timeout_ms,
                      const agc_task *task, agc_more_fn more, unsigned flags, void (*give_back)(void *data)) {
  if (kind->work && kind->cancel && !more) job_refused(vm, kind, data, "a pool job cannot have a cancel half");
  /* A plain deadline is a task timer (vm/timers.c), not a job. */
  if (!kind->work && !kind->external) job_refused(vm, kind, data, "a job needs pool work or a wait");
  agc_loop *loop = new_loop(vm);
  if (!loop) job_refused(vm, kind, data, "cannot start the event loop");
  job *j = calloc(1, sizeof(job));
  if (!j) agc_out_of_memory();
  j->kind = kind;
  j->data = data;
  j->more = more;
  j->give_back = give_back;
  j->loop = loop;
  /* The holders (§16.5): the owner and the wait piece. The timer is no holder: it never touches `data`, and sweep waits
     for its close. */
  atomic_init(&j->refs, 2);
  atomic_init(&j->outcome, AGC_JOB_PENDING);
  atomic_init(&j->detached, task == NULL);
  atomic_init(&j->busy, true);
  atomic_init(&j->ended, false);
  atomic_init(&j->start_failed, false);
  atomic_init(&j->timer_fired, false);
  atomic_init(&j->dropping, false);
  atomic_init(&j->on_loop, false);
  j->detach_seen = task == NULL;
  j->flush = (flags & AGC_JOB_FLUSH) != 0;
  j->compute = (flags & AGC_JOB_COMPUTE) != 0;
  j->main = (flags & AGC_JOB_MAIN) != 0;
  j->always = (flags & AGC_JOB_ALWAYS) != 0;
  j->timed = timeout_ms >= 0;
  agc_resource *r = agc_register(vm, j, NULL);
  r->kind = AGC_RESOURCE_JOB;
  r->context = agc_escape(context);
  j->res = r;
  const agc_trace *tr = &vm->rt->trace;
  if (!(flags & AGC_JOB_QUIET) && AGC_TRACE_ON(tr, AGC_TRACE_IO)) {
    j->started_ns = agc_trace_now();
    AGC_TRACE(tr, AGC_TRACE_IO, "start job=%" PRIu64 " kind=%s task=%" PRIu64 " timeout_ms=%" PRId64, r->id,
              kind->name, task ? task->id : 0, timeout_ms);
  }
  /* Everything the I/O thread may read is set before the start request is posted: once it has the request, the job
     may finish at any moment, and its completion wakes the task that r->task names, or ends the detached job (§16.11). */
  if (task) {
    r->task = vm->task;
    vm->task->parked = r;
  }
  if (agc_is(context, AGC_T_HANDLE)) {
    /* A handle's holder and next_owner change under rt->sync, like its waiters. */
    agc_sync_assert(vm);
    agc_as_handle(vm, context)->holder = r;
  }
  if (!start_direct(vm, loop, j)) post(j, REQ_START, timeout_ms);
  return j;
}

/* The job is the wait of the task, so the task is marked PARKING before the job exists: the job's completion is
   the wake (§10.2.3). */
agc_io_job *agc_io_start_then(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context, int64_t timeout_ms,
                              agc_more_fn more) {
  return agc_io_start_flags(vm, kind, data, context, timeout_ms, more, 0);
}

agc_io_job *agc_io_start_flags(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context, int64_t timeout_ms,
                               agc_more_fn more, unsigned flags) {
  return agc_io_start_give_back(vm, kind, data, context, timeout_ms, more, flags, NULL);
}

// cchecker: ignore CC-OWN-LEAK: job_parking drops data before agc_task_parking could refuse the wait
agc_io_job *agc_io_start_give_back(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context,
                                   int64_t timeout_ms, agc_more_fn more, unsigned flags, void (*give_back)(void *data)) {
  job_parking(vm, kind, data);
  job *j = start_job(vm, kind, data, context, timeout_ms, vm->task, more, flags, give_back);
  agc_task_park(vm, false);
  return j;
}

agc_io_job *agc_io_start(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context, int64_t timeout_ms) {
  return agc_io_start_then(vm, kind, data, context, timeout_ms, NULL);
}

agc_io_job *agc_io_detached(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context, unsigned flags) {
  return start_job(vm, kind, data, context, -1, NULL, NULL, flags, NULL);
}

// cchecker: ignore CC-OWN-LEAK: job_parking drops data before agc_task_parking could refuse the wait
static job *start_compute(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context, unsigned flags) {
  if (!kind->work || kind->external || kind->cancel || agc_is(context, AGC_T_HANDLE))
    job_refused(vm, kind, data, "a compute job needs pool work and nothing else");
  job_parking(vm, kind, data);
  job *j = start_job(vm, kind, data, context, -1, vm->task, NULL, AGC_JOB_COMPUTE | flags, NULL);
  agc_task_park(vm, false);
  return j;
}

agc_io_job *agc_io_compute(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context) {
  return start_compute(vm, kind, data, context, 0);
}

agc_io_job *agc_io_main(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context) {
  if (!vm->rt->loop || !vm->rt->loop->main)
    job_refused(vm, kind, data, "invalid bytecode: a main call in a run without a main pool");
  return start_compute(vm, kind, data, context, AGC_JOB_MAIN);
}

void agc_io_main_always(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context) {
  (void)start_job(vm, kind, data, context, -1, NULL, NULL, AGC_JOB_COMPUTE | AGC_JOB_MAIN | AGC_JOB_ALWAYS, NULL);
}

/* A wait on the loop is over (a service callback): a pool job's work is not, so it is not ended from here. */
void agc_io_ready(agc_io_job *j) {
  if (j->kind->work && !atomic_load(&j->on_loop)) return;
  if (!on_io_thread(j->loop)) {
    post(j, REQ_WAIT_DONE, 0);
    return;
  }
  end_wait(j, AGC_JOB_DONE);
}

/* The handles that watch for the end of the run (the stop signals on Windows, the driver there and on macOS) stay
   referenced, so that the poll between two turns runs the loop and sees them. Only a stall check leaves them out. */
static void keep_stop_watch(agc_loop *loop, bool keep) {
  void (*count)(uv_handle_t *handle) = keep ? uv_ref : uv_unref;
#if defined(_WIN32)
  for (size_t k = 0; k < loop->stop_signal_count; k++) count((uv_handle_t *)&loop->stop_signals[k]);
#endif
#if defined(_WIN32) || defined(__APPLE__)
  if (loop->parent_check_init) count((uv_handle_t *)&loop->parent_check);
#endif
  (void)loop;
  (void)count;
}

/* Whether the loop has anything that can still wake a task. */
static bool work_alive(agc_loop *loop) {
  keep_stop_watch(loop, false);
  bool alive = uv_loop_alive(&loop->uv);
  keep_stop_watch(loop, true);
  return alive;
}

/* With no work alive a waiting poll does not block. It still runs a loop that the stop watch keeps alive, so a stop
   signal that has come goes before the stall. */
bool agc_io_poll(agc_vm *vm, bool wait) {
  agc_loop *loop = vm->rt->loop;
  if (!loop) return false;
  if (loop->inbox) (void)agc_inbox_run(loop->inbox);
  bool alive = uv_loop_alive(&loop->uv);
  bool working = wait ? work_alive(loop) : alive;
  if (alive) {
    const agc_trace *tr = &vm->rt->trace;
    uint64_t before = AGC_TRACE_ON(tr, AGC_TRACE_IO) ? agc_trace_now() : 0;
    bool once = wait && working && !loop->ready;
    uv_run(&loop->uv, once ? UV_RUN_ONCE : UV_RUN_NOWAIT);
    if (once || loop->ready)
      AGC_TRACE(tr, AGC_TRACE_IO, "poll mode=%s us=%" PRIu64, once ? "once" : "nowait",
                (agc_trace_now() - before) / 1000u);
  }
  if (!working && !loop->ready) return false;
  drain(vm);
  return true;
}

static void bound_tick(uv_timer_t *timer) { (void)timer; }

/* Runs the loop once, for at most MS milliseconds. One timer, made on first use and closed with the loop, bounds the
   wait. The flush at the end of the run, the last writes after a stop signal and the native close all wait with it. */
static void run_bounded(agc_loop *loop, uint64_t ms) {
  if (!loop->bound_init) {
    if (uv_timer_init(&loop->uv, &loop->bound) != 0) {
      uv_run(&loop->uv, UV_RUN_NOWAIT);
      return;
    }
    loop->bound_init = true;
  }
  uv_update_time(&loop->uv);
  uv_timer_start(&loop->bound, bound_tick, ms, 0);
  uv_run(&loop->uv, UV_RUN_ONCE);
  uv_timer_stop(&loop->bound);
}

static void release_bound(agc_loop *loop) {
  if (!loop->bound_init) return;
  uv_close((uv_handle_t *)&loop->bound, NULL);
  loop->bound_init = false;
}

/* A loop with nothing alive is run only when ALIVE_REQUIRED is false: the idle step of a scheduler with an armed timer
   waits for its deadline, alive or not, because the timer is work that will come (docs/vm/16-architecture.md §16.9,
   "Timers"). A job that becomes ready or a stop signal ends the wait sooner. */
bool agc_io_run_for(agc_vm *vm, uint64_t ms, bool alive_required) {
  agc_loop *loop = loop_of(vm);
  assert(on_io_thread(loop));
  if (loop->inbox) (void)agc_inbox_run(loop->inbox);
  /* The bound timer is stopped between runs, so it does not make a loop with nothing else in it look alive. */
  bool go = !alive_required || uv_loop_alive(&loop->uv);
  if (go && (loop->ready || ms == 0))
    uv_run(&loop->uv, UV_RUN_NOWAIT);
  else if (go)
    run_bounded(loop, ms);
  drain(vm);
  return go;
}

/* The loop run happens inside a turn: the drain may end detached jobs, whose done halves must not see the waiting
   task (agc_own would give it their resources, a compute call would take its value) or its young window (a shared
   handle or value they store must outlive the task's chunks). So, as in agc_io_service, a scratch task is current, no
   turn is, agc_young_current is NULL, and a done half that raises ends the run through the scheduler's failure
   target, which gives the task back (agc_io_service_reset) and restores the run's outer young window
   (agc_vm_run's agc_young_leave, NULL here, not the waiting task's window; safe because the run ends and never
   resumes the task). */
void agc_io_pause(agc_vm *vm, uint64_t ms) {
  if (!agc_io_here(vm)) {
    agc_sys_sleep_ms(1);
    return;
  }
  agc_task *saved = vm->task;
  agc_catch_buf *jit_catch = vm->jit_catch;
  bool in_turn = vm->in_turn, in_code = vm->in_code;
  vm->service_saved = saved;
  vm->servicing = true;
  vm->task = agc_alloc(sizeof(agc_task));
  vm->jit_catch = NULL;
  vm->in_code = false;
  vm->in_turn = false;
  agc_young *outer_young = agc_young_enter(NULL);
  (void)agc_io_run_for(vm, ms, true);
  agc_young_leave(outer_young);
  vm->in_turn = in_turn;
  vm->in_code = in_code;
  vm->jit_catch = jit_catch;
  vm->task = saved;
  vm->servicing = false;
  vm->service_saved = NULL;
}

static bool call_ended(void *pool) { return agc_compute_ended(pool); }

bool agc_io_compute_ended(agc_vm *vm) {
  agc_loop *loop = vm->rt->loop;
  agc_compute *pool = loop ? atomic_load_explicit(&loop->compute, memory_order_relaxed) : NULL;
  return pool && agc_compute_ended(pool);
}

/* While the spin watches the pool, its end sends no wake (agc_compute_watch); one posted after the watch is off
   wakes the loop, and the uv_run that follows finds the inbox empty. The queue's spin is set up at the first such
   spin, so a run with no compute call pays nothing for it. The level goes up for an end the spin caught, down for a
   spin that missed after one that missed too (a long call in flight would otherwise keep the longest spin at every
   idle wake), and compute_finished settles a single miss. A caught end clears the miss, so it is counted once. */
bool agc_io_compute_spin(agc_vm *vm) {
  agc_loop *loop = vm->rt->loop;
  agc_compute *pool = loop ? atomic_load_explicit(&loop->compute, memory_order_relaxed) : NULL;
  if (!pool || loop->inbox || !agc_compute_running(pool)) return false;
  if (!loop->spin_set) {
    loop->spin_set = true;
    loop->spin_off = agc_sys_parallelism() <= 1;
    if (!loop->spin_off) agc_runq_spin_setup(vm->rt->runq, 1, AGC_SPIN_BUDGET_NS);
  }
  if (loop->spin_off) return false;
  agc_compute_watch(pool, true);
  bool caught = agc_runq_spin_until(vm->rt->runq, vm->spin_level, call_ended, pool);
  agc_compute_watch(pool, false);
  /* An end posted while the watch was on woke nobody: it is taken here, as a caught one. */
  if (!caught && agc_compute_ended(pool)) caught = true;
  if (!caught) {
    if (loop->spin_missed) agc_runq_adapt(&vm->spin_level, false);
    loop->spin_missed = agc_sys_hrtime_ns();
    return false;
  }
  agc_runq_adapt(&vm->spin_level, true);
  loop->spin_missed = 0;
  (void)agc_compute_deliver(pool);
  drain(vm);
  return true;
}

/* The stall check of the I/O thread (docs/vm/16-architecture.md §16.9, "Stall"). Every scheduler waits in an empty
   queue (agc_runq_quiet), so none can make work; then the only producer left is this thread, and the run has stalled
   when this thread has nothing either: no request in the inbox, no ready job, no armed task timer, and nothing alive on
   the loop but the inbox's own handle and the stop watch. The epoch is read again last: a scheduler that woke in between
   ends the check. */
static bool stalled(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  agc_loop *loop = rt->loop;
  uint64_t epoch;
  if (!agc_runq_quiet(rt->runq, &epoch)) return false;
  if (agc_inbox_run(loop->inbox) || loop->ready) return false;
  /* A direct compute call keeps no handle alive: the pool counts them, and drops the count only after the nudge. */
  if (loop->direct && agc_compute_direct_busy(loop->direct)) return false;
  if (loop->main && agc_compute_direct_busy(loop->main)) return false;
  if (agc_timers_armed(vm)) return false;
  agc_inbox_keep(loop->inbox, false);
  bool alive = work_alive(loop);
  agc_inbox_keep(loop->inbox, true);
  return !alive && agc_runq_still_quiet(rt->runq, epoch);
}

/* The I/O thread of a run with several schedulers: the requests, one loop step (the kept inbox makes it block when
   there is nothing to do), and the drain, which wakes tasks and hands detached jobs to the schedulers. It ends the run
   itself on a stop signal or a stall, and returns once the run is over (agc_run_over wakes it). A failure of its own
   (agc_fail in sweep) ends the run too. */
static __attribute__((noinline)) void io_serve(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  agc_loop *loop = rt->loop;
  if (AGC_CATCH(vm->fail) != 0) {
    agc_sync_reset(vm);
    agc_run_over_untasked(vm);
    return;
  }
  while (!atomic_load_explicit(&rt->over, memory_order_acquire)) {
    (void)agc_inbox_run(loop->inbox);
    /* Clear stale startup and drain pointers before uv__io_poll opens its uninitialized event array for the wait. */
    if (!loop->ready) agc_gc_clear_stack(AGC_CLEAR_POLL);
    uv_run(&loop->uv, loop->ready ? UV_RUN_NOWAIT : UV_RUN_ONCE);
    drain(vm);
    /* A subscribed signal is delivered by a scheduler between turns (agc_signals_deliver): the nudge wakes one that
       sleeps, which then passes its stop check. */
    if (agc_io_signals_pending()) agc_runq_nudge(rt->runq);
    int sig = agc_io_stop_signal();
    if (sig) {
      AGC_TRACE(&rt->trace, AGC_TRACE_SCHED, "stop signal=%d", sig);
      vm->outcome->kind = AGC_EXITED;
      vm->outcome->exit_code = 128 + sig;
      agc_run_over_untasked(vm);
    } else if (stalled(vm)) {
      agc_run_stall(vm);
    }
  }
}

void agc_io_serve(agc_vm *vm) {
  agc_gc_clear_stack(AGC_CLEAR_POLL);
  io_serve(vm);
}

/* Preserve errno: tracing is observational and must not change the error of the operation it records. */
uint64_t agc_trace_now(void) {
  int saved = errno;
  uint64_t now = agc_sys_hrtime_ns();
  errno = saved;
  return now;
}

uint64_t agc_trace_cpu_us(void) {
  int saved = errno;
  uv_rusage_t usage;
  uint64_t us = 0;
  if (uv_getrusage(&usage) == 0)
    us = (uint64_t)usage.ru_utime.tv_sec * 1000000u + (uint64_t)usage.ru_utime.tv_usec +
         (uint64_t)usage.ru_stime.tv_sec * 1000000u + (uint64_t)usage.ru_stime.tv_usec;
  errno = saved;
  return us;
}

/* The clock of the schedulers: milliseconds of libuv's monotonic clock. It does not read the loop (uv_now is the
   loop's own cached time, and the loop belongs to the I/O thread), so any thread may call it. Each read raises the
   floor of the coarse clock (agc_clock_coarse_ms), so a Time.monotonic_ms after it, a timer's wake included, is never
   behind it. */
uint64_t agc_clock_ms(void) {
  uint64_t ms = agc_trace_now() / 1000000u;
  agc_clock_note_ms(ms);
  return ms;
}

agc_lock_status agc_handle_wait(agc_vm *vm, agc_resource *handle, int64_t *timeout_ms) {
  agc_sync_assert(vm);
  agc_task *t = vm->task;
  if (handle->closing && !handle->holder) {
    unwait(vm, handle, t);
    if (handle->next_owner == t) handle->next_owner = NULL;
    t->lock_wait = NULL;
    t->lock_deadline = 0;
    return AGC_LOCK_TAKEN;
  }
  uint64_t deadline = t->lock_deadline;
  uint64_t now = deadline ? agc_clock_ms() : 0;
  t->lock_wait = NULL;
  if (handle->next_owner == t || (!handle->holder && !handle->next_owner)) {
    if (deadline) unwait(vm, handle, t);
    t->lock_deadline = 0;
    if (handle->next_owner == t) {
      handle->next_owner = NULL;
      agc_task_wake_all(vm, &handle->waiters, &handle->waiters_tail, "lock");
    }
    if (!deadline) return AGC_LOCK_TAKEN;
    if (now >= deadline) return AGC_LOCK_TIMEOUT;
    /* The longest timeout (INT64_MAX) left whole: its deadline has one more millisecond (agc_deadline_ms). */
    uint64_t left = deadline - now;
    *timeout_ms = left > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)left;
    return AGC_LOCK_TAKEN;
  }
  if (!deadline) {
    now = agc_clock_ms();
    deadline = t->lock_deadline = agc_deadline_ms(now, (uint64_t)*timeout_ms);
  }
  unwait(vm, handle, t);
  if (now >= deadline) {
    t->lock_deadline = 0;
    AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "lock_timeout handle=%" PRIu64 " task=%" PRIu64, handle->id, t->id);
    return AGC_LOCK_TIMEOUT;
  }
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "lock_wait handle=%" PRIu64 " task=%" PRIu64 " wait_ms=%" PRIu64, handle->id,
            t->id, deadline - now);
  agc_task_parking(vm);
  agc_task_enqueue(&handle->waiters, &handle->waiters_tail, t);
  t->lock_wait = handle;
  agc_task_park_until(vm, deadline, true);
  return AGC_LOCK_WAIT;
}

/* The task takes the result of its job. The outcome is read with acquire; one that is still PENDING means the task was
   woken by something else (a lock hand-on, an awaited task that ended), so the job gives up and is `expired`. `ended`
   goes first, then the timer is closed by a request, and the task's reference goes last. When `done` runs it owns the
   data, so the reference goes before it: a `done` that raises must not leak the job. */
agc_value agc_io_finish(agc_vm *vm, agc_task *t) {
  agc_resource *r = t->parked;
  t->parked = NULL;
  r->task = NULL;
  job *j = r->native;
  atomic_store(&j->ended, true);
  close_timer_of(j);
  (void)agc_job_settle(&j->outcome, AGC_JOB_EXPIRED);
  agc_value context = take_context(vm, r);
  if (atomic_load(&j->start_failed)) {
    /* A compute job ends through `done`, which knows that the work did not run, as in end_detached: it gives back
       what the job holds (resources, a Native.Mutex lease), which `drop` cannot reach off rt->sync. */
    void *data = j->compute ? j->data : NULL;
    if (data) j->data = NULL;
    const agc_io_kind *kind = j->kind;
    release(j);
    if (data) (void)run_half(vm, kind, true, data, context);
    close_pending(vm, context);
    agc_fail(vm, "RUNTIME-INTERNAL", "cannot queue pool work", 0);
  }
  job_trace trace = trace_of(r, j);
  bool done = agc_job_outcome_of(&j->outcome) == AGC_JOB_DONE;
  bool waits = j->kind->external || atomic_load(&j->on_loop);
  agc_value result;
  if (done) {
    void *data = j->data;
    j->data = NULL;
    if (waits) abandon_wait(j);
    release(j);
    result = run_half(vm, trace.kind, true, data, context);
  } else {
    result = run_half(vm, trace.kind, false, j->data, context);
    if (waits) abandon_wait(j);
    release(j);
  }
  trace_finish(vm, &trace, done, result);
  close_pending(vm, context);
  sweep_here(vm);
  return result;
}

/* The job loses its task on the I/O thread (detach_job), where its cancel half runs too. */
void agc_io_detach(agc_vm *vm, agc_task *t) {
  agc_resource *r = t->parked;
  t->parked = NULL;
  job *j = r->native;
  atomic_store(&j->detached, true);
  (void)agc_job_settle(&j->outcome, AGC_JOB_CANCELLED);
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "detach job=%" PRIu64 " kind=%s task=%" PRIu64, r->id, j->kind->name, t->id);
  post(j, REQ_DETACH, 0);
}

/* The job still has pool work or a wait on the loop, so the handle that it holds is in use. */
static bool held(const agc_resource *r) {
  const agc_resource *h = r->holder;
  return h && h->slot != SIZE_MAX && h->native && atomic_load(&((const job *)h->native)->busy);
}

static snapshot registry_snapshot(agc_vm *vm) {
  snapshot shot;
  shot.items = agc_registry_copy(vm, &shot.count);
  return shot;
}

static bool registered(const agc_resource *r) { return r->slot != SIZE_MAX; }

static job *job_of(const agc_resource *r) {
  return registered(r) && r->kind == AGC_RESOURCE_JOB ? r->native : NULL;
}

static void release_handles(agc_vm *vm) {
  snapshot shot = registry_snapshot(vm);
  for (size_t k = shot.count; k-- > 0;) {
    agc_resource *r = shot.items[k];
    if (!registered(r) || r->kind == AGC_RESOURCE_JOB || held(r)) continue;
    if (r->native) r->release(r->native);
    r->native = NULL;
    agc_unregister(vm, r);
  }
}

void agc_io_goodbye(agc_vm *vm) {
  /* A close that a scheduler posted after the I/O thread's last pass is still in the inbox: agc_io_serve stops at
     `over`, which a scheduler sets without the inbox. The resource has already left the registry, so the walk below
     does not see it; running the close here sends its goodbye (a TLS socket's close_notify) before the exit. The run
     also handles the other requests left there: DETACH, WAIT_DONE and START (start_pieces skips a task's START once
     the run is over). */
  if (vm->rt->loop && vm->rt->loop->inbox) (void)agc_inbox_run(vm->rt->loop->inbox);
  snapshot shot = registry_snapshot(vm);
  for (size_t k = shot.count; k-- > 0;) {
    agc_resource *r = shot.items[k];
    if (registered(r) && r->goodbye && r->native) r->goodbye(r->native);
  }
}

static bool flushing(agc_vm *vm) {
  snapshot shot = registry_snapshot(vm);
  for (size_t k = shot.count; k-- > 0;) {
    const job *j = job_of(shot.items[k]);
    if (j && j->flush && atomic_load(&j->busy)) return true;
  }
  return agc_output_busy(vm);
}

static void close_files(agc_vm *vm) {
  agc_sync_assert(vm);
  snapshot shot = registry_snapshot(vm);
  for (size_t k = shot.count; k-- > 0;) {
    agc_resource *r = shot.items[k];
    if (!registered(r) || !r->pool_close || !r->native || held(r)) continue;
    r->holder = NULL;
    r->close(vm, r, NULL);
  }
}

/* Every file close flushes its buffer in a pool job; the run waits for them,
   at most the flush limit (30 seconds, --flush-timeout or AGENTICA_FLUSH_TIMEOUT_MS). */
static bool flushed(agc_vm *vm, void *arg) {
  (void)arg;
  drain(vm);
  return !flushing(vm);
}

static void finish_flushes(agc_vm *vm) {
  if (!flushing(vm)) return;
  vm->rt->flush_expired = !agc_io_wait_for(vm, flushed, NULL, vm->rt->flush_by);
}

void agc_io_flush_files(agc_vm *vm) {
  vm->rt->flush_by = agc_clock_ms() + (uint64_t)vm->rt->flush_timeout;
  if (!vm->rt->loop) return;
  /* Closing a file wakes the tasks waiting on it, which changes the shared lists. */
  agc_sync_take(vm);
  close_files(vm);
  agc_sync_drop(vm);
  finish_flushes(vm);
}

void agc_io_compute_each(agc_vm *vm, const agc_io_kind *kind, void (*fn)(void *data, void *arg), void *arg) {
  snapshot shot = registry_snapshot(vm);
  for (size_t k = 0; k < shot.count; k++) {
    const job *j = job_of(shot.items[k]);
    if (j && j->compute && j->kind == kind && j->data) fn(j->data, arg);
  }
}

bool agc_io_wait_for(agc_vm *vm, bool (*ready)(agc_vm *vm, void *arg), void *arg, uint64_t by) {
  while (!ready(vm, arg)) {
    uint64_t now = agc_clock_ms();
    if (now >= by || !agc_io_run_for(vm, by - now, true)) return ready(vm, arg);
  }
  return true;
}

static void aside_work(void *item) {
  aside_call *a = item;
  a->fn(a->data);
}

static void aside_finished(void *item) { ((aside_call *)item)->done = true; }

static bool aside_done(agc_vm *vm, void *arg) {
  (void)vm;
  return ((const aside_call *)arg)->done;
}

/* A compute pool of one thread, made for the call: the run's own pool may be busy with calls that never end, and its
   close detaches a thread that still works, as the exit needs. */
bool agc_io_run_aside(agc_vm *vm, void (*fn)(void *data), void *data, uint64_t by) {
  if (agc_clock_ms() >= by) return false;
  agc_loop *loop = loop_of(vm);
  aside_call *a = malloc(sizeof *a);
  if (!a) agc_out_of_memory();
  *a = (aside_call){fn, data, false};
  agc_compute *pool = agc_compute_open(&loop->uv, 1, aside_finished, NULL);
  if (!pool) {
    free(a);
    return false;
  }
  pool_mask saved;
  pool_enter(&saved);
  bool queued = agc_compute_submit(pool, aside_work, a);
  pool_leave(&saved);
  bool done = queued && agc_io_wait_for(vm, aside_done, a, by);
  agc_compute_close(pool);
  if (done) free(a);
  return done;
}

/* The stop state outlives a loop when one process runs two VMs one after the other (the single binary's front end,
 * then the program): the next VM installs its own wake handle. The handler runs on this thread only (the pool
 * threads have the stop signals blocked, see queue_work), so blocking them here keeps it from sending to a handle
 * that is being closed. */
static void unwatch_stop(agc_loop *loop) {
#if !defined(_WIN32)
  if (loop->stop_grace_init) {
    uv_timer_stop(&loop->stop_grace);
    uv_close((uv_handle_t *)&loop->stop_grace, NULL);
    loop->stop_grace_init = false;
  }
#if defined(__APPLE__)
  if (loop->parent_check_init) {
    uv_timer_stop(&loop->parent_check);
    uv_close((uv_handle_t *)&loop->parent_check, NULL);
    loop->parent_check_init = false;
  }
#endif
  reopen_end(loop);
  if (stop_status()->wake != &loop->wake) return;
  sigset_t saved;
  agc_io_block_stop(&saved);
  stop_status()->wake = NULL;
  pthread_sigmask(SIG_SETMASK, &saved, NULL);
  uv_close((uv_handle_t *)&loop->wake, NULL);
#else
  for (size_t k = 0; k < loop->stop_signal_count; k++) {
    uv_signal_stop(&loop->stop_signals[k]);
    uv_close((uv_handle_t *)&loop->stop_signals[k], NULL);
  }
  loop->stop_signal_count = 0;
  if (loop->winch_init) {
    atomic_store(&stop_status()->winch, false);
    uv_timer_stop(&loop->winch);
    uv_close((uv_handle_t *)&loop->winch, NULL);
    loop->winch_init = false;
  }
  if (loop->stop_grace_init) {
    uv_timer_stop(&loop->stop_grace);
    uv_close((uv_handle_t *)&loop->stop_grace, NULL);
    loop->stop_grace_init = false;
  }
  if (loop->parent_check_init) {
    uv_timer_stop(&loop->parent_check);
    uv_close((uv_handle_t *)&loop->parent_check, NULL);
    loop->parent_check_init = false;
  }
  if (loop->driver) {
    CloseHandle(loop->driver);
    loop->driver = NULL;
  }
#endif
}

static bool finish_native_close(agc_loop *loop) {
  uint64_t deadline = agc_sys_hrtime_ns() + UINT64_C(1000000000);
  while (uv_loop_alive(&loop->uv)) {
    uint64_t now = agc_sys_hrtime_ns();
    if (now >= deadline) break;
    run_bounded(loop, (deadline - now + 999999) / 1000000);
  }
  release_bound(loop);
  uv_run(&loop->uv, UV_RUN_NOWAIT);
  return uv_loop_close(&loop->uv) == 0;
}

static void free_loop(agc_vm *vm) {
  agc_sys_mutex_destroy(&vm->rt->loop->service_lock);
  free(vm->rt->loop);
  vm->rt->loop = NULL;
}

static bool close_all(agc_vm *vm) {
  agc_io_flush_files(vm);
  /* Requests still in the inbox hold references and may name jobs about to be closed: run them first. */
  if (vm->rt->loop && vm->rt->loop->inbox) (void)agc_inbox_run(vm->rt->loop->inbox);
  snapshot shot = registry_snapshot(vm);
  for (size_t k = shot.count; k-- > 0;) {
    job *j = job_of(shot.items[k]);
    if (!j) continue;
    if (!atomic_exchange(&j->ended, true)) drop_ref(j);
    (void)agc_job_settle(&j->outcome, AGC_JOB_CANCELLED);
    if (j->kind->external || atomic_load(&j->on_loop)) abandon_wait(j);
    close_timer(j);
  }
  /* The work that ended is finished first (its job then goes the way of the others); work still running is left to its
     thread, and its job stays registered, so the close is not settled. */
  if (vm->rt->loop && vm->rt->loop->compute) {
    agc_compute_close(vm->rt->loop->compute);
    vm->rt->loop->compute = vm->rt->loop->direct = NULL;
  }
  if (vm->rt->loop && vm->rt->loop->main) {
    agc_compute_close(vm->rt->loop->main);
    vm->rt->loop->main = NULL;
  }
  agc_input_close(vm);
  agc_output_close(vm);
  release_handles(vm);
  if (!vm->rt->loop) return true;
  unwatch_stop(vm->rt->loop);
  agc_wakers_close(vm);
  if (vm->rt->loop->inbox) {
    /* `closed` first: a post that comes after it aborts loudly instead of reaching an inbox that is going away. */
    atomic_store(&vm->rt->loop->closed, true);
    agc_inbox_close(vm->rt->loop->inbox);
    vm->rt->loop->inbox = NULL;
  }
  release_bound(vm->rt->loop);
  for (int attempt = 0; attempt < 4; attempt++) {
    uv_run(&vm->rt->loop->uv, UV_RUN_NOWAIT);
    for (job *j = vm->rt->loop->ready, *next; j; j = next) {
      next = j->ready_next;
      j->ready_next = NULL;
      j->queued = false;
      drop_ref(j);
    }
    vm->rt->loop->ready = vm->rt->loop->ready_tail = NULL;
    /* A detached job handed to a scheduler and never serviced: the run is over, so it only gives its count back. */
    for (job *j = vm->rt->loop->service, *next; j; j = next) {
      next = j->service_next;
      j->service_next = NULL;
      j->in_service = false;
      drop_ref(j);
    }
    vm->rt->loop->service = vm->rt->loop->service_tail = NULL;
    sweep(vm);
    release_handles(vm);
    if (registry_count(vm)) continue;
    if (uv_loop_close(&vm->rt->loop->uv) == 0) {
      free_loop(vm);
      return true;
    }
  }
  if (!registry_count(vm) && finish_native_close(vm->rt->loop)) {
    free_loop(vm);
    return true;
  }
  return false;
}

bool agc_io_close(agc_vm *vm) {
  bool settled = close_all(vm);
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "close resources=%zu settled=%d", registry_count(vm), settled ? 1 : 0);
  return settled;
}
#else
bool agc_io_init(void) { return false; }

const char *agc_uv_version(void) { return NULL; }

static _Noreturn void no_job(agc_vm *vm, const agc_io_kind *kind, CC_FREES void *data) {
  job_refused(vm, kind, data, "this builtin needs Linux");
}

agc_io_job *agc_io_start(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context, int64_t timeout_ms) {
  (void)context;
  (void)timeout_ms;
  no_job(vm, kind, data);
}

void agc_io_ready(agc_io_job *j) { (void)j; }

agc_io_job *agc_io_detached(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context, unsigned flags) {
  (void)context;
  (void)flags;
  no_job(vm, kind, data);
}

agc_io_job *agc_io_compute(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context) {
  (void)context;
  no_job(vm, kind, data);
}

agc_io_job *agc_io_main(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context) {
  (void)context;
  no_job(vm, kind, data);
}

void agc_io_main_always(agc_vm *vm, const agc_io_kind *kind, void *data, agc_value context) {
  (void)context;
  no_job(vm, kind, data);
}

agc_compute *agc_io_open_main(agc_vm *vm) {
  (void)vm;
  return NULL;
}

void agc_io_quit_main(agc_vm *vm) { (void)vm; }

void agc_io_wake_main(agc_vm *vm) { vm->wake_owed = false; }

bool agc_io_main_here(const agc_vm *vm) {
  (void)vm;
  return false;
}

agc_attach_result agc_io_main_attach(const agc_vm *vm, void (*wake)(void *ctx), void (*quit)(void *ctx), void *ctx) {
  (void)vm;
  (void)wake;
  (void)quit;
  (void)ctx;
  return AGC_ATTACH_ENDING;
}

bool agc_io_main_drain(const agc_vm *vm) {
  (void)vm;
  return false;
}

bool agc_io_main_attached(const agc_vm *vm) {
  (void)vm;
  return false;
}

void agc_io_submit_direct(agc_vm *vm) { (void)vm; }

bool agc_io_compute_spin(agc_vm *vm) {
  (void)vm;
  return false;
}

bool agc_io_compute_ended(agc_vm *vm) {
  (void)vm;
  return false;
}

bool agc_io_poll(agc_vm *vm, bool wait) {
  (void)vm;
  (void)wait;
  return false;
}

bool agc_io_service(agc_vm *vm) {
  (void)vm;
  return false;
}

void agc_io_service_reset(agc_vm *vm) { (void)vm; }

void agc_io_hand_off(agc_vm *vm, bool on) {
  (void)vm;
  (void)on;
}

void agc_io_serve(agc_vm *vm) { agc_run_stall(vm); }

void agc_io_wake(agc_vm *vm) { (void)vm; }

void agc_io_wake_idle(void *vm) { (void)vm; }

void agc_io_thread_signals(void) {}

void agc_io_call(agc_vm *vm, void (*fn)(void *data), void *data) {
  (void)vm;
  fn(data);
}

void agc_loop_call(agc_loop *loop, void (*fn)(void *data), void *data) {
  (void)loop;
  fn(data);
}

agc_loop *agc_io_loop(agc_vm *vm) {
  (void)vm;
  return NULL;
}

struct uv_loop_s *agc_loop_uv(agc_loop *loop) {
  (void)loop;
  return NULL;
}

agc_loop *agc_loop_of_uv(struct uv_loop_s *uv) {
  (void)uv;
  return NULL;
}

bool agc_io_here(agc_vm *vm) {
  (void)vm;
  return true;
}

/* Only a task timer (a sleep, a deadline) waits without alive_required, and there is no clock to fire it here. */
bool agc_io_run_for(agc_vm *vm, uint64_t ms, bool alive_required) {
  (void)ms;
  if (!alive_required) agc_fail(vm, "RUNTIME-INTERNAL", "this builtin needs Linux", 0);
  return false;
}

void agc_io_pause(agc_vm *vm, uint64_t ms) {
  (void)vm;
  (void)ms;
}

agc_lock_status agc_handle_wait(agc_vm *vm, agc_resource *handle, int64_t *timeout_ms) {
  (void)vm;
  (void)handle;
  (void)timeout_ms;
  return AGC_LOCK_TAKEN;
}

uint64_t agc_clock_ms(void) { return 0; }

agc_value agc_io_finish(agc_vm *vm, agc_task *t) {
  (void)t;
  agc_fail(vm, "RUNTIME-INTERNAL", "this builtin needs Linux", 0);
}

void agc_io_detach(agc_vm *vm, agc_task *t) {
  (void)vm;
  t->parked = NULL;
}

bool agc_io_close(agc_vm *vm) {
  (void)vm;
  return true;
}

bool agc_io_share(agc_vm *vm, bool keep) {
  (void)vm;
  (void)keep;
  return false;
}

void agc_io_watch_stop(agc_vm *vm, int64_t driver) {
  (void)vm;
  (void)driver;
}

int agc_io_stop_signal(void) { return 0; }

void agc_io_children_stopped(void) {}

void agc_io_signals_set(agc_vm *vm, unsigned mask) {
  (void)vm;
  (void)mask;
}

bool agc_io_signals_pending(void) { return false; }

unsigned agc_io_signals_take(void) { return 0; }

void agc_io_signals_stop(unsigned index) { (void)index; }

void agc_io_signals_end(agc_vm *vm) { (void)vm; }

unsigned agc_io_signals_supported(void) { return 0; }

unsigned agc_io_signals_ignored(void) { return 0; }

int agc_io_signal_number(unsigned index) {
  (void)index;
  return 0;
}

void agc_io_goodbye(agc_vm *vm) { (void)vm; }

void agc_io_flush_files(agc_vm *vm) { (void)vm; }

void agc_io_compute_each(agc_vm *vm, const agc_io_kind *kind, void (*fn)(void *data, void *arg), void *arg) {
  (void)vm;
  (void)kind;
  (void)fn;
  (void)arg;
}

bool agc_io_wait_for(agc_vm *vm, bool (*ready)(agc_vm *vm, void *arg), void *arg, uint64_t by) {
  (void)by;
  return ready(vm, arg);
}

/* No threads here, and no native calls either (vm/ffi_none.c), so nothing reaches it with a free to make. */
bool agc_io_run_aside(agc_vm *vm, void (*fn)(void *data), void *data, uint64_t by) {
  (void)vm;
  (void)by;
  fn(data);
  return true;
}
#endif
