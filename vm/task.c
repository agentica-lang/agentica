/*
 * The scheduler: agc_vm_run (a FIFO run queue, one turn per task, libuv polled
 * between turns), park and wake, spawn, task groups, and cancellation (children
 * first). It also reports unobserved crashes. Core layer. Design:
 * docs/vm/10-io-scheduler.md §10.2.1 and docs/vm/14-core-invariants.md.
 */
#include "aot.h"
#include "core.h"
#include "jit/jit.h"

#include <inttypes.h>
#include <string.h>

/* Wakes between schedulers (docs/vm/16-architecture.md §16.9): a scheduler runs the task in its runnext slot at most
   RUNNEXT_LIMIT times in a row before it looks at the global queue, and an idle scheduler spins for AGC_SPIN_BUDGET_NS
   before it waits on the queue's condvar; the one that spins alone, up to 2^AGC_SPIN_LEVEL_MAX times that while its
   spins find tasks. */
#define RUNNEXT_LIMIT 3u
/* What else a run that cannot start a scheduler thread can do (agc_thread_start_failed). */
#define SCHEDULERS_FIX "set AGENTICA_SCHEDULERS=1"
/* The fields of a gc trace `alloc` line (trace_alloc). */
#define ALLOC_FIELDS                                                                                             \
  " scanned_objects=%" PRIu64 " scanned_bytes=%" PRIu64 " atomic_objects=%" PRIu64 " atomic_bytes=%" PRIu64 \
  " large_objects=%" PRIu64 " large_bytes=%" PRIu64 " freed_objects=%" PRIu64 " freed_bytes=%" PRIu64
#define ALLOC_VALUES(c)                                                                                              \
  (c).scanned_objects, (c).scanned_bytes, (c).atomic_objects, (c).atomic_bytes, (c).large_objects, (c).large_bytes, \
    (c).freed_objects, (c).freed_bytes

/* A set of pointers (open addressing, a power-of-two capacity, at most half full): the containers a walk has seen
   and the resources it has found. Values are immutable and may share parts, so without it a value made of shared
   halves would cost its unfolded size, which can be exponential in its memory. */
typedef struct {
  const void **slots;
  size_t count, capacity;
} pointer_set;

/* The values a spawn_owning walk has still to visit (claim_all). */
typedef struct {
  agc_value *items;
  size_t count, capacity;
} value_stack;

/* An ended task with nothing pending (`closing` is 0): an await of it returns at once and its monitors have fired. */
static bool settled(const agc_task *t) { return t->state == AGC_TASK_DONE && !t->closing; }

/* The state READY means "in the run queue": a task that spawns, yields or is woken is READY before it is pushed. The
   store is sequentially consistent because a cancel of a task that yields is a store-then-load pair like the one at the
   park (cancel_one stores the flag and reads the state; this stores the state and agc_task_next reads the flag): with
   weaker orders both could miss the other on a weakly ordered machine and the cancel would wait for another turn. */
static void enqueue(agc_vm *vm, agc_task *t) {
  atomic_store_explicit(&t->state, AGC_TASK_READY, memory_order_seq_cst);
  agc_runq_push(vm->rt->runq, t);
}

/* The end of a turn that leaves T ready (a yield, or a wake during its own turn). A scheduler thread with an empty
   runnext slot pops the queue next, so it pushes T as its own (agc_runq_push_own): with no other task queued T stays
   on this scheduler and no idle one is woken (#627). A timer or a service end at this turn boundary may still fill the
   slot, and the slot's task runs first, maybe for long (a long builtin, a native call); `own_pending` makes next_ready
   send the skipped wake then (agc_runq_kick), so an idle scheduler takes T. */
static void requeue(agc_vm *vm, agc_task *t) {
  if (!vm->runnext_on || vm->runnext) {
    enqueue(vm, t);
    return;
  }
  atomic_store_explicit(&t->state, AGC_TASK_READY, memory_order_seq_cst);
  vm->own_pending = true;
  agc_runq_push_own(vm->rt->runq, t);
}

/* A waker acts only on a task that waits (docs/vm/10-io-multicore.md §10.2.3), and the CAS lets one waker win, so a
   task is queued at most once. A PARKED task is in no queue: the winner makes it READY and pushes it. A PARKING task
   is still in its own turn, or a sweeper took it back from PARKED for an evacuation (young_sweep): the winner only
   marks it WOKEN and queues nothing; the scheduler finds the mark when it tries to publish PARKED
   (agc_task_commit_park) and queues the task itself. acq_rel: whoever runs the task next sees
   what the waker wrote first (a job's result). Any other state is a stale wake and changes nothing. */
void agc_task_wake(agc_vm *vm, agc_task *t, const char *by) {
  agc_task_state seen = atomic_load_explicit(&t->state, memory_order_acquire);
  while (seen == AGC_TASK_PARKING || seen == AGC_TASK_PARKED) {
    agc_task_state next = seen == AGC_TASK_PARKED ? AGC_TASK_READY : AGC_TASK_WOKEN;
    if (!atomic_compare_exchange_weak_explicit(&t->state, &seen, next, memory_order_acq_rel, memory_order_acquire))
      continue;
    if (next == AGC_TASK_READY) {
      AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "wake task=%" PRIu64 " by=%s", t->id, by);
      /* A wake by a scheduler thread keeps the task on that scheduler when its slot is free: the waker's turn ends
         soon, and the task runs next on the same core, with no lock of the queue and no futex wake. A full slot keeps
         its task; the new one goes to the queue. */
      if (vm->runnext_on && !vm->runnext)
        vm->runnext = t;
      else
        agc_runq_push(vm->rt->runq, t);
    } else {
      AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "woken task=%" PRIu64 " by=%s", t->id, by);
    }
    return;
  }
}

bool agc_task_waiting(const agc_task *t) {
  agc_task_state seen = t->state;
  return seen == AGC_TASK_PARKING || seen == AGC_TASK_PARKED;
}

/* A task whose turn has not ended: it runs, is on its way to PARKED, or was woken on that way. */
static bool executing(const agc_task *t) {
  agc_task_state seen = t->state;
  return seen == AGC_TASK_RUNNING || seen == AGC_TASK_PARKING || seen == AGC_TASK_WOKEN;
}

void agc_task_enqueue(agc_task **head, agc_task **tail, agc_task *t) {
  t->wait_next = NULL;
  if (*tail)
    (*tail)->wait_next = t;
  else
    *head = t;
  *tail = t;
}

void agc_task_wake_all(agc_vm *vm, agc_task **head, agc_task **tail, const char *by) {
  agc_sync_assert(vm);
  agc_task *t = *head;
  *head = *tail = NULL;
  while (t) {
    agc_task *next = t->wait_next;
    t->wait_next = NULL;
    agc_task_wake(vm, t, by);
    t = next;
  }
}

void agc_task_remove(agc_task **head, agc_task **tail, const agc_task *t) {
  agc_task *previous = NULL;
  for (agc_task *k = *head; k; previous = k, k = k->wait_next) {
    if (k != t) continue;
    if (previous)
      previous->wait_next = k->wait_next;
    else
      *head = k->wait_next;
    if (*tail == k) *tail = previous;
    k->wait_next = NULL;
    return;
  }
}

/* The span of the instruction that the top frame of T runs, a builtin's call when the frame is a function's; 0 for a
   native frame. */
static uint32_t running_span(const agc_vm *vm, const agc_task *t) {
  const agc_program *p = vm->rt->program;
  if (!t->frame_count) return 0;
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  if (frame->native || frame->function >= p->function_count) return 0;
  const agc_function *fn = &p->functions[frame->function];
  return frame->pc > 0 && frame->pc <= fn->count ? fn->spans[frame->pc - 1] : 0;
}

/* The refusal of a wait inside a callback of native code, which agc_task_parking makes: C waits for the callback on
   the scheduler's stack. A caller that has already seen vm->task->callbacks calls it directly, so a reader (and an
   analyzer) sees that the code after it never runs. */
_Noreturn void agc_task_refuse_wait(agc_vm *vm) {
  agc_fail(vm, "RUNTIME-NATIVE-CALLBACK", "a callback of native code cannot wait: C waits for it to return",
           running_span(vm, vm->task));
}

/* Starts a wait (§10.2.3): the running task becomes PARKING. It is called BEFORE the wait is registered (before the
   task joins a waiter list, posts a request or starts a job), then the code registers, looks at its condition and
   either parks (agc_task_park) or gives up (agc_task_unpark). From the mark on, a wake finds PARKING and sets WOKEN
   instead of being dropped as the stale wake of a running task, so a wake between the registration and the end of
   the turn cannot be lost. Only the thread that runs the task writes RUNNING, and a waker acts on PARKING and PARKED
   only, so the check and the store cannot race. A second call in the same turn keeps what it finds: a waker may have
   changed PARKING to WOKEN, and a store would erase that. The release store orders the mark before the registration
   that a waker's acquire load reads. */
void agc_task_parking(agc_vm *vm) {
  agc_task *t = vm->task;
  /* Before anything is registered, so the failure leaves no wait behind. */
  if (t->callbacks) agc_task_refuse_wait(vm);
  if (atomic_load_explicit(&t->state, memory_order_relaxed) == AGC_TASK_RUNNING)
    atomic_store_explicit(&t->state, AGC_TASK_PARKING, memory_order_release);
}

void agc_task_check_park(agc_vm *vm, const char *message, uint32_t span) {
  if (vm->task->callbacks) agc_fail(vm, "RUNTIME-NATIVE-CALLBACK", message, span);
  (void)agc_io_loop(vm);
}

void agc_task_check_wait(agc_vm *vm) {
  if (vm->task->callbacks) agc_task_refuse_wait(vm);
  (void)agc_io_loop(vm);
}

/* The wait is not needed after all (the condition is already true, or the task was cancelled): back to RUNNING from
   PARKING or from WOKEN, whichever a waker left. A task that was woken has nothing to do with the wake, which was
   only a hint. */
void agc_task_unpark(agc_vm *vm) {
  agc_task *t = vm->task;
  agc_task_state seen = atomic_load_explicit(&t->state, memory_order_acquire);
  while (seen == AGC_TASK_PARKING || seen == AGC_TASK_WOKEN)
    if (atomic_compare_exchange_weak_explicit(&t->state, &seen, AGC_TASK_RUNNING, memory_order_acq_rel,
                                              memory_order_acquire))
      return;
}

/* Says that this turn ends in a wait: the interpreter parks the task when the builtin returns (park_task in
   interp.c), and with `retry` it runs the builtin again when the task resumes. The caller marked the task already
   (agc_task_parking, once per park, before it registered anything), and the state is not touched here or by anything
   after this call: the scheduler publishes PARKED in agc_vm_run, after it has finished with the task. A caller that
   forgot the mark ends its turn as RUNNING; the commit fails and the scheduler queues the task, so it spins instead of
   waiting, which a test shows at once. */
void agc_task_park(agc_vm *vm, bool retry) {
  agc_task *t = vm->task;
  t->parking = true;
  t->retry = retry;
}

/* The end of a turn that waits: PARKING to PARKED, the one CAS that decides. It holds unless a waker got in first,
   and then the state is WOKEN and nobody queued the task: the caller queues it, and its next turn looks at the wait
   again (a job's result is taken by `resume`, a retry runs the builtin again). The CAS is the last access of the
   scheduler to the task: once the task is PARKED a waker may queue it and another scheduler run it, or a sweeper take
   it back to PARKING (young_sweep), which then publishes the park with this CAS as well. */
bool agc_task_commit_park(agc_task *t) {
  agc_task_state expected = AGC_TASK_PARKING;
  return atomic_compare_exchange_strong_explicit(&t->state, &expected, AGC_TASK_PARKED, memory_order_seq_cst,
                                                 memory_order_seq_cst);
}

/* Takes a PARKED task for the caller, the way a waker does but without queueing it: PARKED to READY. Whoever wins the
   CAS owns the task (nobody else can queue or run it) and either pushes it or ends it. The cancel uses it (cancel_one,
   agc_task_end_turn); a loser finds the state changed by a waker, who queues the task. */
bool agc_task_claim(agc_task *t) {
  agc_task_state expected = AGC_TASK_PARKED;
  return atomic_compare_exchange_strong_explicit(&t->state, &expected, AGC_TASK_READY, memory_order_acq_rel,
                                                 memory_order_acquire);
}

void agc_task_stepper(agc_vm *vm, agc_stepper *stepper) {
  if (!stepper->evac) agc_fail(vm, "RUNTIME-INTERNAL", "a stepper without an evac hook", 0);
  vm->task->stepper = stepper;
}

void agc_stepper_holds_none(agc_evac *e, agc_stepper *self) {
  (void)e;
  (void)self;
}

/* The node in T's list of the link between T and PEER, or NULL. Both lists are walked together, so the walk stops
   when the shorter one ends: O(1) for a worker with one link, whatever its supervisor holds. */
static agc_link *link_to(const agc_task *t, const agc_task *peer) {
  for (agc_link *a = t->links, *b = peer->links; a && b; a = a->next, b = b->next) {
    if (a->peer == peer) return a;
    if (b->peer == t) return b->twin;
  }
  return NULL;
}

static void adopt(agc_vm *vm, agc_task *parent, agc_task *child) {
  agc_sync_assert(vm);
  child->parent = parent;
  child->linked = link_to(child, parent) != NULL;
  child->prev_sibling = NULL;
  child->next_sibling = parent->children;
  if (parent->children) parent->children->prev_sibling = child;
  parent->children = child;
}

static void link_push(agc_task *t, agc_link *l) {
  l->prev = NULL;
  l->next = t->links;
  if (t->links) t->links->prev = l;
  t->links = l;
}

static void link_drop(agc_task *t, agc_link *l) {
  if (l->prev)
    l->prev->next = l->next;
  else
    t->links = l->next;
  if (l->next) l->next->prev = l->prev;
  l->next = l->prev = NULL;
}

/* Links A and B both ways, A and B not linked yet (Task.link checks, a Task.spawn_link child is new); `linked` follows
   a link between a task and its tree parent. Under rt->sync. */
static void link_tasks(agc_vm *vm, agc_task *a, agc_task *b) {
  agc_sync_assert(vm);
  agc_link *la = agc_alloc(sizeof *la), *lb = agc_alloc(sizeof *lb);
  la->peer = b;
  lb->peer = a;
  la->twin = lb;
  lb->twin = la;
  link_push(a, la);
  link_push(b, lb);
  if (a->parent == b) a->linked = true;
  if (b->parent == a) b->linked = true;
}

/* Removes the link of node L of T, at both ends. Under rt->sync. */
static void unlink_pair(agc_task *t, agc_link *l) {
  agc_task *peer = l->peer;
  agc_link *twin = l->twin;
  if (t->parent == peer) t->linked = false;
  if (peer->parent == t) peer->linked = false;
  link_drop(peer, twin);
  link_drop(t, l);
}

static void leave_parent(agc_task *t) {
  if (t->prev_sibling)
    t->prev_sibling->next_sibling = t->next_sibling;
  else if (t->parent)
    t->parent->children = t->next_sibling;
  if (t->next_sibling) t->next_sibling->prev_sibling = t->prev_sibling;
  t->parent = t->prev_sibling = t->next_sibling = NULL;
}

static void trace_spawn(const agc_vm *vm, const agc_task *t, const agc_task *parent) {
  const agc_trace *tr = &vm->rt->trace;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_SCHED) || !t->frame_count) return;
  const agc_string *name = vm->rt->program->functions[t->frames[0].function].name;
  if (parent && parent->group)
    AGC_TRACE(tr, AGC_TRACE_SCHED, "spawn task=%" PRIu64 " parent=group:%" PRIu64 " fn=%.*s", t->id,
              parent->parent ? parent->parent->id : 0, agc_trace_len(name->bytes), name->data);
  else
    AGC_TRACE(tr, AGC_TRACE_SCHED, "spawn task=%" PRIu64 " parent=%" PRIu64 " fn=%.*s", t->id, parent ? parent->id : 0,
              agc_trace_len(name->bytes), name->data);
}

/* A child made but not yet started: no scheduler can run it, so the caller sets its random stream (and a test its own
   mark) here. Once start_child enqueues it, another scheduler may run it at once (N > 1), and a field written after
   that would race with its first turn: an unset stream is all zero, and Random.int never ends on it. */
static agc_task *make_child(agc_vm *vm, agc_task *parent, agc_value fn, const agc_value *args, uint32_t argc,
                            uint32_t span) {
  agc_task *child = agc_new_task(vm);
  child->input_seen = vm->rt->in.eof_seq;
  child->service = parent->service;
  child->test = child->service ? NULL : vm->task->test;
  /* Counted as done from the start, so Task.pending_count (made - done) never sees it; finish_task skips it. */
  if (child->service) atomic_fetch_add_explicit(&vm->rt->tasks_done, 1, memory_order_relaxed);
  child->spawned = true;
  child->spawn_span = span;
  agc_task_call(vm, child, fn, 0, args, argc, 0, span);
  /* The captures and the arguments, now in the child's registers. */
  uint32_t registers = agc_young_on ? vm->rt->program->functions[child->frames[0].function].registers : 0;
  for (uint32_t k = 0; k < registers; k++) child->regs[k] = agc_escape(child->regs[k]);
  return child;
}

/* A service root: a node like agc_task_group that never runs, but it has no parent, so no task's crash, cancel or end
   reaches it, and Test.test finds no leftover under the caller. Its descendants are service tasks: Task.pending_count
   leaves them out and they are in no test. They end by themselves or with the run. */
static agc_task *service_root(void) {
  agc_task *root = agc_alloc(sizeof(agc_task));
  root->group = true;
  root->service = true;
  atomic_store_explicit(&root->state, AGC_TASK_PARKED, memory_order_relaxed);
  root->result = agc_void();
  return root;
}

/* The home slot of the monitor with Ref number REF in a table of CAP slots (a power of two): a Fibonacci hash, so
   the numbers, given in order, spread over the table. */
static size_t monitor_home(uint64_t ref, size_t cap) {
  return (size_t)((ref * UINT64_C(0x9E3779B97F4A7C15)) >> 32) & (cap - 1);
}

static void monitor_place(agc_monitor **slots, size_t cap, agc_monitor *m) {
  size_t at = monitor_home(m->ref, cap);
  while (slots[at]) at = (at + 1) & (cap - 1);
  slots[at] = m;
}

/* Adds M to rt->monitor_slots, which stays at most three quarters full (linear probing). It grows under rt->sync and
   never shrinks, by choice: its size follows the peak count of live monitors. */
static void monitor_table_put(agc_vm *vm, agc_monitor *m) {
  agc_sync_assert(vm);
  agc_runtime *rt = vm->rt;
  if (agc_size_mul(agc_size_add(rt->monitor_count, 1), 4) > agc_size_mul(rt->monitor_cap, 3)) {
    size_t cap = rt->monitor_cap ? agc_size_mul(rt->monitor_cap, 2) : 16;
    agc_monitor **slots = agc_alloc(agc_size_mul(cap, sizeof *slots));
    for (size_t k = 0; k < rt->monitor_cap; k++)
      if (rt->monitor_slots[k]) monitor_place(slots, cap, rt->monitor_slots[k]);
    rt->monitor_slots = slots;
    rt->monitor_cap = cap;
  }
  monitor_place(rt->monitor_slots, rt->monitor_cap, m);
  rt->monitor_count++;
}

/* Takes the monitor of Ref number REF out of the table, or gives NULL. No tombstones: each later entry of the run
   moves back into the hole unless its home lies after the hole (cyclically), so every lookup still reaches it. */
static agc_monitor *monitor_table_take(agc_vm *vm, uint64_t ref) {
  agc_sync_assert(vm);
  agc_runtime *rt = vm->rt;
  if (!rt->monitor_cap) return NULL;
  agc_monitor **slots = rt->monitor_slots;
  size_t mask = rt->monitor_cap - 1, hole = monitor_home(ref, rt->monitor_cap);
  while (slots[hole] && slots[hole]->ref != ref) hole = (hole + 1) & mask;
  agc_monitor *found = slots[hole];
  if (!found) return NULL;
  for (size_t next = (hole + 1) & mask; slots[next]; next = (next + 1) & mask) {
    size_t home = monitor_home(slots[next]->ref, rt->monitor_cap);
    if (((next - home) & mask) >= ((next - hole) & mask)) {
      slots[hole] = slots[next];
      hole = next;
    }
  }
  slots[hole] = NULL;
  rt->monitor_count--;
  return found;
}

static void add_monitor(agc_task *t, agc_monitor *m) {
  m->prev = NULL;
  m->next = t->monitors;
  if (t->monitors) t->monitors->prev = m;
  t->monitors = m;
}

/* Unlinks M only while it is on its task's list: a fired monitor left the list in fire_monitors, and its `next` is
   stale. */
static void drop_monitor(agc_monitor *m) {
  if (!m->prev && m->target->monitors != m) return;
  if (m->prev) m->prev->next = m->next;
  else m->target->monitors = m->next;
  if (m->next) m->next->prev = m->prev;
  m->next = m->prev = NULL;
}

/* The notice of a settled task: TaskDown(task_id, reason, code, message, file, line, column), with the reason read as
   Task.await reads it (a crash first, then a cancel). For a crash the rest is its diagnostic: the stable code, the
   message and where the error was raised, the parts of the crash text of Task.await_result; otherwise "" and 0. */
static agc_value monitor_down(agc_vm *vm, const agc_task *t) {
  const agc_runtime *rt = vm->rt;
  uint32_t reason = t->crashed ? rt->exit_crashed : t->cancelled ? rt->exit_cancelled : rt->exit_ok;
  agc_struct *s = agc_new_struct(rt->down_struct, 7);
  agc_value empty = agc_string_value(rt->empty_string);
  s->fields[0] = agc_int((int64_t)t->id);
  s->fields[1] = agc_enum_value(rt->program->variants[reason].shared);
  s->fields[2] = s->fields[3] = s->fields[4] = empty;
  s->fields[5] = s->fields[6] = agc_int(0);
  if (t->crashed) {
    const agc_span *span = &rt->program->spans[t->crash_span];
    size_t code = strlen(t->crash_code);
    s->fields[2] = agc_string_value(agc_make_string(t->crash_code, code, code));
    s->fields[3] = agc_string_value(t->crash_message);
    s->fields[4] = agc_string_value(rt->program->sources[span->source].name);
    s->fields[5] = agc_int((int64_t)span->start_line);
    s->fields[6] = agc_int((int64_t)span->start_column);
  }
  return agc_struct_value(s);
}

/* The end hook of a monitor's task: a wrap that returned has its value offered to the channel, and a crash whose notice
   went in counts as observed, like an await of it, unless the monitor came through a TaskRef (`observes` is false),
   which cannot await the task either. A wrap that crashed is reported as any task crash; its notice is lost. A
   monitor that Task.demonitor removed while its wrap ran sends nothing; any other leaves the table here, so a later
   demonitor gives false. */
static void monitor_sent(agc_vm *vm, agc_task *runner) {
  agc_monitor *m = runner->end_data;
  if (m->state == AGC_MONITOR_REMOVED) return;
  m->state = AGC_MONITOR_REMOVED;
  if (m->ref) (void)monitor_table_take(vm, m->ref);
  if (runner->crashed || runner->cancelled) return;
  if (agc_channel_offer(vm, m->channel, runner->result) && m->observes && m->target->crashed)
    agc_task_observe(vm, m->target);
}

/* Runs wrap(TaskDown) in a service task (service_root), whatever task or scheduler ends the target, and with no wait:
   the target's end never runs code of the program, never blocks and cannot fail here (Task.monitor checked the wrap
   and found the types). The hook is set before the task is queued. */
static void monitor_fire(agc_vm *vm, agc_monitor *m) {
  m->state = AGC_MONITOR_FIRED;
  agc_value down = monitor_down(vm, m->target);
  agc_task *root = service_root();
  agc_task *runner = make_child(vm, root, m->wrap, &down, 1, m->span);
  agc_random_seed(&runner->random, runner->id);
  runner->end = monitor_sent;
  runner->end_data = m;
  /* start_child without its cancelled branch: nothing cancels a service root. */
  adopt(vm, root, runner);
  trace_spawn(vm, runner, root);
  enqueue(vm, runner);
}

/* The monitors fire in the order they were added (the list is newest first). */
static void fire_monitors(agc_vm *vm, agc_task *t) {
  agc_monitor *m = t->monitors, *older = NULL;
  t->monitors = NULL;
  while (m) {
    agc_monitor *next = m->next;
    m->next = older;
    older = m;
    m = next;
  }
  for (; older; older = older->next) monitor_fire(vm, older);
}

/* An ended task with nothing pending (`closing` is 0) has settled: its awaiters wake, its monitors fire, and an end
   hook that found a close pending, and so put itself back (Task.map), runs again. A task that held another (`holder`,
   see hold) gives its count back, and a holder that has ended and now has nothing pending settles in turn: a loop, not
   a recursion, so a deep chain of cancelled tasks needs no stack. A holder that has not ended yet settles in its
   finish_task. */
static void settle(agc_vm *vm, agc_task *t) {
  while (t) {
    agc_task_wake_all(vm, &t->waiters, &t->waiters_tail, "await");
    fire_monitors(vm, t);
    agc_end_fn end = t->end;
    t->end = NULL;
    if (end) end(vm, t);
    agc_task *holder = t->holder;
    t->holder = NULL;
    if (!holder || --holder->closing != 0 || holder->state != AGC_TASK_DONE) return;
    t = holder;
  }
}

void agc_task_close_done(agc_vm *vm, agc_task *t) {
  if (--t->closing != 0 || t->state != AGC_TASK_DONE) return;
  settle(vm, t);
}

/* A cancelled task `t` that has not settled (it still runs and ends at the end of its turn, or it ended with a file
   close or a held task of its own pending) holds `holder`, the task whose end the cancel reached it through: one
   count in the holder's `closing`, given back when `t` settles. So the end of the holder is not observed (Task.await,
   a Task.map end hook) before the owned handles of `t` and of its own cancelled descendants are closed (§14.5). At
   N = 1 a cancelled task still runs only when it is the canceller's own task.

   A task holds at most one other, so the holders form chains, and a task waits for every task whose chain passes
   through it. When `t` is held already (an earlier cancel reached it through a task that has since ended, and `t`
   moved up to `holder`), the top of its chain holds `holder` instead: every task of a chain holds a count of the next,
   so the top has not settled, and `holder` then waits for `t` through it. No cycle forms, because a holder is always
   older than the task it holds, on the same line of spawns. Every caller passes the tree parent of `t` (its nearest
   live ancestor), or the parent of a fresh child, so the tasks between `t` and `holder` on that line have ended. Each
   link of the chain skipped only tasks that had ended when it was made, so a chain that does not reach the live
   `holder` stops at a top younger than it. */
static void hold(agc_vm *vm, agc_task *t, agc_task *holder) {
  agc_sync_assert(vm);
  if (!holder || settled(t)) return;
  agc_task *top = t;
  for (; top->holder; top = top->holder)
    if (top == holder) return;
  if (top == holder) return;
  top->holder = holder;
  holder->closing++;
}

/* A trapping task that is cancelled or failed by a link ends soon: it takes no notice, and is held like a task that
   does not trap. */
static bool trap_ending(agc_task *t) {
  return t->cancelled || atomic_load_explicit(&t->link_origin, memory_order_acquire);
}

/* The notice of TARGET's end for TRAPPER, a task that traps exits: a monitor of TARGET with the trap's channel and
   wrap. A trapped crash counts as observed once its notice is in the channel. */
static agc_monitor *trap_notice(agc_task *trapper, agc_task *target) {
  agc_monitor *m = agc_alloc(sizeof *m);
  m->target = target;
  m->channel = trapper->trap_channel;
  m->wrap = trapper->trap_wrap;
  m->span = trapper->trap_span;
  m->observes = true;
  return m;
}

static agc_string *out_of_chunks(agc_young *young, const agc_string *s) {
  return s ? agc_young_escape_from(young, agc_string_value((agc_string *)s)).as.p : NULL;
}

static void finish_task(agc_vm *vm, agc_task *t) {
  agc_sync_assert(vm);
  t->left_children = t->children != NULL;
  agc_close_owned(vm, t);
  if (t->inbox.tag == AGC_T_CHANNEL) agc_channel_close_watched(vm, agc_as_channel(vm, t->inbox));
  agc_mutex_release_held(vm, t);
  atomic_store_explicit(&t->state, AGC_TASK_DONE, memory_order_release);
  t->regs = NULL;
  t->reg_capacity = 0;
  t->frames = NULL;
  t->frame_capacity = 0;
  t->nested = NULL;
  t->arena = NULL;
  t->cursor = NULL;
  if (t->crashed && agc_young_on) {
    /* What others read of a crash leaves the task's chunks before they go. */
    agc_outcome *o = vm->outcome;
    agc_string *crash = out_of_chunks(&t->young, t->crash), *message = out_of_chunks(&t->young, t->crash_message);
    /* Others may read both by now: written only when a copy was made. */
    if (crash != t->crash) t->crash = crash;
    if (message != t->crash_message) t->crash_message = message;
    if (o->text) {
      o->text = out_of_chunks(&t->young, o->text);
      o->message = o->text->data;
    }
  }
  agc_young_drop(&t->young);
  t->inbox = agc_void();
  t->trap_channel = NULL;
  t->trap_wrap = agc_void();
  t->trapping = false;
  t->turn_cost = 0;
  /* A service task was counted as done when it was spawned (agc_task_spawn_in), an uncounted one when it left. */
  if (!t->group && !t->service && !t->uncounted) atomic_fetch_add_explicit(&vm->rt->tasks_done, 1, memory_order_relaxed);
  for (agc_link *l = t->links; l; l = l->next) {
    if (!l->peer->trapping || trap_ending(l->peer)) continue;
    add_monitor(t, trap_notice(l->peer, t));
  }
  while (t->links) unlink_pair(t, t->links);
  while (t->children) {
    agc_task *child = t->children;
    leave_parent(child);
    if (t->parent) adopt(vm, t->parent, child);
  }
  leave_parent(t);
  if (!t->closing) {
    settle(vm, t);
    return;
  }
  agc_end_fn end = t->end;
  t->end = NULL;
  if (end) end(vm, t);
}

/* The task is out of the run queue already (cancel_one took it out or claimed it PARKED) or was never in it. */
static void unlink_task(agc_vm *vm, agc_task *t) {
  if (t->parked) agc_io_detach(vm, t);
  agc_timers_disarm(vm, t);
  if (t->lock_wait) agc_handle_leave(vm, t);
  if (t->channel.channel) agc_channel_leave(vm, t);
  if (t->mutex_wait) agc_mutex_leave(vm, t);
  if (t->output.out) agc_output_leave(vm, t);
  if (t->awaiting) agc_task_remove(&t->awaiting->waiters, &t->awaiting->waiters_tail, t);
  t->awaiting = NULL;
  agc_task_remove(&vm->rt->in.waiters, &vm->rt->in.waiters_tail, t);
  t->parking = t->retry = false;
}

static void end_cancelled(agc_vm *vm, agc_task *t) {
  agc_sync_assert(vm);
  unlink_task(vm, t);
  finish_task(vm, t);
}

/* The ending of a cancelled task by a scheduler at the end of its turn or at the pop: rt->sync is not held there. */
static void end_cancelled_locked(agc_vm *vm, agc_task *t) {
  agc_sync_take(vm);
  end_cancelled(vm, t);
  agc_sync_drop(vm);
}

/* The flag is set first, then the state decides who ends the task, and exactly one party does (§16.11):
   - A task that runs, parks or was woken (RUNNING, PARKING, WOKEN) is on a scheduler's turn, or held by a sweeper
     (young_sweep), which ends its hold as a turn ends (publish_park). That scheduler reads the
     flag at the end of the turn and again after it publishes PARKED (agc_task_end_turn), so it ends the task within a
     turn; a canceller on the same scheduler only has to end the turn (`yield`).
   - A READY task is in the queue, or a waker set READY and has not pushed yet. The canceller takes it out of the queue
     and ends it. If it is not there, the pusher or a scheduler that popped it ends it: agc_task_next checks the flag.
   - A PARKED task is claimed by a CAS (agc_task_claim), the same race as a waker's. The winner owns it. A loser looks
     at the state again: a waker made it READY. */
static void cancel_one(agc_vm *vm, agc_task *t, const char *why) {
  atomic_store_explicit(&t->cancelled, true, memory_order_seq_cst);
  /* Two calls, not one with a "%s" for " at=": the trace escaper quotes a text value that holds a space or '='. */
  if (!t->group && why)
    AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "cancel task=%" PRIu64 " at=%s", t->id, why);
  else if (!t->group)
    AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "cancel task=%" PRIu64, t->id);
  for (;;) {
    switch (atomic_load_explicit(&t->state, memory_order_seq_cst)) {
    case AGC_TASK_RUNNING:
    case AGC_TASK_PARKING:
    case AGC_TASK_WOKEN:
      if (t == vm->task) vm->yield = true;
      return;
    case AGC_TASK_READY:
      /* In the canceller's own runnext slot it is taken out like from the queue; in another scheduler's slot it is
         left there, and that scheduler's agc_task_next ends it, as for a popped task. */
      if (vm->runnext == t) {
        vm->runnext = NULL;
        end_cancelled(vm, t);
      } else if (agc_runq_remove(vm->rt->runq, t))
        end_cancelled(vm, t);
      else
        AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "cancel_deferred task=%" PRIu64, t->id);
      return;
    case AGC_TASK_PARKED:
      if (!agc_task_claim(t)) continue;
      end_cancelled(vm, t);
      return;
    case AGC_TASK_DONE:
      return;
    }
  }
}

/* Children before parents, so each cancelled task has no live child left
   to move; a running task only gets its flag and ends after its builtin. `why`, when set, is the at= reason of the
   root's trace line. Each task of the walk below the root that has not settled holds its parent (hold), and so does
   a child that an earlier cancel reached and that still runs; the root holds `holder` (a crashing parent) when set.

   A task that this walk held already (stamped with `walk`) is not held again when it shows up among the children of
   `t` after an adoption: it was held by its parent then, and every task that ended since between it and `t` held its
   own parent right after its cancel_one, so `t` is on its chain already. A close of an ended task may start a nested
   walk (an HTTP server cancels its group), but that walk only reaches a subtree this one has not entered, and its
   own stamp differs. Climbing the chain again at each level would cost O(depth^2) (#499). */
static void cancel_tree(agc_vm *vm, agc_task *root, const char *why, agc_task *holder) {
  agc_sync_assert(vm);
  if (root == vm->rt->main || root->state == AGC_TASK_DONE) return;
  if (root->cancelled) {
    hold(vm, root, holder);
    return;
  }
  uint64_t walk = ++vm->rt->cancel_walks;
  agc_task *t = root;
  uint64_t count = 0;
  for (;;) {
    agc_task *child = t->children;
    while (child && child->cancelled) {
      if (child->held_walk != walk) {
        hold(vm, child, t);
        child->held_walk = walk;
      }
      child = child->next_sibling;
    }
    if (child) {
      t = child;
      continue;
    }
    agc_task *up = t->parent;
    cancel_one(vm, t, t == root ? why : NULL);
    count++;
    if (t == root) break;
    hold(vm, t, up);
    t->held_walk = walk;
    t = up;
  }
  hold(vm, root, holder);
  if (vm->task && executing(vm->task)) agc_charge(vm, count);
}

void agc_task_cancel(agc_vm *vm, agc_task *root) { cancel_tree(vm, root, NULL, NULL); }

bool agc_read_cancelled(agc_vm *vm, agc_value *result) {
  if (!vm->task || !atomic_load_explicit(&vm->task->cancelled, memory_order_acquire)) return false;
  *result = agc_error(vm, AGC_KIND_TASK_CANCELLED, "task: cancelled");
  return true;
}

/* The task takes the result of its job. agc_io_finish takes rt->sync itself for the parts that change shared lists (the
   hand-on of a handle's lock, a close) and for the halves of a kind marked `locked`; the rest, such as the text of a
   file read, is built outside the lock. */
static void resume(agc_vm *vm, agc_task *t) {
  if (t->parked) {
    agc_value result = agc_io_finish(vm, t);
    if (!t->retry) t->regs[t->park_reg] = result;
  } else if (t->timer.timed) {
    /* Only a park that armed a timer pays for its heap's lock here. A void call's register is never read
       (CHECK-VOID-VALUE), so a sleep writes no result. */
    agc_timers_disarm(vm, t);
    t->timer.timed = false;
  }
  t->retry = false;
}

static void trace_turn(const agc_vm *vm, const agc_task *t, agc_turn_result r, bool ran) {
  const agc_trace *tr = &vm->rt->trace;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_SCHED)) return;
  int64_t used = 0;
  if (__builtin_sub_overflow((int64_t)AGC_TURN_STEPS, vm->turn_left, &used) ||
      __builtin_sub_overflow(used, vm->turn_cost_used, &used) || used < 0)
    used = 0;
  const char *why = !ran ? "fail" : r == AGC_TURN_DONE ? "done" : r == AGC_TURN_PARKED ? "park" : "yield";
  AGC_TRACE(tr, AGC_TRACE_SCHED, "turn task=%" PRIu64 " steps=%" PRId64 " cost=%" PRId64 " why=%s", t->id, used,
            vm->turn_cost_used, why);
}

static void trace_gc(agc_vm *vm, const char *when) {
  const agc_trace *tr = &vm->rt->trace;
  agc_gc_info info;
  agc_gc_pauses pauses;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_GC) || !agc_gc_stats(&info) || info.collections == vm->gc_seen ||
      !agc_gc_record(&pauses))
    return;
  vm->gc_seen = info.collections;
  AGC_TRACE(tr, AGC_TRACE_GC,
            "collect at=%s count=%" PRIu64 " heap=%" PRIu64 " free=%" PRIu64 " since=%" PRIu64 " used=%" PRIu64
            " pauses=%" PRIu64 " pause_max_us=%" PRIu64,
            when, info.collections, info.heap, info.free, info.since, pauses.used_last, pauses.pauses, pauses.max_us);
}

/* Starts the gc trace's counts of a run: the stops of the world, and what the calling thread allocates. */
static void trace_gc_start(const agc_vm *vm) {
  if (!AGC_TRACE_ON(&vm->rt->trace, AGC_TRACE_GC)) return;
  agc_gc_record_start();
  agc_alloc_count_start();
}

/* What the calling thread allocated since trace_gc_start or the start of its scheduler: the scheduler's index, or
   `io` for the I/O thread of a run with scheduler threads. */
static void trace_alloc(const agc_vm *vm, bool io) {
  const agc_trace *tr = &vm->rt->trace;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_GC)) return;
  agc_alloc_counts c = agc_alloc_count_end();
  if (io)
    AGC_TRACE(tr, AGC_TRACE_GC, "alloc sched=io" ALLOC_FIELDS, ALLOC_VALUES(c));
  else
    AGC_TRACE(tr, AGC_TRACE_GC, "alloc sched=%" PRIu32 ALLOC_FIELDS, vm->index, ALLOC_VALUES(c));
}

/* The gc_survival trace of the calling thread, when it recorded: the totals of its windows, then the sites that
   kept the most bytes. A site is an address in the binary; `base` is the address of agc_alloc, so a reader can
   subtract it and add agc_alloc's address from `nm` to name the caller (benchmarks/gc_survival.py does). */
#define SURVIVAL_SITES 16
static void trace_survival(const agc_vm *vm) {
  const agc_trace *tr = &vm->rt->trace;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_GC_SURVIVAL)) return;
  agc_survival_totals t;
  agc_survival_site top[SURVIVAL_SITES];
  size_t n = agc_survival_end(&t, top, SURVIVAL_SITES);
  if (n == SIZE_MAX) return;
  (void)agc_alloc_count_end();
  uint64_t permille = t.bytes ? t.kept_bytes * 1000 / t.bytes : 0;
  AGC_TRACE(tr, AGC_TRACE_GC_SURVIVAL,
            "survival sched=%" PRIu32 " window=%" PRIu64 " windows=%" PRIu64 " dropped=%" PRIu64 " objects=%" PRIu64
            " bytes=%" PRIu64
            " kept_objects=%" PRIu64 " kept_bytes=%" PRIu64 " kept_permille=%" PRIu64 " atomic_bytes=%" PRIu64
            " atomic_kept_bytes=%" PRIu64 " sample=%" PRIu32 " base=%" PRIxPTR,
            vm->index, tr->survival_window ? tr->survival_window : (uint64_t)AGC_SURVIVAL_WINDOW, t.windows, t.dropped,
            t.objects, t.bytes, t.kept_objects, t.kept_bytes, permille, t.atomic_bytes, t.atomic_kept_bytes,
            tr->survival_sample ? tr->survival_sample : 1, (uintptr_t)agc_alloc);
  for (size_t k = 0; k < n; k++)
    AGC_TRACE(tr, AGC_TRACE_GC_SURVIVAL,
              "survival_site sched=%" PRIu32 " site=%" PRIxPTR " objects=%" PRIu64 " bytes=%" PRIu64
              " kept_bytes=%" PRIu64,
              vm->index, top[k].site, top[k].objects, top[k].bytes, top[k].kept_bytes);
}

static void survival_start(const agc_vm *vm) {
  const agc_trace *tr = &vm->rt->trace;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_GC_SURVIVAL)) return;
  const char *off = agc_survival_start(tr->survival_window, tr->survival_sample, vm->rt->schedulers);
  if (off) agc_trace_message(tr->fd, "gc_survival is off:", off, strlen(off), false);
}

static void trace_pauses(const agc_vm *vm) {
  const agc_trace *tr = &vm->rt->trace;
  agc_gc_pauses g;
  if (!AGC_TRACE_ON(tr, AGC_TRACE_GC) || !agc_gc_record(&g)) return;
  /* The share of the wall and CPU time spent with the world stopped, in thousandths. */
  uint64_t wall_permille = g.wall_us ? g.total_us * 1000 / g.wall_us : 0;
  uint64_t cpu_permille = g.cpu_us ? g.total_us * 1000 / g.cpu_us : 0;
  AGC_TRACE(tr, AGC_TRACE_GC,
            "pauses total_us=%" PRIu64 " wall_us=%" PRIu64 " cpu_us=%" PRIu64 " wall_permille=%" PRIu64
            " cpu_permille=%" PRIu64 " count=%" PRIu64 " p50_us=%" PRIu64 " p99_us=%" PRIu64 " max_us=%" PRIu64
            " used_last=%" PRIu64 " used_max=%" PRIu64,
            g.total_us, g.wall_us, g.cpu_us, wall_permille, cpu_permille, g.pauses, g.p50_us, g.p99_us, g.max_us,
            g.used_last, g.used_max);
}

static void trace_end(agc_vm *vm) {
  const agc_trace *tr = &vm->rt->trace;
  const agc_outcome *o = &vm->rt->outcome;
  uint64_t task = vm->rt->over ? vm->rt->over_task : vm->task && executing(vm->task) ? vm->task->id : 0;
  if (o->kind == AGC_FAILED)
    AGC_TRACE(tr, AGC_TRACE_SCHED, "fail task=%" PRIu64 " code=%s", task, o->code);
  else if (o->kind == AGC_EXITED)
    AGC_TRACE(tr, AGC_TRACE_SCHED, "exit task=%" PRIu64 " code=%" PRId64, task, o->exit_code);
  trace_gc(vm, "end");
  trace_alloc(vm, vm->rt->schedulers > 1);
  trace_survival(vm);
  trace_pauses(vm);
  if (vm->rt->jit && AGC_TRACE_ON(tr, AGC_TRACE_JIT)) agc_jit_report(vm->rt->jit);
  if (vm->rt->aot && AGC_TRACE_ON(tr, AGC_TRACE_AOT)) agc_aot_report(vm->rt->aot);
  agc_profile_report(vm);
}

static uint64_t pending_tasks(const agc_vm *vm) {
  uint64_t made = atomic_load(&vm->rt->next_task_id) - 1;
  uint64_t done = atomic_load_explicit(&vm->rt->tasks_done, memory_order_relaxed);
  return made > done + 1 ? made - done - 1 : 0;
}

/* No await can observe a hidden task (an HTTP connection task), so of its
   unobserved crashes only the first per test is kept; the others are
   counted on it, which bounds the list in a long-running server. */
static agc_task **quiet_slot(agc_vm *vm, const agc_task *t) {
  if (!t->hidden) return NULL;
  return t->test ? &t->test->quiet : &vm->rt->quiet;
}

/* The crash of T goes on the list of those no await has seen, and counts once; a task that repeats the crash of its link
   (link_deliver) is on no list and has no count, so one failure is one entry however far the links carry it. */
static void note_crash(agc_vm *vm, agc_task *t) {
  vm->rt->crash_count++;
  agc_task **quiet = quiet_slot(vm, t);
  if (quiet && *quiet) {
    (*quiet)->quiet_more++;
    return;
  }
  if (quiet) *quiet = t;
  t->crash_prev = vm->rt->crashes_tail;
  if (vm->rt->crashes_tail)
    vm->rt->crashes_tail->crash_next = t;
  else
    vm->rt->crashes = t;
  vm->rt->crashes_tail = t;
}

/* The crash of ORIGIN reaches PEER, the other end of a link: PEER fails with its diagnostic at the start of its next
   turn (run_turn), whichever scheduler runs it. The first crash to arrive wins. A task in a turn finds the mark at
   the end of it (agc_task_end_turn), a READY one at the start of the next, and a PARKED one is taken out of its wait
   here, as a cancel does, and queued. False when the peer has ended or another crash got there first. Under
   rt->sync. */
static bool link_deliver(agc_vm *vm, agc_task *peer, agc_task *origin) {
  agc_sync_assert(vm);
  agc_task *none = NULL;
  if (peer->state == AGC_TASK_DONE ||
      !atomic_compare_exchange_strong_explicit(&peer->link_origin, &none, origin, memory_order_seq_cst,
                                               memory_order_seq_cst))
    return false;
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "link task=%" PRIu64 " from=%" PRIu64, peer->id, origin->id);
  while (atomic_load_explicit(&peer->state, memory_order_seq_cst) == AGC_TASK_PARKED) {
    if (!agc_task_claim(peer)) continue;
    unlink_task(vm, peer);
    enqueue(vm, peer);
    break;
  }
  return true;
}

/* Runs under the run-level target: a failure here ends the run. */
static void crash(agc_vm *vm, agc_task *t) {
  agc_outcome *o = vm->outcome;
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "crash task=%" PRIu64 " code=%s", t->id, o->code);
  t->crash = agc_crash_text(vm->rt->program, o);
  t->crash_code = o->code;
  t->crash_message = agc_utf8_decode((const uint8_t *)o->message, o->message_len, "\xEF\xBF\xBD");
  t->crash_span = o->span;
  if (o->stack.shown) {
    t->crash_stack = agc_alloc_atomic(sizeof *t->crash_stack);
    *t->crash_stack = o->stack;
  }
  t->crashed = true;
  if (t->link_failed) {
    agc_task *origin = atomic_load_explicit(&t->link_origin, memory_order_acquire);
    t->crash_root = origin->crash_root ? origin->crash_root : origin;
  } else {
    note_crash(vm, t);
  }
  if (!t->session && !t->link_failed) {
    agc_notice notice;
    agc_print_diagnostic(agc_notice_begin(&vm->rt->err, &notice), vm->rt->program, o, vm->rt->style, true);
    agc_notice_end(vm, &notice, AGC_NOTICE_QUEUED);
  }
  o->kind = AGC_DONE;
  unlink_task(vm, t);
  /* The tree first: a task below an unlinked child is cancelled with that child's subtree, even when it is linked to
     this task. Then the links: a linked child, the parent and the tasks that Task.link joined. A trapping child is
     held only when it is ending already. */
  for (agc_task *child = t->children, *next; child; child = next) {
    next = child->next_sibling;
    if (!child->linked)
      cancel_tree(vm, child, NULL, t);
    else if (!child->trapping || trap_ending(child))
      hold(vm, child, t);
  }
  /* A trapping end is not failed: finish_task gives it a notice instead. */
  for (agc_link *l = t->links; l; l = l->next)
    if (!l->peer->trapping) link_deliver(vm, l->peer, t);
  finish_task(vm, t);
}

/* In the child of a session of std/code, the read of a slot that a crashed init function did not set (marked
   AGC_GLOBAL_FAILED by vm/session.c) is the error of that entry, not a broken file: it fails the task alone. The
   interpreter (op_global) reports every unset slot as RUNTIME-INTERNAL and leaves frame->pc after the GLOBAL, which
   names the slot; any other unset slot stays the fatal error. */
static void session_unset_read(agc_vm *vm, const agc_task *t) {
  agc_outcome *o = vm->outcome;
  static const char unset[] = "invalid bytecode: global read before it was set";
  static const char failed[] = "this name has no value: its definition failed in an earlier entry";
  if (!vm->rt->session || o->kind != AGC_FAILED || strcmp(o->code, "RUNTIME-INTERNAL") != 0 ||
      o->message_len != sizeof unset - 1 || memcmp(o->message, unset, sizeof unset - 1) != 0)
    return;
  const agc_program *p = vm->rt->program;
  if (!t->frames || t->frame_count == 0 || t->frame_count > t->frame_capacity) return;
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  if (frame->native || frame->function >= p->function_count) return;
  const agc_function *f = &p->functions[frame->function];
  if (frame->pc == 0 || frame->pc > f->count || f->code[frame->pc - 1].op != AGC_OP_GLOBAL) return;
  const agc_instr *in = &f->code[frame->pc - 1];
  uint32_t slot = (uint32_t)in->b | ((uint32_t)in->c << 16);
  if (slot >= p->global_count || p->globals[slot].tag != AGC_T_VOID || p->globals[slot].as.i != AGC_GLOBAL_FAILED)
    return;
  o->code = "RUNTIME-NO-VALUE";
  o->message = failed;
  o->message_len = sizeof failed - 1;
}

static bool fatal(const agc_vm *vm, const agc_task *t) {
  const agc_outcome *o = vm->outcome;
  return t == vm->rt->main || o->kind != AGC_FAILED || strcmp(o->code, "RUNTIME-STEP-LIMIT") == 0 ||
         strcmp(o->code, "RUNTIME-INTERNAL") == 0;
}

/* The turn of a task that a link reached begins with the failure of the crash that did, before the wait it was taken
   out of is looked at again. */
static void link_fail(agc_vm *vm, agc_task *t) {
  agc_task *origin = atomic_load_explicit(&t->link_origin, memory_order_acquire);
  if (!origin || t->link_failed) return;
  t->link_failed = true;
  agc_fail_again(vm, origin->crash_code, origin->crash_message, origin->crash_span, origin->crash_stack);
}

static bool run_turn(agc_vm *vm, agc_task *t, agc_turn_result *r) {
  if (AGC_CATCH(vm->turn)) {
    vm->in_turn = false;
    agc_sync_reset(vm);
    return false;
  }
  vm->in_turn = true;
  link_fail(vm, t);
  resume(vm, t);
  *r = agc_turn_charge(vm) ? AGC_TURN_YIELD : agc_run_turn(vm);
  vm->in_turn = false;
  return true;
}

static agc_task *first_unobserved(const agc_vm *vm) {
  for (agc_task *t = vm->rt->crashes; t; t = t->crash_next)
    if (!t->observed) return t;
  return NULL;
}

bool agc_report_unobserved(agc_vm *vm) {
  const agc_task *first = first_unobserved(vm);
  if (!first) return false;
  agc_notice notice;
  agc_print_unobserved(agc_notice_begin(&vm->rt->err, &notice), vm->rt->crash_count - vm->rt->observed_count, first->crash,
                       vm->rt->style);
  agc_notice_end(vm, &notice, AGC_NOTICE_QUEUED);
  return true;
}

void agc_task_observe(agc_vm *vm, agc_task *t) {
  if (t->crash_root) t = t->crash_root;
  if (t->observed) return;
  t->observed = true;
  vm->rt->observed_count += 1 + t->quiet_more;
  agc_task **quiet = quiet_slot(vm, t);
  if (quiet && *quiet == t) *quiet = NULL;
  if (t->crash_prev)
    t->crash_prev->crash_next = t->crash_next;
  else if (vm->rt->crashes == t)
    vm->rt->crashes = t->crash_next;
  if (t->crash_next)
    t->crash_next->crash_prev = t->crash_prev;
  else if (vm->rt->crashes_tail == t)
    vm->rt->crashes_tail = t->crash_prev;
  t->crash_next = t->crash_prev = NULL;
}

/* A stop signal ends the run between turns as an exit with 128 + signal;
   agc_launch_exit (vm/launch.c) then raises it again after the exit path. A subscribed signal goes to its channels
   first (agc_signals_deliver), here too: one that no channel wants any more becomes a stop signal there. True when a
   signal was delivered: its receiver may now be in this scheduler's slot or queue, so an idle scheduler looks again
   before it waits. */
static bool check_stop(agc_vm *vm) {
  bool delivered = agc_io_signals_pending() && agc_signals_deliver(vm);
  int sig = agc_io_stop_signal();
  if (sig) agc_stop(vm, sig);
  return delivered;
}

/* A popped task that may run, or NULL when it was ended instead (see agc_task_next). */
static agc_task *admit(agc_vm *vm, agc_task *t) {
  if (atomic_load_explicit(&t->state, memory_order_acquire) == AGC_TASK_DONE) return NULL;
  if (!atomic_load_explicit(&t->cancelled, memory_order_seq_cst)) return t;
  vm->task = t;
  end_cancelled_locked(vm, t);
  return NULL;
}

/* The next ready task: the runnext slot first, unless it has run RUNNEXT_LIMIT times in a row; then the global queue
   gets its look, which resets the count, and an empty queue gives the slot's task after all. So a pair of tasks that
   wake each other cannot keep the queue waiting, and the slot never loses its task. With one scheduler the slot is
   always empty and this is the pop. A task pushed by requeue without a wake is the queue's first one unless another
   scheduler took it: the pop finds it, and only the slot can come first, so taking the slot then sends that wake. */
static agc_task *next_ready(agc_vm *vm) {
  agc_task *slot = vm->runnext;
  bool own = vm->own_pending;
  vm->own_pending = false;
  if (slot && vm->runnext_runs < RUNNEXT_LIMIT) {
    if (own) agc_runq_kick(vm->rt->runq);
    vm->runnext = NULL;
    vm->runnext_runs++;
    return slot;
  }
  agc_task *t = agc_runq_pop(vm->rt->runq);
  vm->runnext_runs = 0;
  if (t || !slot) return t;
  vm->runnext = NULL;
  vm->runnext_runs = 1;
  return slot;
}

/* The next task to run. A DONE task is dropped (a cancel that raced a waker's push). So is a cancelled one that is not
   running: the canceller could not take it out of the queue because a waker had set READY and not pushed yet, or a
   scheduler had popped it already (cancel_one), so whoever pops it ends it. A cancel that comes after this check
   is seen at the end of the turn. NULL when the queue is empty. */
agc_task *agc_task_next(agc_vm *vm) {
  /* Between turns vm->task still names the last task, which may be DONE. That is safe for cancel_one: it compares a
     task with vm->task only in the states of a turn (RUNNING, PARKING, WOKEN), which a DONE task never has again. A
     task that a sweeper holds in PARKING is no scheduler's vm->task, or the one of a turn that is over. */
  /* A scheduler holds rt->sync only inside a builtin or an ending, never between turns. */
  if (vm->sync_depth) agc_fail(vm, "RUNTIME-INTERNAL", "rt->sync held between turns", 0);
  agc_gc_finalize_pending();
  for (;;) {
    agc_task *t = next_ready(vm);
    if (!t) return NULL;
    if ((t = admit(vm, t))) return t;
  }
}

/* Publishes the park of a task that is PARKING, or queues it when a waker marked it meanwhile; then the second look
   at the cancel flag and the link, as the comment of agc_task_end_turn says. The end of a turn, and of a sweeper's
   hold of a parked task (young_sweep). */
static void publish_park(agc_vm *vm, agc_task *t) {
  if (!agc_task_commit_park(t)) {
    requeue(vm, t);
  } else if (atomic_load_explicit(&t->cancelled, memory_order_seq_cst) && agc_task_claim(t)) {
    end_cancelled_locked(vm, t);
  } else if (atomic_load_explicit(&t->link_origin, memory_order_seq_cst) && agc_task_claim(t)) {
    agc_sync_take(vm);
    unlink_task(vm, t);
    agc_sync_drop(vm);
    enqueue(vm, t);
  }
}

/* What the scheduler does with a task when its turn is over. Everything it reads or does with the task comes before
   the park is published: the trace, the cancel flag and the end of a cancelled task. Once agc_task_commit_park has
   succeeded the task belongs to its waker, with one more read: a cancel can set the flag after the first look and
   before the commit, and the canceller saw PARKING and left the task to this turn. So after the commit the flag is read
   again, and the task is claimed by a CAS (agc_task_claim), which a waker or a canceller may win instead, and then they
   own it. The cancel and this end of the turn are a store-then-load on both sides (the canceller stores the flag and
   reads the state; the scheduler stores the state with the commit and reads the flag), so all four accesses are
   sequentially consistent: with weaker orders both sides could read the old value and nobody would end the task. A
   cancel that loses to a normal end (cancel_one finds the task DONE) changes nothing: the task keeps its own result. A
   flag set during the turn wins, even when the turn returned or failed (a failure that is not fatal). Returns true
   when `main` has returned. */
bool agc_task_end_turn(agc_vm *vm, agc_task *t, agc_turn_result r, bool ran) {
  trace_turn(vm, t, r, ran);
  trace_gc(vm, "turn");
  bool main_done = false;
  if (!ran) {
    session_unset_read(vm, t);
    if (fatal(vm, t)) AGC_THROW(vm->fail);
    agc_sync_take(vm);
    /* A task cancelled during its turn ends as cancelled even when the turn failed: the failure may come from the
       cancel itself (Task.await of a child that the walk ended, or that started cancelled), and a task the cancel
       has reached does not report a crash. */
    if (atomic_load_explicit(&t->cancelled, memory_order_acquire)) {
      AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "cancel task=%" PRIu64 " failed=%s", t->id, vm->outcome->code);
      vm->outcome->kind = AGC_DONE;
      end_cancelled(vm, t);
    } else {
      crash(vm, t);
    }
    agc_sync_drop(vm);
  } else if (atomic_load_explicit(&t->cancelled, memory_order_acquire)) {
    end_cancelled_locked(vm, t);
  } else if (r == AGC_TURN_DONE) {
    if (t == vm->rt->main) {
      AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "cancel pending=%" PRIu64, pending_tasks(vm));
      main_done = true;
    } else {
      agc_sync_take(vm);
      finish_task(vm, t);
      agc_sync_drop(vm);
    }
  } else if (r == AGC_TURN_YIELD) {
    requeue(vm, t);
  } else {
    publish_park(vm, t);
  }
  return main_done;
}

/* The wait of a scheduler whose run queue is empty. With no timer it is agc_io_poll(vm, true), and a loop with nothing
   alive means a stall. With a timer the loop runs once until the nearest deadline at most, alive or not. A pending
   channel wait starts its clock first, so it bounds the wait. */
static bool idle_wait(agc_vm *vm) {
  agc_young_pool_clear();
  agc_timers_settle(vm);
  uint64_t due = agc_timers_next_due(vm);
  if (due == UINT64_MAX) return agc_io_poll(vm, true);
  uint64_t now = agc_clock_ms();
  return agc_io_run_for(vm, due > now ? due - now : 0, false);
}

/* The registers of T's frames: a native frame takes the result in its base, and its callbacks start above it. */
static size_t live_registers(const agc_vm *vm, const agc_task *t) {
  size_t top = 0;
  for (uint32_t k = 0; k < t->frame_count; k++) {
    const agc_frame *f = &t->frames[k];
    size_t end = f->native ? (size_t)f->base + 1 : (size_t)f->base + vm->rt->program->functions[f->function].registers;
    if (end > top) top = end;
  }
  return top < t->reg_capacity ? top : t->reg_capacity;
}

#define REGISTERS_SPARE ((size_t)256)
#define FRAMES_SPARE ((size_t)128)

/* Copies the young values that T's frames reach out of its chunks (vm/nursery.c), at the start or the end of a turn:
   the task runs on this scheduler, so no other thread touches its registers (a waker writes its wait, which the
   turn reads). A stepper's state is a root too, through its `evac` hook. What else holds a value got it through
   agc_escape; the data of a job holds no value of the window (docs/vm/05-values-execution-builtins.md §5.3). With ALL
   every chunk goes, the pointer-free one too. */
static void evacuate(agc_vm *vm, agc_task *t, bool all) {
  agc_evac e;
  agc_evac_begin(&e, &t->young);
  size_t live = live_registers(vm, t);
  for (size_t k = 0; k < live; k++) agc_evac_value(&e, &t->regs[k]);
  for (uint32_t k = 0; k < t->frame_count; k++)
    if (t->frames[k].native) agc_native_evac(&e, t->frames[k].native);
  if (agc_evac_young(&e, t->cursor)) t->cursor = NULL;
  agc_evac_end(&e);
  /* What the registers above the frames still hold of the window that is gone. A register file or a frame array
     that a deep call left more than four times what is in use (and some spare) is halved, from the second evacuation
     in a row that finds one so: a task that goes deep again and again keeps them, and one that stays shallow pays,
     over all its evacuations, about twice the size they had. Half of 2^k - 1 items is the size before it
     (stack_capacity in vm/interp.c), and the next deep call grows them as the first one did. */
  bool wide = t->reg_capacity > 4 * (live + REGISTERS_SPARE);
  bool deep = t->frame_capacity > 4 * (t->frame_count + FRAMES_SPARE);
  if (wide && t->young.window->oversized) {
    size_t half = (t->reg_capacity - 1) / 2;
    agc_value *regs = agc_alloc(agc_size_mul(half, sizeof *regs));
    memcpy(regs, t->regs, live * sizeof *regs);
    t->regs = regs;
    t->reg_capacity = half;
  }
  if (deep && t->young.window->oversized) {
    uint32_t half = (t->frame_capacity - 1) / 2;
    agc_frame *frames = agc_alloc(agc_size_mul(half, sizeof *frames));
    memcpy(frames, t->frames, t->frame_count * sizeof *frames);
    t->frames = frames;
    t->frame_capacity = half;
  }
  t->young.window->oversized = wide || deep;
  for (size_t k = live; k < t->reg_capacity; k++) t->regs[k] = agc_void();
  if (all) agc_young_idle(&t->young);
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_GC, "evacuate task=%" PRIu64 " copied=%zu registers=%zu", t->id, e.copied,
            t->reg_capacity);
}

/* A task that parks with chunks, under the marks of a park, is listed for the next collection. */
static void list_parked(agc_vm *vm, agc_task *t) {
  agc_runtime *rt = vm->rt;
  agc_sync_take(vm);
  if (rt->young_parked_n == rt->young_parked_cap) {
    uint32_t cap = rt->young_parked_cap ? rt->young_parked_cap * 2 : 64;
    agc_task **list = agc_alloc(agc_size_mul(cap, sizeof *list));
    if (rt->young_parked_n) memcpy(list, rt->young_parked, rt->young_parked_n * sizeof *list);
    rt->young_parked = list;
    rt->young_parked_cap = cap;
  }
  rt->young_parked[rt->young_parked_n++] = t;
  agc_sync_drop(vm);
}

/* Between two turns, once a collection has run since the last sweep: every task that is parked with chunks gives
   them back, as a collector retires the allocation buffers of its threads. The collector's callback runs with its
   lock held and the world maybe stopped, so nothing is evacuated there: the one scheduler that moves the runtime's
   count on takes the whole list. It takes each task as the task's own turn had it (PARKED to PARKING, so a waker only
   marks it, a canceller leaves it to this end, and a pending timer keeps its entry: start_pending in vm/timers.c),
   evacuates it, and publishes the park again. A task still PARKING is in the turn that listed it, or parks again
   while this sweep had its flag: it goes back on the list, for the next collection. A task that runs or is queued
   lists itself at its next park. Schedulers that sleep need no wake: with nobody running nothing allocates, and no
   collection runs. The chunks go to the collector, not to this scheduler's pool: no task of this scheduler let them
   go, and a scheduler that stays busy would keep them, up to its pool's size, for nobody. While the park is published
   vm->task names the task, as at the end of its turn (a cancelled task is ended there). */
void agc_young_sweep(agc_vm *vm) {
  if (!agc_young_on) return;
  agc_runtime *rt = vm->rt;
  uint64_t ran = agc_gc_number(), swept = atomic_load_explicit(&rt->young_swept, memory_order_relaxed);
  if (ran == swept) return;
  if (!atomic_compare_exchange_strong_explicit(&rt->young_swept, &swept, ran, memory_order_acq_rel,
                                               memory_order_relaxed))
    return;
  /* A task woken into this scheduler's runnext slot cannot run on an idle scheduler while this one sweeps, and any
     task woken or requeued during the sweep would otherwise be held here too. */
  if (vm->runnext) {
    agc_task *next = vm->runnext;
    vm->runnext = NULL;
    agc_runq_push(rt->runq, next);
  }
  bool runnext_on = vm->runnext_on;
  vm->runnext_on = false;
  agc_sync_take(vm);
  agc_task **list = rt->young_parked;
  uint32_t n = rt->young_parked_n;
  rt->young_parked = NULL;
  rt->young_parked_n = rt->young_parked_cap = 0;
  agc_sync_drop(vm);
  agc_task *own = vm->task;
  agc_young_pool *pool = agc_young_pool_enter(NULL);
  for (uint32_t k = 0; k < n; k++) {
    agc_task *t = list[k];
    atomic_store_explicit(&t->young_listed, false, memory_order_release);
    agc_task_state expected = AGC_TASK_PARKED;
    if (!atomic_compare_exchange_strong_explicit(&t->state, &expected, AGC_TASK_PARKING, memory_order_seq_cst,
                                                 memory_order_seq_cst)) {
      if (expected == AGC_TASK_PARKING && !atomic_exchange_explicit(&t->young_listed, true, memory_order_acq_rel))
        list_parked(vm, t);
      continue;
    }
    if (t->frame_count && t->young.regions) evacuate(vm, t, true);
    vm->task = t;
    publish_park(vm, t);
  }
  vm->task = own;
  vm->runnext_on = runnext_on;
  (void)agc_young_pool_enter(pool);
}

/* The bytes of the registers that an evacuation of T reads, taken as those up to the top frame's, with no walk of the
   frames: this runs at every park. */
static size_t register_bytes(const agc_vm *vm, const agc_task *t) {
  if (!t->frame_count) return 0;
  const agc_frame *f = &t->frames[t->frame_count - 1];
  size_t top = f->native ? (size_t)f->base + 1 : (size_t)f->base + vm->rt->program->functions[f->function].registers;
  return top * sizeof(agc_value);
}

/* An evacuation at the start of a turn is due. The registers are looked at only once the fixed mark is passed. */
static bool start_due(const agc_vm *vm, agc_task *t) {
  if (!t->young.regions) return false;
  if (agc_young_collected(&t->young)) return true;
  return agc_young_due(&t->young, 0) && agc_young_due(&t->young, register_bytes(vm, t));
}

/* An evacuation at the end of a turn is due (agc_young_park_due, agc_young_share_due). The tasks are counted only over
   the budget. */
static bool end_due(const agc_vm *vm, const agc_task *t, bool parked) {
  const agc_young *y = &t->young;
  if (!t->frame_count || (!parked && !agc_young_crowded(y))) return false;
  size_t scan = register_bytes(vm, t);
  return parked ? agc_young_park_due(y, scan) : agc_young_share_due(y, pending_tasks(vm) + 1, scan);
}

/* One turn of T on this scheduler and its end. True when `main` has returned. */
static bool run_task(agc_vm *vm, agc_task *t) {
  vm->task = t;
  atomic_store_explicit(&t->state, AGC_TASK_RUNNING, memory_order_relaxed);
  agc_turn_begin(vm);
  agc_turn_result r = AGC_TURN_DONE;
  /* gc_survival measures what the collector is given object by object, so it runs without young chunks. */
  bool young = !AGC_TRACE_ON(&vm->rt->trace, AGC_TRACE_GC_SURVIVAL);
  if (young && agc_young_on) {
    /* The entry function writes the Globals table, which every task reads: while it is the bottom frame, the task
       makes its values in the collector. */
    const agc_program *p = vm->rt->program;
    if (p->global_count && t->frame_count && t->frames[0].function == p->entry) young = false;
    t->young.owner = t->id;
    t->young.sum = &vm->rt->young_taken;
    agc_young_resumed(&t->young);
    if (start_due(vm, t)) evacuate(vm, t, false);
  }
  agc_young *outer = young ? agc_young_enter(&t->young) : NULL;
  bool ran = run_turn(vm, t, &r);
  /* The result of a task that returned, before its chunks go and another task reads it. */
  if (young && agc_young_on && !t->frame_count) t->result = agc_escape(t->result);
  if (young) agc_young_leave(outer);
  if (young && agc_young_on && t->young.made) agc_young_settle(&t->young);
  /* A task that waits gives its window back first, and so does every task while all of them hold too much: it is
     still this scheduler's until agc_task_end_turn publishes the park or queues it, as at the start of a turn. */
  if (young && agc_young_on && ran && r != AGC_TURN_DONE && end_due(vm, t, r == AGC_TURN_PARKED))
    evacuate(vm, t, true);
  if (young && agc_young_on && ran && r == AGC_TURN_PARKED) agc_young_parked(&t->young);
  t->steps += agc_turn_finish(vm);
  if (young && agc_young_on && ran && r == AGC_TURN_PARKED && t->young.regions &&
      !atomic_exchange_explicit(&t->young_listed, true, memory_order_acq_rel))
    list_parked(vm, t);
  if (AGC_TRACE_ON(&vm->rt->trace, AGC_TRACE_GC_SURVIVAL)) agc_survival_turn_end();
  /* The compute call that the turn started goes to the pool now that rt->sync is free (agc_io_compute). */
  if (vm->direct) agc_io_submit_direct(vm);
  return agc_task_end_turn(vm, t, r, ran);
}

/* Several schedulers (docs/vm/16-architecture.md §16.9, "Threads"): N scheduler threads share the run queue, and the
   main thread becomes the I/O thread, the only one that calls libuv. A run takes this path unless it has one scheduler
   (--schedulers 1, or a machine with one core). */

/* The run is over: the first caller records the end in rt->outcome (its own failure, or the end it wrote there), every
   caller ends the run queue, so each scheduler stops at its next turn boundary, and wakes the I/O thread. Nothing reads
   rt->outcome before the I/O thread has joined the schedulers, which orders the copy before the read. */
void agc_run_over(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  bool expected = false;
  if (atomic_compare_exchange_strong_explicit(&rt->over, &expected, true, memory_order_acq_rel,
                                              memory_order_acquire)) {
    if (vm->outcome != &rt->outcome) rt->outcome = *vm->outcome;
    rt->over_task = vm->task && executing(vm->task) ? vm->task->id : 0;
  }
  agc_runq_end(rt->runq);
  agc_io_wake(vm);
}

/* agc_run_over for an end that no task caused (a stop signal, a stall, a failure of the I/O thread): the trace names
   no task. The I/O context keeps its own task for what runs after (a detached ending reads it). */
void agc_run_over_untasked(agc_vm *vm) {
  agc_task *own = vm->task;
  vm->task = NULL;
  agc_run_over(vm);
  vm->task = own;
}

/* The stall of a run with several schedulers, found by the I/O thread (agc_io_serve): the same end as at N = 1, with
   no stack, since no task is running. */
void agc_run_stall(agc_vm *vm) {
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "stall pending=%" PRIu64, pending_tasks(vm) + 1);
  agc_outcome *o = vm->outcome;
  memset(o, 0, sizeof *o);
  o->kind = AGC_FAILED;
  o->code = "RUNTIME-INTERNAL";
  o->message = "every task is waiting and nothing can wake them";
  o->message_len = strlen(o->message);
  agc_run_over_untasked(vm);
}

/* The entry of a file with Globals slots writes them before it hands over to `main` (docs/vm/10-io-multicore.md
   §10.2.3, "The Globals table"), and nothing orders those writes before a read on another thread. So only scheduler 0
   runs tasks until the entry has handed over: then the frame at the bottom of `main` is no longer the entry's. A
   file without slots has nothing to wait for. */
static bool entry_over(const agc_vm *vm) {
  const agc_program *p = vm->rt->program;
  const agc_task *m = vm->rt->main;
  return p->global_count == 0 || !m->frames || m->frame_count == 0 || m->frames[0].function != p->entry;
}

/* Scheduler 0 starts the others (THREAD, which is sched_main) once the entry is over. Each one is counted by the run
   queue before it starts, so the stall check never sees a run as idle while a thread is still on its way in. */
static void start_others(agc_vm *vm, void (*thread)(void *arg)) {
  agc_runtime *rt = vm->rt;
  atomic_store_explicit(&rt->entry_done, true, memory_order_release);
  for (int64_t k = 1; k < rt->schedulers; k++) {
    agc_runq_add_scheduler(rt->runq);
    int err = agc_thread_start(rt->threads, (size_t)k, thread, rt->scheds[k]);
    if (err) agc_thread_start_failed("a scheduler thread", err, SCHEDULERS_FIX);
    atomic_fetch_add_explicit(&rt->started, 1, memory_order_release);
  }
}

/* The loop of one scheduler thread. It never touches libuv: the service work that the I/O thread leaves (the end of
   a detached job) is taken on a nudge, at each turn boundary and when idle; a scheduler with no task waits on the run
   queue, until its nearest timer when it has one. */
static void sched_turns(agc_vm *vm, void (*thread)(void *arg)) {
  agc_runtime *rt = vm->rt;
  agc_runq *q = rt->runq;
  if (vm->index == 0 && entry_over(vm)) start_others(vm, thread);
  for (;;) {
    if (atomic_load_explicit(&rt->over, memory_order_acquire)) return;
    agc_young_sweep(vm);
    agc_task *t = agc_task_next(vm);
    if (!t) {
      if (agc_runq_take_nudge(q)) {
        (void)agc_io_service(vm);
        continue;
      }
      if (check_stop(vm) || agc_timers_run(vm)) continue;
      /* The slot is empty here (agc_task_next takes it whenever the queue is empty), so the spin and the wait never
         leave a task of this scheduler behind. */
      t = agc_runq_spin(q, &vm->spin_level);
      if (!t) {
        /* After the spin, which often finds the peer that ends a pending channel wait; before the wait it bounds. */
        agc_timers_settle(vm);
        uint64_t due = agc_timers_next_due(vm);
        agc_young_pool_clear();
        agc_gc_clear_stack(AGC_CLEAR_IDLE);
        t = due == UINT64_MAX ? agc_runq_wait(q) : agc_runq_wait_until(q, due);
      }
      if (!t || !(t = admit(vm, t))) continue;
    }
    if (run_task(vm, t)) {
      vm->outcome->kind = AGC_DONE;
      agc_run_over(vm);
      return;
    }
    if (vm->index == 0 && t == rt->main && !atomic_load_explicit(&rt->entry_done, memory_order_relaxed) &&
        entry_over(vm))
      start_others(vm, thread);
    if (agc_runq_nudged(q) && agc_runq_take_nudge(q)) (void)agc_io_service(vm);
    (void)agc_timers_run(vm);
    check_stop(vm);
  }
}

/* A scheduler thread: registered with the collector before its first allocation, with the stop signals blocked (the
   I/O thread handles them), and with its own failure target. A failure that reaches it (a fatal task failure, a stop
   signal, System.exit) ends the run. */
static void sched_main(void *arg) {
  agc_vm *vm = arg;
  agc_io_thread_signals();
  /* Registering reads the thread's stack bounds (pthread_getattr_np), which allocates: under a low ulimit -v it fails
     as the thread start itself can, and ends the same way. */
  if (!agc_gc_thread_enter()) agc_thread_start_failed("a scheduler thread", 0, SCHEDULERS_FIX);
  if (AGC_TRACE_ON(&vm->rt->trace, AGC_TRACE_GC)) agc_alloc_count_start();
  (void)agc_young_pool_enter(&vm->young_pool);
  if (AGC_CATCH(vm->fail) == 0) {
    sched_turns(vm, sched_main);
  } else {
    agc_sync_reset(vm);
    agc_io_service_reset(vm);
    agc_run_over(vm);
  }
  agc_young_leave(NULL);
  agc_young_pool_clear();
  (void)agc_young_pool_enter(NULL);
  trace_alloc(vm, false);
  agc_gc_thread_leave();
}

static agc_outcome run_threads(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  size_t n = (size_t)rt->schedulers;
  /* A failure of the setup (the loop cannot be made: no descriptor left) ends the run here, before any scheduler
     starts; agc_io_serve sets its own target once they run. */
  if (AGC_CATCH(vm->fail) != 0) {
    agc_sync_reset(vm);
    agc_io_hand_off(vm, false);
    trace_end(vm);
    return rt->outcome;
  }
  agc_share(vm);
  if (!agc_io_share(vm, true)) agc_internal_abort("cannot start the I/O thread's inbox");
  agc_gc_allow_threads();
  rt->scheds = agc_alloc(agc_size_mul(n, sizeof(agc_vm *)));
  for (size_t k = 0; k < n; k++) {
    agc_vm *s = agc_alloc(sizeof(agc_vm));
    agc_vm_init_context(s, rt);
    agc_timers_share(s);
    s->index = (uint32_t)k;
    s->runnext_on = true;
    agc_profile_start_cover(s);
    rt->scheds[k] = s;
  }
  agc_input_watch(vm);
  rt->threads = agc_threads_new(n);
  agc_runq_on_idle(rt->runq, agc_io_wake_idle, vm);
  /* At most half the schedulers spin, so a burst of wakes still finds some parked to wake and the spin never takes
     every core. */
  agc_runq_spin_setup(rt->runq, n / 2 ? (uint32_t)(n / 2) : 1, AGC_SPIN_BUDGET_NS);
  /* The I/O thread's own failures (agc_io_serve) go to its own record too while the schedulers run. */
  vm->outcome = &vm->own;
  agc_task_enter(vm, rt->main, rt->program->entry);
  trace_spawn(vm, rt->main, NULL);
  enqueue(vm, rt->main);
  agc_runq_add_scheduler(rt->runq);
  /* Counted before it starts: scheduler 0 adds the others to `started` at once, and a later store would hide them
     from the joins below. */
  atomic_store_explicit(&rt->started, 1, memory_order_release);
  int err = agc_thread_start(rt->threads, 0, sched_main, rt->scheds[0]);
  if (err) agc_thread_start_failed("a scheduler thread", err, SCHEDULERS_FIX);
  agc_io_serve(vm);
  /* Scheduler 0 first: it is the one that starts the others, so once it has ended `started` no longer grows. */
  agc_thread_join(rt->threads, 0);
  uint32_t started = atomic_load_explicit(&rt->started, memory_order_acquire);
  for (uint32_t k = 1; k < started; k++) agc_thread_join(rt->threads, k);
  agc_threads_free(rt->threads);
  rt->threads = NULL;
  vm->outcome = &rt->outcome;
  /* One thread again: what the I/O thread hands over now it ends itself, and the detached jobs still listed. */
  agc_io_hand_off(vm, false);
  if (AGC_CATCH(vm->fail) == 0) {
    (void)agc_io_service(vm);
    if (rt->outcome.kind == AGC_DONE && agc_report_unobserved(vm)) {
      rt->outcome.kind = AGC_EXITED;
      rt->outcome.exit_code = 1;
    }
  } else {
    agc_sync_reset(vm);
    agc_io_service_reset(vm);
  }
  trace_end(vm);
  return rt->outcome;
}

agc_outcome agc_vm_run(agc_vm *vm) {
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "run schedulers=%" PRId64, vm->rt->schedulers);
  trace_gc_start(vm);
  survival_start(vm);
  if (vm->rt->schedulers > 1) return run_threads(vm);
  /* A failure that ends the run jumps over run_task's agc_young_leave; the young space of an outer run (a session's
     front end) comes back here. */
  agc_young *outer_young = agc_young_enter(NULL);
  agc_young_pool *outer_pool = agc_young_pool_enter(&vm->young_pool);
  if (AGC_CATCH(vm->fail) == 0) {
    agc_profile_start(vm);
    agc_task_enter(vm, vm->rt->main, vm->rt->program->entry);
    trace_spawn(vm, vm->rt->main, NULL);
    enqueue(vm, vm->rt->main);
    for (;;) {
      agc_young_sweep(vm);
      agc_task *t = agc_task_next(vm);
      if (!t) {
        if (check_stop(vm) || agc_timers_run(vm) || agc_io_compute_spin(vm)) continue;
        if (!idle_wait(vm)) {
          if (check_stop(vm)) continue;
          AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "stall pending=%" PRIu64, pending_tasks(vm) + 1);
          agc_fail(vm, "RUNTIME-INTERNAL", "every task is waiting and nothing can wake them", 0);
        }
        continue;
      }
      if (run_task(vm, t)) break;
      agc_io_poll(vm, false);
      (void)agc_timers_run(vm);
      check_stop(vm);
    }
    vm->rt->outcome.kind = AGC_DONE;
    if (agc_report_unobserved(vm)) {
      vm->rt->outcome.kind = AGC_EXITED;
      vm->rt->outcome.exit_code = 1;
    }
  } else {
    agc_sync_reset(vm);
    agc_io_service_reset(vm);
  }
  agc_young_leave(outer_young);
  agc_young_pool_clear();
  (void)agc_young_pool_enter(outer_pool);
  trace_end(vm);
  return vm->rt->outcome;
}

/* Whether a task made under PARENT would escape a cancel: PARENT, or the task that owns the groups above it, is
   cancelled. Such a task is still finishing its last turn on another scheduler (§10.2.3), after the cancel walk
   over its descendants, so a child it spawns now would be missed by that walk (#392). Read under rt->sync, which
   the walk holds too: a child adopted before the walk is cancelled by it, one adopted after sees the flag here. */
static bool cancelled_parent(const agc_task *parent) {
  for (const agc_task *t = parent; t; t = t->group ? t->parent : NULL)
    if (atomic_load_explicit(&t->cancelled, memory_order_seq_cst)) return true;
  return false;
}

/* The HANDED resources (N of them) move to the child before it can end, so a child that starts cancelled closes
   them. */
static agc_task *start_child(agc_vm *vm, agc_task *parent, agc_task *child, agc_resource *const *handed, size_t n) {
  adopt(vm, parent, child);
  trace_spawn(vm, child, parent);
  for (size_t k = 0; k < n; k++) agc_hand_over(handed[k], child);
  if (!cancelled_parent(parent)) {
    enqueue(vm, child);
    return child;
  }
  /* The child of a cancelled task starts cancelled: it never runs, and Task.await on it reports the cancel. It is
     counted as made (agc_new_task) and left to finish_task to count as done, like any other end, on purpose. */
  atomic_store_explicit(&child->cancelled, true, memory_order_seq_cst);
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "cancel task=%" PRIu64 " at=spawn", child->id);
  end_cancelled(vm, child);
  /* A file close of the handed handle that is still pending holds the parent, as in a cancel walk. */
  hold(vm, child, parent);
  return child;
}

agc_task *agc_task_spawn_test(agc_vm *vm, agc_value fn, uint32_t span, uint64_t seed) {
  agc_task *child = make_child(vm, vm->task, fn, NULL, 0, span);
  child->test = child;
  agc_random_seed(&child->random, seed);
  return start_child(vm, vm->task, child, NULL, 0);
}

/* A node of the task tree that never runs: the parent of an HTTP server's
   connection tasks, so cancelling it reaches every one of them and their
   descendants. It has no id and is not counted as a task. */
agc_task *agc_task_group(agc_vm *vm) {
  agc_task *g = agc_alloc(sizeof(agc_task));
  g->group = true;
  atomic_store_explicit(&g->state, AGC_TASK_PARKED, memory_order_relaxed);
  g->result = agc_void();
  /* A group inside a service tree is a service task too, so the tasks spawned in it are (agc_task_spawn_in). */
  g->service = vm->task->service;
  g->test = vm->task->test;
  adopt(vm, vm->task, g);
  return g;
}

static agc_task *spawn_seeded(agc_vm *vm, agc_task *parent, agc_value fn, const agc_value *args, uint32_t argc,
                              uint32_t span, agc_resource *const *handed, size_t n) {
  agc_task *child = make_child(vm, parent, fn, args, argc, span);
  agc_random_seed(&child->random, agc_random_next(&vm->task->random));
  return start_child(vm, parent, child, handed, n);
}

agc_task *agc_task_spawn_seeded(agc_vm *vm, agc_task *parent, agc_value fn, const agc_value *args, uint32_t argc,
                                uint32_t span) {
  return spawn_seeded(vm, parent, fn, args, argc, span, NULL, 0);
}

static agc_resource *owned_by_caller(agc_vm *vm, agc_value handle) {
  agc_resource *r = agc_owned_of(vm, handle);
  return r && r->owner == vm->task ? r : NULL;
}

bool agc_task_owns(agc_vm *vm, agc_value handle) { return owned_by_caller(vm, handle) != NULL; }

/* The resource that a spawn hands over: a channel nobody owns yet, or a handle the caller owns. */
static agc_resource *claim(agc_vm *vm, agc_value handle, uint32_t span) {
  agc_resource *r = agc_is(handle, AGC_T_CHANNEL) ? agc_channel_claim(vm, agc_as_channel(vm, handle))
                                                  : owned_by_caller(vm, handle);
  if (!r)
    agc_fail(vm, "RUNTIME-HANDLE-NOT-OWNED", "the calling task does not own this handle, or it is closed", span + 2);
  return r;
}

/* Whether V is a value that Task.spawn_owning hands over itself: a channel, a handle, a resource or a C.Pointer. The
   list keeps step with agc_owned_of (vm/loop.c) and with holds_handle? of the checker. */
static bool handle_tag(agc_value v) {
  switch ((agc_tag)v.tag) {
    case AGC_T_CHANNEL:
    case AGC_T_HANDLE:
    case AGC_T_SOCKET:
    case AGC_T_LISTENER:
    case AGC_T_UDP:
    case AGC_T_PROCESS:
    case AGC_T_HTTP_SERVER:
    case AGC_T_C_RESOURCE:
    case AGC_T_C_POINTER: return true;
    default: return false;
  }
}

/* Whether V can hold a handle inside it: a struct, an enum, a Result, a List or a Map. */
static bool holder_tag(agc_value v) {
  switch ((agc_tag)v.tag) {
    case AGC_T_STRUCT:
    case AGC_T_ENUM:
    case AGC_T_RESULT:
    case AGC_T_LIST:
    case AGC_T_MAP: return true;
    default: return false;
  }
}

/* Whether V is a String, Int, Float or Bool. The items of a List and the values of a Map have one static type, so
   when the first one is such a scalar none of them holds a handle. */
/* Whether V is a handle or may hold one. A collection has one static type, so a list or map whose first item is
   neither holds no handle. */
static bool may_hold(agc_value v) { return handle_tag(v) || holder_tag(v); }

/* Puts P in SLOTS (CAPACITY of them, a power of two, never full); false when it was already in. */
static bool slot_put(const void **slots, size_t capacity, const void *p) {
  size_t k = (size_t)(((uintptr_t)p >> 4) * 0x9E3779B97F4A7C15ull) & (capacity - 1);
  for (; slots[k]; k = (k + 1) & (capacity - 1))
    if (slots[k] == p) return false;
  slots[k] = p;
  return true;
}

/* Adds P (not NULL); false when it was already in. */
static bool pointer_set_add(pointer_set *s, const void *p) {
  if (2 * (s->count + 1) > s->capacity) {
    size_t bigger = s->capacity ? agc_size_mul(s->capacity, 2) : 32;
    const void **slots = agc_alloc(agc_size_mul(bigger, sizeof(void *)));
    for (size_t k = 0; k < s->capacity; k++)
      if (s->slots[k]) (void)slot_put(slots, bigger, s->slots[k]);
    s->slots = slots;
    s->capacity = bigger;
  }
  if (!slot_put(s->slots, s->capacity, p)) return false;
  s->count++;
  return true;
}

static void value_push(value_stack *s, agc_value v) {
  if (s->count == s->capacity) {
    size_t bigger = s->capacity ? agc_size_mul(s->capacity, 2) : 16;
    agc_value *grown = agc_alloc(agc_size_mul(bigger, sizeof(agc_value)));
    if (s->count) memcpy(grown, s->items, s->count * sizeof(agc_value));
    s->items = grown;
    s->capacity = bigger;
  }
  s->items[s->count++] = v;
}

/* Pushes V when it is a handle or may hold one; a scalar is left out. */
static void push_part(value_stack *todo, agc_value v) {
  if (may_hold(v)) value_push(todo, v);
}

static void push_value(agc_value v, void *todo) { push_part(todo, v); }

/* The handle values inside ARG (through struct fields, enum payloads, Result values, list items and map values), each
   object once. Values are immutable, so the walk needs no lock. Each container is walked once (a value may share its
   parts, and its unfolded size can be exponential in its memory), so the walk is bounded by the size of the value in
   memory. Map keys are Ints or Strings and are never walked. */
static value_stack find_handles(agc_vm *vm, agc_value arg) {
  pointer_set seen = {NULL, 0, 0}, found = {NULL, 0, 0};
  value_stack todo = {NULL, 0, 0}, handles = {NULL, 0, 0};
  push_part(&todo, arg);
  while (todo.count) {
    agc_value v = todo.items[--todo.count];
    agc_charge(vm, 1);
    if (handle_tag(v)) {
      uint64_t word = agc_value_word(v);
      if (!word || pointer_set_add(&found, (const void *)(uintptr_t)word)) value_push(&handles, v);
      continue;
    }
    switch ((agc_tag)v.tag) {
      case AGC_T_STRUCT: {
        const agc_struct *x = agc_as_struct(vm, v);
        if (pointer_set_add(&seen, x))
          for (size_t k = 0; k < x->n; k++) push_part(&todo, x->fields[k]);
        break;
      }
      case AGC_T_ENUM: {
        const agc_enum *x = agc_as_enum(vm, v);
        if (pointer_set_add(&seen, x))
          for (size_t k = 0; k < x->n; k++) push_part(&todo, x->payload[k]);
        break;
      }
      case AGC_T_RESULT: {
        const agc_result *x = agc_as_result(vm, v);
        if (pointer_set_add(&seen, x)) push_part(&todo, x->value);
        break;
      }
      case AGC_T_LIST: {
        /* A packed list (Int, Float, Float32) or one whose items cannot hold a handle is skipped. */
        const agc_list *x = agc_as_list(vm, v);
        if (!agc_list_len(x) || agc_list_kind(x) || !may_hold(agc_list_get(x, 0)) || !pointer_set_add(&seen, x))
          break;
        agc_list_cursor c;
        agc_value item;
        agc_list_cursor_begin(&c, x, 0);
        while (agc_list_cursor_next(&c, &item)) push_part(&todo, item);
        break;
      }
      case AGC_T_MAP: {
        const agc_map *x = agc_as_map(vm, v);
        agc_value first;
        if (!x->size || (agc_map_any_value(x, &first) && !may_hold(first)) || !pointer_set_add(&seen, x)) break;
        agc_map_each_value(x, push_value, &todo);
        break;
      }
      default: break;
    }
  }
  return handles;
}

agc_value *agc_handles_in(agc_vm *vm, agc_value v, size_t *count) {
  value_stack found = find_handles(vm, v);
  *count = found.count;
  return found.items;
}

/* Task.spawn_owning(&f, value): the new task gets VALUE as its argument and owns every handle in it, all or none. The
   row is not shared: the walk over VALUE runs without rt->sync, which is taken only to claim the handles it found
   (claim changes no owner, so a handle the caller does not own fails here before any of them moves), hand them over
   and start the task. A bare handle needs no walk. */
static agc_task *spawn_owning(agc_vm *vm, agc_task *parent, agc_value fn, agc_value handle, agc_value inbox,
                              uint32_t span) {
  value_stack found = {&handle, 1, 1};
  if (!handle_tag(handle)) found = find_handles(vm, handle);
  agc_resource *one;
  agc_resource **handed = found.count > 1 ? agc_alloc(agc_size_mul(found.count, sizeof(*handed))) : &one;
  pointer_set claimed = {NULL, 0, 0};
  size_t n = 0;
  agc_sync_take(vm);
  for (size_t k = 0; k < found.count; k++) {
    agc_resource *r = claim(vm, found.items[k], span);
    if (found.count == 1 || pointer_set_add(&claimed, r)) handed[n++] = r;
  }
  agc_task *child = make_child(vm, parent, fn, &handle, 1, span);
  agc_random_seed(&child->random, agc_random_next(&vm->task->random));
  if (inbox.tag == AGC_T_CHANNEL) agc_channel_mark_actor(vm, agc_as_channel(vm, inbox));
  child->inbox = agc_escape(inbox);
  start_child(vm, parent, child, handed, n);
  agc_sync_drop(vm);
  return child;
}

agc_task *agc_task_spawn_owning(agc_vm *vm, agc_task *parent, agc_value fn, agc_value handle, uint32_t span) {
  return spawn_owning(vm, parent, fn, handle, agc_void(), span);
}

static agc_value builtin_spawn(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_task_value(agc_task_spawn_seeded(vm, vm->task, args[0], &args[1], 1, span));
}

/* Task.spawn(f): the function takes no parameter. */
static agc_value builtin_spawn_bare(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_task_value(agc_task_spawn_seeded(vm, vm->task, args[0], NULL, 0, span));
}

/* Task.spawn_link: the child is linked to the caller before it can run. */
static agc_task *spawn_linked(agc_vm *vm, agc_value fn, const agc_value *args, uint32_t argc, uint32_t span) {
  agc_task *child = make_child(vm, vm->task, fn, args, argc, span);
  agc_random_seed(&child->random, agc_random_next(&vm->task->random));
  link_tasks(vm, vm->task, child);
  return start_child(vm, vm->task, child, NULL, 0);
}

static agc_value builtin_spawn_link(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_task_value(spawn_linked(vm, args[0], &args[1], 1, span));
}

static agc_value builtin_spawn_link_bare(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_task_value(spawn_linked(vm, args[0], NULL, 0, span));
}

static agc_value builtin_spawn_owning(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_task_value(agc_task_spawn_owning(vm, vm->task, args[0], args[1], span));
}

bool agc_task_join(agc_vm *vm, agc_task *target) {
  vm->task->awaiting = NULL;
  if (settled(target)) return false;
  agc_task_parking(vm);
  vm->task->awaiting = target;
  agc_task_enqueue(&target->waiters, &target->waiters_tail, vm->task);
  agc_task_park(vm, true);
  return true;
}

/* A timed waiter holds a timer and ends by itself, so it is not an edge of the chain. */
static bool awaits_caller(agc_vm *vm, const agc_task *target) {
  uint64_t hops = 0;
  const agc_task *t = target;
  while (t && t != vm->task) {
    t = t->await_deadline ? NULL : t->awaiting;
    hops++;
  }
  agc_charge(vm, hops);
  return t != NULL;
}

static agc_value outcome(agc_vm *vm, agc_task *target, uint32_t span, bool result) {
  if (target->crashed) {
    link_fail(vm, vm->task);
    agc_task_observe(vm, target);
    if (result) return agc_error_string(vm, AGC_KIND_TASK_CRASHED, target->crash);
    agc_fail_text(vm, "RUNTIME-TASK-CRASHED", target->crash, span);
  }
  if (target->cancelled) {
    if (result) return agc_error(vm, AGC_KIND_TASK_CANCELLED, "task: cancelled");
    agc_fail(vm, "RUNTIME-TASK-CANCELLED", "task was cancelled", span);
  }
  return target->result;
}

static agc_value await_task(agc_vm *vm, agc_value task, uint32_t span, bool result) {
  agc_task *target = agc_as_task(vm, task);
  if (target->state != AGC_TASK_DONE && awaits_caller(vm, target))
    agc_fail(vm, "RUNTIME-TASK-AWAIT-CYCLE", "this await would wait for a task that is waiting for this task", span);
  if (agc_task_join(vm, target)) return agc_void();
  return outcome(vm, target, span, result);
}

static agc_runtime *await_variants(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  if (!rt->await_found) {
    rt->await_done = agc_builtin_variant(vm, "Await", "Done", 1);
    rt->await_timed_out = agc_builtin_variant(vm, "Await", "TimedOut", 0);
    rt->await_found = true;
  }
  return rt;
}

static agc_value await_done(agc_vm *vm, agc_value value) {
  agc_enum *e = agc_new_enum(await_variants(vm)->await_done, 1);
  e->payload[0] = value;
  return agc_enum_value(e);
}

static agc_value await_timed_out(agc_vm *vm) {
  return agc_enum_value(vm->rt->program->variants[await_variants(vm)->await_timed_out].shared);
}

static void leave_target(agc_task *t) {
  if (!t->awaiting) return;
  agc_task_remove(&t->awaiting->waiters, &t->awaiting->waiters_tail, t);
  t->awaiting = NULL;
}

static agc_value await_timeout(agc_vm *vm, agc_value *args, uint32_t span, bool result) {
  agc_task *target = agc_as_task(vm, args[0]);
  int64_t timeout = agc_as_int(vm, args[1]);
  if (timeout <= 0) agc_fail(vm, "RUNTIME-INVALID-DURATION", "await timeout must be positive milliseconds", span + 2);
  agc_task *t = vm->task;
  leave_target(t);
  if (settled(target)) {
    t->await_deadline = 0;
    return await_done(vm, outcome(vm, target, span, result));
  }
  uint64_t now = agc_clock_ms();
  /* The first call always parks, even for a wait of 0 ms (agc_timeout_length); a retry with the deadline passed is a
     timeout. 0 means "not set", so the stored deadline is made odd, never 0: with the millisecond of agc_deadline_ms,
     the timeout ends at most 2 ms late. */
  if (!t->await_deadline)
    t->await_deadline = agc_deadline_ms(now, (uint64_t)agc_timeout_length(vm, timeout)) | 1;
  else if (t->await_deadline <= now) {
    t->await_deadline = 0;
    return await_timed_out(vm);
  }
  agc_task_parking(vm);
  t->awaiting = target;
  agc_task_enqueue(&target->waiters, &target->waiters_tail, t);
  agc_task_park_until(vm, t->await_deadline, true);
  return agc_void();
}

static agc_value builtin_await(agc_vm *vm, agc_value *args, uint32_t span) {
  return await_task(vm, args[0], span, false);
}

static agc_value builtin_await_result(agc_vm *vm, agc_value *args, uint32_t span) {
  return await_task(vm, args[0], span, true);
}

static agc_value builtin_await_timeout(agc_vm *vm, agc_value *args, uint32_t span) {
  return await_timeout(vm, args, span, false);
}

static agc_value builtin_await_timeout_result(agc_vm *vm, agc_value *args, uint32_t span) {
  return await_timeout(vm, args, span, true);
}

/* Task.pass: ends the turn, as Task.sleep(0) does, and the task goes to the back of the run queue. It reads and writes
   no state that schedulers share. */
static agc_value builtin_pass(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  vm->yield = true;
  return agc_void();
}

static agc_value builtin_sleep(agc_vm *vm, agc_value *args, uint32_t span) {
  int64_t ms = agc_as_int(vm, args[0]);
  if (ms < 0) agc_fail(vm, "RUNTIME-INVALID-DURATION", "sleep duration must be nonnegative", span + 1);
  if (ms == 0 || vm->rt->no_files) {
    vm->yield = true;
    return agc_void();
  }
  agc_task_parking(vm);
  agc_task_park_until(vm, agc_deadline_ms(agc_clock_ms(), (uint64_t)ms), false);
  return agc_void();
}

/* Task.cancel: marks the task and its descendants cancelled and returns at once; it never waits. A task that has
   ended, or was cancelled, is left as it is. A task may cancel itself or an ancestor (it is then a descendant of the
   root and is cancelled too): cancel_one sets `yield` for the caller's own task, so it stops after this call. main's
   own handle (Task.current) is refused by the walk, so main is never cancelled. */
static agc_value builtin_cancel(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  cancel_tree(vm, agc_as_task(vm, args[0]), "call", NULL);
  return agc_void();
}

/* Task.link: a task that has ended has no links to take. One that crashed reaches the caller at once, as a link would
   have: the caller's turn ends after this call and its next one fails with that crash (link_fail). */
static agc_value builtin_link(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_task *t = vm->task, *peer = agc_as_task(vm, args[0]);
  if (peer == t) return agc_void();
  if (peer->state == AGC_TASK_DONE) {
    if (t->trapping) {
      agc_monitor *m = trap_notice(t, peer);
      if (!peer->closing) {
        monitor_fire(vm, m);
      } else {
        add_monitor(peer, m);
      }
    } else if (peer->crashed && link_deliver(vm, t, peer)) {
      vm->yield = true;
    }
    return agc_void();
  }
  if (!link_to(t, peer)) link_tasks(vm, t, peer);
  return agc_void();
}

/* Task.unlink: a crash that reached the caller before (its link_origin) is not taken back. */
static agc_value builtin_unlink(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_link *l = link_to(vm->task, agc_as_task(vm, args[0]));
  if (l) unlink_pair(vm->task, l);
  return agc_void();
}

static agc_value builtin_pending_count(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  return agc_int((int64_t)pending_tasks(vm));
}

static agc_value builtin_unobserved_crash(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  const agc_task *t = first_unobserved(vm);
  if (!t) return agc_error(vm, AGC_KIND_ERROR, "no unobserved crash");
  return agc_result_value(true, agc_string_value(t->crash));
}

/* The TaskDown struct and the TaskExit variants, found once; missing from forged bytecode, the call fails here and not
   at the end of a task. */
static void down_types(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  if (rt->down_found) return;
  static const char *const fields[] = {"task_id", "reason", "code", "message", "file", "line", "column"};
  rt->down_struct = agc_builtin_struct(vm, "TaskDown", fields, 7);
  rt->exit_ok = agc_builtin_variant(vm, "TaskExit", "Ok", 0);
  rt->exit_crashed = agc_builtin_variant(vm, "TaskExit", "Crashed", 0);
  rt->exit_cancelled = agc_builtin_variant(vm, "TaskExit", "Cancelled", 0);
  rt->down_found = true;
}

/* Task.monitor(task, channel, wrap): fires at once for a task that has settled, else when it settles (settle), and
   returns a Ref for Task.demonitor, numbered from the counter of Ref.new. The wrap is checked as the call of its task
   will make it (call_value in vm/interp.c), so that call cannot fail. */
static agc_value monitor(agc_vm *vm, agc_value *args, uint32_t span, bool observes) {
  agc_task *target = agc_as_task(vm, args[0]);
  agc_channel *channel = agc_as_channel(vm, args[1]);
  const agc_fn *fn = agc_as_fn(vm, args[2]);
  const agc_program *p = vm->rt->program;
  if (!agc_fn_takes(p, fn, 1))
    agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: function value does not match its call", span + 3);
  down_types(vm);
  agc_monitor *m = agc_alloc(sizeof *m);
  m->target = target;
  m->channel = channel;
  m->wrap = agc_escape(args[2]);
  m->span = span;
  m->observes = observes;
  m->ref = atomic_fetch_add_explicit(&vm->rt->next_ref, 1, memory_order_relaxed) + 1;
  monitor_table_put(vm, m);
  if (settled(target)) {
    monitor_fire(vm, m);
  } else {
    add_monitor(target, m);
  }
  return agc_ref(m->ref);
}

static agc_value builtin_monitor(agc_vm *vm, agc_value *args, uint32_t span) { return monitor(vm, args, span, true); }

/* Task.trap_exit(channel, wrap): the wrap is checked as Task.monitor checks it, so the call of its task cannot fail. */
static agc_value builtin_trap_exit(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_channel *channel = agc_as_channel(vm, args[0]);
  const agc_fn *fn = agc_as_fn(vm, args[1]);
  if (!agc_fn_takes(vm->rt->program, fn, 1))
    agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: function value does not match its call", span + 2);
  down_types(vm);
  agc_task *t = vm->task;
  t->trap_channel = channel;
  t->trap_wrap = agc_escape(args[1]);
  t->trap_span = span;
  t->trapping = true;
  return agc_void();
}

/* Task.monitor of a TaskRef (Task.current), which lowering picks by the type of the task: its notice does not observe
   a crash, since only the holder of the Task[R] can await it. */
static agc_value builtin_monitor_ref(agc_vm *vm, agc_value *args, uint32_t span) {
  return monitor(vm, args, span, false);
}

/* Task.demonitor(ref): true when the monitor was still to send its notice, which it now never sends: taken off its
   task, or, when its wrap already runs, marked so that monitor_sent offers nothing. False when the notice went to the
   channel (or was dropped there) already, or the Ref was removed before or is not a monitor's. Under rt->sync, as
   monitor_sent is, so no notice of the monitor reaches the channel after the call. */
static agc_value builtin_demonitor(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_monitor *m = monitor_table_take(vm, agc_as_ref(vm, args[0]));
  if (!m) return agc_bool(false);
  if (m->state == AGC_MONITOR_WAITING) drop_monitor(m);
  m->state = AGC_MONITOR_REMOVED;
  return agc_bool(true);
}

/* Task.alive?: false once the task has settled, as Task.await and the monitors see its end. It reads the state only:
   no result is taken and no crash is observed. */
static agc_value builtin_alive(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_bool(!settled(agc_as_task(vm, args[0])));
}

static agc_value builtin_current(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  return agc_task_value(vm->task);
}

static agc_value builtin_id(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int((int64_t)agc_as_task(vm, args[0])->id);
}

static agc_value builtin_inbox_spawn(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)agc_as_channel(vm, args[2]);
  return agc_task_value(spawn_owning(vm, vm->task, args[0], args[1], args[2], span));
}

/* BddScenario.uncount (std/bdd only): the running task leaves Task.pending_count, as main is out of it, so a scenario
   that a worker runs in a task counts the same tasks as in a child of its own. Counted as done now, once; main and
   service tasks are out already. */
static agc_value builtin_uncount(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  agc_task *t = vm->task;
  if (t == vm->rt->main || t->service || t->uncounted) return agc_void();
  t->uncounted = true;
  atomic_fetch_add_explicit(&vm->rt->tasks_done, 1, memory_order_relaxed);
  return agc_void();
}

/* BddScenario.budget (std/bdd only): a worker gives each scenario the step budget that a child of its own would start
   with. A run with --max-steps keeps its limit: there the call does nothing, so bytecode cannot lift it. */
static agc_value builtin_budget(agc_vm *vm, agc_value *args, uint32_t span) {
  int64_t steps = agc_as_int(vm, args[0]);
  if (steps < 0) agc_fail(vm, "RUNTIME-INVALID-RANGE", "a step budget cannot be negative", span);
  if (vm->rt->budget_settable) agc_steps_reset(vm, steps);
  return agc_void();
}

static agc_value builtin_inbox(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  agc_value inbox = vm->task->inbox;
  return agc_optional_value(vm, inbox.tag == AGC_T_CHANNEL, inbox, span);
}

const agc_builtin agc_task_builtins[] = {
  {"Task.spawn", 2, builtin_spawn, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.await", 1, builtin_await, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"Task.await", 2, builtin_await_timeout, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"Task.sleep", 1, builtin_sleep, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"Task.pass", 0, builtin_pass, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Task.pending_count", 0, builtin_pending_count, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.await_result", 1, builtin_await_result, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"Task.await_result", 2, builtin_await_timeout_result, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"Task.unobserved_crash", 0, builtin_unobserved_crash, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.spawn_owning", 2, builtin_spawn_owning, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Task.spawn_link", 2, builtin_spawn_link, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.spawn_link", 1, builtin_spawn_link_bare, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.cancel", 1, builtin_cancel, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.spawn", 1, builtin_spawn_bare, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.monitor", 3, builtin_monitor, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.current", 0, builtin_current, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.id", 1, builtin_id, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.monitor_ref", 3, builtin_monitor_ref, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"ActorInbox.spawn", 3, builtin_inbox_spawn, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"ActorInbox.get", 0, builtin_inbox, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"BddScenario.uncount", 0, builtin_uncount, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"BddScenario.budget", 1, builtin_budget, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.link", 1, builtin_link, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.unlink", 1, builtin_unlink, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.trap_exit", 2, builtin_trap_exit, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.demonitor", 1, builtin_demonitor, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Task.alive?", 1, builtin_alive, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
};

const size_t agc_task_builtin_count = sizeof agc_task_builtins / sizeof agc_task_builtins[0];
