/*
 * The parts of a loaded PE library of kernels: its sections, without the headers before them, where the loader writes
 * the address of the library, and without the sections that only the loader or a debugger reads. GNU ld keeps a
 * writable section for the imports with an empty table, which is allowed. Platform adapter behind aot_map.h.
 */
#include "aot_map.h"

#ifdef _WIN32
#include <windows.h>
#include <string.h>

static bool inside_map(const agc_aot_map *map, size_t at, size_t size) {
  return at <= map->size && size <= map->size - at;
}

/* A block of the table has its page and its size, and then a word for each relocation, whose kind 0 is padding. */
static bool relocated(const agc_aot_map *map, const IMAGE_DATA_DIRECTORY *table) {
  size_t at = table->VirtualAddress, left = table->Size;
  if (!inside_map(map, at, left)) return true;
  while (left >= sizeof(IMAGE_BASE_RELOCATION)) {
    IMAGE_BASE_RELOCATION block;
    memcpy(&block, map->base + at, sizeof block);
    if (!block.SizeOfBlock) return false;
    if (block.SizeOfBlock < sizeof block || block.SizeOfBlock > left) return true;
    for (size_t k = sizeof block; k + sizeof(WORD) <= block.SizeOfBlock; k += sizeof(WORD)) {
      WORD one;
      memcpy(&one, map->base + at + k, sizeof one);
      if (one >> 12 != IMAGE_REL_BASED_ABSOLUTE) return true;
    }
    at += block.SizeOfBlock;
    left -= block.SizeOfBlock;
  }
  return false;
}

/* An empty table has one entry of zeros. */
static const char *imported(const agc_aot_map *map, const IMAGE_DATA_DIRECTORY *table) {
  IMAGE_IMPORT_DESCRIPTOR first;
  if (!table->Size) return NULL;
  if (table->Size < sizeof first || !inside_map(map, table->VirtualAddress, sizeof first))
    return "its headers are wrong";
  memcpy(&first, map->base + table->VirtualAddress, sizeof first);
  return first.Name ? "it has imports" : NULL;
}

/* What a debugger reads has the path of its file. */
static const char *find_debug(agc_aot_map *map, const IMAGE_DATA_DIRECTORY *table) {
  size_t count = table->Size / sizeof(IMAGE_DEBUG_DIRECTORY);
  if (count > AGC_AOT_TEXTS) return "it has too many parts";
  if (!inside_map(map, table->VirtualAddress, table->Size)) return "its headers are wrong";
  for (; map->text_count < count; map->text_count++) {
    IMAGE_DEBUG_DIRECTORY one;
    memcpy(&one, map->base + table->VirtualAddress + map->text_count * sizeof one, sizeof one);
    size_t size = one.AddressOfRawData ? one.SizeOfData : 0;
    map->texts[map->text_count] = (agc_aot_part){one.AddressOfRawData, size, false};
  }
  return NULL;
}

static bool all_zeros(const uint8_t *at, size_t size) {
  while (size && !*at) at++, size--;
  return size == 0;
}

static const char *read_sections(const IMAGE_NT_HEADERS *head, agc_aot_map *map) {
  const IMAGE_SECTION_HEADER *section = IMAGE_FIRST_SECTION(head);
  if (head->FileHeader.NumberOfSections > AGC_AOT_PARTS) return "it has too many parts";
  for (uint32_t k = 0; k < head->FileHeader.NumberOfSections; k++, section++) {
    size_t at = section->VirtualAddress;
    size_t size = section->Misc.VirtualSize ? section->Misc.VirtualSize : section->SizeOfRawData;
    if (!inside_map(map, at, size)) return "its headers are wrong";
    DWORD flags = section->Characteristics;
    if (size && !(flags & IMAGE_SCN_MEM_READ)) return "it has a part that cannot be copied";
    if (flags & IMAGE_SCN_MEM_WRITE) {
      if (size && (memcmp(section->Name, ".idata", sizeof ".idata") != 0 || !all_zeros(map->base + at, size)))
        return "it has writable data";
    } else if (!(flags & IMAGE_SCN_MEM_DISCARDABLE)) {
      map->parts[map->count++] = (agc_aot_part){at, size, (flags & IMAGE_SCN_MEM_EXECUTE) != 0};
    }
  }
  return NULL;
}

const char *agc_aot_map_of(const void *inside, agc_aot_map *map) {
  *map = (agc_aot_map){0};
  MEMORY_BASIC_INFORMATION info;
  if (!VirtualQuery(inside, &info, sizeof info) || info.Type != MEM_IMAGE) return "the system does not know it";
  map->base = info.AllocationBase;
  const IMAGE_DOS_HEADER *start = info.AllocationBase;
  const IMAGE_NT_HEADERS *head = (const void *)(map->base + start->e_lfanew);
  map->size = head->OptionalHeader.SizeOfImage;
  const IMAGE_DATA_DIRECTORY *tables = head->OptionalHeader.DataDirectory;
  const char *why = imported(map, &tables[IMAGE_DIRECTORY_ENTRY_IMPORT]);
  if (why) return why;
  if (tables[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].Size) return "it has imports";
  if (tables[IMAGE_DIRECTORY_ENTRY_TLS].Size) return "it has writable data";
  if (head->FileHeader.Characteristics & IMAGE_FILE_RELOCS_STRIPPED) return "its relocations are stripped";
  if (relocated(map, &tables[IMAGE_DIRECTORY_ENTRY_BASERELOC])) return "it has relocations";
  why = find_debug(map, &tables[IMAGE_DIRECTORY_ENTRY_DEBUG]);
  if (why) return why;
  return read_sections(head, map);
}

bool agc_aot_whole(const char *path) {
  (void)path;
  return true;
}
#endif
