/*
 * The compute pool: the threads that run the work of a job that agc_io_compute started (a native call of a `compute
 * def`, or a KDF derivation or an RSA key generation of vm/crypto.c), apart from the libuv pool, which takes only
 * bounded work (docs/vm/14-core-invariants.md §14.1). At most one thread per scheduler, started on demand; items run
 * in the order they came. A thread never touches GC memory, and an item that ends goes back to the loop's thread
 * through the pool's own inbox, or, for an item that a scheduler gave directly (agc_compute_submit_direct), to the
 * pool's `ended` callback on the pool thread. An external pool starts no thread: the caller of agc_compute_serve is
 * its one worker (the main thread in UI mode), and one of its items may run a UI toolkit's loop, which then serves the
 * pool through agc_compute_drain. Core layer. Design: docs/vm/16-architecture.md §16.9, "Compute pool".
 */
#include "core.h"
#include "sys.h"

#include <stdlib.h>

/* The `kind` of a queue entry that a scheduler submitted (agc_compute_submit_direct); 0 is a loop's item. */
#define DIRECT 1

/* How deep drains may nest, so that modal loops open inside each other do not use up the C stack: 32 KiB each of the
   1 MiB that a Windows main thread has. */
#define DRAINS_MAX 32

typedef struct {
  agc_compute *pool;
  /* Under the pool's lock: the thread runs an item now. `join`: it was idle when the pool closed, so the close joins
     it. `level`: the thread's own, for the length of its spin (spin_for). */
  bool busy, join;
  uint32_t level;
} worker;

/* malloc memory, no GC pointer. `lock` guards the queue, the counts, the workers' flags and `closed`; `queued` is the
   length of the queue, `idle` the threads waiting for an item; `refs` counts the loop's hold and one per started
   thread, and the last one out frees the pool. `external`: the one worker is a thread that the pool did not start, so
   it is `started` from the open and never joined. `running` (items given and not yet
   finished) belongs to the loop's thread, which alone may ref or unref the inbox's handle. `direct` counts the direct
   items given and not yet ended (any thread), which the loop's thread reads for its stall check instead.
   A thread that ran an item spins for the next one before it waits (spin_for), as an idle scheduler does
   (agc_runq_spin): a short call hands over in a few microseconds where a condvar wake costs tens. `spinning` (under
   the lock) counts them, at most `spin_max`, and a submit signals only when the queue holds more items than threads
   spin. They poll `queued` and `closed`, which change under the lock and are atomic for that read; a spinner takes
   the lock again and tests the queue before it waits, so no item is left behind. `spin_pauses` is 0 when the process
   may run on one CPU only, where a spin would only delay the thread that submits.
   The rest is for an external pool, under the lock but for `server`, the worker's thread, set before it takes an item.
   `attached`: the item that runs is in a toolkit's loop, with the hooks `wake_loop` and `quit_loop` of `hook_ctx`.
   `woken`: the loop was woken and has not drained since. Whenever the lock is free and the worker is in the loop, a
   queue that is not empty means `woken`, or that who submitted is about to call agc_compute_wake. `calling` counts the
   hooks that run now, outside the lock: the detach waits for them on `wake`, on which only the worker waits. `depth` is
   how many drains run inside each other, and `refused` that one too deep left its items. `quitting`: the run ends, so
   no loop may attach any more. */
struct agc_compute {
  agc_sys_mutex lock;
  agc_sys_cond wake;
  agc_request *first, *last;
  void *threads;
  worker *workers;
  uint32_t size, started, idle, refs, spinning, spin_max;
  _Atomic uint32_t queued;
  _Atomic bool closed, grown;
  bool external;
  uint64_t spin_pauses;
  agc_inbox *done;
  void (*finished)(void *item);
  void (*ended)(void *item);
  uint64_t running;
  _Atomic uint64_t direct;
  agc_sys_thread server;
  void (*wake_loop)(void *ctx), (*quit_loop)(void *ctx);
  void *hook_ctx;
  uint32_t calling, depth;
  bool attached, woken, refused, quitting;
};

static void destroy(agc_compute *pool) {
  agc_sys_cond_destroy(&pool->wake);
  agc_sys_mutex_destroy(&pool->lock);
  agc_threads_free(pool->threads);
  free(pool->workers);
  free(pool);
}

/* Drops a hold under the lock; the caller frees the pool, after the unlock, when this was the last one. */
static bool let_go(agc_compute *pool) { return --pool->refs == 0; }

/* A thread's level goes up when its spin found an item, or would have with a longer spin: the next one came within the
   longest spin after this one ended. It goes down when the thread then slept for longer. */
static void adapt(worker *w, bool up) {
  if (up)
    w->level += w->level < AGC_SPIN_LEVEL_MAX;
  else
    w->level -= w->level > 0;
}

/* Under the lock, with the queue empty: spins for an item outside the lock when fewer than spin_max threads spin, for
   spin_pauses at level 0, longer at the thread's level when no other thread spins. Returns with the lock held; the
   caller tests the queue again. True when the thread spun alone and found nothing: the caller then times its wait for
   `adapt`. */
static bool spin_for(agc_compute *pool, worker *w) {
  if (!pool->spin_pauses || pool->spinning >= pool->spin_max) return false;
  bool alone = pool->spinning++ == 0;
  uint64_t budget = alone ? pool->spin_pauses << w->level : pool->spin_pauses;
  agc_sys_mutex_unlock(&pool->lock);
  uint64_t spent = 0;
  unsigned pauses = 1;
  bool found;
  while (!(found = atomic_load_explicit(&pool->queued, memory_order_relaxed) != 0 ||
                   atomic_load_explicit(&pool->closed, memory_order_relaxed)) &&
         spent < budget) {
    spent += pauses;
    pauses = agc_spin_step(pauses);
  }
  agc_sys_mutex_lock(&pool->lock);
  pool->spinning--;
  if (alone && found) adapt(w, true);
  return alone && !found;
}

/* The first item, off the queue; under the lock. */
static agc_request *take(agc_compute *pool) {
  agc_request *item = pool->first;
  pool->first = item->next;
  if (!pool->first) pool->last = NULL;
  pool->queued--;
  return item;
}

/* The end of an item whose work is over, to the loop's thread or to `ended`. It is posted under the lock, so a post
   never races agc_compute_close, which closes the inbox only after it set `closed` under the same lock. After the close
   an item that ends has nobody to take it, so its entry is freed here. */
static void finish(agc_compute *pool, agc_request *item) {
  if (item->kind == DIRECT && pool->ended) {
    /* Under the lock, like the post: once the close has set `closed`, nobody takes the end any more. The count
       drops after `ended` has published the end, so a stall check never sees neither. */
    if (!pool->closed) pool->ended(item->subject);
    free(item);
    atomic_fetch_sub_explicit(&pool->direct, 1, memory_order_seq_cst);
    return;
  }
  /* A direct item after agc_compute_end_direct ends as the loop's own (its count already moved to `running`). */
  if (item->kind == DIRECT) atomic_fetch_sub_explicit(&pool->direct, 1, memory_order_seq_cst);
  if (pool->closed)
    free(item);
  else
    agc_inbox_post(pool->done, item);
}

/* Calls a hook of the attached loop; under the lock, which it lets go meanwhile. */
static void call_hook(agc_compute *pool, void (*hook)(void *ctx)) {
  void *ctx = pool->hook_ctx;
  pool->calling++;
  agc_sys_mutex_unlock(&pool->lock);
  hook(ctx);
  agc_sys_mutex_lock(&pool->lock);
  if (--pool->calling == 0) agc_sys_cond_signal(&pool->wake);
}

static void wake_loop(agc_compute *pool) {
  if (!pool->attached || pool->woken) return;
  pool->woken = true;
  call_hook(pool, pool->wake_loop);
}

/* The item that attached has returned: once no hook runs, what the hooks use is the module's again. */
static void detach(agc_compute *pool) {
  pool->attached = false;
  while (pool->calling) agc_sys_cond_wait(&pool->wake, &pool->lock);
}

/* A pool thread: the next item in order, its work outside the lock, then its end. */
static void serve(void *arg) {
  worker *w = arg;
  agc_compute *pool = w->pool;
  agc_sys_mutex_lock(&pool->lock);
  for (;;) {
    bool missed = !pool->first && !pool->closed && spin_for(pool, w);
    uint64_t slept = missed ? agc_sys_hrtime_ns() : 0;
    while (!pool->first && !pool->closed) {
      pool->idle++;
      agc_sys_cond_wait(&pool->wake, &pool->lock);
      pool->idle--;
    }
    if (missed) adapt(w, pool->first && agc_sys_hrtime_ns() - slept < AGC_SPIN_BUDGET_NS << AGC_SPIN_LEVEL_MAX);
    agc_request *item = pool->first;
    if (pool->closed || !item) break;
    (void)take(pool);
    w->busy = true;
    agc_sys_mutex_unlock(&pool->lock);
    item->call(item->subject);
    agc_sys_mutex_lock(&pool->lock);
    w->busy = false;
    detach(pool);
    finish(pool, item);
  }
  bool last = let_go(pool);
  agc_sys_mutex_unlock(&pool->lock);
  if (last) destroy(pool);
}

/* The loop's thread: each ended item to `finished`, then the inbox keeps the loop alive only while items run, so an
   idle pool never holds a run that has nothing else to wait for. */
static void deliver(void *owner, agc_request *list) {
  agc_compute *pool = owner;
  while (list) {
    agc_request *next = list->next;
    pool->running--;
    pool->finished(list->subject);
    free(list);
    list = next;
  }
  agc_inbox_keep(pool->done, pool->running > 0);
}

agc_compute *agc_compute_open(struct uv_loop_s *loop, uint32_t size, void (*finished)(void *item),
                              void (*ended)(void *item)) {
  agc_compute *pool = calloc(1, sizeof *pool);
  if (!pool) agc_out_of_memory();
  pool->size = size ? size : 1;
  pool->workers = calloc(pool->size, sizeof(worker));
  if (!pool->workers) agc_out_of_memory();
  pool->threads = agc_threads_new(pool->size);
  pool->finished = finished;
  pool->ended = ended;
  pool->refs = 1;
  pool->spin_max = pool->size / 2 ? pool->size / 2 : 1;
  if (agc_sys_parallelism() > 1) {
    uint64_t pauses = agc_pauses_for(AGC_SPIN_BUDGET_NS);
    uint64_t least = (uint64_t)2 * AGC_SPIN_PAUSES_MAX;
    pool->spin_pauses = pauses < least ? least : pauses;
  }
  if (agc_sys_mutex_init(&pool->lock) != 0) {
    agc_threads_free(pool->threads);
    free(pool->workers);
    free(pool);
    return NULL;
  }
  if (agc_sys_cond_init(&pool->wake) != 0) {
    agc_sys_mutex_destroy(&pool->lock);
    agc_threads_free(pool->threads);
    free(pool->workers);
    free(pool);
    return NULL;
  }
  pool->done = agc_inbox_open(loop, deliver, pool);
  if (!pool->done) {
    destroy(pool);
    return NULL;
  }
  agc_inbox_keep(pool->done, false);
  return pool;
}

/* The worker counts as started, with its hold, before it serves: a submit then never starts a thread, and an item that
   comes first waits for it. */
agc_compute *agc_compute_open_external(struct uv_loop_s *loop, void (*finished)(void *item),
                                       void (*ended)(void *item)) {
  agc_compute *pool = agc_compute_open(loop, 1, finished, ended);
  if (!pool) return NULL;
  pool->external = true;
  pool->started = 1;
  pool->refs++;
  pool->workers[0].pool = pool;
  atomic_store_explicit(&pool->grown, true, memory_order_release);
  return pool;
}

void agc_compute_serve(agc_compute *pool) {
  pool->server = agc_sys_thread_self();
  serve(&pool->workers[0]);
}

bool agc_compute_serving(const agc_compute *pool) { return agc_sys_thread_equal(pool->server, agc_sys_thread_self()); }

/* The items that came since the worker took this one never woke it: the loop starts with a wake for them. */
agc_attach_result agc_compute_attach(agc_compute *pool, void (*wake)(void *ctx), void (*quit)(void *ctx), void *ctx) {
  agc_sys_mutex_lock(&pool->lock);
  agc_attach_result result = pool->quitting ? AGC_ATTACH_ENDING : pool->attached ? AGC_ATTACH_TAKEN : AGC_ATTACH_OK;
  if (result == AGC_ATTACH_OK) {
    pool->wake_loop = wake;
    pool->quit_loop = quit;
    pool->hook_ctx = ctx;
    pool->attached = true;
    pool->woken = false;
    if (pool->first) wake_loop(pool);
  }
  agc_sys_mutex_unlock(&pool->lock);
  return result;
}

/* Takes one item at a time, so an item that drains inside itself (a modal loop) finds the ones behind it, and wakes the
   loop for those before it runs one: that inner loop knows of them only through a wake. It ends after as many items as
   it found, so items that keep coming do not hold the toolkit's loop; each later one has its wake. One too deep runs
   nothing and stays `woken`, and the drain around it wakes the loop for what is left. */
bool agc_compute_drain(agc_compute *pool) {
  agc_sys_mutex_lock(&pool->lock);
  bool attached = pool->attached;
  if (attached && pool->depth == DRAINS_MAX) {
    pool->refused = true;
    agc_sys_mutex_unlock(&pool->lock);
    return true;
  }
  pool->depth++;
  pool->woken = false;
  for (uint32_t left = attached ? pool->queued : 0; left && pool->first; left--) {
    agc_request *item = take(pool);
    if (pool->first) wake_loop(pool);
    agc_sys_mutex_unlock(&pool->lock);
    item->call(item->subject);
    agc_sys_mutex_lock(&pool->lock);
    finish(pool, item);
  }
  pool->depth--;
  if (pool->refused) {
    pool->refused = pool->woken = false;
    if (pool->first) wake_loop(pool);
  }
  agc_sys_mutex_unlock(&pool->lock);
  return attached;
}

/* Apart from the submit, whose caller may hold a lock that the hook must not run under. */
void agc_compute_wake(agc_compute *pool) {
  agc_sys_mutex_lock(&pool->lock);
  if (pool->first) wake_loop(pool);
  agc_sys_mutex_unlock(&pool->lock);
}

void agc_compute_quit(agc_compute *pool) {
  agc_sys_mutex_lock(&pool->lock);
  bool first = !pool->quitting;
  pool->quitting = true;
  if (first && pool->attached) call_hook(pool, pool->quit_loop);
  agc_sys_mutex_unlock(&pool->lock);
}

bool agc_compute_attached(agc_compute *pool) {
  agc_sys_mutex_lock(&pool->lock);
  bool attached = pool->attached || pool->calling;
  agc_sys_mutex_unlock(&pool->lock);
  return attached;
}

/* Queues ENTRY and starts a thread when it needs one, under the lock, which the caller holds and drops (then calls
   wake_one on success). False, with ENTRY taken back off the queue, when no thread exists and none can start: the
   caller then drops the lock and frees ENTRY. */
static bool enqueue(agc_compute *pool, agc_request *entry) {
  if (pool->last)
    pool->last->next = entry;
  else
    pool->first = entry;
  pool->last = entry;
  pool->queued++;
  /* A new thread when the queue holds more items than threads wait for: a woken thread leaves `idle` only once it has
     the lock, so a burst of items still finds threads to start. The pool grows to its size under load and no further. */
  if (pool->queued > pool->idle + pool->spinning && pool->started < pool->size) {
    uint32_t k = pool->started;
    pool->workers[k].pool = pool;
    pool->workers[k].busy = pool->workers[k].join = false;
    if (agc_thread_start(pool->threads, k, serve, &pool->workers[k]) == 0) {
      pool->started++;
      pool->refs++;
      if (pool->started == pool->size) atomic_store_explicit(&pool->grown, true, memory_order_release);
    }
  }
  if (pool->started == 0) {
    pool->first = pool->last = NULL;
    pool->queued = 0;
    return false;
  }
  return true;
}

/* Under the lock: whether an item needs a waiting thread woken. A busy thread takes it when it comes back for the next,
   and a spinning one takes one item each. */
static bool must_wake(const agc_compute *pool) { return pool->idle > 0 && pool->queued > pool->spinning; }

/* After the unlock, so the thread it wakes does not wait for the lock at once. */
static void wake_one(agc_compute *pool, bool waiting) {
  if (waiting) agc_sys_cond_signal(&pool->wake);
}

static agc_request *new_entry(int kind, void (*work)(void *item), void *item) {
  agc_request *entry = malloc(sizeof *entry);
  if (!entry) agc_out_of_memory();
  *entry = (agc_request){NULL, kind, item, 0, work};
  return entry;
}

bool agc_compute_submit(agc_compute *pool, void (*work)(void *item), void *item) {
  agc_request *entry = new_entry(0, work, item);
  agc_sys_mutex_lock(&pool->lock);
  if (!enqueue(pool, entry)) {
    agc_sys_mutex_unlock(&pool->lock);
    free(entry);
    return false;
  }
  bool waiting = must_wake(pool);
  agc_sys_mutex_unlock(&pool->lock);
  wake_one(pool, waiting);
  if (pool->running++ == 0) agc_inbox_keep(pool->done, true);
  return true;
}

/* Any thread: the item does not go back through the loop's thread, so it touches neither `running` nor the inbox. The
   count goes up under the lock, before the item is queued, so it is never below the items a thread may still end, and
   agc_compute_end_direct counts exactly the items it turns over. */
bool agc_compute_submit_direct(agc_compute *pool, void (*work)(void *item), void *item) {
  agc_request *entry = new_entry(DIRECT, work, item);
  agc_sys_mutex_lock(&pool->lock);
  if (!pool->ended) {
    agc_sys_mutex_unlock(&pool->lock);
    free(entry);
    return false;
  }
  atomic_fetch_add_explicit(&pool->direct, 1, memory_order_seq_cst);
  if (!enqueue(pool, entry)) {
    agc_sys_mutex_unlock(&pool->lock);
    free(entry);
    atomic_fetch_sub_explicit(&pool->direct, 1, memory_order_seq_cst);
    return false;
  }
  bool waiting = must_wake(pool);
  agc_sys_mutex_unlock(&pool->lock);
  wake_one(pool, waiting);
  return true;
}

/* Under the lock, so each direct item still queued or running is counted here exactly when serve has not ended it
   yet: those now go through the inbox, which keeps the loop alive until the last one is back (the end of the run
   waits for a call that still holds a resource by running the loop). */
void agc_compute_end_direct(agc_compute *pool) {
  agc_sys_mutex_lock(&pool->lock);
  pool->ended = NULL;
  uint64_t left = atomic_load_explicit(&pool->direct, memory_order_seq_cst);
  agc_sys_mutex_unlock(&pool->lock);
  if (left && pool->running == 0) agc_inbox_keep(pool->done, true);
  pool->running += left;
}

bool agc_compute_running(const agc_compute *pool) { return pool->running > 0; }

bool agc_compute_ended(agc_compute *pool) { return agc_inbox_full(pool->done); }

bool agc_compute_deliver(agc_compute *pool) { return agc_inbox_run(pool->done); }

void agc_compute_watch(agc_compute *pool, bool watch) { agc_inbox_watch(pool->done, watch); }

bool agc_compute_may_grow(const agc_compute *pool) { return !atomic_load_explicit(&pool->grown, memory_order_acquire); }

bool agc_compute_direct_busy(agc_compute *pool) {
  return atomic_load_explicit(&pool->direct, memory_order_seq_cst) != 0;
}

void agc_compute_close(agc_compute *pool) {
  agc_sys_mutex_lock(&pool->lock);
  pool->closed = true;
  /* Items that no thread took never run: the run is over. */
  for (agc_request *item = pool->first, *next; item; item = next) {
    next = item->next;
    free(item);
  }
  pool->first = pool->last = NULL;
  pool->queued = 0;
  agc_sys_cond_broadcast(&pool->wake);
  uint32_t started = pool->started;
  for (uint32_t k = 0; k < started; k++) pool->workers[k].join = !pool->workers[k].busy;
  agc_sys_mutex_unlock(&pool->lock);
  /* An idle thread ends at once. A thread inside a native call cannot be stopped: it is detached, ends after the call
     and drops the result, and the last thread out frees the pool. An external worker is not the pool's to join. */
  for (uint32_t k = 0; k < started && !pool->external; k++) {
    if (pool->workers[k].join)
      agc_thread_join(pool->threads, k);
    else
      agc_thread_detach(pool->threads, k);
  }
  agc_inbox_close(pool->done);
  agc_sys_mutex_lock(&pool->lock);
  bool last = let_go(pool);
  agc_sys_mutex_unlock(&pool->lock);
  if (last) destroy(pool);
}
