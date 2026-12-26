/*
 * The young space of a task (#1695; docs/vm/05-values-execution-builtins.md §5.3), on by default with libgc.
 * AGENTICA_GC_YOUNG can select `off` or `check`. Value constructors bump-allocate in chunks that the running task
 * takes from the collector, so libgc's lock is taken once per chunk (#2175). At the start of a turn, once the task has
 * bumped about 1 MiB or made or received 8 MiB of big objects, or a collection ran, the evacuation copies the young
 * values that its frames reach into the collector and lets the chunk go; at the end of a turn it lets every chunk go,
 * when the task parks (YOUNG_PARK) or holds its share of a budget that is spent (YOUNG_BUDGET). agc_escape copies
 * values before another task or an object without a tracer gets them. Core layer.
 */
#include "core.h"

#include <stdatomic.h>
#include <string.h>

/* Below this many bytes of young objects a task allocates them one by one in the collector, so a task that makes
   few values (a parked server connection) holds no chunk. Then chunks of YOUNG_FIRST bytes, doubling up to
   YOUNG_LAST. libgc adds a byte to each object for interior pointers: CHUNK_SLACK keeps a chunk in whole blocks. */
#ifdef AGC_GC_STRESS
/* The GC stress build takes chunks at once and evacuates at the start of every turn after one that bumped. */
#define YOUNG_EARLY ((uint64_t)1)
#else
#define YOUNG_EARLY ((uint64_t)32 * 1024)
#endif
#define YOUNG_FIRST ((size_t)32 * 1024)
#define YOUNG_LAST ((size_t)1024 * 1024)
#define CHUNK_SLACK ((size_t)16)
/* The check mode maps whole pages; 64 KiB covers the page size of every target. */
#define CHECK_PAGE ((size_t)65536)
/* A task evacuates at the start of the first turn after it has bumped YOUNG_WINDOW bytes since the last evacuation. A
   window of about 1 MiB copies about a fifth of the front end's bytes, one turn about half (#1695). The bytes of the
   task's registers take its place when they are more, up to YOUNG_DEEP (agc_young_due), but not near --max-heap.
   YOUNG_DEEP bounds what one evacuation copies, and keeps one task alone under YOUNG_BUDGET. */
#define YOUNG_DEEP ((size_t)16 * 1024 * 1024)
#ifdef AGC_GC_STRESS
#define YOUNG_WINDOW ((size_t)1)
#define YOUNG_PARK ((size_t)1)
#else
#define YOUNG_WINDOW ((size_t)1024 * 1024)
/* A task that ends a turn parked evacuates once it has bumped this much, and lets every chunk go: under it, a task
   that parks every few instructions (a ping-pong over a channel) keeps its window. */
#define YOUNG_PARK ((size_t)64 * 1024)
#endif
/* In a dropped list a string of 20 KB takes about 33 bytes of the window and stays alive in the collector: 1 MiB of
   such lists kept 640 MB (#2433). So a task also evacuates once it has made or received this many bytes of big
   objects there. */
#define YOUNG_LARGE ((size_t)8 * 1024 * 1024)
/* The chunks of the tasks of a runtime that can run, and the big objects they made or received, together
   (agc_young.sum). Over YOUNG_BUDGET a task that ends a turn with its share of the budget or more (the budget by the
   number of tasks) evacuates and lets them go, so many tasks that run in turns hold about the budget and not a window
   each. A sum over the budget has a task with its share, so the evacuations bring it down: no task evacuates turn
   after turn for nothing. The exception is a task whose registers are more than its chunks: it keeps them, so tasks
   deep in a recursion can stay over the budget, each by at most about YOUNG_DEEP. A parked task that kept chunks is
   not in the sum, which it cannot bring down until it runs, and a task whose park failed is out until its next turn:
   the sum is then low, and the budget only looser. */
#define YOUNG_BUDGET ((size_t)32 * 1024 * 1024)
/* A task that parks with this many times the mark in chunks gives them back whatever it bumped: the pointer-free
   chunk of up to 1 MiB that an evacuation at the start of a turn left it, which stays whole while its rest is the
   window. */
#define YOUNG_REST ((size_t)4)

/* The bytes of the chunks that windows and pools hold, of every thread: the collector finds them in use, and they are
   no live data to size its next collection from (agc_young_bytes, vm/value.c). Relaxed: a count for an estimate. It
   is the process's, not a runtime's, and errs high after a run ends, which drops neither the window of `main` nor
   those of the tasks still pending: a later run in the same process starts with a live estimate that much lower. */
static atomic_size_t held; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)


static void give_back(agc_young *y, size_t kept) {
  agc_young_window *w = y->window;
  atomic_fetch_sub_explicit(&held, w->taken - kept, memory_order_relaxed);
  if (y->sum && !w->uncounted) atomic_fetch_sub_explicit(y->sum, w->taken - kept + w->large, memory_order_relaxed);
  w->taken = kept;
  w->large = 0;
}
/* libgc's granule on 64-bit targets, the alignment agc_alloc gives. */
#define ALIGN ((size_t)16)
_Static_assert(sizeof(void *) == 8, "young chunks assume 64-bit targets and 16-byte granules");

/* Never in ASan builds, where a chunk would hide each object from the per-object checks. Set once by agc_init, before
   any thread starts. */
#if defined(__SANITIZE_ADDRESS__)
#define YOUNG_BUILD false
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define YOUNG_BUILD false
#endif
#endif
#ifndef YOUNG_BUILD
#define YOUNG_BUILD true
#endif

static agc_young_mode mode = AGC_YOUNG_OFF;                // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
bool agc_young_on;                                         // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
_Thread_local agc_young *agc_young_current; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

bool agc_young_setting(const char *text, agc_young_mode *out) {
  static const char *const names[] = {"off", "all", "check"};
  if (!text || !*text) {
#ifdef AGC_NO_GC
    *out = AGC_YOUNG_OFF;
#else
    *out = YOUNG_BUILD ? AGC_YOUNG_ALL : AGC_YOUNG_OFF;
#endif
    return true;
  }
  for (int k = 0; k < 3; k++) {
    if (strcmp(text, names[k]) == 0) {
      *out = (agc_young_mode)k;
      return k != AGC_YOUNG_CHECK || !YOUNG_BUILD || agc_young_check_setup();
    }
  }
  return false;
}

/* Zero in the check mode, whose chunks are mappings outside the collector's heap. */
size_t agc_young_bytes(void) {
  return mode == AGC_YOUNG_ALL ? atomic_load_explicit(&held, memory_order_relaxed) : 0;
}

void agc_young_setup(const char *text) {
  agc_young_mode chosen;
  if (!agc_young_setting(text, &chosen)) chosen = AGC_YOUNG_OFF;
  mode = YOUNG_BUILD ? chosen : AGC_YOUNG_OFF;
  agc_young_on = mode != AGC_YOUNG_OFF;
}

/* A task starts to take chunks here, between two turns, and never inside one: a constructor that makes an object
   and then its parts would else leave the object in the collector with parts in a chunk, where no evacuation
   follows them. */
agc_young *agc_young_enter(agc_young *young) {
  agc_young *outer = agc_young_current;
  if (mode == AGC_YOUNG_OFF) return outer;
  if (young && young->early >= YOUNG_EARLY) young->chunks = true;
  agc_young_current = young;
  return outer;
}

void agc_young_leave(agc_young *outer) { agc_young_current = outer; }

/* Only this thread reads or writes its pool, so a chunk changes tasks without a lock or the collector. */
static _Thread_local agc_young_pool *pool; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

agc_young_pool *agc_young_pool_enter(agc_young_pool *next) {
  agc_young_pool *before = pool;
  pool = next;
  return before;
}

void agc_young_pool_clear(void) {
  if (!pool) return;
  atomic_fetch_sub_explicit(&held, pool->bytes, memory_order_relaxed);
  memset(pool, 0, sizeof *pool);
}

_Static_assert(YOUNG_FIRST << (AGC_YOUNG_SIZES - 1) == YOUNG_LAST, "a pool has a row for each chunk size");

/* The pool's row for a chunk of the space S, as a region names it (never zero). */
static uint32_t row_of(size_t size, bool atomic) {
  return 1 + 2 * (uint32_t)__builtin_ctzll(size / YOUNG_FIRST) + atomic;
}

static size_t row_room(uint32_t row) { return (YOUNG_FIRST << ((row - 1) / 2)) - CHUNK_SLACK; }

static char **row_slots(uint32_t row) { return pool->chunk[(row - 1) & 1][(row - 1) / 2]; }

/* A chunk of the pool reads as zero when it has pointers, as one of the collector does: cleared when it was let go,
   so it holds on to nothing meanwhile. The GC stress build fills every part let go with bytes that are no value, so
   a read through a pointer that an evacuation or an escape missed fails in `all` too, and clears the chunk here. */
#define GONE_BYTE 0xEE

static char *pooled(uint32_t row) {
  if (!pool) return NULL;
  char **slot = row_slots(row);
  for (int k = 0; k < AGC_YOUNG_SPARE; k++) {
    char *chunk = slot[k];
    if (!chunk) continue;
    slot[k] = NULL;
    pool->bytes -= row_room(row);
    atomic_fetch_sub_explicit(&held, row_room(row), memory_order_relaxed);
#ifdef AGC_GC_STRESS
    if (!((row - 1) & 1)) memset(chunk, 0, row_room(row));
#endif
    return chunk;
  }
  return NULL;
}

static void reuse(const agc_young_region *r) {
#ifdef AGC_GC_STRESS
  memset(r->start, GONE_BYTE, (size_t)(r->end - r->start));
#endif
  if (!r->pool || !pool || pool->bytes + row_room(r->pool) > AGC_YOUNG_POOL) return;
  char **slot = row_slots(r->pool);
  for (int k = 0; k < AGC_YOUNG_SPARE; k++) {
    if (slot[k]) continue;
    slot[k] = r->end - row_room(r->pool);
    pool->bytes += row_room(r->pool);
    atomic_fetch_add_explicit(&held, row_room(r->pool), memory_order_relaxed);
#ifndef AGC_GC_STRESS
    if (!((r->pool - 1) & 1)) memset(slot[k], 0, row_room(r->pool));
#endif
    return;
  }
}

/* Under --max-heap a collection frees no chunk of a pool, so once the heap is nearly full the pools go: each
   scheduler that runs lets its chunks go at its next evacuation and empties its own pool here, with no other
   thread's pool to reach, and an idle one holds none. Asked once for all the parts. */
static void let_go(const agc_young_region *region, uint32_t regions, uint64_t owner) {
  agc_young_pool *kept = pool;
  if (regions && kept && mode != AGC_YOUNG_CHECK && agc_heap_tight()) {
    agc_young_pool_clear();
    pool = NULL;
  }
  for (uint32_t k = 0; k < regions; k++) {
    if (mode == AGC_YOUNG_CHECK)
      agc_young_let_go(region[k].start, region[k].end, owner);
    else
      reuse(&region[k]);
  }
  pool = kept;
}

void agc_young_drop(agc_young *young) {
  if (young->window) give_back(young, 0);
  let_go(young->region, young->regions, young->owner);
  memset(young, 0, sizeof *young);
}

/* The parts are sorted by address, so agc_evac_young is a binary search. */
static void add_region(agc_young *y, char *start, char *end, uint32_t row) {
  if (y->regions == y->region_cap) {
    uint32_t cap = y->region_cap ? y->region_cap * 2 : 32;
    agc_young_region *region = agc_alloc(agc_size_mul(cap, sizeof *region));
    if (y->regions) memcpy(region, y->region, y->regions * sizeof *region);
    y->region = region;
    y->region_cap = cap;
  }
  uint32_t at = y->regions++;
  for (; at && y->region[at - 1].start > start; at--) y->region[at] = y->region[at - 1];
  y->region[at] = (agc_young_region){start, end, row};
}

static agc_young_window *window_of(agc_young *y) {
  if (!y->window) y->window = agc_alloc(sizeof *y->window);
  return y->window;
}

/* A part of the window of SIZE bytes: a chunk of the thread's pool (ROW, zero for a part that is no chunk), else a
   collected object; in the check mode a mapping of whole pages, which is never used again. */
static char *take(agc_young *y, size_t size, bool atomic, size_t *room, uint32_t row) {
  *room = size;
  char *part;
  if (mode == AGC_YOUNG_CHECK) {
    *room = (size + CHECK_PAGE - 1) & ~(CHECK_PAGE - 1);
    part = agc_young_map(*room, !atomic);
    row = 0;
  } else {
    part = row ? pooled(row) : NULL;
    if (!part) {
      size_t made = y->made;
      part = atomic ? agc_alloc_atomic(size) : agc_alloc(size);
      y->made = made;
    }
  }
  agc_young_window *w = window_of(y);
  if (!y->regions) w->collection = agc_gc_number();
  add_region(y, part, part + *room, row);
  w->taken += *room;
  atomic_fetch_add_explicit(&held, *room, memory_order_relaxed);
  if (y->sum) atomic_fetch_add_explicit(y->sum, *room, memory_order_relaxed);
  return part;
}

static void *refill(agc_young *y, agc_young_space *s, size_t size, bool atomic) {
  if (!y->chunks) {
    y->early += size;
    return atomic ? agc_alloc_atomic(size) : agc_alloc(size);
  }
  s->size = s->size ? (s->size < YOUNG_LAST ? s->size * 2 : YOUNG_LAST) : YOUNG_FIRST;
  agc_young_window *w = window_of(y);
  char **start = atomic ? &w->atomic_start : &w->scanned_start;
  w->full += (size_t)(s->next - *start);
  size_t room;
  char *chunk = take(y, s->size - CHUNK_SLACK, atomic, &room, row_of(s->size, atomic));
  *start = chunk;
  s->next = chunk + size;
  s->end = chunk + room;
  return chunk;
}

/* A refill and the collector's own allocations count for the GC stress build there; a bump counts here, so a chunk
   that only interior pointers keep is collected under its values as often. */
static void *bump(agc_young *y, size_t size, bool atomic) {
  size_t n = (size + ALIGN - 1 + !size) & ~(ALIGN - 1);
  agc_young_space *s = atomic ? &y->atomic : &y->scanned;
  if (!s->next || n > (size_t)(s->end - s->next)) return refill(y, s, n, atomic);
#ifdef AGC_GC_STRESS
  agc_gc_stress_step();
#endif
  void *p = s->next;
  s->next += n;
  return p;
}

/* The inline callers in value.h check the mode, so only the size sends a request to the collector here. */
void *agc_young_alloc(agc_young *y, size_t size, bool atomic) {
  if (size >= AGC_YOUNG_SMALL) return atomic ? agc_alloc_atomic(size) : agc_alloc(size);
  return bump(y, size, atomic);
}

/* A struct, an enum or a closure of any size is filled with values the task has, so one too big for a chunk is a
   part of the window by itself while the window has young values: in the collector, nothing would follow it. */
void *agc_young_alloc_values(agc_young *y, size_t size) {
  size_t room;
  if (size < AGC_YOUNG_SMALL) return bump(y, size, false);
  if (!y->chunks) return agc_alloc(size);
  window_of(y)->full += size;
  return take(y, size, false, &room, 0);
}

/* The bytes bumped in the window: its full parts, and the two chunks up to their bump pointers. */
static bool bumped(const agc_young *y, size_t bytes) {
  const agc_young_window *w = y->window;
  if (!y->regions) return false;
  size_t open = (size_t)(y->scanned.next - w->scanned_start) + (size_t)(y->atomic.next - w->atomic_start);
  return w->full + open >= bytes;
}

/* An evacuation reads every register of the task's frames, so each mark is at least their bytes: a task deep in a
   recursion reads them once per as many bytes made. The mark at the start of a turn stops at YOUNG_DEEP, and is
   YOUNG_WINDOW while the heap is nearly at --max-heap: a collection frees no chunk of a window. */
bool agc_young_due(const agc_young *y, size_t scan) {
#ifdef AGC_GC_STRESS
  scan = 0;
#endif
  if (scan > YOUNG_DEEP) scan = YOUNG_DEEP;
  if (y->regions && y->window->large >= (scan > YOUNG_LARGE ? scan : YOUNG_LARGE)) return true;
  if (scan <= YOUNG_WINDOW) return bumped(y, YOUNG_WINDOW);
  return bumped(y, scan) || (bumped(y, YOUNG_WINDOW) && agc_heap_tight());
}

/* A collection marks the registers and what they reach, so an evacuation for each one costs no more than that. It
   bounds what the marks do not see: a value in a list that another task made, and any window near --max-heap, where the
   collections come after half the room that is left. */
bool agc_young_collected(agc_young *y) {
  if (!y->regions) return false;
  uint64_t ran = agc_gc_number();
  if (y->window->collection == ran) return false;
  y->window->collection = ran;
  return true;
}

/* A task without a window does not count V: that misses at most the first value, whose Result may open the window. A
   window with no chunks counts it, since the turn may still take one. */
void agc_young_received(agc_value v) {
  size_t size = 0;
  if (v.tag == AGC_T_STRING) size = ((const agc_string *)v.as.p)->bytes;
  if (v.tag == AGC_T_BYTES) size = ((const agc_bytes *)v.as.p)->len;
  if (size < AGC_YOUNG_BIG || !agc_young_current || !agc_young_current->window) return;
  agc_young_window *w = agc_young_current->window;
  uint64_t ran = agc_gc_number();
  if (w->received == ~(uintptr_t)v.as.p && w->received_in == ran) return;
  w->received = ~(uintptr_t)v.as.p;
  w->received_in = ran;
  agc_young_current->made += size;
}

void agc_young_settle(agc_young *y) {
  size_t made = y->made;
  y->made = 0;
  if (!y->regions || !made) return;
  y->window->large += made;
  if (y->sum) atomic_fetch_add_explicit(y->sum, made, memory_order_relaxed);
}

/* What the window keeps in use: its chunks and the big objects that they may hold. */
static size_t holds(const agc_young_window *w) { return w->taken + w->large; }

bool agc_young_park_due(const agc_young *y, size_t scan) {
  if (!y->regions) return false;
#ifdef AGC_GC_STRESS
  /* The GC stress build evacuates at every park. */
  scan = 0;
#endif
  size_t mark = scan > YOUNG_PARK ? scan : YOUNG_PARK;
  return bumped(y, mark) || holds(y->window) >= YOUNG_REST * mark;
}

/* Under --max-heap at most an eighth of it: a collection frees nothing of the sum. */
static size_t budget(void) {
  size_t limit = agc_heap_limit();
  return limit && limit / 8 < YOUNG_BUDGET ? limit / 8 : YOUNG_BUDGET;
}

bool agc_young_crowded(const agc_young *y) {
  return y->regions && y->sum && atomic_load_explicit(y->sum, memory_order_relaxed) >= budget();
}

/* The share has the same floor as the mark of a park: with many tasks it is a few KiB, and a task deep in a
   recursion would read all its registers at every turn. */
bool agc_young_share_due(const agc_young *y, uint64_t tasks, size_t scan) {
  size_t share = budget() / (tasks ? tasks : 1);
  return y->regions && holds(y->window) >= (share > scan ? share : scan);
}

void agc_young_count(agc_young *y, bool counted) {
  agc_young_window *w = y->window;
  if (y->sum && counted) atomic_fetch_add_explicit(y->sum, holds(w), memory_order_relaxed);
  if (y->sum && !counted) atomic_fetch_sub_explicit(y->sum, holds(w), memory_order_relaxed);
  w->uncounted = !counted;
}

/* After an evacuation: the rest of the pointer-free chunk goes too, and the next chunks start small again, so a task
   that waits holds no chunk. */
void agc_young_idle(agc_young *y) {
  agc_young_window *w = y->window;
  let_go(y->region, y->regions, y->owner);
  give_back(y, 0);
  memset(y->region, 0, y->regions * sizeof *y->region);
  y->regions = 0;
  y->atomic.next = y->atomic.end = w->atomic_start = NULL;
  y->atomic.size = y->scanned.size = 0;
}

bool agc_evac_young(const agc_evac *e, const void *p) {
  const agc_young_region *r = e->young->region;
  const char *c = p;
  for (uint32_t lo = 0, hi = e->young->regions; lo < hi;) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (c < r[mid].start)
      hi = mid;
    else if (c >= r[mid].end)
      lo = mid + 1;
    else
      return true;
  }
  if (mode == AGC_YOUNG_CHECK && p) agc_young_stale(p, e->young->owner);
  return false;
}

/* The table of the window's copies is the task's: an escape and the evacuation that follows share it, so a value is
   copied once however often it leaves (a spawn for each of N tasks, a send for each). It starts small: most escapes
   copy a few objects, and one that finds nothing young allocates nothing. The queue is an array of the collector that
   only E (on the C stack) reaches. */
void agc_evac_begin(agc_evac *e, agc_young *young) {
  *e = (agc_evac){.young = young, .copied = young->window ? young->window->used : 0};
}

static size_t slot_of(const agc_young_window *w, const void *p) {
  size_t k = (size_t)(((uintptr_t)p >> 4) * UINT64_C(0x9e3779b97f4a7c15)) & (w->cap - 1);
  while (w->table[k].from && w->table[k].from != p) k = (k + 1) & (w->cap - 1);
  return k;
}

static void grow_table(agc_young_window *w) {
  const agc_evac_pair *old = w->table;
  size_t cap = w->cap;
  w->cap = cap ? agc_size_mul(cap, 2) : 16;
  w->table = agc_alloc(agc_size_mul(w->cap, sizeof *w->table));
  for (size_t k = 0; k < cap; k++)
    if (old[k].from) w->table[slot_of(w, old[k].from)] = old[k];
}

void *agc_evac_copy(agc_evac *e, const void *p, size_t size, bool atomic, agc_evac_kind kind, uint32_t aux) {
  agc_young_window *w = e->young->window;
  if (w->used * 2 >= w->cap) grow_table(w);
  size_t k = slot_of(w, p);
  if (w->table[k].from) return w->table[k].to;
  void *to = atomic ? agc_alloc_atomic(size) : agc_alloc(size);
  memcpy(to, p, size);
  w->table[k] = (agc_evac_pair){p, to};
  w->used++;
  if (atomic) return to;
  if (e->todo_n == e->todo_cap) {
    agc_evac_item *todo = agc_alloc(agc_size_mul(e->todo_cap ? e->todo_cap * 2 : 16, sizeof *todo));
    if (e->todo_n) memcpy(todo, e->todo, e->todo_n * sizeof *todo);
    e->todo = todo;
    e->todo_cap = e->todo_cap ? e->todo_cap * 2 : 16;
  }
  e->todo[e->todo_n++] = (agc_evac_item){to, kind, aux};
  return to;
}

_Static_assert(offsetof(agc_struct, fields) == 8 && offsetof(agc_enum, payload) == 8 &&
                   offsetof(agc_fn, captured) == 8 && offsetof(agc_result, value) == 8,
               "AGC_EVAC_VALUES finds the values of these layouts 8 bytes in");

static size_t values_bytes(const void *p) { return 8 + agc_size_mul(((const uint32_t *)p)[1], sizeof(agc_value)); }

void agc_evac_value(agc_evac *e, agc_value *v) {
  void *p = v->as.p;
  switch (v->tag) {
    case AGC_T_STRING:
      if (agc_evac_young(e, p))
        v->as.p = agc_evac_copy(e, p, sizeof(agc_string) + ((agc_string *)p)->bytes, true, AGC_EVAC_VALUES, 0);
      break;
    case AGC_T_BYTES:
      if (agc_evac_young(e, p))
        v->as.p = agc_evac_copy(e, p, sizeof(agc_bytes) + ((agc_bytes *)p)->len, true, AGC_EVAC_VALUES, 0);
      break;
    case AGC_T_RANGE:
      if (agc_evac_young(e, p)) v->as.p = agc_evac_copy(e, p, sizeof(agc_range), true, AGC_EVAC_VALUES, 0);
      break;
    case AGC_T_RESULT:
      if (agc_evac_young(e, p)) v->as.p = agc_evac_copy(e, p, sizeof(agc_result), false, AGC_EVAC_VALUES, 1);
      break;
    case AGC_T_STRUCT:
    case AGC_T_ENUM:
    case AGC_T_FN:
      if (agc_evac_young(e, p))
        v->as.p = agc_evac_copy(e, p, values_bytes(p), false, AGC_EVAC_VALUES, ((const uint32_t *)p)[1]);
      break;
    case AGC_T_LIST: agc_list_evac(e, (agc_list **)&v->as.p); break;
    case AGC_T_MAP:
    case AGC_T_SET: agc_map_evac(e, (agc_map **)&v->as.p); break;
    case AGC_T_JSON: agc_json_evac(e, (agc_json **)&v->as.p); break;
    default: break;
  }
}

static void copy_children(agc_evac *e) {
  while (e->todo_n) {
    agc_evac_item it = e->todo[--e->todo_n];
    if (it.kind == AGC_EVAC_VALUES) {
      agc_value *v = (agc_value *)(void *)((char *)it.object + 8);
      for (uint32_t k = 0; k < it.aux; k++) agc_evac_value(e, &v[k]);
    } else if (it.kind <= AGC_EVAC_LEAF) {
      agc_list_evac_scan(e, it.kind, it.object, it.aux);
    } else if (it.kind <= AGC_EVAC_KEYS) {
      agc_map_evac_scan(e, it.kind, it.object, it.aux);
    } else {
      agc_json_evac_scan(e, it.kind, it.object, it.aux);
    }
  }
}

/* The chunk with pointers is let go: kept on, its old part would keep the chunks before it, whose values that part
   points to, and so on back. An atomic chunk points nowhere, so what is left of it is the next window, except in the
   check mode, where a stale pointer to a string must fault too. */
void agc_evac_end(agc_evac *e) {
  copy_children(e);
  agc_young *y = e->young;
  agc_young_window *w = y->window;
  e->copied = w->used - e->copied;
  const bool sized = bumped(y, YOUNG_WINDOW);
  /* The pointer-free chunk that stays: the part bumped so far is let go without it, and its rest is the part that
     gives the chunk to a pool, later. */
  uint32_t kept = 0;
  for (uint32_t k = 0; mode != AGC_YOUNG_CHECK && y->atomic.next && k < y->regions; k++) {
    if (y->region[k].end != y->atomic.end) continue;
    kept = y->region[k].pool;
    y->region[k].pool = 0;
    y->region[k].end = y->atomic.next;
  }
  /* A window that ended early used little of its chunk: twice that size would be cleared and scanned for nothing. */
  if (!sized) y->scanned.size = 0;
  let_go(y->region, y->regions, y->owner);
  memset(y->region, 0, y->regions * sizeof *y->region);
  if (mode == AGC_YOUNG_CHECK) y->atomic.next = y->atomic.end = NULL;
  y->regions = 0;
  w->full = 0;
  w->collection = agc_gc_number();
  w->table = NULL;
  w->cap = w->used = 0;
  y->scanned.next = y->scanned.end = w->scanned_start = NULL;
  w->atomic_start = y->atomic.next;
  /* The pointer-free chunk stays whole while its rest is the window. */
  give_back(y, y->atomic.next ? y->atomic.size - CHUNK_SLACK : 0);
  if (y->atomic.next) add_region(y, y->atomic.next, y->atomic.end, kept);
}

bool agc_young_inside(const void *p) {
  const agc_young *y = agc_young_current;
  agc_evac e = {.young = (agc_young *)y};
  return y && agc_evac_young(&e, p);
}

bool agc_young_outside(const void *p) {
  const agc_young *y = agc_young_current;
  if (!y || !y->regions) return false;
  agc_evac e = {.young = (agc_young *)y};
  return !agc_evac_young(&e, p);
}

void agc_young_escape_list(agc_list *l) {
  agc_evac e = {.young = agc_young_current};
  agc_list_evac_inside(&e, l);
  copy_children(&e);
}

agc_value agc_young_escape_from(agc_young *y, agc_value v) {
  if (!y || !y->regions) return v;
  agc_evac e = {.young = y};
  agc_evac_value(&e, &v);
  copy_children(&e);
  return v;
}

agc_value agc_young_escape(agc_value v) { return agc_young_escape_from(agc_young_current, v); }
