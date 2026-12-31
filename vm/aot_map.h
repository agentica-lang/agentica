/*
 * What the system's loader made of a library of kernels (vm/agentica_aot.h), as its own headers in memory say it: the
 * parts that a copy of the code needs, or why the code cannot run without the loader. One reader for each format:
 * aot_map_posix.c (ELF), aot_map_darwin.c (Mach-O) and aot_map_windows.c (PE). Adapter header; vm/aot_image.c makes
 * the copy. Design: docs/vm/05-values-execution-builtins.md §6.5.
 */
#ifndef AGC_AOT_MAP_H
#define AGC_AOT_MAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* gcc and clang give a library of kernels up to 8. */
#define AGC_AOT_PARTS 32
#define AGC_AOT_TEXTS 4

/* SIZE bytes of code (`code`) or constants, AT bytes after the start of the mapping. */
typedef struct {
  size_t at, size;
  bool code;
} agc_aot_part;

/* The library in memory, `size` bytes from `base`. `texts` is what only the loader or a debugger reads, which
   may have paths of the machine that built the library: a copy has zeros there. */
typedef struct {
  const uint8_t *base;
  size_t size;
  uint32_t count, text_count;
  agc_aot_part parts[AGC_AOT_PARTS], texts[AGC_AOT_TEXTS];
} agc_aot_map;

/* Fills MAP with the open library that holds the address INSIDE. NULL, or why it is no block of code and constants that
   runs at any address: it has a relocation, an import or writable data. */
const char *agc_aot_map_of(const void *inside, agc_aot_map *map);

/* Whether the file has every byte that its segments map: Linux maps a file that was cut off without a word, and the
   first use of a missing page ends the process (SIGBUS). The loaders of macOS and Windows check it themselves. */
bool agc_aot_whole(const char *path);

#endif
