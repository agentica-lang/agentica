/*
 * The opening of a library of kernels (vm/agentica_aot.h, "Loading"), by the system's loader, and of the image of one
 * (vm/aot_image.c), in pages like those of the JIT's code; and the hash that ties its kernels to functions of the
 * program. Driver, not a layer: it joins the adapters of the libraries and of the hashes to vm/aot.c, which checks the
 * table. Design: docs/vm/05-values-execution-builtins.md §6.5.
 */
#include "aot.h"
#include "aot_map.h"
#include "digest.h"
#include "ffi_os.h"
#include "services.h"

#include <stdio.h>
#include <string.h>

#ifndef AGC_VERSION
#error "AGC_VERSION must be defined"
#endif

/* What a hash gets, gathered so that a number is no call of the library. */
typedef struct {
  agc_sha256_stream *hash;
  bool done;
  size_t used;
  uint8_t bytes[1024];
} feed;

/* The functions of the hash in their order, and the place there of each function of the program, from 1. */
typedef struct {
  uint32_t *order, *places;
  uint32_t count;
} reached;

static void flush(feed *to) {
  to->done = to->done && agc_sha256_update(to->hash, to->bytes, to->used);
  to->used = 0;
}

static void add_number(feed *to, uint32_t number) {
  if (to->used + 4 > sizeof to->bytes) flush(to);
  for (uint32_t k = 0; k < 4; k++) to->bytes[to->used++] = (uint8_t)(number >> (8 * k));
}

static void add_text(feed *to, const char *text, size_t size) {
  add_number(to, (uint32_t)size);
  flush(to);
  to->done = to->done && agc_sha256_update(to->hash, (const uint8_t *)text, size);
}

/* The name as `Types.display_name` gives it: without the `@N::` of its module. */
static const uint8_t *display_name(const agc_string *name, size_t *size) {
  const uint8_t *text = (const uint8_t *)name->data;
  size_t at = name->bytes && text[0] == '@' ? 1 : 0;
  while (at && at < name->bytes && text[at] >= '0' && text[at] <= '9') at++;
  at = at < 2 || name->bytes - at < 2 || text[at] != ':' || text[at + 1] != ':' ? 0 : at + 2;
  *size = name->bytes - at;
  return text + at;
}

/* The hash of agc_aot_key.name. */
static uint32_t name_hash(const agc_string *name) {
  size_t size;
  const uint8_t *text = display_name(name, &size);
  uint32_t hash = 0;
  for (size_t k = 0; k < size; k++) hash = hash * 16777619u + text[k];
  return hash;
}

static uint32_t place_of(reached *seen, uint32_t function) {
  if (!seen->places[function]) {
    seen->order[seen->count++] = function;
    seen->places[function] = seen->count;
  }
  return seen->places[function];
}

static void add_function(feed *to, const agc_program *p, const agc_function *f, reached *seen) {
  add_number(to, f->params);
  add_number(to, f->registers);
  add_number(to, f->count);
  for (uint32_t k = 0; k < f->count; k++) {
    agc_instr in = f->code[k];
    uint32_t op = agc_plain_op(in.op), operand = (uint32_t)in.b | (uint32_t)in.c << 16;
    add_number(to, op);
    add_number(to, in.a);
    if (op == AGC_OP_CONST) {
      agc_value v = p->constants[operand];
      uint64_t word = v.tag == AGC_T_VOID ? 0 : v.tag == AGC_T_BOOL ? v.as.b : agc_value_word(v);
      add_number(to, v.tag);
      add_number(to, (uint32_t)word);
      add_number(to, (uint32_t)(word >> 32));
    } else if (op == AGC_OP_CALL_BUILTIN) {
      add_text(to, p->builtins[operand]->name, strlen(p->builtins[operand]->name));
    } else if ((op == AGC_OP_CALL || op == AGC_OP_TAIL_CALL) && p->functions[operand].prelude) {
      add_number(to, 0);
      size_t size;
      const uint8_t *name = display_name(p->functions[operand].name, &size);
      add_text(to, (const char *)name, size);
    } else if (op == AGC_OP_CALL || op == AGC_OP_TAIL_CALL) {
      add_number(to, place_of(seen, operand));
    } else {
      add_number(to, operand);
    }
  }
}

/* The hash of agc_aot_library.code for kernels of the COUNT functions at FUNCTIONS. Each function is read once. */
static bool code_of(const agc_program *p, const uint32_t *functions, uint32_t count, uint8_t out[AGC_AOT_CODE]) {
  size_t size = agc_size_mul((size_t)p->function_count + 1, sizeof(uint32_t));
  reached seen = {.order = agc_alloc_atomic(size), .places = agc_alloc_atomic(size)};
  memset(seen.places, 0, size);
  feed to = {.hash = agc_sha256_begin()};
  to.done = to.hash != NULL;
  add_text(&to, AGC_VERSION, sizeof AGC_VERSION - 1);
  add_number(&to, count);
  for (uint32_t k = 0; k < count; k++) place_of(&seen, functions[k]);
  for (uint32_t k = 0; k < seen.count; k++) add_function(&to, p, &p->functions[seen.order[k]], &seen);
  flush(&to);
  bool done = to.done && agc_sha256_final(to.hash, out);
  agc_sha256_free(to.hash);
  return done;
}

/* The functions that the COUNT keys name, rising; NULL when one names none. */
static uint32_t *functions_of(const agc_program *p, const agc_aot_key *keys, uint32_t count) {
  uint32_t *functions = agc_alloc_atomic(agc_size_mul((size_t)count + 1, sizeof *functions)), next = 0;
  for (uint32_t j = 0; j < count; j++) {
    uint32_t left = keys[j].skipped;
    while (next < p->function_count && (name_hash(p->functions[next].name) != keys[j].name || left--)) next++;
    if (next == p->function_count || next == p->entry || p->functions[next].prelude) return NULL;
    functions[j] = next++;
  }
  return functions;
}

static uint32_t *fitting(const agc_program *program, const agc_aot_library *library, const agc_aot_key *keys,
                         char *why) {
  uint32_t *functions = functions_of(program, keys, library->count);
  uint8_t code[AGC_AOT_CODE];
  if (functions && code_of(program, functions, library->count, code) && !memcmp(code, library->code, sizeof code))
    return functions;
  snprintf(why, AGC_AOT_WHY, "it is of another program or release");
  return NULL;
}

static agc_aot *fill_from(const agc_program *program, const uint32_t *functions, uint32_t count,
                          const void *code, const agc_trace *trace, char *why) {
  agc_aot_fill *fill;
  memcpy(&fill, &code, sizeof fill);
  return agc_aot_new(program, functions, count, fill, trace, why);
}

agc_aot *agc_aot_open(const agc_program *program, const char *path, const agc_trace *trace, char *why) {
  if (!agc_aot_whole(path)) {
    snprintf(why, AGC_AOT_WHY, "it is not a whole library");
    return NULL;
  }
  /* A library that is then refused stays open: nothing closes one that agc_ffi_symbol opened. */
  const agc_aot_library *library = agc_ffi_symbol(path, "agentica_aot", why, AGC_AOT_WHY);
  if (!library || !agc_aot_fits(program, library, why)) return NULL;
  const uint32_t *functions = fitting(program, library, library->keys, why);
  if (!functions) return NULL;
  const void *found = agc_ffi_symbol(path, "agentica_aot_fill", why, AGC_AOT_WHY);
  return found ? fill_from(program, functions, library->count, found, trace, why) : NULL;
}

#ifdef __aarch64__
#define CODE_ALIGNMENT 4
#else
#define CODE_ALIGNMENT 1
#endif

agc_aot *agc_aot_open_image(const agc_program *program, const uint8_t *image, size_t size, const agc_trace *trace,
                            char *why) {
  agc_aot_image_head head = {0};
  agc_aot_library library;
  if (size >= sizeof head) memcpy(&head, image, sizeof head);
  if (head.size < sizeof library || head.size != size - sizeof head || head.library > head.size - sizeof library ||
      head.fill >= head.size || head.fill % CODE_ALIGNMENT) {
    snprintf(why, AGC_AOT_WHY, "its table or its code is outside of it");
    return NULL;
  }
  image += sizeof head;
  memcpy(&library, image + head.library, sizeof library);
  if (!agc_aot_fits(program, &library, why)) return NULL;
  size_t keys_at = head.library + sizeof library, keys_size = agc_size_mul(library.count, sizeof(agc_aot_key));
  if (keys_size > head.size - keys_at) {
    snprintf(why, AGC_AOT_WHY, "its keys are outside of it");
    return NULL;
  }
  agc_aot_key *keys = agc_alloc_atomic(keys_size + 1);
  memcpy(keys, image + keys_at, keys_size);
  const uint32_t *functions = fitting(program, &library, keys, why);
  if (!functions) return NULL;
  size_t page = agc_jit_mem_page(), mapped = (head.size + page - 1) / page * page;
  uint8_t *pages = agc_jit_mem_reserve(mapped);
  bool sealed = false;
  if (pages && agc_jit_mem_open(pages, mapped)) {
    memcpy(pages, image, head.size);
    sealed = agc_jit_mem_seal(pages, mapped);
  }
  agc_aot *aot = NULL;
  if (sealed)
    aot = fill_from(program, functions, library.count, pages + head.fill, trace, why);
  else
    snprintf(why, AGC_AOT_WHY, "the system gives no executable memory");
  if (pages && !aot) agc_jit_mem_unmap(pages, mapped);
  return aot;
}
