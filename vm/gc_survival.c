/*
 * The gc_survival trace (phase F0 of #1695): of the objects under AGC_SURVIVAL_SMALL bytes that a scheduler thread
 * allocates, how many are still live when a window of about `window` bytes ends at a turn end. That is the share a
 * per-task nursery collected at its first turn end past that budget would promote into the old heap. A window ends
 * with a full collection (agc_gc_kept), so the run is much slower: a measurement, never on in a normal run. The state
 * is the calling thread's, in malloc memory the collector does not scan, so the records keep nothing alive. With
 * several schedulers a collection that another thread starts moves the marks, so measure with one. Core layer.
 */
#include "core.h"

#include <stdlib.h>

#define SITE_SLOTS 1024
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
  bool on;
} survival_state;

static _Thread_local survival_state *state; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

static void *grown(void *old, size_t count, size_t size) {
  void *p = realloc(old, agc_size_mul(count, size));
  if (!p) agc_out_of_memory();
  return p;
}

void agc_survival_start(size_t window, uint32_t sample) {
  if (!state) {
    state = calloc(1, sizeof *state);
    if (!state) agc_out_of_memory();
  }
  state->window = window ? window : AGC_SURVIVAL_WINDOW;
  state->sample = sample ? sample : 1;
  state->on = true;
  agc_alloc_count_start();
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
  if (s->count == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 4096;
    s->objects = grown(s->objects, s->cap, sizeof *s->objects);
    s->sizes = grown(s->sizes, s->cap, sizeof *s->sizes);
    s->site_of = grown(s->site_of, s->cap, sizeof *s->site_of);
    s->kept = grown(s->kept, s->cap, sizeof *s->kept);
  }
  uint32_t slot = site_slot((uintptr_t)site);
  s->objects[s->count] = object;
  s->sizes[s->count] = (uint32_t)size | (atomic ? ATOMIC_BIT : 0);
  s->site_of[s->count] = slot;
  s->count++;
  s->bytes += size;
  s->sites[slot].objects++;
  s->sites[slot].bytes += size;
}

static void close_window(survival_state *s) {
  if (!s->count) return;
  agc_survival_totals *t = &s->totals;
  t->windows++;
  /* Off while it collects: an allocation there (a finalizer's) must not move the arrays under agc_gc_kept. */
  s->on = false;
  bool marked = agc_gc_kept(s->objects, s->count, s->kept);
  s->on = true;
  for (size_t k = 0; k < s->count; k++) {
    uint64_t size = s->sizes[k] & ~ATOMIC_BIT;
    bool atomic = s->sizes[k] & ATOMIC_BIT;
    t->objects++;
    t->bytes += size;
    if (atomic) t->atomic_bytes += size;
    if (!marked || !s->kept[k]) continue;
    t->kept_objects++;
    t->kept_bytes += size;
    if (atomic) t->atomic_kept_bytes += size;
    s->sites[s->site_of[k]].kept_bytes += size;
  }
  s->count = 0;
  s->bytes = 0;
}

/* A window that the sample skips is dropped without a collection; its objects count nowhere. The last window of a
   run, cut short, is always measured (agc_survival_end). */
void agc_survival_turn_end(void) {
  survival_state *s = state;
  if (!s || !s->on || s->bytes < s->window) return;
  if (++s->seen % s->sample == 0) {
    close_window(s);
    return;
  }
  for (size_t k = 0; k < s->count; k++) {
    agc_survival_site *site = &s->sites[s->site_of[k]];
    site->objects--;
    site->bytes -= s->sizes[k] & ~ATOMIC_BIT;
  }
  s->count = 0;
  s->bytes = 0;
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
  close_window(s);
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
