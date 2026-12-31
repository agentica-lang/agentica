/*
 * The opening of a library of kernels (vm/agentica_aot.h, "Loading"), by the system's loader, and of the image of one
 * (vm/aot_image.c), in pages like those of the JIT's code; and the hash of the .agcb file that ties both to their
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

static size_t u32_at(const uint8_t *data, size_t at) {
  return (size_t)data[at] | (size_t)data[at + 1] << 8 | (size_t)data[at + 2] << 16 | (size_t)data[at + 3] << 24;
}

/* The SHA-256 of a file that agc_load took, without its sources and spans (docs/vm/18-bytecode-format.md §18.3): the
   loader has checked the counts and lengths read here. */
static bool fingerprint(const uint8_t *data, size_t n, uint8_t out[AGC_AOT_FINGERPRINT]) {
  size_t header = 12 + u32_at(data, 8), at = header + 4;
  for (size_t k = 2 * u32_at(data, header); k > 0; k--) at += 4 + u32_at(data, at);
  at += 4 + 20 * u32_at(data, at);
  agc_sha256_stream *hash = agc_sha256_begin();
  bool done = hash && agc_sha256_update(hash, data, header) && agc_sha256_update(hash, data + at, n - at) &&
              agc_sha256_final(hash, out);
  agc_sha256_free(hash);
  return done;
}

static bool fits(const agc_program *program, const uint8_t *bytecode, size_t n, const agc_aot_library *library,
                 char *why) {
  uint8_t own[AGC_AOT_FINGERPRINT];
  if (fingerprint(bytecode, n, own)) return agc_aot_fits(program, library, own, why);
  snprintf(why, AGC_AOT_WHY, "no SHA-256 of the program");
  return false;
}

static agc_aot *fill_from(const agc_program *program, uint32_t count, const void *code, const agc_trace *trace,
                          char *why) {
  agc_aot_fill *fill;
  memcpy(&fill, &code, sizeof fill);
  return agc_aot_new(program, count, fill, trace, why);
}

agc_aot *agc_aot_open(const agc_program *program, const uint8_t *bytecode, size_t n, const char *path,
                      const agc_trace *trace, char *why) {
  if (!agc_aot_whole(path)) {
    snprintf(why, AGC_AOT_WHY, "it is not a whole library");
    return NULL;
  }
  /* A library that is then refused stays open: nothing closes one that agc_ffi_symbol opened. */
  const agc_aot_library *library = agc_ffi_symbol(path, "agentica_aot", why, AGC_AOT_WHY);
  if (!library || !fits(program, bytecode, n, library, why)) return NULL;
  const void *found = agc_ffi_symbol(path, "agentica_aot_fill", why, AGC_AOT_WHY);
  return found ? fill_from(program, library->count, found, trace, why) : NULL;
}

#ifdef __aarch64__
#define CODE_ALIGNMENT 4
#else
#define CODE_ALIGNMENT 1
#endif

agc_aot *agc_aot_open_image(const agc_program *program, const uint8_t *bytecode, size_t n, const uint8_t *image,
                            size_t size, const agc_trace *trace, char *why) {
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
  if (!fits(program, bytecode, n, &library, why)) return NULL;
  size_t page = agc_jit_mem_page(), mapped = (head.size + page - 1) / page * page;
  uint8_t *pages = agc_jit_mem_reserve(mapped);
  bool sealed = false;
  if (pages && agc_jit_mem_open(pages, mapped)) {
    memcpy(pages, image, head.size);
    sealed = agc_jit_mem_seal(pages, mapped);
  }
  agc_aot *aot = NULL;
  if (sealed)
    aot = fill_from(program, library.count, pages + head.fill, trace, why);
  else
    snprintf(why, AGC_AOT_WHY, "the system gives no executable memory");
  if (pages && !aot) agc_jit_mem_unmap(pages, mapped);
  return aot;
}
