/*
 * Task.monitor, Task.demonitor and Task.alive? called directly, on hand-made tasks ended by hand (no bytecode runs):
 * a demonitor before the end, between the fire and the send, after the send, and from another thread racing the end
 * (a removed monitor never sends); alive? for running, returned, crashed, cancelled and closing tasks.
 */
#include "../core.h"
#include "builtin_test.h"
#include "test_program.h"
#include "test_support.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <uv.h>

#define RACE_ROUNDS 4000

enum { F_ENTRY, F_WRAP, F_COUNT };

static agc_vm vm;
static agc_task *main_task;
static agc_program program;
static agc_test_source source;
static agc_span spans[4];
static agc_value constants[1];
static agc_function fns[F_COUNT];
static agc_instr code[F_COUNT][1];
static uint32_t code_spans[F_COUNT][1];
static agc_struct_def structs[1];
static agc_enum_def enums[1];
static agc_variant_def variants[3];
static agc_value wrap;

static agc_string *name(const char *s) { return agc_make_string(s, strlen(s), strlen(s)); }

/* TaskDown and TaskExit, which Task.monitor looks up, and F_WRAP, the one-parameter function of the notice. */
static void build_program(void) {
  agc_test_program(&program, &source, spans, 4, constants, NULL, 0, fns, F_COUNT, &code[0][0], &code_spans[0][0], 1,
                   F_ENTRY);
  static const char *const fields[] = {"task_id", "reason", "code", "message", "file", "line", "column"};
  structs[0].name = name("TaskDown");
  structs[0].count = 7;
  structs[0].fields = agc_test_field_names(fields, 7);
  static const char *const reasons[] = {"Ok", "Crashed", "Cancelled"};
  enums[0].name = name("TaskExit");
  enums[0].first = 0;
  enums[0].count = 3;
  enums[0].nullary = true;
  for (uint32_t k = 0; k < 3; k++) {
    variants[k].name = name(reasons[k]);
    variants[k].owner = 0;
    variants[k].arity = 0;
    variants[k].shared = agc_new_enum(k, 0);
  }
  program.structs = structs;
  program.struct_count = 1;
  program.enums = enums;
  program.enum_count = 1;
  program.variants = variants;
  program.variant_count = 3;
  vm.rt->program = &program;
  wrap = agc_fn_value(agc_new_fn(F_WRAP, 0));
}

static agc_value call(const char *name, uint32_t arity, agc_value *args) {
  vm.task = main_task;
  agc_sync_take(&vm);
  agc_value v = agc_test_call_row(&vm, name, arity, args);
  agc_sync_drop(&vm);
  return v;
}

static agc_value channel(void) {
  agc_value args[1] = {agc_int(8)};
  return call("Channel.new", 1, args);
}

static agc_value monitor(agc_task *target, agc_value ch) {
  agc_value args[3] = {agc_task_value(target), ch, wrap};
  return call("Task.monitor", 3, args);
}

static bool demonitor(agc_value ref) { return agc_as_bool(&vm, call("Task.demonitor", 1, &ref)); }

static bool alive(agc_task *t) {
  agc_value arg = agc_task_value(t);
  return agc_as_bool(&vm, call("Task.alive?", 1, &arg));
}

/* How many notices CH holds, taken out. */
static int drain(agc_value ch) {
  int n = 0;
  for (;;) {
    agc_value args[2] = {ch, agc_int(0)};
    vm.task = main_task;
    if (!agc_as_result(&vm, agc_test_call_row(&vm, "Channel.recv", 2, args))->ok) return n;
    n++;
  }
}

/* A task parked on nothing, as one waiting for ever. */
static agc_task *parked_task(void) {
  agc_task *t = agc_new_task(&vm);
  atomic_store(&t->state, AGC_TASK_PARKED);
  return t;
}

/* Ends T as a turn that returned VALUE ends. */
static void end_returned(agc_task *t, agc_value value) {
  vm.task = t;
  atomic_store(&t->state, AGC_TASK_RUNNING);
  t->result = value;
  assert(!agc_task_end_turn(&vm, t, AGC_TURN_DONE, true));
  vm.task = main_task;
}

static void end_crashed(agc_task *t) {
  vm.task = t;
  atomic_store(&t->state, AGC_TASK_RUNNING);
  if (AGC_CATCH(vm.fail) == 0) agc_fail(&vm, "RUNTIME-DIVISION-BY-ZERO", "division by zero", 0);
  assert(!agc_task_end_turn(&vm, t, AGC_TURN_DONE, false));
  vm.task = main_task;
}

static void cancel(agc_task *t) {
  agc_sync_take(&vm);
  agc_task_cancel(&vm, t);
  agc_sync_drop(&vm);
}

/* Runs the wraps of the fired monitors: each returns its notice, which its end hook offers. */
static int run_wraps(void) {
  int n = 0;
  for (agc_task *runner; (runner = agc_task_next(&vm)); n++) end_returned(runner, agc_int(1));
  return n;
}

static void test_demonitor(void) {
  agc_value ch = channel();
  agc_task *t = parked_task();
  agc_value before = monitor(t, ch), kept = monitor(t, ch);
  assert(demonitor(before));
  assert(!demonitor(before));
  cancel(t);
  assert(run_wraps() == 1);
  assert(drain(ch) == 1);
  assert(!demonitor(kept));

  agc_value fired = monitor(t, ch);
  assert(demonitor(fired));
  assert(run_wraps() == 1 && drain(ch) == 0);

  agc_value sent = monitor(t, ch);
  assert(run_wraps() == 1 && drain(ch) == 1);
  assert(!demonitor(sent));
  assert(!demonitor(agc_ref(atomic_fetch_add(&vm.rt->next_ref, 1) + 1)));
  assert(vm.rt->monitor_count == 0);
}

/* The monitor that Ref REF names, read from the runtime's table. */
static agc_monitor *find_monitor(agc_value ref) {
  for (size_t k = 0; k < vm.rt->monitor_cap; k++) {
    agc_monitor *m = vm.rt->monitor_slots[k];
    if (m && m->ref == agc_as_ref(&vm, ref)) return m;
  }
  return NULL;
}

/* Monitors fired by the end are off their task's list, with stale links: removing the middle one (FIRED, its wrap not
   run yet) leaves the task's list empty and the other two still send. */
static void test_demonitor_fired(void) {
  agc_value ch = channel();
  agc_task *t = parked_task();
  agc_value first = monitor(t, ch), middle = monitor(t, ch), last = monitor(t, ch);
  assert(find_monitor(middle)->state == AGC_MONITOR_WAITING);
  cancel(t);
  assert(t->monitors == NULL);
  assert(find_monitor(first)->state == AGC_MONITOR_FIRED && find_monitor(middle)->state == AGC_MONITOR_FIRED);
  assert(demonitor(middle));
  assert(t->monitors == NULL);
  assert(demonitor(last));
  assert(t->monitors == NULL);
  assert(run_wraps() == 3 && drain(ch) == 1);
  assert(!demonitor(first) && vm.rt->monitor_count == 0);
}

/* A crash monitor removed before its notice is sent does not observe the crash; one whose notice is sent does. */
static void test_crash_observed(void) {
  agc_value ch = channel();
  agc_task *t = parked_task();
  agc_value removed = monitor(t, ch);
  end_crashed(t);
  assert(t->crashed && !t->observed);
  assert(demonitor(removed));
  assert(run_wraps() == 1 && drain(ch) == 0 && !t->observed);
  (void)monitor(t, ch);
  assert(run_wraps() == 1 && drain(ch) == 1 && t->observed);
}

/* Many monitors on one task, removed in a mixed order: the table grows, and the ones left all send. */
static void test_many(void) {
  agc_value ch = channel();
  agc_task *t = parked_task();
  agc_value refs[100];
  for (int k = 0; k < 100; k++) refs[k] = monitor(t, ch);
  for (int k = 0; k < 100; k += 3) assert(demonitor(refs[k]));
  for (int k = 99; k >= 0; k -= 5)
    if (k % 3) assert(demonitor(refs[k]));
  size_t left = vm.rt->monitor_count;
  int listed = 0;
  for (agc_monitor *m = t->monitors; m; m = m->next) listed++;
  assert((size_t)listed == left);
  cancel(t);
  assert(run_wraps() == listed && drain(ch) == listed);
  assert(vm.rt->monitor_count == 0);
}

static void test_alive(void) {
  assert(alive(main_task));
  agc_task *running = agc_new_task(&vm);
  atomic_store(&running->state, AGC_TASK_RUNNING);
  assert(alive(running));

  agc_task *returned = parked_task();
  end_returned(returned, agc_int(5));
  assert(!alive(returned) && agc_as_int(&vm, returned->result) == 5);

  agc_task *crashed = parked_task();
  end_crashed(crashed);
  assert(!alive(crashed) && crashed->crashed && !crashed->observed);

  agc_task *cancelled = parked_task();
  cancel(cancelled);
  assert(!alive(cancelled) && cancelled->cancelled);

  /* An ended task with a close pending has not settled: an await still waits and its monitors have not fired. */
  agc_value ch = channel();
  agc_task *closing = parked_task();
  (void)monitor(closing, ch);
  closing->closing = 1;
  end_returned(closing, agc_int(6));
  assert(closing->state == AGC_TASK_DONE && alive(closing) && run_wraps() == 0);
  agc_sync_take(&vm);
  agc_task_close_done(&vm, closing);
  agc_sync_drop(&vm);
  assert(!alive(closing) && run_wraps() == 1 && drain(ch) == 1);
}

static agc_vm other;
static agc_value race_ref;
static _Atomic int race_go, race_done;
static _Atomic bool race_removed;

static void spin(int n) {
  for (volatile int k = 0; k < n; k++) {}
}

/* Another scheduler's demonitor, under rt->sync as the interpreter calls it. */
static void remover(void *arg) {
  (void)arg;
  assert(agc_gc_thread_enter());
  for (int round = 1; round <= RACE_ROUNDS; round++) {
    while (atomic_load_explicit(&race_go, memory_order_acquire) < round) agc_test_yield();
    spin((round * 13) % 97);
    agc_value ref = race_ref;
    agc_sync_take(&other);
    bool removed = agc_as_bool(&other, agc_test_call_row(&other, "Task.demonitor", 1, &ref));
    agc_sync_drop(&other);
    atomic_store_explicit(&race_removed, removed, memory_order_relaxed);
    atomic_fetch_add_explicit(&race_done, 1, memory_order_release);
  }
  agc_gc_thread_leave();
}

/* The demonitor lands before the end, between the fire and the send, or after the send, as the spins move it: in each
   round exactly one of "it gave true" and "the notice is in the channel" holds. */
static void test_race(void) {
  agc_share(&vm);
  agc_vm_init_context(&other, vm.rt);
  agc_value ch = channel();
  uv_thread_t thread;
  assert(uv_thread_create(&thread, remover, NULL) == 0);
  int removed_count = 0;
  for (int round = 1; round <= RACE_ROUNDS; round++) {
    agc_task *t = parked_task();
    race_ref = monitor(t, ch);
    atomic_store_explicit(&race_go, round, memory_order_release);
    spin(round % 61);
    cancel(t);
    spin(round % 37);
    run_wraps();
    while (atomic_load_explicit(&race_done, memory_order_acquire) < round) agc_test_yield();
    run_wraps();
    bool removed = atomic_load_explicit(&race_removed, memory_order_relaxed);
    removed_count += removed;
    assert(drain(ch) == (removed ? 0 : 1));
  }
  assert(uv_thread_join(&thread) == 0);
  assert(vm.rt->monitor_count == 0);
  printf("race: %d of %d removed before the send\n", removed_count, RACE_ROUNDS);
}

static agc_value watch_addr, watch_reply;
static _Atomic int watch_go, watch_done;
static _Atomic bool watch_accepted;

static void watcher(void *arg) {
  (void)arg;
  assert(agc_gc_thread_enter());
  for (int round = 1; round <= RACE_ROUNDS; round++) {
    while (atomic_load_explicit(&watch_go, memory_order_acquire) < round) agc_test_yield();
    spin((round * 17) % 89);
    agc_sync_take(&other);
    bool accepted;
    if (round % 3 == 1) {
      agc_value args[2] = {watch_reply, agc_int(round)};
      accepted = agc_as_bool(&other, agc_test_call_row(&other, "ActorInbox.reply", 2, args));
    } else {
      agc_value args[4] = {watch_addr, agc_int(round), agc_int(0), watch_reply};
      accepted = agc_as_result(&other, agc_test_call_row(&other, "ActorInbox.send", 4, args))->ok;
      if (round % 3 == 0) (void)agc_test_call_row(&other, "Channel.close", 1, &watch_reply);
    }
    agc_sync_drop(&other);
    atomic_store_explicit(&watch_accepted, accepted, memory_order_relaxed);
    atomic_fetch_add_explicit(&watch_done, 1, memory_order_release);
  }
  agc_gc_thread_leave();
}

/* Race send, close and reply against the end of the actor task. */
static void test_actor_watch_race(void) {
  other.task = agc_new_task(&vm);
  atomic_store(&other.task->state, AGC_TASK_RUNNING);
  uv_thread_t thread;
  assert(uv_thread_create(&thread, watcher, NULL) == 0);
  for (int round = 1; round <= RACE_ROUNDS; round++) {
    agc_value inbox = channel();
    agc_sync_take(&vm);
    agc_channel_mark_actor(&vm, agc_as_channel(&vm, inbox));
    agc_sync_drop(&vm);
    agc_value addr = call("Channel.address", 1, &inbox);
    agc_task *t = parked_task();
    t->inbox = inbox;
    watch_addr = addr;
    watch_reply = channel();
    if (round % 3 == 1) {
      agc_value args[4] = {addr, agc_int(round), agc_int(0), watch_reply};
      assert(agc_as_result(&vm, call("ActorInbox.send", 4, args))->ok);
    }
    atomic_store_explicit(&watch_go, round, memory_order_release);
    spin(round % 1600);
    cancel(t);
    while (atomic_load_explicit(&watch_done, memory_order_acquire) < round) agc_test_yield();
    bool accepted = atomic_load_explicit(&watch_accepted, memory_order_relaxed);
    assert(agc_as_bool(&vm, call("Channel.closed?", 1, &watch_reply)));
    if (round % 3 == 0) continue;
    agc_value args[2] = {watch_reply, agc_int(0)};
    const agc_result *r = agc_as_result(&vm, call("Channel.recv", 2, args));
    const char *reason = "actor: gone";
    if (round % 3 == 1 && accepted) {
      assert(r->ok && agc_as_int(&vm, r->value) == round);
      r = agc_as_result(&vm, call("Channel.recv", 2, args));
      reason = "channel: closed";
    }
    const agc_string *s = agc_as_string(&vm, r->value);
    assert(!r->ok && s->bytes == strlen(reason) && memcmp(s->data, reason, s->bytes) == 0);
  }
  assert(uv_thread_join(&thread) == 0);
}

int main(void) {
  agc_test_deadline(300);
  agc_init();
  agc_gc_allow_threads();
  agc_io_init();
  /* The crash notices go to a scratch file, or to stderr where none can be made. */
  FILE *quiet = tmpfile();
  if (!quiet) quiet = stderr;
  agc_vm_init(&vm, NULL, stdout, quiet, INT64_MAX);
  main_task = vm.task;
  atomic_store(&main_task->state, AGC_TASK_RUNNING);
  build_program();
  AGC_TEST_RUN(test_demonitor());
  AGC_TEST_RUN(test_demonitor_fired());
  AGC_TEST_RUN(test_crash_observed());
  AGC_TEST_RUN(test_many());
  AGC_TEST_RUN(test_alive());
  AGC_TEST_RUN(test_race());
  AGC_TEST_RUN(test_actor_watch_race());
  puts("task monitor tests passed");
  return 0;
}
