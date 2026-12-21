/*
 * The global run queue: the ready tasks, one FIFO shared by every scheduler
 * (docs/vm/16-architecture.md §16.3). An intrusive list through `agc_task.next`
 * and one mutex. Core layer.
 */
#include "core.h"
#include "sys.h"

/* The longest single condvar wait of agc_runq_wait_until. */
#define WAIT_SLICE_MS UINT64_C(3600000)
/* The pauses that agc_pauses_for times to learn how long one takes. */
#define PAUSE_CALIBRATION 2048u

/* GC memory (agc_runq_new): the list links tasks, and a head that malloc memory held would hide them from the
   collector (docs/vm/16-architecture.md §16.5, "GC rule"). `solo` is true while one thread uses the queue: it takes no
   lock then, which is what one scheduler costs. */
struct agc_runq {
  agc_sys_mutex lock;
  agc_sys_cond wake;
  agc_task *first, *last;
  bool solo;
  /* Set under the lock; a spinning scheduler reads it without (agc_runq_spin). */
  _Atomic bool ended;
  /* Work for a scheduler that is not a task (the end of a detached job, §16.11): set under the lock, so a waiter sees it
     in its test, and read without it at the turn boundary of a busy scheduler. */
  _Atomic bool nudged;
  /* The stall check of several schedulers (docs/vm/16-architecture.md §16.9, "Stall"): `count` schedulers use the
     queue and `idle` of them wait in it; `epoch` grows each time one leaves its wait. All three change under the lock.
     The one that makes every scheduler idle calls `on_idle`, which wakes the I/O thread to look. */
  uint32_t count, idle;
  uint64_t epoch;
  void (*on_idle)(void *data);
  void *on_idle_data;
  /* The spin of an idle scheduler before it waits (docs/vm/16-architecture.md §16.9, "Wakes between schedulers"). At
     most `spin_max` schedulers spin at once, each for `spin_pauses` CPU pauses, the count that lasts the budget on this
     machine (agc_pauses_for times it once): the spin reads no clock, since a clock read can cost a system call (a
     machine whose clock source is not the TSC), which would make each look slower than the pauses it waits for.
     The scheduler that starts to spin while no other does spins longer: `spin_pauses` times two to its own level
     (agc_runq_spin), which follows how often its spins find a task.
     spin_max is 0 (no spin) until agc_runq_spin_setup.
     `spinning` counts them, and `work` says whether the shared queue holds a task: the spinners poll it, not the lock.
     A push reads `spinning` under the lock (sequentially consistent, like the spinner's increment and decrement) and
     skips the condvar signal when a scheduler spins. No wake is lost: a spinner that left before that read is seen as
     gone, so the push signals; one that leaves after it takes the lock after the push's unlock (the push held it at
     the read), so its wait finds the task, and one that keeps spinning sees `work`. `signals` counts the signals that
     pushes sent (agc_runq_stats). */
  uint32_t spin_max;
  uint64_t spin_pauses;
  _Atomic uint32_t spinning;
  _Atomic bool work;
  uint64_t signals;
};

/* A sleep on the queue, for the function that agc_gc_blocking runs. */
typedef struct {
  agc_runq *q;
  uint64_t due_ms; /* UINT64_MAX is no time limit */
} sleep_call;

/* A short lock, which the loop's thread may take: it is held to link or unlink tasks, its waits give it back
   (agc_sys_cond_wait), and a push signals after the unlock, so the loop thread may wake a task (fail_stream under
   agc_output_forward).
   The helpers name the lock's class for cchecker, which cannot tell it through agc_sys_mutex_lock's parameter: a take
   through that alone counts as blocking on a short path. */
CC_ACQUIRES(q->lock) CC_ASSUME_SHORT static void queue_lock(agc_runq *q) { agc_sys_mutex_lock(&q->lock); }

CC_RELEASES(q->lock) static void queue_unlock(agc_runq *q) { agc_sys_mutex_unlock(&q->lock); }

agc_runq *agc_runq_new(void) {
  agc_runq *q = agc_alloc(sizeof *q);
  if (agc_sys_mutex_init(&q->lock) != 0 || agc_sys_cond_init(&q->wake) != 0) agc_out_of_memory();
  q->solo = true;
  return q;
}

/* From here on every push, pop and remove takes the lock. The caller runs it before the second thread exists, so
   thread creation orders this write before that thread's first read of `solo`. */
void agc_runq_share(agc_runq *q) {
  q->solo = false;
  atomic_store_explicit(&q->work, q->first != NULL, memory_order_relaxed);
}

/* After a change of the list of a shared queue, under the lock. A push stores `true` with the order of the protocol
   (see agc_runq); a removal may be relaxed, since the lock orders it with the pushes. */
static void note_work(agc_runq *q) { atomic_store_explicit(&q->work, q->first != NULL, memory_order_relaxed); }

static void link_last(agc_runq *q, agc_task *t) {
  t->next = NULL;
  if (q->last)
    q->last->next = t;
  else
    q->first = t;
  q->last = t;
}

/* The caller has set the state of the task already. The link is written under the lock, so whoever pops the task sees
   everything the pusher wrote to it, and the signal comes after the unlock (§16.3, "Wake after publish"). */
static void push(agc_runq *q, agc_task *t, bool own) {
  if (q->solo) {
    link_last(q, t);
    return;
  }
  queue_lock(q);
  /* An own push into an empty queue neither signals nor tells the spinners: the pusher pops the task next
     (agc_runq_push_own), and a scheduler that stops spinning still finds it under the lock in its wait. */
  bool alone = own && !q->first;
  link_last(q, t);
  if (alone) {
    queue_unlock(q);
    return;
  }
  /* A spinner takes the task, or finds it under this lock when it stops spinning: no futex wake. `spinning` is read
     before `work` is published, so a spinner cannot see the task and leave between the two and cost a spare signal. */
  bool wake = atomic_load_explicit(&q->spinning, memory_order_seq_cst) == 0;
  atomic_store_explicit(&q->work, true, memory_order_seq_cst);
  if (wake) q->signals++;
  queue_unlock(q);
  if (wake) agc_sys_cond_signal(&q->wake);
}

void agc_runq_push(agc_runq *q, agc_task *t) { push(q, t, false); }

/* The push of the task whose turn just ended on the calling scheduler, when that scheduler pops the queue next (its
   runnext slot is empty). If the queue was empty, the task is the first one it pops, so no other scheduler is woken for
   it: one CPU-bound task that yields at every turn would otherwise wake an idle scheduler per turn and move between
   cores (#627). If the caller takes a task from its slot first after all, it sends the skipped wake with
   agc_runq_kick. A queue that already held tasks signals as agc_runq_push does: the caller pops the first of those,
   and this task needs a scheduler of its own. */
void agc_runq_push_own(agc_runq *q, agc_task *t) { push(q, t, true); }

/* The wake that agc_runq_push_own skipped, sent when its caller runs another task before it pops (a task woken into its
   runnext slot at the turn boundary): if the queue still holds a task, it publishes `work` for the spinners and, when
   none spins, signals one waiter, as agc_runq_push would have. An empty queue (the task was taken) sends nothing. */
void agc_runq_kick(agc_runq *q) {
  if (q->solo) return;
  queue_lock(q);
  bool queued = q->first != NULL;
  bool wake = queued && atomic_load_explicit(&q->spinning, memory_order_seq_cst) == 0;
  if (queued) atomic_store_explicit(&q->work, true, memory_order_seq_cst);
  if (wake) q->signals++;
  queue_unlock(q);
  if (wake) agc_sys_cond_signal(&q->wake);
}

static agc_task *take_first(agc_runq *q) {
  agc_task *t = q->first;
  if (!t) return NULL;
  q->first = t->next;
  if (!q->first) q->last = NULL;
  t->next = NULL;
  return t;
}

/* One task, never a batch: the other schedulers would idle with work waiting. NULL when the queue is empty. */
agc_task *agc_runq_pop(agc_runq *q) {
  if (q->solo) return take_first(q);
  queue_lock(q);
  agc_task *t = take_first(q);
  if (t) note_work(q);
  queue_unlock(q);
  return t;
}

/* The pop of an idle scheduler: waits until a task is queued or the run has ended, and returns NULL only for the end.
   A solo queue has no other thread to push, so it never waits and returns NULL when empty. The wait is a loop that
   tests the queue and the flag again: a condvar may return with no signal, and Boehm's suspend signals interrupt it.
   Both are tested under the lock that the pusher and agc_runq_end take, so no wake falls between the test and the
   wait (§16.3, "Idle schedulers"). An ended queue returns NULL even if tasks are left: the run is over. A nudge
   (agc_runq_nudge) also ends the wait with NULL when no task is queued; the caller tells the two apart with
   agc_runq_take_nudge. */
static bool must_wait(const agc_runq *q) {
  return !q->first && !atomic_load_explicit(&q->ended, memory_order_relaxed) &&
         !atomic_load_explicit(&q->nudged, memory_order_relaxed);
}

/* The task a waiting or spinning scheduler leaves with, under the lock: none once the run has ended. When it leaves
   with a task, more are queued, others wait and nobody spins, it passes the wake on (*CHAIN, signalled by the caller
   after the unlock): a spinner absorbs the signals of every push it sees, and this chain wakes one parked scheduler
   per task taken until the queue is empty or a scheduler spins again. */
static agc_task *take_waited(agc_runq *q, bool *chain) {
  *chain = false;
  if (atomic_load_explicit(&q->ended, memory_order_relaxed)) return NULL;
  agc_task *t = take_first(q);
  if (!t || q->solo) return t;
  note_work(q);
  *chain = q->first && q->idle && atomic_load_explicit(&q->spinning, memory_order_seq_cst) == 0;
  if (*chain) q->signals++;
  return t;
}

/* The end of a wait or a spin: unlocks, then sends the chained wake if take_waited asked for one. */
CC_RELEASES(q->lock) static agc_task *leave_with(agc_runq *q, agc_task *t, bool chain) {
  queue_unlock(q);
  if (chain) agc_sys_cond_signal(&q->wake);
  return t;
}

/* Under the lock: the caller is about to wait. The one that makes every scheduler idle wakes the I/O thread for the
   stall check (on_idle, a uv_async_send) after the unlock, as a push signals (§16.3, "Wake after publish"), so no
   other thread waits on the lock for that system call. The caller then takes the lock again and must test its wait
   condition again before it waits: a push, a nudge or the end that falls in the gap signals no waiter, and that test
   finds it. The idle count was published under the lock before the wake, so the I/O thread sees it; in the gap the
   caller makes no work, so a stall check that counts it as waiting is still right. */
static void enter_idle(agc_runq *q) {
  if (++q->idle != q->count || !q->on_idle) return;
  queue_unlock(q);
  q->on_idle(q->on_idle_data);
  queue_lock(q);
}

static void leave_idle(agc_runq *q) {
  q->idle--;
  q->epoch++;
}

/* Runs marked blocked, so it reads the queue but takes no task. The time left is read here, since entering the blocked
   state may have waited for a collection. */
static void sleep_now(void *arg) {
  const sleep_call *s = arg;
  agc_runq *q = s->q;
  queue_lock(q);
  if (must_wait(q) && s->due_ms == UINT64_MAX) {
    agc_sys_cond_wait(&q->wake, &q->lock);
  } else if (must_wait(q)) {
    uint64_t now = agc_clock_ms();
    /* At most an hour per wait, so the nanoseconds never overflow; the caller's loop waits again for the rest. */
    uint64_t left = s->due_ms - now < WAIT_SLICE_MS ? s->due_ms - now : WAIT_SLICE_MS;
    if (now < s->due_ms) (void)agc_sys_cond_timedwait(&q->wake, &q->lock, left * UINT64_C(1000000));
  }
  queue_unlock(q);
}

agc_task *agc_runq_wait(agc_runq *q) { return agc_runq_wait_until(q, UINT64_MAX); }

/* The wait of an idle scheduler that has a timer: as agc_runq_wait, but it also returns NULL once agc_clock_ms reaches
   DUE_MS, with no task (docs/vm/16-architecture.md §16.9, "Timers"). The caller tells the end, a nudge and the deadline
   apart by asking the queue and the clock. Only the scheduler that owns the nearest deadline waits timed; the others wait
   untimed, so one deadline does not wake every idle scheduler. A solo queue never waits.
   The sleep keeps no dead object alive (#2360). It is marked blocked for the collector, which would scan the vector
   registers of a stopped thread: they keep what the last turn, or the thread that started this one, left there. The
   caller clears the stack below its own frame first (agc_gc_clear_stack): the frames of the wait have gaps, this one
   too, that would show the last turn's pointers. */
agc_task *agc_runq_wait_until(agc_runq *q, uint64_t due_ms) {
  bool chain;
  if (q->solo) return take_waited(q, &chain);
  queue_lock(q);
  bool idle = false;
  while (must_wait(q)) {
    if (due_ms != UINT64_MAX && agc_clock_ms() >= due_ms) break;
    if (!idle) {
      idle = true;
      /* enter_idle may drop the lock: test the queue and the clock again before the wait. */
      enter_idle(q);
      continue;
    }
    /* Without the lock: entering and leaving the blocked state take the collector's lock, which is held through a
       collection. sleep_now and the loop test the queue again, so a wake in the gaps is not lost. */
    queue_unlock(q);
    sleep_call call = {q, due_ms};
    agc_gc_blocking(sleep_now, &call);
    queue_lock(q);
  }
  if (idle) leave_idle(q);
  agc_task *t = take_waited(q, &chain);
  return leave_with(q, t, chain);
}

/* `calibrated` holds the nanoseconds that PAUSE_CALIBRATION pauses took, timed once by the first caller (a race times
   it twice, and either result will do): a pause takes from a few to over a hundred cycles, by the CPU. */
uint64_t agc_pauses_for(uint64_t ns) {
  static _Atomic uint64_t calibrated;
  uint64_t took = atomic_load_explicit(&calibrated, memory_order_relaxed);
  if (!took) {
    uint64_t start = agc_sys_hrtime_ns();
    for (unsigned k = 0; k < PAUSE_CALIBRATION; k++) AGC_CPU_PAUSE();
    took = agc_sys_hrtime_ns() - start;
    if (!took) took = 1;
    atomic_store_explicit(&calibrated, took, memory_order_relaxed);
  }
  return ns > UINT64_MAX / PAUSE_CALIBRATION ? ns / took * PAUSE_CALIBRATION : ns * PAUSE_CALIBRATION / took;
}

/* Sets the spin of idle schedulers: at most MAX of them spin at once, each for about BUDGET_NS at level 0, as a count
   of pauses (at least one round of each step). Called before the scheduler threads start; a queue that is never set
   up never spins (one scheduler, the C tests). */
void agc_runq_spin_setup(agc_runq *q, uint32_t max, uint64_t budget_ns) {
  q->spin_max = max;
  uint64_t pauses = agc_pauses_for(budget_ns);
  uint64_t least = (uint64_t)2 * AGC_SPIN_PAUSES_MAX;
  q->spin_pauses = pauses < least ? least : pauses;
}

/* Joins the spinners if fewer than spin_max spin. *ALONE says whether no other scheduler spun then. */
static bool join_spinners(agc_runq *q, bool *alone) {
  uint32_t n = atomic_load_explicit(&q->spinning, memory_order_relaxed);
  do {
    if (n >= q->spin_max) return false;
  } while (!atomic_compare_exchange_weak_explicit(&q->spinning, &n, n + 1, memory_order_seq_cst,
                                                  memory_order_relaxed));
  *alone = n == 0;
  return true;
}

/* Something for a spinner to stop for: a task, a nudge or the end. */
static bool spin_found(agc_runq *q) {
  return atomic_load_explicit(&q->work, memory_order_seq_cst) ||
         atomic_load_explicit(&q->nudged, memory_order_relaxed) ||
         atomic_load_explicit(&q->ended, memory_order_relaxed);
}

static uint64_t spin_budget(const agc_runq *q, uint32_t level) {
  return q->spin_pauses > UINT64_MAX >> level ? UINT64_MAX : q->spin_pauses << level;
}

/* An up/down count: a spin that took a task doubles the scheduler's next budget, up to AGC_SPIN_LEVEL_MAX doublings,
   and one that took none halves it. Pushes that keep coming within the longest budget (the clients of one busy task,
   #1362) hold the level at its top, so a spinner takes them with no futex wake per task; while none comes within the
   least budget, the level falls to 0 and stays there. Only a scheduler that spins alone has the longer budget and
   changes its level, so at most one core spins for long. */
void agc_runq_adapt(uint32_t *level, bool took) {
  if (took)
    *level += *level < AGC_SPIN_LEVEL_MAX;
  else
    *level -= *level > 0;
}

/* The busy wait of an idle scheduler before it waits on the condvar: it polls `work` with growing runs of CPU pauses
   (1, 2, 4, ... AGC_SPIN_PAUSES_MAX between two looks), never a system sleep, until a task shows up or its budget has
   passed: spin_budget of *LEVEL (the caller's own count, 0 at first) when no other scheduler spins, else spin_pauses.
   It leaves the spinners before it takes the lock, so a push from then on signals or is found by its wait. Its take
   starts the chained wake of take_waited: the pushes it absorbed sent no signal. NULL when it found no task (the
   caller waits, and that wait returns at once on a nudge or the end); also NULL at once when spinning is off or
   spin_max spin. */
agc_task *agc_runq_spin(agc_runq *q, uint32_t *level) {
  bool alone;
  if (q->solo || !join_spinners(q, &alone)) return NULL;
  uint64_t budget = alone ? spin_budget(q, *level) : q->spin_pauses;
  uint64_t spent = 0;
  unsigned pauses = 1;
  bool found;
  while (!(found = spin_found(q)) && spent < budget) {
    spent += pauses;
    pauses = agc_spin_step(pauses);
  }
  atomic_fetch_sub_explicit(&q->spinning, 1, memory_order_seq_cst);
  agc_task *t = NULL;
  if (found) {
    bool chain;
    queue_lock(q);
    t = take_waited(q, &chain);
    (void)leave_with(q, t, chain);
  }
  if (alone) agc_runq_adapt(level, t != NULL);
  return t;
}

/* False at once when spinning is off (agc_runq_spin_setup was not called). */
bool agc_runq_spin_until(const agc_runq *q, uint32_t level, bool (*found)(void *arg), void *arg) {
  if (!q->spin_pauses) return false;
  uint64_t budget = spin_budget(q, level);
  uint64_t spent = 0;
  unsigned pauses = 1;
  bool seen;
  while (!(seen = found(arg)) && spent < budget) {
    spent += pauses;
    pauses = agc_spin_step(pauses);
  }
  return seen;
}

agc_runq_counts agc_runq_stats(agc_runq *q) {
  queue_lock(q);
  agc_runq_counts c = {atomic_load(&q->spinning), q->idle, q->signals};
  queue_unlock(q);
  return c;
}

/* Asks one scheduler to run the service work (agc_io_service). The flag is set under the lock and the signal comes
   after the unlock; one waiter is enough, because the service takes the whole list. While a scheduler spins it sends
   none, as a push does: the spinner sees the flag (spin_found), and one that stops spinning finds it in its wait. */
void agc_runq_nudge(agc_runq *q) {
  if (q->solo) {
    atomic_store_explicit(&q->nudged, true, memory_order_relaxed);
    return;
  }
  queue_lock(q);
  bool wake = atomic_load_explicit(&q->spinning, memory_order_seq_cst) == 0;
  atomic_store_explicit(&q->nudged, true, memory_order_seq_cst);
  if (wake) q->signals++;
  queue_unlock(q);
  if (wake) agc_sys_cond_signal(&q->wake);
}

bool agc_runq_nudged(const agc_runq *q) { return atomic_load_explicit(&q->nudged, memory_order_relaxed); }

/* True for the one caller that clears the flag. It clears before it takes the work, and the work was published before
   the nudge, so a nudge that falls after the clear is seen by the next waiter. */
bool agc_runq_take_nudge(agc_runq *q) {
  if (q->solo) return atomic_exchange_explicit(&q->nudged, false, memory_order_relaxed);
  queue_lock(q);
  bool was = atomic_exchange_explicit(&q->nudged, false, memory_order_relaxed);
  queue_unlock(q);
  return was;
}

/* The run is over: every agc_runq_wait returns NULL, now and later. The flag changes under the lock, as the wait
   reads it, and the broadcast comes after the unlock. */
void agc_runq_end(agc_runq *q) {
  if (q->solo) {
    atomic_store_explicit(&q->ended, true, memory_order_relaxed);
    return;
  }
  queue_lock(q);
  atomic_store_explicit(&q->ended, true, memory_order_relaxed);
  queue_unlock(q);
  agc_sys_cond_broadcast(&q->wake);
}

static bool unlink_from(agc_runq *q, const agc_task *t) {
  agc_task *previous = NULL;
  for (agc_task *k = q->first; k; previous = k, k = k->next) {
    if (k != t) continue;
    if (previous)
      previous->next = k->next;
    else
      q->first = k->next;
    if (q->last == k) q->last = previous;
    k->next = NULL;
    return true;
  }
  return false;
}

/* Takes a task out of the middle of the queue (a cancel of a ready task). O(n), under the lock. False when the task
   is not in the queue, which for a READY task means a waker set the state and has not pushed yet. */
bool agc_runq_remove(agc_runq *q, const agc_task *t) {
  if (q->solo) return unlink_from(q, t);
  queue_lock(q);
  bool found = unlink_from(q, t);
  if (found) note_work(q);
  queue_unlock(q);
  return found;
}

/* A scheduler thread starts using the queue. */
void agc_runq_add_scheduler(agc_runq *q) {
  queue_lock(q);
  q->count++;
  queue_unlock(q);
}

/* FN runs without the queue's lock, on the scheduler that makes every scheduler idle, just before it waits
   (enter_idle). It may run on two schedulers at once (one still in FN when another goes idle last), so FN must be
   thread-safe. Set before the first scheduler thread starts. */
void agc_runq_on_idle(agc_runq *q, void (*fn)(void *data), void *data) {
  q->on_idle = fn;
  q->on_idle_data = data;
}

/* True when every scheduler waits in an empty queue with no nudge and the run has not ended; EPOCH says when, for
   agc_runq_still_quiet. While that holds no scheduler can make work, so whatever else the caller then finds idle stays
   idle, unless the epoch moved: a scheduler woke in between. */
bool agc_runq_quiet(agc_runq *q, uint64_t *epoch) {
  queue_lock(q);
  bool quiet = q->count && q->idle == q->count && must_wait(q);
  *epoch = q->epoch;
  queue_unlock(q);
  return quiet;
}

bool agc_runq_still_quiet(agc_runq *q, uint64_t epoch) {
  queue_lock(q);
  bool quiet = q->epoch == epoch && q->idle == q->count && must_wait(q);
  queue_unlock(q);
  return quiet;
}
