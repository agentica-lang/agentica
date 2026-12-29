/*
 * Lists in C: a persistent vector, a 32-way trie of leaves of 32 items plus an
 * inline tail. It owns the layout (list_impl.h is private to it, interp.c and
 * tests/list_test.c): the sized builder and cursor, get, append, set, slice and
 * concat that share leaves, reverse and repeat, and the unboxed leaves of Int,
 * Float and Float32 lists. Core layer. Design: docs/vm/17-lists.md.
 */
#include "agentica_aot.h"
#include "core.h"
#include "list_impl.h"

#include <stdlib.h>
#include <string.h>

_Static_assert(offsetof(agc_aot_list, length) == offsetof(agc_list, len) &&
                 offsetof(agc_aot_list, root) == offsetof(agc_list, root) &&
                 offsetof(agc_aot_list, shift) == offsetof(agc_list, shift) &&
                 offsetof(agc_aot_list, kind) == offsetof(agc_list, kind) &&
                 offsetof(agc_aot_list, tail) == offsetof(agc_list, tail) && LIST_WIDTH == 32,
               "kernels read lists through agc_aot_list");
_Static_assert(offsetof(agc_aot_bytes, length) == offsetof(agc_bytes, len) &&
                 offsetof(agc_aot_bytes, data) == offsetof(agc_bytes, data),
               "kernels read Bytes through agc_aot_bytes");

#define MAX_LEVELS 12
#define SLAB_BYTES 65536

typedef struct {
  list_branch *root;
  uint32_t shift;
} list_trie;

static size_t trie_items(size_t n) { return n ? list_tail_off(n) : 0; }

static uint32_t shift_for(size_t trie_len) {
  if (trie_len == 0) return 0;
  uint32_t s = LIST_BITS;
  while (trie_len > ((size_t)1 << (s + LIST_BITS))) s += LIST_BITS;
  return s;
}

static size_t stride_of(uint32_t kind) {
  return (kind ? sizeof(uint64_t) : sizeof(agc_value)) >> (kind == AGC_T_FLOAT32);
}

static uint32_t kind_of(agc_value v) {
  return v.tag == AGC_T_INT || v.tag == AGC_T_FLOAT || v.tag == AGC_T_FLOAT32 ? v.tag : 0;
}

static void *items_alloc(uint32_t kind, size_t bytes) {
  return kind ? agc_alloc_young_atomic(bytes) : agc_alloc_young(bytes);
}

/* Boehm adds a byte to each object for interior pointers: SLAB_BYTES - 1 keeps a slab in 16 heap blocks, not 17. */
static size_t slab_leaves(uint32_t kind) { return (SLAB_BYTES - 1) / (LIST_WIDTH * stride_of(kind)); }

/* Only a Float32 list has 4-byte items, so the item size tells it here. A test of the kind itself made GCC split append
   and set by kind, and list-build ran 15% slower with --jit off. */
static void item_put(uint32_t kind, char *dst, agc_value v) {
  if (stride_of(kind) == sizeof(uint32_t)) {
    uint32_t word = agc_float32_word(v);
    memcpy(dst, &word, sizeof word);
  } else if (kind) {
    uint64_t word = agc_value_word(v);
    memcpy(dst, &word, sizeof word);
  } else {
    memcpy(dst, &v, sizeof v);
  }
}

static agc_list *list_alloc(size_t len, size_t tail, uint32_t kind) {
  /* tail <= LIST_WIDTH, so the size cannot overflow */
  agc_list *l = agc_alloc_young(sizeof(agc_list) + tail * stride_of(kind));
  l->len = len;
  l->kind = len ? kind : 0;
  return l;
}

static list_branch *branch_copy(const list_branch *src) {
  list_branch *b = agc_alloc_young(sizeof(list_branch));
  memcpy(b, src, sizeof(list_branch));
  return b;
}

static char *leaf_copy(uint32_t kind, const char *items, size_t count) {
  size_t stride = stride_of(kind);
  char *leaf = items_alloc(kind, LIST_WIDTH * stride);
  memcpy(leaf, items, count * stride);
  return leaf;
}

static list_branch *branch_chain(uint32_t shift, char *leaf) {
  void *node = leaf;
  for (uint32_t s = LIST_BITS; s <= shift; s += LIST_BITS) {
    list_branch *b = agc_alloc_young(sizeof(list_branch));
    b->child[0] = node;
    node = b;
  }
  return node;
}

static list_trie trie_add_leaf(list_branch *root, uint32_t shift, size_t off, char *leaf) {
  if (!root) {
    list_branch *top = agc_alloc_young(sizeof(list_branch));
    top->child[0] = leaf;
    return (list_trie){top, LIST_BITS};
  }
  if (off == (size_t)1 << (shift + LIST_BITS)) {
    list_branch *top = agc_alloc_young(sizeof(list_branch));
    top->child[0] = root;
    top->child[1] = branch_chain(shift, leaf);
    return (list_trie){top, shift + LIST_BITS};
  }
  list_branch *top = branch_copy(root);
  list_branch *dst = top;
  for (uint32_t s = shift; s > LIST_BITS; s -= LIST_BITS) {
    size_t slot = (off >> s) & LIST_MASK;
    list_branch *src = dst->child[slot];
    if (!src) {
      dst->child[slot] = branch_chain(s - LIST_BITS, leaf);
      return (list_trie){top, shift};
    }
    list_branch *copy = branch_copy(src);
    dst->child[slot] = copy;
    dst = copy;
  }
  dst->child[(off >> LIST_BITS) & LIST_MASK] = leaf;
  return (list_trie){top, shift};
}

static char *leaf_of(const agc_list *l, size_t k) {
  const list_branch *node = l->root;
  for (uint32_t s = l->shift; s > LIST_BITS; s -= LIST_BITS) node = node->child[((k << LIST_BITS) >> s) & LIST_MASK];
  return node->child[k & LIST_MASK];
}

/* The first `shared` leaves are leaves first, first + 1, ... of src, which has the same kind. The others are slices of
   slabs of less than SLAB_BYTES, and every branch is its own object: under conservative marking, a false pointer into
   a leaf keeps one slab of garbage alive, not a whole build. path[d] is the current branch of level d (0 holds
   leaves). */
static void trie_make(agc_list *l, size_t items, uint32_t kind, const agc_list *src, size_t first, size_t shared) {
  /* the bound of 16-byte items for every kind, checked before shift_for: a len above SIZE_MAX / 16 ends in the out-of-memory exit here (17.7) */
  (void)agc_size_mul(items, sizeof(agc_value));
  if (shared && !src) abort();
  size_t leaves = items >> LIST_BITS;
  size_t leaf_bytes = LIST_WIDTH * stride_of(kind);
  size_t per = slab_leaves(kind);
  uint32_t shift = shift_for(items);
  size_t depth = shift / LIST_BITS;
  list_branch *path[MAX_LEVELS];
  path[depth - 1] = agc_alloc_young(sizeof(list_branch));
  l->root = path[depth - 1];
  l->shift = shift;
  char *next = NULL, *end = NULL;
  for (size_t k = 0; k < leaves; k++) {
    for (size_t d = depth - 1; d-- > 0 && !(k & LIST_MASK);) {
      size_t bits = LIST_BITS * (d + 1);
      if (k & (((size_t)1 << bits) - 1)) continue;
      path[d] = agc_alloc_young(sizeof(list_branch));
      path[d + 1]->child[(k >> bits) & LIST_MASK] = path[d];
    }
    if (src && k < shared) {
      path[0]->child[k & LIST_MASK] = leaf_of(src, first + k);
      continue;
    }
    if (next == end) {
      size_t count = leaves - k < per ? leaves - k : per;
      next = items_alloc(kind, count * leaf_bytes);
      end = next + count * leaf_bytes;
    }
    path[0]->child[k & LIST_MASK] = next;
    next += leaf_bytes;
  }
}

static const char *list_chunk(const agc_list *l, size_t i, size_t *start, size_t *end) {
  size_t off = list_tail_off(l->len);
  if (i >= off) {
    *start = off;
    *end = l->len;
    return (const char *)l->tail;
  }
  const list_branch *node = l->root;
  for (uint32_t s = l->shift; s > LIST_BITS; s -= LIST_BITS) node = node->child[(i >> s) & LIST_MASK];
  *start = i & ~(size_t)LIST_MASK;
  *end = *start + LIST_WIDTH;
  return node->child[(i >> LIST_BITS) & LIST_MASK];
}

/* Points next and stop at the next slab of the trie, then at the tail. */
static void builder_advance(agc_list_builder *b) {
  size_t leaves = trie_items(b->n) >> LIST_BITS;
  size_t stride = stride_of(b->kind);
  if (b->leaf < leaves) {
    size_t per = slab_leaves(b->kind);
    size_t count = leaves - b->leaf < per ? leaves - b->leaf : per;
    b->next = leaf_of(b->out, b->leaf);
    b->stop = b->next + count * LIST_WIDTH * stride;
    b->leaf += count;
    return;
  }
  if (!b->after) abort();
  b->next = b->after;
  b->stop = b->after + (b->n - trie_items(b->n)) * stride;
  b->after = NULL;
}

static void builder_begin(agc_list_builder *b, size_t n, uint32_t kind, const agc_list *src, size_t first,
                          size_t shared) {
  size_t items = trie_items(n);
  agc_list *l = list_alloc(n, n - items, kind);
  if (items) trie_make(l, items, kind, src, first, shared);
  *b = (agc_list_builder){.out = l, .after = (char *)l->tail, .n = n, .kind = kind, .leaf = shared};
  builder_advance(b);
}

/* v has the builder's kind, or the builder is of agc_values */
static void builder_push(agc_list_builder *b, agc_value v) {
  if (b->next == b->stop) builder_advance(b);
  item_put(b->kind, b->next, v);
  b->next += stride_of(b->kind);
}

static void builder_put(agc_list_builder *b, const char *src, size_t bytes) {
  while (bytes) {
    if (b->next == b->stop) builder_advance(b);
    size_t room = (size_t)(b->stop - b->next);
    size_t part = room < bytes ? room : bytes;
    memcpy(b->next, src, part);
    b->next += part;
    src += part;
    bytes -= part;
  }
}

static void builder_copy(agc_list_builder *b, const agc_list *src, size_t from, size_t count) {
  size_t start, end;
  size_t stride = stride_of(src->kind);
  size_t stop = from + count;
  for (size_t i = from; i < stop; i = end) {
    const char *chunk = list_chunk(src, i, &start, &end);
    if (end > stop) end = stop;
    builder_put(b, chunk + (i - start) * stride, (end - i) * stride);
  }
}

static void builder_replay(agc_list_builder *wide, const agc_list *src, size_t count) {
  agc_list_cursor cursor;
  agc_value v;
  agc_list_cursor_begin(&cursor, src, 0);
  for (size_t k = 0; k < count && agc_list_cursor_next(&cursor, &v); k++) builder_push(wide, v);
}

/* The items written so far are the first `done` of the half-built list: the slabs, then the tail. A numeric builder
   shares no leaves, so its slab starts at a multiple of slab_leaves(kind) leaves (511 for Float32, 255 for Int and
   Float). */
static size_t builder_done(const agc_list_builder *b) {
  size_t slab = (b->leaf - 1) / slab_leaves(b->kind) * slab_leaves(b->kind);
  size_t stride = stride_of(b->kind);
  return b->after ? slab * LIST_WIDTH + (size_t)(b->next - leaf_of(b->out, slab)) / stride
                  : trie_items(b->n) + (size_t)(b->next - (char *)b->out->tail) / stride;
}

/* The same items in a new list of KIND. */
static void builder_again(agc_list_builder *b, uint32_t kind) {
  agc_list_builder again;
  builder_begin(&again, b->n, kind, NULL, 0, 0);
  builder_replay(&again, b->out, builder_done(b));
  *b = again;
}

static void builder_demote(agc_list_builder *b) { builder_again(b, 0); }

static agc_list *list_wide(const agc_list *l) {
  agc_list_builder b;
  builder_begin(&b, l->len, 0, NULL, 0, 0);
  builder_replay(&b, l, l->len);
  return agc_list_builder_finish(&b);
}

static agc_list *join_small(const agc_list *a, const agc_list *b) {
  uint32_t kind = a->kind;
  size_t stride = stride_of(kind);
  size_t off = list_tail_off(a->len);
  size_t tail = a->len - off;
  size_t room = LIST_WIDTH - tail;
  size_t len = agc_size_add(a->len, b->len);
  if (b->len <= room) {
    agc_list *r = list_alloc(len, tail + b->len, kind);
    r->root = a->root;
    r->shift = a->shift;
    memcpy(r->tail, a->tail, tail * stride);
    memcpy((char *)r->tail + tail * stride, b->tail, b->len * stride);
    return r;
  }
  char *leaf = leaf_copy(kind, (const char *)a->tail, tail);
  memcpy(leaf + tail * stride, b->tail, room * stride);
  list_trie t = trie_add_leaf(a->root, a->shift, off, leaf);
  agc_list *r = list_alloc(len, b->len - room, kind);
  r->root = t.root;
  r->shift = t.shift;
  memcpy(r->tail, (const char *)b->tail + room * stride, (b->len - room) * stride);
  return r;
}

static agc_list *join_wide(const agc_list *a, const agc_list *b) {
  agc_list_builder out;
  builder_begin(&out, agc_size_add(a->len, b->len), 0, NULL, 0, 0);
  builder_replay(&out, a, a->len);
  builder_replay(&out, b, b->len);
  return agc_list_builder_finish(&out);
}

static void copy_reversed(char *dst, const char *end, size_t count, uint32_t kind) {
  const size_t half = sizeof(uint32_t), word = sizeof(uint64_t), value = sizeof(agc_value);
  if (kind == AGC_T_FLOAT32) {
    for (size_t k = 0; k < count; k++) memcpy(dst + k * half, end - (k + 1) * half, half);
  } else if (kind) {
    for (size_t k = 0; k < count; k++) memcpy(dst + k * word, end - (k + 1) * word, word);
  } else {
    for (size_t k = 0; k < count; k++) memcpy(dst + k * value, end - (k + 1) * value, value);
  }
}

agc_value agc_list_trie_get(const agc_list *l, size_t i) {
  const list_branch *node = l->root;
  for (uint32_t s = l->shift; s > LIST_BITS; s -= LIST_BITS) node = node->child[(i >> s) & LIST_MASK];
  return list_item(l->kind, node->child[(i >> LIST_BITS) & LIST_MASK], i & LIST_MASK);
}

agc_value agc_list_item_narrow(const char *items, size_t k) {
  uint32_t word;
  memcpy(&word, items + k * sizeof word, sizeof word);
  return agc_word_float32(word);
}

void agc_list_builder_push_narrow(agc_list_builder *b, agc_value v) {
  uint32_t word = agc_float32_word(v);
  memcpy(b->next, &word, sizeof word);
  b->next += sizeof word;
}

agc_value agc_list_narrow_get(const agc_list *l, size_t i) {
  size_t off = list_tail_off(l->len);
  const char *items = (const char *)l->tail;
  if (i < off) {
    const list_branch *node = l->root;
    for (uint32_t s = l->shift; s > LIST_BITS; s -= LIST_BITS) node = node->child[(i >> s) & LIST_MASK];
    items = node->child[(i >> LIST_BITS) & LIST_MASK];
    off = i & ~(size_t)LIST_MASK;
  }
  return agc_list_item_narrow(items, i - off);
}

size_t agc_list_len(const agc_list *l) { return list_len(l); }

agc_value agc_list_get(const agc_list *l, size_t i) { return list_get(l, i); }

uint32_t agc_list_kind(const agc_list *l) { return l->kind; }

void agc_list_builder_sized(agc_list_builder *b, size_t n) {
  *b = (agc_list_builder){.n = n};
  if (!n) builder_begin(b, 0, 0, NULL, 0, 0);
}

void agc_list_builder_more(agc_list_builder *b, agc_value v) {
  if (!b->out)
    builder_begin(b, b->n, kind_of(v), NULL, 0, 0);
  else if (b->kind && v.tag != b->kind)
    builder_demote(b);
  builder_push(b, v);
}

/* A builder makes its list before the items. No evacuation follows a list that is not in the task's chunks (made
   before the task took one, or built again outside them by agc_list_builder_evac), so what it holds in the chunks
   leaves them here (agc_list_evac_inside). */
agc_list *agc_list_builder_finish(agc_list_builder *b) {
  if (!b->out || b->after || b->next != b->stop) abort();
  if (__builtin_expect(agc_young_on, 0) && agc_young_outside(b->out)) agc_young_escape_list(b->out);
  return b->out;
}

agc_list *agc_list_of_bytes(const uint8_t *data, size_t n) {
  agc_list_builder b;
  agc_list_builder_sized(&b, n);
  for (size_t k = 0; k < n; k++) agc_list_builder_push(&b, agc_int(data[k]));
  return agc_list_builder_finish(&b);
}

_Static_assert(sizeof(float) == sizeof(uint32_t), "a Float32 leaf holds the 4 bytes of a C float");

agc_list *agc_list_of_float32(const float *data, size_t n) {
  agc_list_builder b;
  if (!n) {
    agc_list_builder_sized(&b, 0);
    return agc_list_builder_finish(&b);
  }
  builder_begin(&b, n, AGC_T_FLOAT32, NULL, 0, 0);
  builder_put(&b, (const char *)data, agc_size_mul(n, sizeof(float)));
  return agc_list_builder_finish(&b);
}

agc_list *agc_list_from_array(const agc_value *items, size_t n) {
  agc_list_builder b;
  uint32_t kind = n ? kind_of(items[0]) : 0;
  if (kind) {
    builder_begin(&b, n, kind, NULL, 0, 0);
    size_t k = 0;
    while (k < n && items[k].tag == kind) agc_list_builder_push(&b, items[k++]);
    if (k == n) return agc_list_builder_finish(&b);
  }
  builder_begin(&b, n, 0, NULL, 0, 0);
  builder_put(&b, (const char *)items, n * sizeof(agc_value));
  return agc_list_builder_finish(&b);
}

void agc_list_to_array(const agc_list *l, agc_value *out) {
  agc_list_cursor cursor;
  agc_list_cursor_begin(&cursor, l, 0);
  size_t k = 0;
  while (agc_list_cursor_next(&cursor, out + k)) k++;
}

void agc_list_cursor_begin(agc_list_cursor *c, const agc_list *l, size_t at) {
  if (at > l->len) abort();
  c->list = l;
  c->index = at;
  c->start = 0;
  c->end = 0;
  c->chunk = NULL;
  c->kind = l->kind;
}

bool agc_list_cursor_fill(agc_list_cursor *c) {
  if (c->index >= c->list->len) return false;
  c->chunk = list_chunk(c->list, c->index, &c->start, &c->end);
  return true;
}

agc_list *agc_list_append(const agc_list *l, agc_value v) {
  uint32_t kind = l->len ? l->kind : kind_of(v);
  if (kind && v.tag != kind) {
    l = list_wide(l);
    kind = 0;
  }
  size_t stride = stride_of(kind);
  size_t len = agc_size_add(l->len, 1);
  size_t off = trie_items(l->len);
  size_t tail = l->len - off;
  if (tail < LIST_WIDTH) {
    agc_list *r = list_alloc(len, tail + 1, kind);
    r->root = l->root;
    r->shift = l->shift;
    memcpy(r->tail, l->tail, tail * stride);
    item_put(kind, (char *)r->tail + tail * stride, v);
    return r;
  }
  list_trie t = trie_add_leaf(l->root, l->shift, off, leaf_copy(kind, (const char *)l->tail, LIST_WIDTH));
  agc_list *r = list_alloc(len, 1, kind);
  r->root = t.root;
  r->shift = t.shift;
  item_put(kind, (char *)r->tail, v);
  return r;
}

agc_list *agc_list_set(const agc_list *l, size_t i, agc_value v) {
  if (i >= l->len) abort();
  if (l->kind && v.tag != l->kind) l = list_wide(l);
  uint32_t kind = l->kind;
  size_t stride = stride_of(kind);
  size_t off = list_tail_off(l->len);
  size_t tail = l->len - off;
  agc_list *r = list_alloc(l->len, tail, kind);
  r->root = l->root;
  r->shift = l->shift;
  memcpy(r->tail, l->tail, tail * stride);
  if (i >= off) {
    item_put(kind, (char *)r->tail + (i - off) * stride, v);
    return r;
  }
  list_branch *dst = branch_copy(l->root);
  r->root = dst;
  for (uint32_t s = l->shift; s > LIST_BITS; s -= LIST_BITS) {
    size_t slot = (i >> s) & LIST_MASK;
    list_branch *copy = branch_copy(dst->child[slot]);
    dst->child[slot] = copy;
    dst = copy;
  }
  size_t slot = (i >> LIST_BITS) & LIST_MASK;
  char *leaf = leaf_copy(kind, dst->child[slot], LIST_WIDTH);
  item_put(kind, leaf + (i & LIST_MASK) * stride, v);
  dst->child[slot] = leaf;
  return r;
}

agc_list *agc_list_repeat(agc_value v, size_t n) {
  /* the bound trie_make has, checked before shift_for (17.7) */
  (void)agc_size_mul(n, sizeof(agc_value));
  uint32_t kind = kind_of(v);
  size_t stride = stride_of(kind);
  size_t items = trie_items(n);
  agc_list *l = list_alloc(n, n - items, kind);
  for (size_t k = 0; k < n - items; k++) item_put(kind, (char *)l->tail + k * stride, v);
  if (!items) return l;
  char *leaf = items_alloc(kind, LIST_WIDTH * stride);
  for (size_t k = 0; k < LIST_WIDTH; k++) item_put(kind, leaf + k * stride, v);
  uint32_t shift = shift_for(items);
  void *full = leaf;
  void *last = leaf;
  size_t count = items >> LIST_BITS;
  for (uint32_t s = LIST_BITS; s <= shift; s += LIST_BITS) {
    size_t used = ((count - 1) & LIST_MASK) + 1;
    list_branch *f = agc_alloc_young(sizeof(list_branch));
    list_branch *e = agc_alloc_young(sizeof(list_branch));
    for (size_t k = 0; k < LIST_WIDTH; k++) f->child[k] = full;
    for (size_t k = 0; k + 1 < used; k++) e->child[k] = full;
    e->child[used - 1] = last;
    full = f;
    last = e;
    count = (count + LIST_MASK) >> LIST_BITS;
  }
  l->root = last;
  l->shift = shift;
  return l;
}

agc_list *agc_list_slice(const agc_list *l, size_t from, size_t count) {
  if (from > l->len || count > l->len - from) abort();
  if (from == 0 && count == l->len) return (agc_list *)l;
  size_t off = trie_items(l->len);
  if (from == 0 && count > off) {
    agc_list *r = list_alloc(count, count - off, l->kind);
    r->root = l->root;
    r->shift = l->shift;
    memcpy(r->tail, l->tail, (count - off) * stride_of(l->kind));
    return r;
  }
  agc_list_builder b;
  size_t shared = (from & LIST_MASK) == 0 && count >= l->len / 2 ? trie_items(count) >> LIST_BITS : 0;
  builder_begin(&b, count, l->kind, l, from >> LIST_BITS, shared);
  builder_copy(&b, l, from + shared * LIST_WIDTH, count - shared * LIST_WIDTH);
  return agc_list_builder_finish(&b);
}

agc_list *agc_list_reverse(const agc_list *l) {
  agc_list_builder b;
  size_t start, end;
  size_t stride = stride_of(l->kind);
  builder_begin(&b, l->len, l->kind, NULL, 0, 0);
  for (size_t high = l->len; high > 0; high = start) {
    const char *chunk = list_chunk(l, high - 1, &start, &end);
    for (size_t i = high; i > start;) {
      if (b.next == b.stop) builder_advance(&b);
      size_t room = (size_t)(b.stop - b.next) / stride;
      size_t part = room < i - start ? room : i - start;
      copy_reversed(b.next, chunk + (i - start) * stride, part, l->kind);
      b.next += part * stride;
      i -= part;
    }
  }
  return agc_list_builder_finish(&b);
}

agc_list *agc_list_concat(const agc_list *a, const agc_list *b) {
  if (b->len == 0) return (agc_list *)a;
  if (a->len == 0) return (agc_list *)b;
  if (a->kind != b->kind) return join_wide(a, b);
  if (b->len <= LIST_WIDTH) return join_small(a, b);
  agc_list_builder out;
  size_t shared = trie_items(a->len) >> LIST_BITS;
  builder_begin(&out, agc_size_add(a->len, b->len), a->kind, a, 0, shared);
  builder_copy(&out, a, shared * LIST_WIDTH, a->len - shared * LIST_WIDTH);
  builder_copy(&out, b, 0, b->len);
  return agc_list_builder_finish(&out);
}

static size_t tail_items(const agc_list *l) { return l->len ? ((l->len - 1) & LIST_MASK) + 1 : 0; }

void agc_list_evac(agc_evac *e, agc_list **slot) {
  const agc_list *l = *slot;
  if (!agc_evac_young(e, l)) return;
  *slot = agc_evac_copy(e, l, sizeof(agc_list) + tail_items(l) * stride_of(l->kind), false, AGC_EVAC_LIST, 0);
}

static bool holds_young(const agc_evac *e, const agc_value *items) {
  for (size_t k = 0; k < LIST_WIDTH; k++) {
    switch (items[k].tag) {
      case AGC_T_STRING: case AGC_T_BYTES: case AGC_T_RANGE: case AGC_T_RESULT: case AGC_T_STRUCT: case AGC_T_ENUM:
      case AGC_T_FN: case AGC_T_LIST: case AGC_T_MAP: case AGC_T_SET: case AGC_T_JSON:
        if (agc_evac_young(e, items[k].as.p)) return true;
        break;
      default: break;
    }
  }
  return false;
}

/* A branch at SHIFT holds branches at SHIFT - LIST_BITS, or leaves at LIST_BITS. AUX carries the shift and the kind.
   A leaf in a collector slab (a big build) is copied too when it holds young values, so it does not keep their chunks;
   the slab itself may be shared, so it is never written. */
static void evac_node(agc_evac *e, void **slot, uint32_t shift, uint32_t kind) {
  if (!agc_evac_young(e, *slot)) {
    if (!shift && !kind && holds_young(e, *slot))
      *slot = agc_evac_copy(e, *slot, LIST_WIDTH * sizeof(agc_value), false, AGC_EVAC_LEAF, 0);
    return;
  }
  if (shift)
    *slot = agc_evac_copy(e, *slot, sizeof(list_branch), false, AGC_EVAC_BRANCH, shift << 8 | kind);
  else
    *slot = agc_evac_copy(e, *slot, LIST_WIDTH * stride_of(kind), kind != 0, AGC_EVAC_LEAF, 0);
}

void agc_list_evac_scan(agc_evac *e, agc_evac_kind kind, void *object, uint32_t aux) {
  if (kind == AGC_EVAC_LIST) {
    agc_list *l = object;
    if (!l->kind)
      for (size_t k = 0; k < tail_items(l); k++) agc_evac_value(e, &l->tail[k]);
    if (l->root) evac_node(e, (void **)&l->root, l->shift, l->kind);
  } else if (kind == AGC_EVAC_BRANCH) {
    list_branch *b = object;
    for (size_t k = 0; k < LIST_WIDTH; k++)
      if (b->child[k]) evac_node(e, &b->child[k], (aux >> 8) - LIST_BITS, aux & 0xff);
  } else {
    agc_value *items = object;
    for (size_t k = 0; k < LIST_WIDTH; k++) agc_evac_value(e, &items[k]);
  }
}

/* A branch outside the chunks is one of the list's own, made with it: its leaves may hold young items. */
static void evac_inside(agc_evac *e, void **slot, uint32_t shift, uint32_t kind) { // NOLINT(misc-no-recursion)
  if (!shift || agc_evac_young(e, *slot)) {
    evac_node(e, slot, shift, kind);
    return;
  }
  list_branch *b = *slot;
  for (size_t k = 0; k < LIST_WIDTH; k++)
    if (b->child[k]) evac_inside(e, &b->child[k], shift - LIST_BITS, kind);
}

void agc_list_evac_inside(agc_evac *e, agc_list *l) {
  if (!l->kind)
    for (size_t k = 0; k < tail_items(l); k++) agc_evac_value(e, &l->tail[k]);
  if (l->root) evac_inside(e, (void **)&l->root, l->shift, l->kind);
}

void agc_list_cursor_evac(agc_evac *e, agc_list_cursor *c) {
  if (!c->list || !agc_evac_young(e, c->list)) return;
  agc_list_evac(e, (agc_list **)&c->list);
  c->start = c->end = 0;
  c->chunk = NULL;
}

/* The items the builder has written since the last evacuation: the earlier ones point at copies already. Only the
   builders of native frames get here, which share no leaves (agc_list_builder_sized), so their slabs of
   slab_leaves(kind) leaves start at leaf 0 (builder_advance) and the slab of the last leaf taken holds `next`. */
void agc_list_builder_evac(agc_evac *e, agc_list_builder *b) {
  if (!b->out) return;
  /* A list in the window, made whole when the builder began, is built again in the collector: no task's young space
     is the thread's during an evacuation. */
  if (agc_evac_young(e, b->out)) {
    size_t evacuated = b->evacuated;
    builder_again(b, b->kind);
    b->evacuated = evacuated;
  }
  if (b->kind) return;
  size_t items = trie_items(b->n), done = builder_done(b);
  for (size_t k = b->evacuated; k < done; k++) {
    agc_value *slot = k < items ? (agc_value *)(void *)leaf_of(b->out, k >> LIST_BITS) + (k & LIST_MASK)
                                : &b->out->tail[k - items];
    agc_evac_value(e, slot);
  }
  b->evacuated = done;
}
