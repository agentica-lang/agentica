/*
 * Boehm with threads (docs/vm/10-io-multicore.md §10.2.3, "GC"): threads that libuv starts register, allocate (also
 * in young chunks, vm/nursery.c), and are scanned and stopped by collections that any of them starts. Each keeps its
 * list head only in a local, so a missed stack or chunk would free live nodes. Also: agc_init's heap divisor and
 * floor, and a collector abort's line. No collector under sanitizers.
 */
#include "../value.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <uv.h>
#if !defined(_WIN32) && !defined(AGC_NO_GC)
#include <gc.h>
#include <string.h>
#include "test_child.h"
#endif
#if defined(_WIN32) && !defined(AGC_NO_GC)
#define GC_THREADS
#include <gc.h>
#include <windows.h>
/* gc.h makes CreateThread register the new thread; the watchdog below must stay unknown to the collector. */
#undef CreateThread
#endif

#define THREADS 4
#define NODES 20000
#define ROUNDS 5

#if !defined(_WIN32) && !defined(AGC_NO_GC)
typedef struct {
  GC_abort_func on_abort;
  const char *message;
} abort_call;
#endif

typedef struct node {
  struct node *next;
  uint64_t value;
} node;

static _Atomic int finished;
static _Atomic bool failed;
static bool young_nodes;

/* Builds NODES nodes holding SEED + k, collects between rounds, and checks every node. */
static void build_and_check(uint64_t seed) {
  node *head = NULL;
  for (uint64_t k = 0; k < NODES; k++) {
    node *n = young_nodes ? agc_alloc_young(sizeof *n) : agc_alloc(sizeof *n);
    n->next = head;
    n->value = seed + k;
    head = n;
    if (k % (NODES / ROUNDS) == 0) {
      agc_gc_collect();
      /* As a new turn does: a task takes chunks from the turn after its first young bytes. */
      if (agc_young_current) (void)agc_young_enter(agc_young_current);
    }
  }
  uint64_t expect = seed + NODES;
  for (const node *n = head; n; n = n->next) {
    if (n->value != --expect) atomic_store(&failed, true);
  }
  if (expect != seed) atomic_store(&failed, true);
}

static void work(void *arg) {
  if (!agc_gc_thread_enter()) {
    atomic_store(&failed, true);
    return;
  }
  agc_young young = {0};
  agc_young *outer = agc_young_enter(&young);
  build_and_check((uint64_t)(uintptr_t)arg * 1000000u);
  agc_young_leave(outer);
  atomic_fetch_add(&finished, 1);
  agc_gc_thread_leave();
}

#if defined(_WIN32) && !defined(AGC_NO_GC)
/* #528: on Windows a collection stops the other threads with SuspendThread, wherever they are, so one may hold the
   process heap's lock, and the collecting thread must not malloc until the world starts again. libgc 8.2's mark phase
   (GC_mark_some, built with GCC) sets a SIGSEGV handler with signal(), and the UCRT's signal() mallocs the thread's
   own action table the first time a thread calls it, so a thread's first collection waited for ever on that lock
   (vm/value.c keeps own_signal_table for it). With bdwgc master (8.3.0-dev, 27835746) this test hangs after the
   holder is suspended holding the lock, so Windows builds release-8_2 (vm/third_party/bdwgc-windows). Here a new
   registered thread, which has never
   collected, collects; when the collection has suspended the main thread (GC_EVENT_THREAD_SUSPENDED), which only
   waits on an event, a registered holder thread that is still running takes the heap lock (HeapLock), so
   the collection then suspends it holding the lock: the collection must finish. The threads are suspended in the
   order of libgc's thread table, so when the holder comes before the main thread the round misses and another
   starts with a new holder; the test fails unless a round suspended the holder with the lock held. With libgc 8.2
   and without own_signal_table this hangs. Nothing here mallocs while the lock is held, and a round that hangs fails
   the test from a watchdog thread with Win32 calls only, naming the round's phase. */
#define HEAP_ROUNDS 64
#define PHASE_START 0
#define PHASE_COLLECTING 1
#define PHASE_TAKING 2
#define PHASE_HELD 3
#define PHASE_SUSPENDED_HOLDING 4
#define PHASE_DONE 5
static const char *const phase_names[] = {"starting threads", "collecting", "holder taking the heap lock",
                                          "holder holds the heap lock", "holder suspended holding the heap lock",
                                          "round done"};
static HANDLE holder_in, collector_in, take_heap, heap_held, heap_free, collect_go, collect_done, dog_in, round_end;
static _Atomic DWORD holder_id, main_id;
static _Atomic bool armed, took, holding, holder_stopped, all_done;
static _Atomic int suspended_holding, phase, round_no, misses;

static void on_suspended(GC_EventType event, void *thread) {
  if (event != GC_EVENT_THREAD_SUSPENDED || !atomic_load(&armed)) return;
  DWORD id = GetThreadId((HANDLE)thread);
  if (id == atomic_load(&holder_id)) {
    atomic_store(&holder_stopped, true);
    if (atomic_load(&holding)) {
      atomic_fetch_add(&suspended_holding, 1);
      atomic_store(&phase, PHASE_SUSPENDED_HOLDING);
    }
    atomic_store(&armed, false);
  } else if (id == atomic_load(&main_id) && !atomic_load(&holder_stopped) && !atomic_exchange(&took, true)) {
    atomic_store(&phase, PHASE_TAKING);
    SetEvent(take_heap);
    WaitForSingleObject(heap_held, INFINITE);
    atomic_store(&phase, PHASE_HELD);
  }
}

static void hold_heap(void *arg) {
  (void)arg;
  if (!agc_gc_thread_enter()) atomic_store(&failed, true);
  atomic_store(&holder_id, GetCurrentThreadId());
  SetEvent(holder_in);
  WaitForSingleObject(take_heap, INFINITE);
  if (atomic_load(&took)) {
    HeapLock(GetProcessHeap());
    atomic_store(&holding, true);
    SetEvent(heap_held);
    WaitForSingleObject(heap_free, INFINITE);
    atomic_store(&holding, false);
    HeapUnlock(GetProcessHeap());
  }
  agc_gc_thread_leave();
}

static void collect_once(void *arg) {
  (void)arg;
  if (!agc_gc_thread_enter()) atomic_store(&failed, true);
  SetEvent(collector_in);
  WaitForSingleObject(collect_go, INFINITE);
  agc_gc_collect();
  SetEvent(collect_done);
  agc_gc_thread_leave();
}

/* Writes TEXT and then N in decimal, with Win32 calls only. */
static void write_number(const char *text, int n) {
  char line[96];
  size_t len = 0;
  while (*text && len < 64) line[len++] = *text++;
  char digits[12];
  size_t k = 0;
  unsigned value = n < 0 ? 0u : (unsigned)n;
  do {
    digits[k++] = (char)('0' + value % 10);
    value /= 10;
  } while (value && k < sizeof digits);
  while (k) line[len++] = digits[--k];
  DWORD written;
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, (DWORD)len, &written, NULL);
}

/* The watchdog is a thread the collector does not know, so a round that hangs does not stop it as it stops the main
   thread. Each round has 20 s. */
static DWORD WINAPI watchdog(LPVOID arg) {
  (void)arg;
  SetEvent(dog_in);
  while (WaitForSingleObject(round_end, 20000) == WAIT_OBJECT_0) {
    if (atomic_load(&all_done)) return 0;
  }
  static const char text[] = "gc_thread_test: a collection hung while a stopped thread held the heap lock: ";
  DWORD written;
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, sizeof text - 1, &written, NULL);
  const char *name = phase_names[atomic_load(&phase)];
  DWORD length = 0;
  while (name[length]) length++;
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), name, length, &written, NULL);
  write_number(", round ", atomic_load(&round_no));
  write_number(", misses ", atomic_load(&misses));
  WriteFile(GetStdHandle(STD_ERROR_HANDLE), "\n", 1, &written, NULL);
  TerminateProcess(GetCurrentProcess(), 1);
  return 1;
}

/* One round: a new holder and a new collector; the holder is let go either way, so a failure never hangs the join. */
static void heap_round(void) {
  HANDLE *events[] = {&holder_in, &collector_in, &take_heap, &heap_held, &heap_free, &collect_go, &collect_done};
  for (size_t k = 0; k < sizeof events / sizeof events[0]; k++) {
    *events[k] = CreateEventW(NULL, TRUE, FALSE, NULL);
    assert(*events[k]);
  }
  atomic_store(&phase, PHASE_START);
  atomic_store(&took, false);
  atomic_store(&holder_stopped, false);
  uv_thread_t collector, holder;
  assert(uv_thread_create(&collector, collect_once, NULL) == 0);
  assert(uv_thread_create(&holder, hold_heap, NULL) == 0);
  /* Both are registered first: a registration waits for the collector's lock, which the collection holds. */
  WaitForSingleObject(holder_in, INFINITE);
  WaitForSingleObject(collector_in, INFINITE);
  atomic_store(&phase, PHASE_COLLECTING);
  atomic_store(&armed, true);
  SetEvent(collect_go);
  WaitForSingleObject(collect_done, INFINITE);
  atomic_store(&armed, false);
  if (!atomic_load(&took)) atomic_fetch_add(&misses, 1);
  SetEvent(take_heap);
  SetEvent(heap_free);
  assert(uv_thread_join(&holder) == 0);
  assert(uv_thread_join(&collector) == 0);
  for (size_t k = 0; k < sizeof events / sizeof events[0]; k++) CloseHandle(*events[k]);
  atomic_store(&phase, PHASE_DONE);
}

static void collect_beside_a_held_heap(void) {
  dog_in = CreateEventW(NULL, TRUE, FALSE, NULL);
  round_end = CreateEventW(NULL, FALSE, FALSE, NULL);
  assert(dog_in && round_end);
  atomic_store(&main_id, GetCurrentThreadId());
  HANDLE dog = CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
  assert(dog);
  /* A starting thread may take the heap lock (thread attach), so it runs before the lock is held. */
  WaitForSingleObject(dog_in, INFINITE);
  GC_set_on_thread_event(on_suspended);
  for (int round = 0; round < HEAP_ROUNDS && atomic_load(&suspended_holding) == 0; round++) {
    atomic_store(&round_no, round);
    heap_round();
    SetEvent(round_end);
  }
  GC_set_on_thread_event(NULL);
  atomic_store(&all_done, true);
  SetEvent(round_end);
  WaitForSingleObject(dog, INFINITE);
  CloseHandle(dog);
  CloseHandle(dog_in);
  CloseHandle(round_end);
  /* A round suspended the holder while it held the heap lock, so the case ran; else the rounds ran out. */
  if (atomic_load(&suspended_holding) == 0) {
    fprintf(stderr, "gc_thread_test: no round suspended the holder with the heap lock held (%d of %d missed)\n",
            atomic_load(&misses), HEAP_ROUNDS);
    atomic_store(&failed, true);
  }
}
#endif

#if !defined(_WIN32) && !defined(AGC_NO_GC)
static void call_abort(void *arg) {
  const abort_call *call = arg;
  call->on_abort(call->message);
}

/* The abort function agc_init sets, called with MESSAGE in a child: it must exit 70 with LINE alone on stderr. The
   function is read before the fork: GC_get_abort_func takes libgc's lock, which a child must not wait on. */
static void gc_abort_ends_with(const char *message, const char *line) {
  abort_call call = {GC_get_abort_func(), message};
  char text[256];
  int status = agc_test_child(call_abort, &call, text, sizeof text);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 70);
  assert(strcmp(text, line) == 0);
}

/* libgc's aborts for memory the system refused are the out-of-memory line (#1384), one per prefix of on_gc_abort; any
   other stays a GC fault. */
static void gc_aborts(void) {
  static const char *const out_of_memory[] = {
      "Insufficient memory for main local_mark_stack", "Insufficient space for /proc read",
      "Failed to allocate memory for thread registering", "Not enough memory to process remapping"};
  for (size_t k = 0; k < sizeof out_of_memory / sizeof out_of_memory[0]; k++)
    gc_abort_ends_with(out_of_memory[k], "agentica: out of memory\n");
  gc_abort_ends_with("Failed to create key for local allocator", "agentica: internal GC error\n");
  gc_abort_ends_with("Too many heap sections", "agentica: internal GC error\n");
  gc_abort_ends_with("Cannot allocate executable pages", "agentica: internal GC error\n");
  gc_abort_ends_with("Insufficient", "agentica: internal GC error\n");
}
#endif

static void run_threads(void) {
  atomic_store(&finished, 0);
  uv_thread_t threads[THREADS];
  for (uintptr_t k = 0; k < THREADS; k++) assert(uv_thread_create(&threads[k], work, (void *)(k + 1)) == 0);
  build_and_check(0);
  for (size_t k = 0; k < THREADS; k++) assert(uv_thread_join(&threads[k]) == 0);
  assert(!atomic_load(&failed) && atomic_load(&finished) == THREADS);
}

/* AGENTICA_GC_YOUNG's values; then "all", and the bump itself: after the first young bytes a task allocates one by
   one, small objects come 16-byte aligned and next to each other, and a big one or one outside a turn does not. */
static void young_settings(void) {
  agc_young_mode mode;
  assert(agc_young_setting("off", &mode) && mode == AGC_YOUNG_OFF);
  assert(!agc_young_setting("atomic", &mode));
  assert(agc_young_setting("all", &mode) && mode == AGC_YOUNG_ALL);
  assert(!agc_young_setting("on", &mode) && !agc_young_setting("ALL", &mode));
  agc_young_setup("all");
#ifdef AGC_NO_GC
  agc_young_mode expected = AGC_YOUNG_OFF;
#else
  agc_young_mode expected = agc_young_on ? AGC_YOUNG_ALL : AGC_YOUNG_OFF;
#endif
  agc_young_mode other = expected == AGC_YOUNG_ALL ? AGC_YOUNG_OFF : AGC_YOUNG_ALL;
  mode = other;
  assert(agc_young_setting(NULL, &mode) && mode == expected);
  mode = other;
  assert(agc_young_setting("", &mode) && mode == expected);
  if (!agc_young_on) return;
  agc_young young = {0};
  assert(agc_young_enter(&young) == NULL);
  for (int k = 0; k < 64; k++) (void)agc_alloc_young(1000);
  /* Chunks start with a turn. */
  assert(agc_young_enter(&young) == &young);
  char *a = agc_alloc_young(0), *b = agc_alloc_young(24), *c = agc_alloc_young(8);
  assert(((uintptr_t)a & 15) == 0 && b == a + 16 && c == b + 32);
  char *next = young.scanned.next;
  (void)agc_alloc_young(AGC_YOUNG_SMALL);
  assert(young.scanned.next == next);
  agc_young_leave(NULL);
  (void)agc_alloc_young(16);
  assert(young.scanned.next == next);
  agc_young_drop(&young);
  assert(!young.scanned.next && !young.early);
}

int main(void) {
  agc_init();
#if !defined(_WIN32) && !defined(AGC_NO_GC)
  gc_aborts();
#endif
#ifndef AGC_NO_GC
  /* agc_init grows the heap with divisor 2 (vm/value.c) unless the environment names another. */
  if (!getenv("GC_FREE_SPACE_DIVISOR")) assert(GC_get_free_space_divisor() == 2);
  /* It also starts the heap at 32 MB unless the environment sets a size. */
  if (!getenv("GC_INITIAL_HEAP_SIZE") && !getenv("AGENTICA_GC_HEAP")) assert(GC_get_heap_size() >= (size_t)32 << 20);
#endif
  size_t bytes = 1;
  assert(agc_gc_heap_parse("0", &bytes) && bytes == 0);
  assert(agc_gc_heap_parse("33554432", &bytes) && bytes == (size_t)32 << 20);
  assert(agc_gc_heap_parse("32M", &bytes) && bytes == (size_t)32 << 20);
  assert(agc_gc_heap_parse("4k", &bytes) && bytes == 4096);
  assert(agc_gc_heap_parse("1024G", &bytes) && bytes == (size_t)1 << 40);
  static const char *bad[] = {"", "M", "-1", "1.5G", "1025G", "32X", "32MB", " 32M", "1099511627777", "99999999999999999999"};
  for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++) assert(!agc_gc_heap_parse(bad[k], &bytes));
  agc_gc_allow_threads();
#if defined(_WIN32) && !defined(AGC_NO_GC)
  collect_beside_a_held_heap();
  assert(!atomic_load(&failed));
#endif
  run_threads();
  young_nodes = true;
  young_settings();
  run_threads();
  /* The collector still works for the main thread once the others have left. */
  build_and_check(7);
  agc_gc_collect();
  puts("gc thread tests passed");
  return 0;
}
