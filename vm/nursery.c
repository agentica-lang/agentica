/*
 * The young space of a task (phase F1 of #1695; docs/vm/05-values-execution-builtins.md §5.3), off unless
 * AGENTICA_GC_YOUNG is `atomic` (pointer-free values) or `all`. Value constructors bump-allocate in chunks that the
 * running task takes from the collector, so libgc's lock is taken once per chunk, not once per 4 KiB block (#2175).
 * A chunk is an ordinary collected object, kept while anything points into it (interior pointers are on) and never
 * rewound, so a young value lives as long as a collected one; the cost is memory, as one live value keeps its chunk.
 * The space is reached through the thread that runs the task (agc_young_enter in run_task). Core layer.
 */
#include "core.h"

#include <string.h>

/* Below this many bytes of young objects a task allocates them one by one in the collector, so a task that makes
   few values (a parked server connection) holds no chunk. Then chunks of YOUNG_FIRST bytes, doubling up to
   YOUNG_LAST. libgc adds a byte to each object for interior pointers: CHUNK_SLACK keeps a chunk in whole blocks. */
#define YOUNG_EARLY ((uint64_t)32 * 1024)
#define YOUNG_FIRST ((size_t)32 * 1024)
#define YOUNG_LAST ((size_t)1024 * 1024)
#define CHUNK_SLACK ((size_t)16)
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
bool agc_young_scanned_on, agc_young_atomic_on;           // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
_Thread_local agc_young *agc_young_current; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

bool agc_young_setting(const char *text, agc_young_mode *out) {
  static const char *const names[] = {"off", "atomic", "all"};
  if (!text || !*text) return true;
  for (int k = 0; k < 3; k++) {
    if (strcmp(text, names[k]) == 0) {
      *out = (agc_young_mode)k;
      return true;
    }
  }
  return false;
}

void agc_young_setup(const char *text) {
  agc_young_mode chosen = AGC_YOUNG_OFF;
  (void)agc_young_setting(text, &chosen);
  mode = YOUNG_BUILD ? chosen : AGC_YOUNG_OFF;
  agc_young_atomic_on = mode != AGC_YOUNG_OFF;
  agc_young_scanned_on = mode == AGC_YOUNG_ALL;
}

agc_young *agc_young_enter(agc_young *young) {
  agc_young *outer = agc_young_current;
  if (mode != AGC_YOUNG_OFF) agc_young_current = young;
  return outer;
}

void agc_young_leave(agc_young *outer) { agc_young_current = outer; }

void agc_young_drop(agc_young *young) { memset(young, 0, sizeof *young); }

static void *refill(agc_young *y, agc_young_space *s, size_t size, bool atomic) {
  if (y->early < YOUNG_EARLY) {
    y->early += size;
    return atomic ? agc_alloc_atomic(size) : agc_alloc(size);
  }
  s->size = s->size ? (s->size < YOUNG_LAST ? s->size * 2 : YOUNG_LAST) : YOUNG_FIRST;
  size_t room = s->size - CHUNK_SLACK;
  char *chunk = atomic ? agc_alloc_atomic(room) : agc_alloc(room);
  s->next = chunk + size;
  s->end = chunk + room;
  return chunk;
}

/* The inline callers in value.h check the mode, so only the size sends a request to the collector here. A refill
   and the collector's own allocations count for the GC stress build there; a bump counts here, so a chunk that only
   interior pointers keep is collected under its values as often. */
void *agc_young_alloc(agc_young *y, size_t size, bool atomic) {
  if (size >= AGC_YOUNG_SMALL) return atomic ? agc_alloc_atomic(size) : agc_alloc(size);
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
