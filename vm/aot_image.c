/*
 * The image of a library of kernels (vm/agentica_aot.h), for a program that carries its kernels: the system's loader
 * maps the library, aot_map.h says where its code and constants are, and they are copied from there. Service layer.
 * Design: docs/vm/05-values-execution-builtins.md §6.5.
 */
#include "services.h"
#include "agentica_aot.h"
#include "aot_map.h"
#include "ffi_os.h"

#include <stdio.h>
#include <string.h>

/* Whether SIZE bytes at the offset AT are in one part of MAP, of code when CODE. */
static bool in_a_part(const agc_aot_map *map, size_t at, size_t size, bool code) {
  for (uint32_t k = 0; k < map->count; k++) {
    const agc_aot_part *part = &map->parts[k];
    if ((part->code || !code) && at >= part->at && at - part->at <= part->size && size <= part->size - (at - part->at))
      return true;
  }
  return false;
}

/* The bytes that the parts reach, 0 when one is not in the mapping. */
static size_t reach(const agc_aot_map *map) {
  size_t end = 0;
  for (uint32_t k = 0; k < map->count; k++) {
    const agc_aot_part *part = &map->parts[k];
    if (part->at > map->size || part->size > map->size - part->at) return 0;
    if (part->size && part->at + part->size > end) end = part->at + part->size;
  }
  return end;
}

static const agc_bytes *copy(const agc_aot_map *map, agc_aot_image_head head) {
  size_t size = sizeof head + head.size;
  agc_bytes *image = agc_new_bytes(size);
  memset(image->data, 0, size);
  memcpy(image->data, &head, sizeof head);
  for (uint32_t k = 0; k < map->count; k++)
    memcpy(image->data + sizeof head + map->parts[k].at, map->base + map->parts[k].at, map->parts[k].size);
  for (uint32_t k = 0; k < map->text_count; k++) {
    const agc_aot_part *text = &map->texts[k];
    if (text->at >= head.size) continue;
    size_t left = head.size - text->at;
    memset(image->data + sizeof head + text->at, 0, text->size < left ? text->size : left);
  }
  return image;
}

static const agc_bytes *take(void *hold, const char *path, char *why, size_t size) {
  const uint8_t *library = agc_ffi_held_symbol(hold, path, "agentica_aot", why, size);
  if (!library) return NULL;
  agc_aot_map map;
  const char *refused = agc_aot_map_of(library, &map);
  size_t end = refused ? 0 : reach(&map), at = (size_t)(library - map.base);
  if (!refused && (!end || end > AGC_AOT_IMAGE_MAX)) refused = "its size is wrong";
  if (!refused && (at % _Alignof(agc_aot_library) || !in_a_part(&map, at, sizeof(agc_aot_library), false)))
    refused = "its agentica_aot is not a constant";
  if (refused) {
    snprintf(why, size, "%s", refused);
    return NULL;
  }
  const agc_aot_library *known = (const void *)library;
  if (known->version != AGC_AOT_VERSION || known->value_size != sizeof(agc_value)) {
    snprintf(why, size, "it is of another contract");
    return NULL;
  }
  if (!in_a_part(&map, at, agc_size_add(sizeof *known, agc_size_mul(known->count, sizeof *known->keys)), false)) {
    snprintf(why, size, "its agentica_aot is not a constant");
    return NULL;
  }
  const uint8_t *fill = agc_ffi_held_symbol(hold, path, "agentica_aot_fill", why, size);
  if (!fill) return NULL;
  if (!in_a_part(&map, (size_t)(fill - map.base), 1, true)) {
    snprintf(why, size, "its agentica_aot_fill is not code");
    return NULL;
  }
  return copy(&map, (agc_aot_image_head){(uint32_t)end, (uint32_t)at, (uint32_t)(fill - map.base)});
}

const agc_bytes *agc_aot_image(const char *path, char *why, size_t size) {
  if (!agc_aot_whole(path)) {
    snprintf(why, size, "it is not a whole library");
    return NULL;
  }
  void *hold = agc_ffi_open(path, why, size);
  if (!hold) return NULL;
  const agc_bytes *image = take(hold, path, why, size);
  agc_ffi_release(hold);
  return image;
}
