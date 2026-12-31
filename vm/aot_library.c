/*
 * The opening of a library of kernels (vm/agentica_aot.h, "Loading"), by the system's loader, and of the image of one
 * (vm/aot_image.c), in pages like those of the JIT's code; and the hashes that tie its kernels to functions of the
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

/* The functions of one hash in their order, and the place there of each function of the program, from 1. */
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
static void add_name(feed *to, const agc_string *name) {
  size_t at = name->bytes && name->data[0] == '@' ? 1 : 0;
  while (at && at < name->bytes && name->data[at] >= '0' && name->data[at] <= '9') at++;
  if (at < 2 || name->bytes - at < 2 || name->data[at] != ':' || name->data[at + 1] != ':')
    at = 0;
  else
    at += 2;
  add_text(to, name->data + at, name->bytes - at);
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
      add_name(to, p->functions[operand].name);
    } else if (op == AGC_OP_CALL || op == AGC_OP_TAIL_CALL) {
      add_number(to, place_of(seen, operand));
    } else {
      add_number(to, operand);
    }
  }
}

/* The hash of agc_aot_key.code for FUNCTION. SEEN has room for every function, with all places 0, and is so after. */
static bool code_of(const agc_program *p, uint32_t function, reached *seen, uint8_t out[AGC_AOT_CODE]) {
  feed to = {.hash = agc_sha256_begin()};
  to.done = to.hash != NULL;
  add_text(&to, AGC_VERSION, sizeof AGC_VERSION - 1);
  add_name(&to, p->functions[function].name);
  seen->count = 0;
  place_of(seen, function);
  for (uint32_t k = 0; k < seen->count; k++) {
    add_function(&to, p, &p->functions[seen->order[k]], seen);
  }
  for (uint32_t k = 0; k < seen->count; k++) seen->places[seen->order[k]] = 0;
  flush(&to);
  bool done = to.done && agc_sha256_final(to.hash, out);
  agc_sha256_free(to.hash);
  return done;
}

/* The function of each of the COUNT keys, rising; NULL when one has none. */
static uint32_t *functions_of(const agc_program *p, const agc_aot_key *keys, uint32_t count) {
  size_t size = agc_size_mul((size_t)p->function_count + 1, sizeof(uint32_t));
  reached seen = {.order = agc_alloc_atomic(size), .places = agc_alloc_atomic(size)};
  uint32_t *functions = agc_alloc_atomic(size), next = 0;
  memset(seen.places, 0, size);
  for (uint32_t j = 0; j < count; j++) {
    bool found = false;
    for (; next < p->function_count && !found; next++) {
      const agc_function *f = &p->functions[next];
      uint8_t code[AGC_AOT_CODE];
      if (next == p->entry || f->prelude || f->params != keys[j].params || f->registers != keys[j].registers ||
          f->count != keys[j].instructions || !code_of(p, next, &seen, code))
        continue;
      found = memcmp(code, keys[j].code, sizeof code) == 0;
      functions[j] = next;
    }
    if (!found) return NULL;
  }
  return functions;
}

static uint32_t *fitting(const agc_program *program, const agc_aot_key *keys, uint32_t count, char *why) {
  uint32_t *functions = functions_of(program, keys, count);
  if (!functions) snprintf(why, AGC_AOT_WHY, "it is of another program or release");
  return functions;
}

static agc_aot *fill_from(const agc_program *program, const agc_aot_key *keys, const uint32_t *functions,
                          uint32_t count, const void *code, const agc_trace *trace, char *why) {
  agc_aot_fill *fill;
  memcpy(&fill, &code, sizeof fill);
  return agc_aot_new(program, keys, functions, count, fill, trace, why);
}

agc_aot *agc_aot_open(const agc_program *program, const char *path, const agc_trace *trace, char *why) {
  if (!agc_aot_whole(path)) {
    snprintf(why, AGC_AOT_WHY, "it is not a whole library");
    return NULL;
  }
  /* A library that is then refused stays open: nothing closes one that agc_ffi_symbol opened. */
  const agc_aot_library *library = agc_ffi_symbol(path, "agentica_aot", why, AGC_AOT_WHY);
  if (!library || !agc_aot_fits(program, library, why)) return NULL;
  const uint32_t *functions = fitting(program, library->keys, library->count, why);
  if (!functions) return NULL;
  const void *found = agc_ffi_symbol(path, "agentica_aot_fill", why, AGC_AOT_WHY);
  return found ? fill_from(program, library->keys, functions, library->count, found, trace, why) : NULL;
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
  const uint32_t *functions = fitting(program, keys, library.count, why);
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
    aot = fill_from(program, keys, functions, library.count, pages + head.fill, trace, why);
  else
    snprintf(why, AGC_AOT_WHY, "the system gives no executable memory");
  if (pages && !aot) agc_jit_mem_unmap(pages, mapped);
  return aot;
}
