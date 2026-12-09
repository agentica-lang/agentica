/*
 * The young space of a task (#1695; docs/vm/05-values-execution-builtins.md §5.3), off unless AGENTICA_GC_YOUNG is
 * `all` or `check`. Value constructors bump-allocate in chunks that the running task takes from the collector, so
 * libgc's lock is taken once per chunk (#2175). At the start of a turn, once the task has bumped about 1 MiB, the
 * evacuation copies the young values that its frames reach into the collector and lets the chunk go; agc_escape
 * copies a value before another task or an object without a tracer gets it. With `all` a chunk is a collected
 * object, so a pointer that both missed still reads; with `check` it is a mapping that loses its pages. Core layer.
 */
#include "core.h"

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
/* A task evacuates at the start of the first turn after it has bumped YOUNG_WINDOW bytes since the last evacuation: a
   window of about 1 MiB copies about a fifth of the front end's bytes, one turn about half (#1695). */
#ifdef AGC_GC_STRESS
#define YOUNG_WINDOW ((size_t)1)
#else
#define YOUNG_WINDOW ((size_t)1024 * 1024)
#endif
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
  if (!text || !*text) return true;
  for (int k = 0; k < 3; k++) {
    if (strcmp(text, names[k]) == 0) {
      *out = (agc_young_mode)k;
      return k != AGC_YOUNG_CHECK || !YOUNG_BUILD || agc_young_check_setup();
    }
  }
  return false;
}

void agc_young_setup(const char *text) {
  agc_young_mode chosen = AGC_YOUNG_OFF;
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

void agc_young_keep(agc_young *young) {
  if (!agc_young_on) return;
  if (!young) young = agc_young_current;
  if (young) young->keep = true;
}

/* The end of a window. In the check mode its chunks lose their pages, unless something that no evacuation follows
   may still point into them (`keep`): those stay for good, scanned up to where the task bumped. */
static void let_go(agc_young *y) {
  for (uint32_t k = 0; mode == AGC_YOUNG_CHECK && k < y->regions; k++) {
    agc_young_region *r = &y->region[k];
    char *top = y->scanned.next >= r->start && y->scanned.next <= r->end ? y->scanned.next : r->end;
    agc_young_let_go(r->start, r->end, y->keep ? top : NULL, y->owner);
  }
}

void agc_young_drop(agc_young *young) {
  let_go(young);
  memset(young, 0, sizeof *young);
}

static void add_region(agc_young *y, char *start, char *end) {
  if (y->regions == y->region_cap) {
    uint32_t cap = y->region_cap ? y->region_cap * 2 : 32;
    agc_young_region *region = agc_alloc(agc_size_mul(cap, sizeof *region));
    if (y->regions) memcpy(region, y->region, y->regions * sizeof *region);
    y->region = region;
    y->region_cap = cap;
  }
  y->region[y->regions++] = (agc_young_region){start, end};
}

/* A part of the window of SIZE bytes: a collected object, or in the check mode a mapping of whole pages. */
static char *take(agc_young *y, size_t size, bool atomic, size_t *room) {
  *room = size;
  char *part;
  if (mode == AGC_YOUNG_CHECK) {
    *room = (size + CHECK_PAGE - 1) & ~(CHECK_PAGE - 1);
    part = agc_young_map(*room, !atomic);
  } else {
    part = atomic ? agc_alloc_atomic(size) : agc_alloc(size);
  }
  add_region(y, part, part + *room);
  return part;
}

static void *refill(agc_young *y, agc_young_space *s, size_t size, bool atomic) {
  if (!y->chunks) {
    y->early += size;
    return atomic ? agc_alloc_atomic(size) : agc_alloc(size);
  }
  s->size = s->size ? (s->size < YOUNG_LAST ? s->size * 2 : YOUNG_LAST) : YOUNG_FIRST;
  size_t room;
  char *chunk = take(y, s->size - CHUNK_SLACK, atomic, &room);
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
  if (size >= AGC_YOUNG_SMALL) return y->regions ? take(y, size, false, &room) : agc_alloc(size);
  return bump(y, size, false);
}

/* The bytes bumped in the window: a region up to the bump pointer of the chunk it is in, else whole. */
static size_t window_bytes(const agc_young *y) {
  size_t n = 0;
  for (uint32_t k = 0; k < y->regions; k++) {
    const agc_young_region *r = &y->region[k];
    const char *top = r->end;
    if (y->scanned.next >= r->start && y->scanned.next <= r->end) top = y->scanned.next;
    if (y->atomic.next >= r->start && y->atomic.next <= r->end) top = y->atomic.next;
    n += (size_t)(top - r->start);
  }
  return n;
}

bool agc_young_due(const agc_young *young) { return young->regions && window_bytes(young) >= YOUNG_WINDOW; }

bool agc_evac_young(const agc_evac *e, const void *p) {
  const char *c = p;
  for (uint32_t k = 0; k < e->young->regions; k++)
    if (c >= e->young->region[k].start && c < e->young->region[k].end) return true;
  return false;
}

/* The table and the queue are arrays of the collector that only E (on the C stack) reaches, so a collection during
   the evacuation keeps both the young objects and their copies. */
void agc_evac_begin(agc_evac *e, agc_young *young) { *e = (agc_evac){.young = young, .cap = 1024, .todo_cap = 256}; }

static size_t slot_of(const agc_evac *e, const void *p) {
  size_t k = (size_t)(((uintptr_t)p >> 4) * UINT64_C(0x9e3779b97f4a7c15)) & (e->cap - 1);
  while (e->table[k].from && e->table[k].from != p) k = (k + 1) & (e->cap - 1);
  return k;
}

static void grow_table(agc_evac *e) {
  agc_evac_pair *old = e->table;
  size_t cap = e->cap;
  e->cap = agc_size_mul(cap, 2);
  e->table = agc_alloc(agc_size_mul(e->cap, sizeof *e->table));
  for (size_t k = 0; k < cap; k++)
    if (old[k].from) e->table[slot_of(e, old[k].from)] = old[k];
}

void *agc_evac_copy(agc_evac *e, const void *p, size_t size, bool atomic, agc_evac_kind kind, uint32_t aux) {
  if (!e->table) {
    e->table = agc_alloc(e->cap * sizeof *e->table);
    e->todo = agc_alloc(e->todo_cap * sizeof *e->todo);
  }
  size_t k = slot_of(e, p);
  if (e->table[k].from) return e->table[k].to;
  void *to = atomic ? agc_alloc_atomic(size) : agc_alloc(size);
  memcpy(to, p, size);
  e->table[k] = (agc_evac_pair){p, to};
  if (++e->used * 2 > e->cap) grow_table(e);
  if (atomic) return to;
  if (e->todo_n == e->todo_cap) {
    agc_evac_item *todo = agc_alloc(agc_size_mul(e->todo_cap * 2, sizeof *todo));
    memcpy(todo, e->todo, e->todo_n * sizeof *todo);
    e->todo = todo;
    e->todo_cap *= 2;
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
  let_go(y);
  if (mode == AGC_YOUNG_CHECK && !y->keep) y->atomic.next = y->atomic.end = NULL;
  memset(y->region, 0, y->regions * sizeof *y->region);
  y->regions = 0;
  y->keep = false;
  y->scanned.next = y->scanned.end = NULL;
  if (y->atomic.next) add_region(y, y->atomic.next, y->atomic.end);
}

bool agc_young_outside(const void *p) {
  const agc_young *y = agc_young_current;
  if (!y || !y->regions) return false;
  agc_evac e = {.young = (agc_young *)y};
  return !agc_evac_young(&e, p);
}

void agc_young_escape_list(agc_list *l) {
  agc_evac e = {.young = agc_young_current, .cap = 16, .todo_cap = 16};
  agc_list_evac_inside(&e, l);
  copy_children(&e);
}

/* The table starts small: most escapes copy a few objects, and one that finds nothing young allocates nothing. */
agc_value agc_young_escape(agc_value v) {
  agc_young *y = agc_young_current;
  if (!y || !y->regions) return v;
  agc_evac e = {.young = y, .cap = 16, .todo_cap = 16};
  agc_evac_value(&e, &v);
  copy_children(&e);
  return v;
}
