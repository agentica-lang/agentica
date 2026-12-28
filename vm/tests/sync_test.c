/*
 * rt->sync (docs/vm/16-architecture.md §16.9): solo until agc_share, then one mutual exclusion that nests per
 * scheduler and is undone by agc_sync_reset. Threads each hold a copy of the vm, as schedulers do. Also the shared and
 * leaf marks of the builtin rows, the check that stops a call of a row marked leaf by mistake, and the count of native
 * memory against --max-heap (agc_heap_try).
 */
#include "../core.h"
#include "../services.h"
#include "test_abort.h"
#include "test_program.h"
#include "test_support.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <uv.h>
#include <setjmp.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define THREADS 4
#define ROUNDS 20000

static agc_vm vm;
static agc_vm copies[THREADS];
static long counter;
static _Atomic int inside;
static _Atomic int reset_taken;

/* The rows whose mark differs from their table's, checked one by one. Task.pass only ends the turn of its own
   scheduler. Task.spawn_owning walks its argument without rt->sync and takes the lock itself to hand the handles
   over. LogRegistry.level, .floor and .lowest are leaves that
   read atomics, which the writers change under it. A send, a receive and the reads of a channel take the channel's
   lock, not rt->sync. */
static const struct {
  const char *name;
  uint32_t arity;
  bool shared;
} expected[] = {
    {"IO.gets", 0, true},          {"IO.read", 0, true},     {"File.read_line", 2, true}, {"File.close", 2, true},
    {"puts", 1, false},            {"File.read_text", 2, false}, {"File.write_text", 3, false},
    {"File.stat", 2, false},       {"Path.join", 1, false},  {"Task.spawn_owning", 2, false},
    {"Task.pass", 0, false},
    {"LogRegistry.level", 0, false}, {"LogRegistry.floor", 0, false}, {"LogRegistry.lowest", 0, false},
    {"Channel.new", 0, false},     {"Channel.new", 1, false},  {"Channel.send", 3, false},
    {"Channel.recv", 2, false},    {"Channel.closed?", 1, false}, {"Channel.empty?", 1, false},
    {"Address.send", 3, false},
};

/* Before agc_share nothing is taken: the count stays 0 and a drop without a take is harmless. */
static void test_solo(void) {
  agc_sync_take(&vm);
  agc_sync_take(&vm);
  assert(vm.sync_depth == 0 && !vm.rt->shared);
  agc_sync_drop(&vm);
  agc_sync_drop(&vm);
  agc_sync_reset(&vm);
  assert(vm.sync_depth == 0);
}

static void count_up(void *arg) {
  agc_vm *self = arg;
  assert(agc_gc_thread_enter());
  for (int k = 0; k < ROUNDS; k++) {
    agc_sync_take(self);
    agc_sync_take(self);
    assert(atomic_fetch_add(&inside, 1) == 0);
    counter++;
    assert(atomic_fetch_sub(&inside, 1) == 1);
    agc_sync_drop(self);
    assert(self->sync_depth == 1);
    agc_sync_drop(self);
  }
  assert(self->sync_depth == 0);
  agc_gc_thread_leave();
}

/* The lock excludes (the plain counter is exact and only one thread is inside at a time) and a nested take by the
   holder does not block on itself. */
static void test_exclusion_and_nesting(void) {
  agc_share(&vm);
  assert(vm.rt->shared);
  uv_thread_t threads[THREADS];
  for (int k = 0; k < THREADS; k++) {
    copies[k] = vm;
    assert(uv_thread_create(&threads[k], count_up, &copies[k]) == 0);
  }
  for (int k = 0; k < THREADS; k++) assert(uv_thread_join(&threads[k]) == 0);
  assert(counter == (long)THREADS * ROUNDS);
}

static void take_after_reset(void *arg) {
  agc_vm *self = arg;
  assert(agc_gc_thread_enter());
  agc_sync_take(self);
  atomic_store(&reset_taken, 1);
  agc_sync_drop(self);
  agc_gc_thread_leave();
}

/* A failure that jumped out of a builtin leaves the lock held at some depth: the reset frees it for the others. */
static void test_reset_frees_the_lock(void) {
  agc_sync_take(&vm);
  agc_sync_take(&vm);
  agc_sync_take(&vm);
  assert(vm.sync_depth == 3);
  agc_sync_reset(&vm);
  assert(vm.sync_depth == 0);
  agc_vm other = vm;
  uv_thread_t thread;
  assert(uv_thread_create(&thread, take_after_reset, &other) == 0);
  assert(uv_thread_join(&thread) == 0);
  assert(atomic_load(&reset_taken) == 1);
  agc_sync_reset(&vm);
}

static bool checked_by_row(const agc_builtin *b) {
  for (size_t k = 0; k < sizeof expected / sizeof expected[0]; k++)
    if (b->arity == expected[k].arity && strcmp(b->name, expected[k].name) == 0) return true;
  return false;
}

/* Every row of one table has the given mark, but the rows of `expected`. A table of a build without that service has
   one empty row. */
static void table_marked(const agc_builtin *table, size_t count, bool shared) {
  for (size_t k = 0; k < count; k++) {
    if (!table[k].fn || checked_by_row(&table[k])) continue;
    if (table[k].shared != shared) fprintf(stderr, "%s/%u: shared should be %d\n", table[k].name, table[k].arity, shared);
    assert(table[k].shared == shared);
  }
}

/* Which builtins the interpreter locks: marked by row. Every row of the tables of tasks, Task.map, channels, the
   logger, processes, duplex channels, TCP, UDP and HTTP is locked (but the rows in `expected`); no row of the
   pure libraries (String, Bytes, numbers, dates, JSON, Profile, Std, the regex matcher) or of DNS.lookup (own data) is.
   The mixed tables (the core one and File) are checked by row: stdin, handles and closes are locked, the output and
   the file calls that name a path are not. */
static void test_builtin_classes(void) {
  table_marked(agc_task_builtins, agc_task_builtin_count, true);
  table_marked(agc_task_map_builtins, agc_task_map_builtin_count, true);
  table_marked(agc_channel_builtins, agc_channel_builtin_count, true);
  table_marked(agc_logger_builtins, agc_logger_builtin_count, true);
  table_marked(agc_process_builtins, agc_process_builtin_count, true);
  table_marked(agc_duplex_builtins, agc_duplex_builtin_count, true);
  table_marked(agc_tcp_builtins, agc_tcp_builtin_count, true);
  table_marked(agc_udp_builtins, agc_udp_builtin_count, true);
  table_marked(agc_http_server_builtins, agc_http_server_builtin_count, true);
  table_marked(agc_string_builtins, agc_string_builtin_count, false);
  table_marked(agc_bytes_builtins, agc_bytes_builtin_count, false);
  table_marked(agc_number_builtins, agc_number_builtin_count, false);
  table_marked(agc_date_builtins, agc_date_builtin_count, false);
  table_marked(agc_crypto_builtins, agc_crypto_builtin_count, false);
  table_marked(agc_json_builtins, agc_json_builtin_count, false);
  table_marked(agc_lazy_builtins, agc_lazy_builtin_count, false);
  table_marked(agc_profile_builtins, agc_profile_builtin_count, false);
  table_marked(agc_std_builtins, agc_std_builtin_count, false);
  table_marked(agc_regex_builtins, agc_regex_builtin_count, false);
  table_marked(agc_dns_builtins, agc_dns_builtin_count, false);
  for (size_t k = 0; k < sizeof expected / sizeof expected[0]; k++) {
    const agc_builtin *b = agc_find_builtin((const uint8_t *)expected[k].name, strlen(expected[k].name), expected[k].arity);
    assert(b && b->shared == expected[k].shared);
  }
}

/* A leaf row is a plain call (agc_builtin.leaf): never shared, no native frame, no cost by size. The hot accessors are
   marked; a map lookup is not, since hashing a String key charges turn cost, nor is a String op whose work grows with
   the text (slice), nor anything that writes output. A direct row is a call compiled code makes itself
   (agc_builtin.direct): not a leaf, never shared, no native frame. The String, List, Map and Set operations that only
   return a value are marked; output, input, tasks and the block calls are not. A parking row (agc_builtin.parks) is
   neither: the channel, task, stdin, file and socket calls that wait are marked; output, Channel.close and the
   steppers are not. */
static void test_leaf_direct_and_parking_rows(void) {
  for (size_t t = 0; t < agc_builtin_table_count; t++) {
    for (size_t i = 0; i < *agc_builtin_tables[t].count; i++) {
      const agc_builtin *b = &agc_builtin_tables[t].entries[i];
      if (b->leaf && (b->shared || b->native != AGC_NATIVE_NONE || b->cost != AGC_COST_NONE || !b->fn))
        fprintf(stderr, "%s/%u: a leaf row must be a plain call\n", b->name, b->arity);
      if (b->direct && (b->leaf || b->shared || b->native != AGC_NATIVE_NONE || !b->fn))
        fprintf(stderr, "%s/%u: a direct row must be a plain call that is not a leaf\n", b->name, b->arity);
      if (b->parks && (b->leaf || b->direct || b->native != AGC_NATIVE_NONE || !b->fn))
        fprintf(stderr, "%s/%u: a parking row must be neither leaf, direct nor a block call\n", b->name, b->arity);
      assert(!b->leaf || (b->fn && !b->shared && b->native == AGC_NATIVE_NONE && b->cost == AGC_COST_NONE));
      assert(!b->direct || (b->fn && !b->leaf && !b->shared && b->native == AGC_NATIVE_NONE));
      assert(!b->parks || (b->fn && !b->leaf && !b->direct && b->native == AGC_NATIVE_NONE));
    }
  }
  struct {
    const char *name;
    uint32_t arity;
    bool leaf, direct, parks;
  } expected[] = {
      {"List.size", 1, true, false, false},      {"List.at", 2, true, false, false},
      {"String.length", 1, true, false, false},  {"Int.bit_and", 2, true, false, false},
      {"Map.get.optional", 2, false, true, false}, {"Map.put", 3, false, true, false},
      {"Map.has_key?", 2, false, true, false},   {"Set.include?", 2, false, true, false},
      {"List.concat", 2, false, true, false},    {"String.slice", 3, false, true, false},
      {"String.split", 2, false, true, false},   {"puts", 1, false, false, false},
      {"List.map", 2, false, false, false},      {"IO.gets", 0, false, false, true},
      {"Task.spawn", 1, false, false, false},    {"Native.closed?", 1, true, false, false},
      {"LogRegistry.floor", 0, true, false, false}, {"LogRegistry.set_level", 1, false, false, false},
      {"Value.equal", 2, false, true, false},    {"Optional.equal", 2, false, true, false},
      {"Enum.name", 1, true, false, false},      {"Enum.parse", 3, false, true, false},
      {"Channel.recv", 2, false, false, true},   {"Channel.close", 1, false, false, false},
      {"Task.await", 2, false, false, true},     {"TCP.send", 3, false, false, true},
      {"TLS.connect", 4, false, false, true},    {"File.each_line", 4, false, false, false},
      {"DNS.lookup", 2, false, false, true},     {"UDP.recvfrom", 3, false, false, true},
      {"UDP.send", 3, false, false, true},       {"UDP.connect", 4, false, false, true},
  };
  for (size_t k = 0; k < sizeof expected / sizeof expected[0]; k++) {
    const char *name = expected[k].name;
    const agc_builtin *b = agc_find_builtin((const uint8_t *)name, strlen(name), expected[k].arity);
    if (!b) fprintf(stderr, "sync-test: no row %s/%u\n", name, expected[k].arity);
    assert(b && b->leaf == expected[k].leaf && b->direct == expected[k].direct && b->parks == expected[k].parks);
  }
}

#if AGC_LEAF_CHECK && !defined(_WIN32)
static agc_value charges_cost(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  agc_charge(vm, 1);
  return agc_void();
}

static const agc_builtin mismarked = {
  "Test.mismarked", 0, charges_cost, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false};

/* A program whose entry calls the mismarked builtin and returns, with the profile on or off (the two copies of the
   turn loop). */
static void run_mismarked(bool profiled) {
  static agc_program p;
  static agc_test_source src;
  static agc_span spans[4];
  static agc_value constants[1];
  static const agc_builtin *builtins[1] = {&mismarked};
  static agc_function fns[1];
  static agc_instr code[4];
  static uint32_t code_spans[4];
  static agc_vm leaf_vm;
  agc_test_program(&p, &src, spans, 4, constants, builtins, 1, fns, 1, code, code_spans, 4, 0);
  agc_test_emit(&fns[0], 4, AGC_OP_CALL_BUILTIN, 0, 0, 1);
  agc_test_emit(&fns[0], 4, AGC_OP_RETURN, 0, 0, 2);
  agc_vm_init(&leaf_vm, &p, stdout, stderr, INT64_MAX);
  if (profiled) agc_trace_parse(&leaf_vm.rt->trace, "profile", 2);
  agc_vm_run(&leaf_vm);
}

static void run_mismarked_plain(void) { run_mismarked(false); }

static void run_mismarked_profiled(void) { run_mismarked(true); }

/* The sanitizer and GC-stress builds stop a leaf call that charged turn cost, naming the row, with or without the
   profile. */
static void test_mismarked_leaf_aborts(void) {
  agc_test_aborts_with(run_mismarked_plain, "builtin Test.mismarked/0 is marked leaf but charged turn cost");
  agc_test_aborts_with(run_mismarked_profiled, "builtin Test.mismarked/0 is marked leaf but charged turn cost");
}
#endif

/* In a shared VM a mutator of the shared lists that runs without rt->sync fails with a diagnostic, and agc_sync_reset
   gives back what a failed builtin held. */
static void test_assert_and_reset(void) {
  assert(vm.rt->shared);
  if (AGC_CATCH(vm.fail) == 0) {
    agc_sync_assert(&vm);
    assert(!"agc_sync_assert let a call without the lock through");
  }
  agc_sync_take(&vm);
  agc_sync_assert(&vm);
  agc_sync_drop(&vm);
  agc_sync_take(&vm);
  agc_sync_take(&vm);
  vm.stream_lock = vm.rt->out.lock;
  agc_lock_take(vm.stream_lock);
  agc_sync_reset(&vm);
  assert(vm.sync_depth == 0 && !vm.stream_lock && !agc_lock_held(vm.rt->out.lock) && !agc_lock_held(vm.rt->sync));
}

#ifndef _WIN32
static void relock(void) {
  agc_lock *l = agc_lock_new("test");
  agc_lock_share(l);
  agc_lock_take(l);
  agc_lock_take(l);
}

/* A thread that takes a lock it holds ends the process (SIGABRT) instead of deadlocking, and the message names the
   lock. */
static void test_relock_aborts(void) { agc_test_aborts_with(relock, "already holds (lock=test"); }
#endif

#define HEAP_LIMIT ((size_t)1 << 30)

/* A share that always fits, whatever the others ask for and are refused; one so big that only two fit; and one that
   never does. */
static void try_heap(void *arg) {
  atomic_int *big = arg;
  assert(agc_gc_thread_enter());
  for (int k = 0; k < ROUNDS; k++) {
    assert(!agc_heap_try(HEAP_LIMIT + 1) && !agc_heap_try(SIZE_MAX));
    assert(agc_heap_try(HEAP_LIMIT / 20));
    agc_heap_give(HEAP_LIMIT / 20);
    if (!agc_heap_try(HEAP_LIMIT / 5 * 2)) continue;
    assert(atomic_fetch_add(big, 1) < 2);
    atomic_fetch_sub(big, 1);
    agc_heap_give(HEAP_LIMIT / 5 * 2);
  }
  agc_gc_thread_leave();
}

static void test_heap_try(void) {
  atomic_int big = 0;
  uv_thread_t threads[THREADS];
  agc_heap_limit_set(HEAP_LIMIT, false);
  for (int k = 0; k < THREADS; k++) assert(uv_thread_create(&threads[k], try_heap, &big) == 0);
  for (int k = 0; k < THREADS; k++) assert(uv_thread_join(&threads[k]) == 0);
  assert(agc_heap_try(HEAP_LIMIT / 10 * 9));
  agc_heap_give(HEAP_LIMIT / 10 * 9);
  agc_heap_limit_set(0, false);
}

int main(void) {
  agc_test_deadline(120);
  agc_init();
#ifndef _WIN32
  /* Before the collector may start threads: the child allocates the lock through the GC after the fork. */
  test_relock_aborts();
#endif
#if AGC_LEAF_CHECK && !defined(_WIN32)
  test_mismarked_leaf_aborts();
#endif
  agc_gc_allow_threads();
  agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
  test_builtin_classes();
  test_leaf_direct_and_parking_rows();
  test_solo();
  test_exclusion_and_nesting();
  test_reset_frees_the_lock();
  test_assert_and_reset();
  test_heap_try();
  puts("sync tests passed");
  return 0;
}
