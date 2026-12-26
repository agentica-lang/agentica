/*
 * The young check mode (AGENTICA_GC_YOUNG=check, vm/nursery.c): after an evacuation a root and an escaped value read
 * as before, and a read through a pointer that was neither faults with a report that names the owner task. A build
 * or a system without the mode (ASan, Windows) skips.
 */
#if defined(__SANITIZE_ADDRESS__)
#define NO_YOUNG 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NO_YOUNG 1
#endif
#endif
#if defined(NO_YOUNG) || defined(_WIN32)
#define NO_CHECK 1
#endif
#include "../value.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifndef NO_CHECK
#include <signal.h>

#include "test_child.h"
#endif

#define OWNER 7

#ifndef NO_YOUNG
#ifndef NO_CHECK
typedef struct {
  agc_young *young;
  agc_value v;
} stale_root;
#endif

/* A struct in the task's chunks whose field is a string in them. */
static agc_value record(const char *text) {
  agc_struct *s = agc_new_struct(0, 1);
  s->fields[0] = agc_string_value(agc_make_string(text, strlen(text), strlen(text)));
  return agc_struct_value(s);
}

static bool reads(agc_value v, const char *text) {
  const agc_string *s = ((const agc_struct *)v.as.p)->fields[0].as.p;
  return s->bytes == strlen(text) && memcmp(s->data, text, s->bytes) == 0;
}

/* With `all`, the chunks that a task lets go wait in the thread's pool and are the next ones taken, by this task or
   another: one with pointers reads as zero then. The GC stress build fills what is let go, so a value that the
   evacuation missed no longer reads. */
static void reuses(void) {
  agc_young_setup("all");
  agc_young_pool pool;
  memset(&pool, 0, sizeof pool);
  (void)agc_young_pool_enter(&pool);
  const size_t held = agc_young_bytes();
  agc_young young = {.owner = OWNER, .chunks = true};
  (void)agc_young_enter(&young);
  agc_value kept = record("kept"), missed = record("missed");
  assert(agc_young_bytes() == held + young.window->taken);
  /* The chunks are no big objects of the task. */
  assert(!young.made);
  char *scanned = young.window->scanned_start, *atomic = young.window->atomic_start;
  size_t room = (size_t)(young.scanned.end - scanned);
  assert(!pool.chunk[0][0][0] && !pool.chunk[1][0][0]);
  agc_evac e;
  agc_evac_begin(&e, &young);
  agc_evac_value(&e, &kept);
  agc_evac_end(&e);
  /* The pointer-free chunk stays with the task while its rest is the window. */
  assert(reads(kept, "kept") && pool.chunk[0][0][0] == scanned && !pool.chunk[1][0][0]);
#ifdef AGC_GC_STRESS
  assert(*(const unsigned char *)missed.as.p == 0xEE);
#else
  (void)missed;
#endif
#ifndef AGC_GC_STRESS
  /* The next chunk doubles only after a full window. */
  assert(!young.scanned.size);
#endif
  agc_young_idle(&young);
  assert(pool.chunk[1][0][0] == atomic);
  agc_young_drop(&young);
  agc_young other = {.owner = OWNER + 1, .chunks = true};
  (void)agc_young_enter(&other);
  agc_value next = record("next");
  assert(other.window->scanned_start == scanned && other.window->atomic_start == atomic && reads(next, "next"));
  assert(!pool.chunk[0][0][0] && !pool.chunk[1][0][0]);
  for (const char *p = other.scanned.next; p < scanned + room; p++) assert(!*p);
  /* Each size has its row, and a task that ends gives all its chunks. */
  while (other.regions < 3) (void)agc_alloc_young(1000);
  agc_young_drop(&other);
  assert(pool.chunk[0][0][0] == scanned && pool.chunk[0][1][0] && pool.chunk[1][0][0] == atomic);
  agc_young_pool_clear();
  assert(!pool.chunk[0][0][0] && !pool.chunk[0][1][0] && !pool.chunk[1][0][0] && !pool.bytes);
  /* What windows and pools hold is counted for the collector's estimate, and comes back to where it was. */
  assert(agc_young_bytes() == held);
  /* The pool keeps AGC_YOUNG_POOL bytes at most: the rest of what a task lets go is the collector's again. Two
     chunks of each size and kind, which this task has, are nearly twice that. */
  agc_young wide = {.owner = OWNER + 2, .chunks = true};
  (void)agc_young_enter(&wide);
  (void)agc_alloc_young(1000);
  while (wide.window->taken < 2 * AGC_YOUNG_POOL) (void)agc_alloc_young(1000);
  while (wide.window->taken < 4 * AGC_YOUNG_POOL) (void)agc_alloc_young_atomic(1000);
  agc_young_drop(&wide);
  assert(pool.bytes > AGC_YOUNG_POOL / 2 && pool.bytes <= AGC_YOUNG_POOL);
  assert(!pool.chunk[0][AGC_YOUNG_SIZES - 1][1] || !pool.chunk[1][AGC_YOUNG_SIZES - 1][1]);
  /* Under --max-heap with three quarters of the limit in use (here bytes counted outside the heap), a chunk let go
     empties the pool and stays out of it, since no collection frees a chunk of a pool. */
  const size_t limit = (size_t)1 << 30, most = limit / 8 * 7;
  agc_heap_limit_set(limit, false);
  agc_heap_take(most);
  agc_young tight = {.owner = OWNER + 3, .chunks = true};
  (void)agc_young_enter(&tight);
  (void)agc_alloc_young(1000);
  agc_young_drop(&tight);
  assert(!pool.bytes && !pool.chunk[0][0][0] && !pool.chunk[0][5][0]);
  agc_heap_give(most);
  tight = (agc_young){.owner = OWNER + 3, .chunks = true};
  (void)agc_young_enter(&tight);
  (void)agc_alloc_young(1000);
  agc_young_drop(&tight);
  assert(pool.bytes && pool.chunk[0][0][0]);
  agc_heap_limit_set(0, false);
  agc_young_pool_clear();
  agc_young_leave(NULL);
  (void)agc_young_pool_enter(NULL);
}
#endif

#ifndef NO_CHECK
static void read_it(void *arg) { _exit(reads(*(const agc_value *)arg, "missed") ? 0 : 1); }

/* A child reads V, which no evacuation saw: it must die of the fault, after a line with OWNER and REASON. */
static void faults(agc_value v, const char *reason) {
  char text[4096];
  int status = agc_test_child(read_it, &v, text, sizeof text);
  assert(WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS));
  char owner[64];
  (void)snprintf(owner, sizeof owner, "a chunk that task %d let go", OWNER);
  assert(strncmp(text, "agentica: young check: ", 23) == 0 && strstr(text, owner) && strstr(text, reason));
}

/* A child gives V, which points into a chunk let go, to an evacuation of YOUNG as a root: it must be reported, since
   nothing reads through it. */
static void root_it(void *arg) {
  stale_root *s = arg;
  agc_evac e;
  agc_evac_begin(&e, s->young);
  agc_evac_value(&e, &s->v);
  _exit(0);
}

static void stale(agc_young *young, agc_value v) {
  char text[4096];
  stale_root s = {young, v};
  int status = agc_test_child(root_it, &s, text, sizeof text);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && strstr(text, "(a stale root)"));
}
#endif

int main(void) {
  agc_init();
#ifndef NO_YOUNG
  reuses();
#endif
#ifdef NO_CHECK
  puts("nursery tests skipped: no check mode in this build");
#else
  agc_young_mode mode = AGC_YOUNG_OFF;
  assert(agc_young_setting("check", &mode) && mode == AGC_YOUNG_CHECK);
  agc_young_setup("check");
  /* The bytes of the chunks the task holds are in the sum of its runtime, and leave it with them. */
  _Atomic size_t sum = 0;
  agc_young young = {.owner = OWNER, .sum = &sum};
  (void)agc_young_enter(&young);
  for (int k = 0; k < 64; k++) (void)agc_alloc_young(1000);
  /* Chunks start with a turn. */
  (void)agc_young_enter(&young);
  (void)agc_alloc_young(16);
  assert(young.regions && sum && sum == young.window->taken);
  {
    agc_value rooted = record("rooted"), missed = record("missed"), sent = record("sent");
    agc_value escaped = agc_escape(sent), again = sent;
    assert(!agc_young_outside(sent.as.p) && agc_young_outside(escaped.as.p));
    /* One copy for a value, however often it leaves the window. */
    assert(agc_escape(sent).as.p == escaped.as.p && young.window->used == 2);
    /* A struct too big for a chunk is a part of the window too, so an evacuation follows its fields. */
    agc_struct *big = agc_new_struct(0, 1000);
    big->fields[999] = record("big");
    assert(!agc_young_outside(big));
    agc_value wide = agc_struct_value(big);
    agc_evac e;
    agc_evac_begin(&e, &young);
    agc_evac_value(&e, &rooted);
    agc_evac_value(&e, &wide);
    agc_evac_value(&e, &again);
    agc_evac_end(&e);
    assert(!young.regions && reads(rooted, "rooted") && reads(escaped, "sent") && again.as.p == escaped.as.p);
    assert(!sum);
    assert(reads(((const agc_struct *)wide.as.p)->fields[999], "big"));
    faults(missed, "a missed root");
    stale(&young, missed);
    /* A parked task that kept chunks is out of the sum until it runs; giving them back, or the end of the task,
       takes out what is in. */
    (void)agc_alloc_young(16);
    size_t taken = young.window->taken;
    assert(taken && sum == taken);
    agc_young_parked(&young);
    assert(!sum && young.window->taken == taken);
    agc_young_resumed(&young);
    assert(sum == taken);
    agc_evac_begin(&e, &young);
    agc_evac_end(&e);
    agc_young_idle(&young);
    assert(!sum && !young.regions && !agc_young_park_due(&young, 0) && !agc_young_share_due(&young, 1 << 20, 0));
    (void)agc_alloc_young(16);
    assert(sum);
    /* The big objects of a turn count for the window and the sum from its end, and go with the window. */
    const size_t large = (size_t)5 << 20;
    taken = young.window->taken;
    young.made = 0;
    (void)agc_alloc_atomic(large);
    agc_young_settle(&young);
    assert(!young.made && young.window->large == large && sum == taken + large && agc_young_park_due(&young, 0));
    agc_young_parked(&young);
    assert(!sum);
    agc_young_resumed(&young);
    assert(sum == taken + large);
#ifndef AGC_GC_STRESS
    assert(!agc_young_due(&young, 0));
    (void)agc_alloc_young_atomic(large);
    agc_young_settle(&young);
    /* A big value received counts, once between two collections; a small one does not. */
    char *text = agc_alloc_atomic(3000);
    memset(text, 'x', 3000);
    agc_value big_text = agc_string_value(agc_make_string(text, 3000, 3000));
    agc_value other = agc_string_value(agc_make_string(text, 3000, 3000));
    young.made = 0;
    agc_young_received(agc_string_value(agc_make_string("small", 5, 5)));
    assert(!young.made);
    agc_young_received(big_text);
    agc_young_received(big_text);
    assert(young.made == 3000);
    agc_young_received(other);
    assert(young.made == 6000);
    agc_gc_collect();
    agc_young_received(other);
    assert(young.made == 9000);
    young.made = 0;
    assert(agc_young_due(&young, 0) && !agc_young_due(&young, (size_t)16 << 20));
#endif
    /* A collection makes one evacuation due. */
    agc_evac_begin(&e, &young);
    agc_evac_end(&e);
    assert(!sum && !young.window->large && !agc_young_due(&young, 0));
    (void)agc_alloc_young(16);
    agc_gc_collect();
    assert(agc_young_collected(&young) && !agc_young_collected(&young));
    /* One that ran while the task had no window is no reason for the next window. */
    agc_evac_begin(&e, &young);
    agc_evac_end(&e);
    agc_young_idle(&young);
    agc_gc_collect();
    (void)agc_alloc_young(16);
#ifndef AGC_GC_STRESS
    assert(young.regions && !agc_young_collected(&young));
#endif
#ifndef AGC_GC_STRESS
    /* A park is due from 64 KiB bumped, or from the registers' bytes when they are more, or with 256 KiB in chunks;
       over the budget, a task with its share is due. */
    assert(!agc_young_park_due(&young, 0) && !agc_young_crowded(&young));
    for (int k = 0; k < 70; k++) (void)agc_alloc_young(1000);
    assert(agc_young_park_due(&young, 0) && !agc_young_park_due(&young, (size_t)16 << 20));
    taken = young.window->taken;
    assert(sum == taken && taken < ((size_t)1 << 20) && !agc_young_share_due(&young, 2, 0));
    /* The start of a turn: from 1 MiB bumped, or from the registers' bytes when they are more, up to 16 MiB. */
    size_t full = young.window->full;
    assert(!agc_young_due(&young, 0));
    young.window->full = (size_t)1 << 20;
    assert(agc_young_due(&young, 0) && agc_young_due(&young, (size_t)1 << 20) &&
           !agc_young_due(&young, (size_t)2 << 20));
    young.window->full = (size_t)16 << 20;
    assert(agc_young_due(&young, (size_t)200 << 20));
    /* 1 MiB again while three quarters of --max-heap are in use: 256 MiB of 300, and the rest of the heap is small. */
    young.window->full = (size_t)1 << 20;
    const char *ballast = agc_alloc_atomic((size_t)256 << 20);
    agc_heap_limit_set((size_t)1 << 30, false);
    assert(!agc_young_due(&young, (size_t)2 << 20));
    agc_heap_limit_set((size_t)300 << 20, false);
    assert(ballast && agc_young_due(&young, (size_t)2 << 20));
    agc_heap_limit_set(0, false);
    young.window->full = full;
    sum = (size_t)32 << 20;
    assert(agc_young_crowded(&young) && agc_young_share_due(&young, 1024, 0) && !agc_young_share_due(&young, 16, 0));
    /* The registers' bytes are a floor of the share. */
    assert(!agc_young_share_due(&young, 1024, (size_t)1 << 20));
    young.sum = NULL;
    assert(!agc_young_crowded(&young));
    young.sum = &sum;
    sum = taken;
    young.window->taken = (size_t)4 << 20;
    assert(agc_young_park_due(&young, (size_t)1 << 20) && !agc_young_park_due(&young, (size_t)2 << 20));
    young.window->taken = taken;
#endif

    agc_young_parked(&young);
    agc_young_drop(&young);
    assert(!sum);
    young = (agc_young){.owner = OWNER, .sum = &sum, .chunks = true};
    (void)agc_alloc_young(16);
    assert(sum);
    agc_young_drop(&young);
    assert(!sum);
    agc_young_leave(NULL);
    faults(missed, "a missed escape");
    faults(sent, "a missed escape");
    puts("nursery tests passed");
  }
#endif
  return 0;
}
