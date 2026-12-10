/*
 * The Linux and macOS side of the young check mode (AGENTICA_GC_YOUNG=check, vm/nursery.c;
 * docs/vm/05-values-execution-builtins.md §5.3): chunks mapped outside the collector, which scans the ones with
 * pointers as roots, and that lose their pages when their task lets them go, so a read through a pointer that an
 * evacuation or an escape missed faults and is reported. The Windows side, which has no check mode, is
 * vm/nursery_windows.c. Core layer.
 */
#ifndef _WIN32
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "core.h"

#if defined(__GLIBC__) || defined(__APPLE__)
#include <execinfo.h>
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

/* The ranges let go are kept without pages, so their addresses are not given out again, up to this many: each may be
   a mapping of its own, and Linux allows about 65,000 (vm.max_map_count). The oldest then goes back to the system. */
#define GONE 8192

/* A chunk with pointers that the collector scans from START to END: those of the windows that tasks have. */
typedef struct chunk {
  struct chunk *next, *prev;
  char *start, *end;
} chunk;

typedef struct {
  _Atomic(char *) start, end;
  _Atomic uint64_t owner;
} gone;

typedef struct {
  char *start, *end;
  uint64_t owner;
  size_t size;
  bool scanned;
} request;

/* What agc_young_stale asks about a slot of `was`. */
typedef struct {
  const char *at;
  size_t slot;
  uint64_t owner;
  bool inside;
} stale_look;

#define LEAVES ((size_t)1 << 16)
typedef struct {
  _Atomic uint16_t over, from;
} where;
_Static_assert(GONE < UINT16_MAX, "a slot of `was`, plus one, fits a where");

/* Changed under the collector's lock (agc_gc_locked), which its scan of the chunks holds; the fault handler reads
   `was` without it, and agc_young_stale reads the leaves without it and `was` under it. */
static struct {
  chunk *chunks;
  gone was[GONE];
  size_t next;
  /* For agc_young_stale, which runs for every root that is not young: the slot of `was`, plus one, of the range
     that holds the first byte of each 64 KiB of the address space, and of the range that starts after it (ranges are
     64 KiB or more, so one at most), in leaves of 2^16 made when first written. The directory of LEAVES pointers is
     made by agc_young_check_setup, outside the collector's heap and its roots. */
  _Atomic(where *) *leaf;
  struct sigaction before[2];
} check; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

static void push_chunks(void (*push)(char *start, char *end)) {
  for (const chunk *c = check.chunks; c; c = c->next) push(c->start, c->end);
}

/* Reports a read or a write in a range that was let go, then gives the signal back to what handled it before, so
   the instruction faults again and ends the process as any other bad access does. A slot of `was` that another
   thread rewrites meanwhile may be read half new: the report then names the wrong task or is left out, and the
   fault still ends the process. */
static void on_fault(int sig, siginfo_t *info, void *context) {
  (void)context;
  const char *at = info->si_addr;
  for (size_t k = 0; k < GONE; k++) {
    const char *start = atomic_load(&check.was[k].start);
    if (!start || at < start || at >= atomic_load(&check.was[k].end)) continue;
    uint64_t owner = atomic_load(&check.was[k].owner), now = agc_young_current ? agc_young_current->owner : 0;
    char line[200], from[40] = "outside a turn";
    if (agc_young_current) (void)snprintf(from, sizeof from, "task %llu", (unsigned long long)now);
    int n = snprintf(line, sizeof line,
                     "agentica: young check: access at %p, in a chunk that task %llu let go, from %s (%s)\n",
                     (const void *)at, (unsigned long long)owner, from,
                     agc_young_current && now == owner ? "a missed root" : "a missed escape");
    if (n > 0 && write(2, line, (size_t)n) < 0) n = 0;
#if defined(__GLIBC__) || defined(__APPLE__)
    void *frames[32];
    backtrace_symbols_fd(frames, backtrace(frames, 32), 2);
#endif
    break;
  }
  (void)sigaction(sig, &check.before[sig == SIGBUS], NULL);
}

bool agc_young_check_exists(void) { return true; }

bool agc_young_check_setup(void) {
  static bool done;
  if (done) return true;
  done = true;
  check.leaf = calloc(LEAVES, sizeof *check.leaf);
  if (!check.leaf) agc_out_of_memory();
  struct sigaction act;
  memset(&act, 0, sizeof act);
  act.sa_sigaction = on_fault;
  act.sa_flags = SA_SIGINFO;
  (void)sigemptyset(&act.sa_mask);
  (void)sigaction(SIGSEGV, &act, &check.before[0]);
  (void)sigaction(SIGBUS, &act, &check.before[1]);
#if defined(__GLIBC__) || defined(__APPLE__)
  /* The first backtrace loads its unwinder, which the handler must not do. */
  void *frame[1];
  (void)backtrace(frame, 1);
#endif
  agc_gc_roots(push_chunks);
  return true;
}

/* Each range let go may be a mapping of its own, and the system limits their number. */
static _Noreturn void no_room(void) {
  static const char text[] = "agentica: young check: cannot map a chunk (out of memory, or of mappings: vm.max_map_count)\n";
  if (write(2, text, sizeof text - 1) < 0) abort();
  agc_out_of_memory();
}

static void map_locked(void *data) {
  request *q = data;
  q->start = mmap(NULL, q->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (q->start == MAP_FAILED) no_room();
  if (!q->scanned) return;
  chunk *c = malloc(sizeof *c);
  if (!c) agc_out_of_memory();
  *c = (chunk){check.chunks, NULL, q->start, q->start + q->size};
  if (c->next) c->next->prev = c;
  check.chunks = c;
}

char *agc_young_map(size_t size, bool scanned) {
  /* A mapping with pages counts against --max-heap as the collector's heap does, until its task lets it go. Outside
     the collector's lock: finding room may collect. */
  agc_heap_take(size);
  request q = {.size = size, .scanned = scanned};
  agc_gc_locked(map_locked, &q);
  return q.start;
}

static where *leaf_of(uintptr_t unit, bool make) {
  if (unit >> 16 >= LEAVES || !check.leaf) return NULL;
  where *leaf = atomic_load(&check.leaf[unit >> 16]);
  if (leaf || !make) return leaf;
  leaf = calloc((size_t)1 << 16, sizeof *leaf);
  if (!leaf) agc_out_of_memory();
  atomic_store(&check.leaf[unit >> 16], leaf);
  return leaf;
}

/* Writes TO where the range START..END is noted as FROM (zero: nowhere yet, or no longer). */
static void note(const char *start, const char *end, uint16_t from, uint16_t to) {
  uintptr_t first = (uintptr_t)start >> 16, last = ((uintptr_t)end - 1) >> 16;
  for (uintptr_t unit = first; unit <= last; unit++) {
    where *leaf = leaf_of(unit, to != 0);
    if (!leaf) continue;
    _Atomic uint16_t *at = unit == first && ((uintptr_t)start & 0xffff) ? &leaf[unit & 0xffff].from
                                                                         : &leaf[unit & 0xffff].over;
    if (atomic_load(at) == from) atomic_store(at, to);
  }
}

static void let_go_locked(void *data) {
  const request *q = data;
  chunk *c = check.chunks;
  while (c && c->start != q->start) c = c->next;
  if (c) {
    if (c->prev) c->prev->next = c->next;
    else check.chunks = c->next;
    if (c->next) c->next->prev = c->prev;
    free(c);
  }
  char *start = q->start;
  agc_heap_give((size_t)(q->end - start));
  if (mmap(start, (size_t)(q->end - start), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
    no_room();
  size_t slot = check.next++ % GONE;
  gone *g = &check.was[slot];
  char *old = atomic_exchange(&g->start, NULL);
  if (old) {
    note(old, atomic_load(&g->end), (uint16_t)(slot + 1), 0);
    (void)munmap(old, (size_t)(atomic_load(&g->end) - old));
  }
  atomic_store(&g->end, q->end);
  atomic_store(&g->owner, q->owner);
  atomic_store(&g->start, start);
  note(start, q->end, 0, (uint16_t)(slot + 1));
}

static void stale_locked(void *data) {
  stale_look *q = data;
  const gone *g = &check.was[q->slot];
  const char *start = atomic_load(&g->start);
  q->inside = start && q->at >= start && q->at < atomic_load(&g->end);
  q->owner = atomic_load(&g->owner);
}

/* A root that an evacuation reads may point into no chunk that was let go: nothing reads through it, so it does not
   fault, but once chunks are used again (the pool of vm/nursery.c) the evacuation would take what is there now for
   the root's object. The leaves say without the lock which slots of `was` may hold P, which is none for a root
   that is right; a slot is then read under the lock, where no let_go_locked rewrites it meanwhile. */
void agc_young_stale(const void *p, uint64_t task) {
  const where *leaf = leaf_of((uintptr_t)p >> 16, false);
  if (!leaf) return;
  const where *w = &leaf[((uintptr_t)p >> 16) & 0xffff];
  uint16_t slots[2] = {atomic_load_explicit(&w->over, memory_order_relaxed),
                       atomic_load_explicit(&w->from, memory_order_relaxed)};
  for (int n = 0; n < 2; n++) {
    if (!slots[n]) continue;
    stale_look q = {.at = p, .slot = slots[n] - 1u};
    agc_gc_locked(stale_locked, &q);
    if (!q.inside) continue;
    char line[200];
    int len = snprintf(line, sizeof line,
                       "agentica: young check: a root of task %llu points to %p, in a chunk that task %llu let go "
                       "(a stale root)\n",
                       (unsigned long long)task, p, (unsigned long long)q.owner);
    if (len > 0 && write(2, line, (size_t)len) < 0) len = 0;
    abort();
  }
}

void agc_young_let_go(char *start, char *end, uint64_t owner) {
  request q = {.start = start, .end = end, .owner = owner};
  agc_gc_locked(let_go_locked, &q);
}
#endif
