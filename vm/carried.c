/*
 * The program at the end of a copy of the binary: its slot, the bounds of the slot and the split of the bytes. The
 * file is not trusted: each number is checked before it is used as a size. Driver, not a layer.
 * Design: docs/vm/08-loader-and-cli.md ("The carried program").
 */
#include "carried.h"

#include "core.h"
#include "services.h"
#include "zlib_codec.h"

#include <stddef.h>
#include <string.h>

_Static_assert(sizeof(agc_carried_slot) == 40 && offsetof(agc_carried_slot, offset) == 16 &&
                 offsetof(agc_carried_slot, crc) == 32,
               "the builder writes this layout");

/* volatile: the builder changes these bytes after the link, so the compiler must read them. used: it must keep them
 * whole. */
__attribute__((used)) static const volatile agc_carried_slot here = {
  .magic = {'A', 'G', 'E', 'N', 'T', 'I', 'C', 'A', '-', 'C', 'A', 'R', 'R', 'I', 'E', 'D'}};

static uint32_t read_u32(const uint8_t *data) {
  return (uint32_t)data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

bool agc_carried(agc_carried_slot *slot) {
  /* Number by number: for a copy of the whole struct, clang takes the zeros that it sees above. */
  *slot = (agc_carried_slot){.offset = here.offset, .length = here.length, .crc = here.crc, .format = here.format};
  return slot->offset || slot->length || slot->crc || slot->format;
}

const char *agc_carried_check(const agc_carried_slot *slot, uint64_t file_size) {
  if (slot->format != AGC_CARRIED_FORMAT) return "its format is unknown";
  if (slot->length > AGC_MAX_FILE_BYTES) return "it is larger than 256 MiB";
  if (slot->length > file_size || slot->offset > file_size - slot->length)
    return "its end is missing (the file was cut or stripped)";
  return NULL;
}

const char *agc_carried_split(const agc_carried_slot *slot, const uint8_t *data, const char *name, int argc,
                              char **argv, agc_front_end *fe) {
  static const char bad_options[] = "its options are not valid";
  static const char bad_image[] = "its image of kernels is not valid";
  static char name_flag[] = "--program-name";
  size_t left = (size_t)slot->length;
  if (agc_zlib_crc32(0, data, left) != slot->crc) return "its checksum is wrong";
  if (left < 4) return bad_options;
  uint32_t count = read_u32(data);
  if (count > AGC_FRONT_END_MAX_OPTIONS) return bad_options;
  data += 4;
  left -= 4;
  char **options = agc_alloc(((size_t)count + 2) * sizeof *options);
  options[0] = name_flag;
  options[1] = (char *)name;
  for (uint32_t k = 0; k < count; k++) {
    if (left < 4) return bad_options;
    uint32_t len = read_u32(data);
    data += 4;
    left -= 4;
    if (len > left || memchr(data, 0, len)) return bad_options;
    char *option = agc_alloc_atomic((size_t)len + 1);
    memcpy(option, data, len);
    option[len] = '\0';
    options[k + 2] = option;
    data += len;
    left -= len;
  }
  agc_aot_image_head head;
  if (left < sizeof head) return bad_image;
  memcpy(&head, data, sizeof head);
  if (head.size > left - sizeof head || (!head.size && (head.library || head.fill))) return bad_image;
  const uint8_t *image = head.size ? data : NULL;
  size_t image_len = sizeof head + head.size;
  data += image_len;
  left -= image_len;
  *fe = (agc_front_end){.handed = true,
                        .program = data,
                        .program_len = left,
                        .image = image,
                        .image_len = image ? image_len : 0,
                        .options = options,
                        .option_count = (size_t)count + 2,
                        .arguments = argc > 0 ? argv + 1 : argv,
                        .argument_count = argc > 0 ? (size_t)argc - 1 : 0};
  return NULL;
}
