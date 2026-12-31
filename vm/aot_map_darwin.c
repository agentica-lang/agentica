/*
 * The parts of a loaded Mach-O library of kernels: the sections of __TEXT, without the headers before them, which have
 * the path that the library was linked to. A relocation or an import needs a segment that can be written, so any such
 * segment refuses the library. Platform adapter behind aot_map.h.
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "aot_map.h"

#ifdef __APPLE__
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <string.h>

static const char *read_text(const struct segment_command_64 *segment, agc_aot_map *map) {
  const struct section_64 *section = (const void *)(segment + 1);
  if (segment->nsects > (segment->cmdsize - sizeof *segment) / sizeof *section) return "its headers are wrong";
  if (segment->nsects > AGC_AOT_PARTS) return "it has too many parts";
  map->size = segment->vmsize;
  for (; map->count < segment->nsects; map->count++, section++) {
    bool code = (section->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0;
    map->parts[map->count] = (agc_aot_part){section->addr - segment->vmaddr, section->size, code};
  }
  return NULL;
}

const char *agc_aot_map_of(const void *inside, agc_aot_map *map) {
  *map = (agc_aot_map){0};
  Dl_info info;
  if (!dladdr(inside, &info)) return "the system does not know it";
  map->base = info.dli_fbase;
  const struct mach_header_64 *head = info.dli_fbase;
  const uint8_t *at = (const uint8_t *)(head + 1);
  size_t left = head->sizeofcmds;
  const char *why = NULL;
  for (uint32_t k = 0; !why && k < head->ncmds; k++) {
    const struct load_command *command = (const void *)at;
    if (left < sizeof *command || command->cmdsize < sizeof *command || command->cmdsize > left)
      return "its headers are wrong";
    const struct segment_command_64 *segment = (const void *)at;
    if (command->cmd == LC_SEGMENT_64) {
      if (command->cmdsize < sizeof *segment) return "its headers are wrong";
      if (segment->vmsize && segment->initprot & VM_PROT_WRITE) why = "it has relocations, imports or writable data";
      else if (strncmp(segment->segname, SEG_TEXT, sizeof segment->segname) == 0) why = read_text(segment, map);
      else if (segment->vmsize && strncmp(segment->segname, SEG_LINKEDIT, sizeof segment->segname) != 0)
        why = "it has a segment of its own";
    }
    at += command->cmdsize;
    left -= command->cmdsize;
  }
  return why;
}

bool agc_aot_whole(const char *path) {
  (void)path;
  return true;
}
#endif
