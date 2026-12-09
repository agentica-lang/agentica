/*
 * The gc_survival trace (phase F0 of #1695): of the objects under AGC_SURVIVAL_SMALL bytes that a scheduler thread
 * allocates, how many are still live when a window of about `window` bytes ends at a turn end. That is the share a
 * per-task nursery collected at its first turn end past that budget would promote into the old heap. A window ends
 * with a full collection (agc_gc_kept), so the run is much slower: a measurement, never on in a normal run. The state
 * is the calling thread's, in malloc memory the collector does not scan, so the records keep nothing alive. It runs
 * with one scheduler only: another thread's collection would replace the marks before they are read. Core layer.
 */
#include "core.h"

#include <stdlib.h>

#define SITE_SLOTS 1024
/* The most objects a window records; past it the window only counts bytes and is dropped as truncated. */
#define MAX_RECORDS ((size_t)1 << 22)
/* The top bit of a recorded size says the object is atomic (no pointers). */
#define ATOMIC_BIT (UINT32_C(1) << 31)

typedef struct {
  void **objects;
  uint32_t *sizes, *site_of;
  uint8_t *kept;
  size_t count, cap, bytes, window;
  uint32_t sample, seen;
  agc_survival_totals totals;
  agc_survival_site sites[SITE_SLOTS];
  bool on, measured, truncated;
} survival_state;

static _Thread_local survival_state *state; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

static void *grown(void *old, size_t count, size_t size) {
  void *p = realloc(old, agc_size_mul(count, size));
  if (!p) agc_out_of_memory();
  return p;
}

/* Whether the window that opens now is measured: one in `sample`, the last of each group. */
static void open_window(survival_state *s) {
  s->count = 0;
  s->bytes = 0;
  s->truncated = false;
  s->measured = (s->seen + 1) % s->sample == 0;
}

const char *agc_survival_start(size_t window, uint32_t sample, int64_t schedulers) {
#ifdef AGC_NO_GC
  (void)window;
  (void)sample;
  (void)schedulers;
  return "it needs the collector";
#else
  if (schedulers > 1) return "it needs AGENTICA_SCHEDULERS=1";
  if (!state) {
    state = calloc(1, sizeof *state);
    if (!state) agc_out_of_memory();
  }
  state->window = window ? window : AGC_SURVIVAL_WINDOW;
  state->sample = sample ? sample : 1;
  state->on = true;
  open_window(state);
  agc_alloc_count_start();
  return NULL;
#endif
}

/* The slot of SITE in the open table; the last slot takes every site past the table's room. */
static uint32_t site_slot(uintptr_t site) {
  uint32_t k = (uint32_t)((site >> 4) * 2654435761u) % (SITE_SLOTS - 1);
  for (uint32_t probe = 0; probe < SITE_SLOTS - 1; probe++, k = (k + 1) % (SITE_SLOTS - 1)) {
    if (state->sites[k].site == site) return k;
    if (!state->sites[k].site) {
      state->sites[k].site = site;
      return k;
    }
  }
  return SITE_SLOTS - 1;
}

void agc_survival_note(void *object, size_t size, bool atomic, const void *site) {
  survival_state *s = state;
  if (!s || !s->on || size >= AGC_SURVIVAL_SMALL) return;
  s->bytes += size;
  if (!s->measured || s->truncated) return;
  if (s->count == MAX_RECORDS) {
    s->truncated = true;
    return;
  }
  if (s->count == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 4096;
    s->objects = grown(s->objects, s->cap, sizeof *s->objects);
    s->sizes = grown(s->sizes, s->cap, sizeof *s->sizes);
    s->site_of = grown(s->site_of, s->cap, sizeof *s->site_of);
    s->kept = grown(s->kept, s->cap, sizeof *s->kept);
  }
  s->objects[s->count] = object;
  s->sizes[s->count] = (uint32_t)size | (atomic ? ATOMIC_BIT : 0);
  s->site_of[s->count] = site_slot((uintptr_t)site);
  s->count++;
}

/* Counts the window's records. A truncated window, or one whose collection did not run (the collector paused, as
   while a program loads), is dropped: its marks say nothing about its objects. */
static void close_window(survival_state *s) {
  agc_survival_totals *t = &s->totals;
  if (!s->measured || !s->count) return;
  if (s->truncated || !agc_gc_kept(s->objects, s->count, s->kept)) {
    t->dropped++;
    return;
  }
  t->windows++;
  for (size_t k = 0; k < s->count; k++) {
    uint64_t size = s->sizes[k] & ~ATOMIC_BIT;
    bool atomic = s->sizes[k] & ATOMIC_BIT;
    agc_survival_site *site = &s->sites[s->site_of[k]];
    t->objects++;
    t->bytes += size;
    site->objects++;
    site->bytes += size;
    if (atomic) t->atomic_bytes += size;
    if (!s->kept[k]) continue;
    t->kept_objects++;
    t->kept_bytes += size;
    site->kept_bytes += size;
    if (atomic) t->atomic_kept_bytes += size;
  }
}

void agc_survival_turn_end(void) {
  survival_state *s = state;
  if (!s || !s->on || s->bytes < s->window) return;
  close_window(s);
  s->seen++;
  open_window(s);
}

/* The most kept bytes first, then the most bytes, so the empty slots come last. */
static int by_kept(const void *a, const void *b) {
  const agc_survival_site *x = a, *y = b;
  if (x->kept_bytes != y->kept_bytes) return x->kept_bytes < y->kept_bytes ? 1 : -1;
  return x->bytes < y->bytes ? 1 : x->bytes > y->bytes ? -1 : 0;
}

size_t agc_survival_end(agc_survival_totals *totals, agc_survival_site *top, size_t room) {
  survival_state *s = state;
  if (!s || !s->on) return SIZE_MAX;
  if (s->bytes >= s->window) close_window(s);
  s->on = false;
  *totals = s->totals;
  qsort(s->sites, SITE_SLOTS, sizeof s->sites[0], by_kept);
  size_t n = 0;
  while (n < room && n < SITE_SLOTS && s->sites[n].bytes) {
    top[n] = s->sites[n];
    n++;
  }
  free(s->objects);
  free(s->sizes);
  free(s->site_of);
  free(s->kept);
  free(s);
  state = NULL;
  return n;
}
