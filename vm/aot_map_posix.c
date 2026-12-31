/*
 * The parts of a loaded ELF library of kernels, from the program headers that dl_iterate_phdr gives. The parts are the
 * segments that cannot be written. Of a writable segment only what a linker always makes is allowed: the dynamic
 * section, the reserved words of a table that nothing uses, and padding. Platform adapter behind aot_map.h.
 */
#if !defined(_WIN32) && !defined(__APPLE__)
#define _GNU_SOURCE
#endif
#include "aot_map.h"

#if !defined(_WIN32) && !defined(__APPLE__)
#include <link.h>
#include <stdio.h>
#include <string.h>

typedef struct {
  uintptr_t inside;
  agc_aot_map *map;
  const char *why;
} search;

static bool holds(const struct dl_phdr_info *info, uintptr_t address) {
  for (uint32_t k = 0; k < info->dlpi_phnum; k++) {
    const ElfW(Phdr) *part = &info->dlpi_phdr[k];
    if (part->p_type == PT_LOAD && address - info->dlpi_addr - part->p_vaddr < part->p_memsz) return true;
  }
  return false;
}

static const char *needs(const ElfW(Dyn) *entry) {
  for (; entry->d_tag != DT_NULL; entry++) {
    if (entry->d_tag == DT_NEEDED) return "it needs another library";
    if (entry->d_tag == DT_JMPREL) return "it has imports";
    /* 36 is DT_RELR, which older headers do not have. */
    if (entry->d_tag == DT_RELA || entry->d_tag == DT_REL || entry->d_tag == 36) return "it has relocations";
  }
  return NULL;
}

/* The strings of the dynamic section, which have the search path of the library. glibc writes the address of the table
   over its offset. */
static void find_strings(const ElfW(Dyn) *entry, agc_aot_map *map) {
  agc_aot_part *text = &map->texts[0];
  map->text_count = 1;
  for (; entry->d_tag != DT_NULL; entry++) {
    if (entry->d_tag == DT_STRSZ) text->size = entry->d_un.d_val;
    if (entry->d_tag != DT_STRTAB) continue;
    uintptr_t base = (uintptr_t)map->base, at = entry->d_un.d_ptr;
    text->at = at < base ? at : at - base;
  }
}

/* GNU ld for ARM always reserves a word in .got, the address of the dynamic section as the file has it, and three zeros
   in .got.plt, which is first with -z now. Without relocations nothing uses them. */
static bool reserved(const uint8_t *at, size_t size, ElfW(Addr) dynamic) {
#ifdef __aarch64__
  const ElfW(Addr) lazy[4] = {dynamic}, now[4] = {0, 0, 0, dynamic};
  return size == sizeof lazy && (memcmp(at, lazy, size) == 0 || memcmp(at, now, size) == 0);
#else
  (void)at, (void)size, (void)dynamic;
  return false;
#endif
}

static bool writable_data(const uint8_t *base, const ElfW(Phdr) *part, const ElfW(Phdr) *dynamic,
                          const ElfW(Phdr) *relro) {
  if (!dynamic || dynamic->p_vaddr != part->p_vaddr || dynamic->p_memsz > part->p_filesz) return true;
  size_t rest = part->p_filesz - dynamic->p_memsz;
  if (rest && !reserved(base + dynamic->p_vaddr + dynamic->p_memsz, rest, dynamic->p_vaddr)) return true;
  /* lld fills the last page of what the loader makes read-only. */
  return part->p_memsz > part->p_filesz &&
         (!relro || part->p_vaddr + part->p_memsz > relro->p_vaddr + relro->p_memsz);
}

static int read_library(struct dl_phdr_info *info, size_t size, void *data) {
  (void)size;
  search *s = data;
  if (!holds(info, s->inside)) return 0;
  agc_aot_map *map = s->map;
  map->base = (const uint8_t *)info->dlpi_addr;
  const ElfW(Phdr) *dynamic = NULL, *relro = NULL;
  for (uint32_t k = 0; k < info->dlpi_phnum; k++) {
    const ElfW(Phdr) *part = &info->dlpi_phdr[k];
    if (part->p_type == PT_DYNAMIC) dynamic = part;
    if (part->p_type == PT_GNU_RELRO) relro = part;
    if (part->p_type == PT_TLS) s->why = "it has writable data";
  }
  if (dynamic && !s->why) {
    s->why = needs((const void *)(map->base + dynamic->p_vaddr));
    find_strings((const void *)(map->base + dynamic->p_vaddr), map);
  }
  for (uint32_t k = 0; !s->why && k < info->dlpi_phnum; k++) {
    const ElfW(Phdr) *part = &info->dlpi_phdr[k];
    if (part->p_type != PT_LOAD) continue;
    if (part->p_vaddr + part->p_memsz > map->size) map->size = part->p_vaddr + part->p_memsz;
    if (part->p_flags & PF_W) {
      if (writable_data(map->base, part, dynamic, relro)) s->why = "it has writable data";
    } else if (!(part->p_flags & PF_R) || part->p_memsz != part->p_filesz) {
      s->why = "it has a part that cannot be copied";
    } else if (map->count == AGC_AOT_PARTS) {
      s->why = "it has too many parts";
    } else {
      map->parts[map->count++] = (agc_aot_part){part->p_vaddr, part->p_filesz, (part->p_flags & PF_X) != 0};
      /* The header of the file says where the sections are, after the debug data. */
      if (!part->p_offset && map->text_count < AGC_AOT_TEXTS)
        map->texts[map->text_count++] = (agc_aot_part){part->p_vaddr, sizeof(ElfW(Ehdr)), false};
    }
  }
  return 1;
}

const char *agc_aot_map_of(const void *inside, agc_aot_map *map) {
  *map = (agc_aot_map){0};
  search s = {(uintptr_t)inside, map, NULL};
  return dl_iterate_phdr(read_library, &s) ? s.why : "the system does not know it";
}

bool agc_aot_whole(const char *path) {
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
}
#endif
