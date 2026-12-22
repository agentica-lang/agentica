/*
 * The wake and the cancel against the park (docs/vm/10-io-multicore.md §10.2.3, docs/vm/16-architecture.md §16.11):
 * threads race the scheduler's agc_task_commit_park and agc_task_end_turn. Per round the task is queued, or ended,
 * exactly once, whichever side sees the flag, and is never left PARKED. A dropped wake or a double queue fails. Then
 * the runnext slot of a scheduler: a local wake, the limit, and a cancel by its owner and by another scheduler.
 */
#include "../core.h"
#include "test_support.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <uv.h>

#define WAKERS 2
#define ROUNDS 20000

static agc_vm vm;
static agc_task *task;
static _Atomic int go;
static _Atomic int finished;

static void spin(int n) {
  for (volatile int k = 0; k < n; k++) {}
}

/* Each round waits for the scheduler's signal, spins a different time so that the wake falls before, inside and after
   the commit, and wakes twice (the second wake is a stale one whatever the first did). */
static void waker(void *arg) {
  int self = (int)(uintptr_t)arg;
  assert(agc_gc_thread_enter());
  for (int round = 1; round <= ROUNDS; round++) {
    while (atomic_load_explicit(&go, memory_order_acquire) < round) agc_test_yield();
    spin((round * 7 + self * 13) % 41);
    agc_task_wake(&vm, task, "test");
    agc_task_wake(&vm, task, "test");
    atomic_fetch_add_explicit(&finished, 1, memory_order_release);
  }
  agc_gc_thread_leave();
}

/* The scheduler thread. Odd rounds signal the wakers before the commit (the wake races the CAS), even rounds after
   it (the task is PARKED, or already queued). */
static void test_wake_against_park(void) {
  agc_runq *q = vm.rt->runq;
  agc_runq_share(q);
  uv_thread_t threads[WAKERS];
  for (uintptr_t k = 0; k < WAKERS; k++) assert(uv_thread_create(&threads[k], waker, (void *)k) == 0);
  vm.task = task;
  for (int round = 1; round <= ROUNDS; round++) {
    atomic_store_explicit(&task->state, AGC_TASK_RUNNING, memory_order_relaxed);
    agc_task_parking(&vm);
    assert(task->state == AGC_TASK_PARKING);
    bool committed;
    if (round & 1) {
      atomic_store_explicit(&go, round, memory_order_release);
      spin(round % 23);
      committed = agc_task_commit_park(task);
    } else {
      committed = agc_task_commit_park(task);
      atomic_store_explicit(&go, round, memory_order_release);
    }
    if (!committed) {
      assert(task->state == AGC_TASK_WOKEN);
      atomic_store_explicit(&task->state, AGC_TASK_READY, memory_order_relaxed);
      agc_runq_push(q, task);
    }
    while (atomic_load_explicit(&finished, memory_order_acquire) < round * WAKERS) agc_test_yield();
    assert(agc_runq_pop(q) == task);
    assert(agc_runq_pop(q) == NULL);
    assert(task->state == AGC_TASK_READY);
  }
  for (size_t k = 0; k < WAKERS; k++) assert(uv_thread_join(&threads[k]) == 0);
}

/* On one thread: the marks and their ends. A wake of a RUNNING task is stale; unpark takes PARKING and WOKEN back to
   RUNNING; a second wake of a PARKED task queues nothing. */
static void test_states(void) {
  agc_runq *q = vm.rt->runq;
  vm.task = task;
  atomic_store(&task->state, AGC_TASK_RUNNING);
  agc_task_wake(&vm, task, "test");
  assert(task->state == AGC_TASK_RUNNING && !agc_runq_pop(q));
  agc_task_parking(&vm);
  agc_task_parking(&vm);
  assert(task->state == AGC_TASK_PARKING && agc_task_waiting(task));
  agc_task_unpark(&vm);
  assert(task->state == AGC_TASK_RUNNING && !agc_task_waiting(task));
  agc_task_parking(&vm);
  agc_task_wake(&vm, task, "test");
  assert(task->state == AGC_TASK_WOKEN && !agc_task_waiting(task) && !agc_runq_pop(q));
  agc_task_parking(&vm);
  assert(task->state == AGC_TASK_WOKEN);
  agc_task_unpark(&vm);
  assert(task->state == AGC_TASK_RUNNING);
  agc_task_parking(&vm);
  assert(agc_task_commit_park(task) && task->state == AGC_TASK_PARKED);
  agc_task_wake(&vm, task, "test");
  agc_task_wake(&vm, task, "test");
  assert(task->state == AGC_TASK_READY && agc_runq_pop(q) == task && !agc_runq_pop(q));
}

#define CANCEL_ROUNDS 20000

static agc_vm canceller_vm;
static agc_task *victim;
static _Atomic int cancel_go;
static _Atomic int cancel_done;

/* The canceller is no task (its vm has no task), like a cancel from a thread that runs none. */
static void canceller(void *arg) {
  (void)arg;
  assert(agc_gc_thread_enter());
  for (int round = 1; round <= CANCEL_ROUNDS; round++) {
    while (atomic_load_explicit(&cancel_go, memory_order_acquire) < round) agc_test_yield();
    spin((round * 11) % 53);
    agc_task_cancel(&canceller_vm, victim);
    atomic_fetch_add_explicit(&cancel_done, 1, memory_order_release);
  }
  agc_gc_thread_leave();
}

/* Odd rounds start the cancel before the end of the turn, even rounds after it, and the spins move it through the
   first look at the flag, the commit and the second look. Without the second look a cancel that falls between the
   first look and the commit leaves the task PARKED for ever, and this check fails. The VM is solo on purpose (no
   agc_share): rt->sync would serialize the cancel and the end of the turn, and the test is of the state protocol
   (the CAS and the second look), which must hold without the lock. */
static void test_cancel_against_park(void) {
  canceller_vm = vm;
  canceller_vm.task = NULL;
  uint64_t base = atomic_load(&vm.rt->tasks_done);
  uv_thread_t thread;
  assert(uv_thread_create(&thread, canceller, NULL) == 0);
  for (int round = 1; round <= CANCEL_ROUNDS; round++) {
    agc_task *t = agc_new_task(&vm);
    atomic_store_explicit(&t->state, AGC_TASK_RUNNING, memory_order_relaxed);
    vm.task = t;
    agc_task_parking(&vm);
    victim = t;
    if (round & 1) {
      atomic_store_explicit(&cancel_go, round, memory_order_release);
      spin(round % 29);
      agc_task_end_turn(&vm, t, AGC_TURN_PARKED, true);
    } else {
      agc_task_end_turn(&vm, t, AGC_TURN_PARKED, true);
      atomic_store_explicit(&cancel_go, round, memory_order_release);
    }
    while (atomic_load_explicit(&cancel_done, memory_order_acquire) < round) agc_test_yield();
    assert(t->state == AGC_TASK_DONE && t->cancelled);
    assert(atomic_load(&vm.rt->tasks_done) - base == (uint64_t)round);
    assert(agc_runq_pop(vm.rt->runq) == NULL);
  }
  assert(uv_thread_join(&thread) == 0);
}

/* On one thread: the READY cases of a cancel. A task in the queue is taken out and ended. A READY task that is not in
   the queue (a waker set the state and has not pushed) keeps its flag, and agc_task_next ends it when it is pushed;
   a task that is not cancelled comes out of agc_task_next as it is. A PARKED task is claimed once. */
static void test_cancel_ready(void) {
  agc_runq *q = vm.rt->runq;
  vm.task = NULL;
  uint64_t before = atomic_load(&vm.rt->tasks_done);
  agc_task *queued = agc_new_task(&vm);
  agc_runq_push(q, queued);
  agc_task_cancel(&vm, queued);
  assert(queued->state == AGC_TASK_DONE && agc_runq_pop(q) == NULL);

  agc_task *unpushed = agc_new_task(&vm);
  assert(unpushed->state == AGC_TASK_READY);
  agc_task_cancel(&vm, unpushed);
  assert(unpushed->state == AGC_TASK_READY && unpushed->cancelled && atomic_load(&vm.rt->tasks_done) == before + 1);
  agc_task *plain = agc_new_task(&vm);
  agc_runq_push(q, unpushed);
  agc_runq_push(q, plain);
  assert(agc_task_next(&vm) == plain && unpushed->state == AGC_TASK_DONE && atomic_load(&vm.rt->tasks_done) == before + 2);
  assert(agc_task_next(&vm) == NULL);

  agc_task *parked = agc_new_task(&vm);
  atomic_store(&parked->state, AGC_TASK_PARKED);
  assert(agc_task_claim(parked) && parked->state == AGC_TASK_READY && !agc_task_claim(parked));
  atomic_store(&parked->state, AGC_TASK_PARKED);
  agc_task_cancel(&vm, parked);
  assert(parked->state == AGC_TASK_DONE && agc_runq_pop(q) == NULL && atomic_load(&vm.rt->tasks_done) == before + 3);
}

/* A woken task: PARKED, then woken by SCHED (a scheduler thread's context when its runnext_on is set). */
static void wake_parked(agc_vm *sched, agc_task *t) {
  atomic_store(&t->state, AGC_TASK_PARKED);
  agc_task_wake(sched, t, "test");
  assert(t->state == AGC_TASK_READY);
}

/* Wakes T on `vm` and takes it back from agc_task_next, N times in a row. */
static void slot_runs(agc_task *t, int n) {
  for (int k = 0; k < n; k++) {
    wake_parked(&vm, t);
    assert(agc_task_next(&vm) == t);
  }
}

/* The runnext slot (docs/vm/16-architecture.md §16.9, "Wakes between schedulers"), on one thread with two scheduler
   contexts of one runtime. A wake by a scheduler fills its free slot and pushes nothing; a full slot keeps its task
   and the next wake goes to the queue; a context without the slot (one scheduler, the I/O thread) pushes. The slot
   runs before the queue, at most three times in a row: the fourth pick takes the queue's task, and with the queue
   empty the slot's task still runs. A cancel by the owner takes the task out of the slot and ends it at once; a cancel
   from another scheduler leaves it, and the owner's agc_task_next ends it. */
static void test_runnext(void) {
  agc_runq *q = vm.rt->runq;
  agc_vm other;
  agc_vm_init_context(&other, vm.rt);
  vm.task = NULL;
  vm.runnext_on = other.runnext_on = true;
  agc_task *a = agc_new_task(&vm), *b = agc_new_task(&vm), *f = agc_new_task(&vm);

  wake_parked(&vm, a);
  assert(vm.runnext == a && agc_runq_pop(q) == NULL);
  wake_parked(&vm, b);
  assert(vm.runnext == a && agc_test_ready_head(q) == b);
  assert(agc_task_next(&vm) == a && agc_task_next(&vm) == b && agc_task_next(&vm) == NULL);

  agc_runq_push(q, f);
  slot_runs(a, 3);
  wake_parked(&vm, a);
  assert(agc_task_next(&vm) == f && vm.runnext == a);
  assert(agc_task_next(&vm) == a && vm.runnext == NULL);
  slot_runs(a, 3);
  wake_parked(&vm, a);
  assert(agc_task_next(&vm) == a && agc_task_next(&vm) == NULL);

  vm.runnext_on = false;
  wake_parked(&vm, b);
  assert(vm.runnext == NULL && agc_runq_pop(q) == b);
  vm.runnext_on = true;

  uint64_t before = atomic_load(&vm.rt->tasks_done);
  agc_task *mine = agc_new_task(&vm);
  wake_parked(&vm, mine);
  agc_task_cancel(&vm, mine);
  assert(mine->state == AGC_TASK_DONE && vm.runnext == NULL && atomic_load(&vm.rt->tasks_done) == before + 1);

  agc_task *theirs = agc_new_task(&vm);
  wake_parked(&vm, theirs);
  agc_task_cancel(&other, theirs);
  assert(theirs->state == AGC_TASK_READY && theirs->cancelled && vm.runnext == theirs);
  assert(agc_task_next(&vm) == NULL && theirs->state == AGC_TASK_DONE && vm.runnext == NULL);
  assert(atomic_load(&vm.rt->tasks_done) == before + 2 && agc_runq_pop(q) == NULL);
  vm.runnext_on = false;
}

/* A sweep, as after a collection, with T the only parked task listed. */
static void sweep_parked(agc_task *t) {
  agc_task **list = agc_alloc(sizeof *list);
  list[0] = t;
  vm.rt->young_parked = list;
  vm.rt->young_parked_n = vm.rt->young_parked_cap = 1;
  atomic_store(&vm.rt->young_swept, agc_gc_number() - 1);
  agc_young_sweep(&vm);
}

/* A sweep after a collection hands the task in runnext to the global queue first, so an idle scheduler can take it
   instead of waiting for the sweep; a task woken during the sweep also goes to the queue, vm.runnext_on comes back
   after, and when no collection ran, runnext stays. */
static void test_runnext_before_sweep(void) {
  agc_young_setup("all");
  if (!agc_young_on) return;
  agc_runq *q = vm.rt->runq;
  agc_vm other;
  agc_vm_init_context(&other, vm.rt);
  vm.runnext_on = other.runnext_on = true;
  agc_task *a = agc_new_task(&vm);
  agc_task *parked = agc_new_task(&vm);
  agc_task *waiter = agc_new_task(&vm);

  wake_parked(&vm, a);
  assert(vm.runnext == a && agc_test_ready_head(q) == NULL);
  atomic_store(&vm.rt->young_swept, agc_gc_number());
  agc_young_sweep(&vm);
  assert(vm.runnext == a && agc_runq_pop(q) == NULL);

  atomic_store(&parked->state, AGC_TASK_PARKED);
  atomic_store(&parked->cancelled, true);
  atomic_store(&waiter->state, AGC_TASK_PARKED);
  agc_task_enqueue(&parked->waiters, &parked->waiters_tail, waiter);
  sweep_parked(parked);
  assert(vm.runnext == NULL && vm.runnext_on);
  assert(agc_task_next(&other) == a && agc_task_next(&other) == waiter && agc_task_next(&other) == NULL);

  vm.runnext_on = false;
}

/* A frame array that a deep call left is halved from the second evacuation in a row that finds it so, down to a size
   near what is in use, and keeps its frames. */
static void test_frames_shrink(void) {
  if (!agc_young_on) return;
  agc_function function = {.registers = 1};
  agc_program program = {.functions = &function};
  vm.rt->program = &program;
  agc_task *t = agc_new_task(&vm);
  t->reg_capacity = 15;
  t->regs = agc_alloc(t->reg_capacity * sizeof *t->regs);
  t->frame_capacity = (1u << 14) - 1;
  t->frames = agc_alloc(t->frame_capacity * sizeof *t->frames);
  t->frame_count = 1;
  t->frames[0] = (agc_frame){.pc = 77};
  t->young.chunks = true;
  uint32_t seen[] = {(1u << 14) - 1, (1u << 13) - 1, (1u << 12) - 1, (1u << 11) - 1, (1u << 10) - 1, (1u << 9) - 1,
                     (1u << 9) - 1};
  for (size_t k = 0; k < sizeof seen / sizeof *seen; k++) {
    agc_young *before = agc_young_enter(&t->young);
    (void)agc_alloc_young(16);
    agc_young_leave(before);
    atomic_store(&t->state, AGC_TASK_PARKED);
    sweep_parked(t);
    assert(t->state == AGC_TASK_PARKED && t->frame_capacity == seen[k] && t->frames[0].pc == 77);
  }
  vm.rt->program = NULL;
}

int main(void) {
  agc_test_deadline(300);
  agc_init();
  agc_gc_allow_threads();
  agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
  task = agc_new_task(&vm);
  test_states();
  test_wake_against_park();
  test_cancel_ready();
  test_cancel_against_park();
  test_runnext();
  test_runnext_before_sweep();
  test_frames_shrink();
  puts("task wake tests passed");
  return 0;
}
