/*
 * The opening of a library of kernels (vm/agentica_aot.h, "Loading"): the system's loader, and the hash of the .agcb
 * file that ties the library to its program. Driver, not a layer: it joins the adapters of the libraries and of the
 * hashes to vm/aot.c, which checks the table. Design: docs/vm/05-values-execution-builtins.md §6.5.
 */
#include "aot.h"
#include "digest.h"
#include "ffi_os.h"

#include <stdio.h>
#include <string.h>
#ifdef __ELF__
#include <link.h>
#endif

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

/* Whether the file has every byte that its segments map: the system maps a file that was cut off without a word, and
   the first use of a missing page ends the process (SIGBUS). The loaders of macOS and Windows check it themselves. */
static bool whole(const char *path) {
#ifdef __ELF__
  ElfW(Ehdr) head;
  ElfW(Phdr) part;
  FILE *f = fopen(path, "rb");
  if (!f) return true;
  bool ok = fread(&head, sizeof head, 1, f) == 1 && head.e_phentsize == sizeof part && fseek(f, 0, SEEK_END) == 0;
  long size = ok ? ftell(f) : -1;
  ok = size >= 0 && head.e_phoff < (uint64_t)size && fseek(f, (long)head.e_phoff, SEEK_SET) == 0;
  for (uint32_t k = 0; ok && k < head.e_phnum; k++)
    ok = fread(&part, sizeof part, 1, f) == 1 && part.p_offset <= (uint64_t)size &&
         part.p_filesz <= (uint64_t)size - part.p_offset;
  fclose(f);
  return ok;
#else
  (void)path;
  return true;
#endif
}

agc_aot *agc_aot_open(const agc_program *program, const uint8_t *bytecode, size_t n, const char *path,
                      const agc_trace *trace, char *why) {
  if (!whole(path)) {
    snprintf(why, AGC_AOT_WHY, "it is not a whole library");
    return NULL;
  }
  uint8_t own[AGC_AOT_FINGERPRINT];
  if (!fingerprint(bytecode, n, own)) {
    snprintf(why, AGC_AOT_WHY, "no SHA-256 of the program");
    return NULL;
  }
  /* A library that is then refused stays open: nothing closes one that agc_ffi_symbol opened. */
  const agc_aot_library *library = agc_ffi_symbol(path, "agentica_aot", why, AGC_AOT_WHY);
  if (!library || !agc_aot_fits(program, library, own, why)) return NULL;
  void *found = agc_ffi_symbol(path, "agentica_aot_fill", why, AGC_AOT_WHY);
  if (!found) return NULL;
  agc_aot_fill *fill;
  memcpy(&fill, &found, sizeof fill);
  return agc_aot_new(program, library->count, fill, trace, why);
}
