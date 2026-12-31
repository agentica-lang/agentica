/*
 * vm/carried.c on hostile bytes: a slot whose numbers overflow or pass the file or the limit, a program cut at every
 * byte with a checksum that fits it, bad option counts and lengths, bad sizes of the image, and a start with an argc
 * of 0. Each block has the exact size of its bytes, so the sanitizer build sees a read past the end.
 */
#include "../carried.c"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define MIB ((uint64_t)1024 * 1024)

static char program_name[] = "app", first[] = "--version", second[] = "";
static char *words[] = {program_name, first, second, NULL};

static agc_carried_slot slot_at(uint64_t offset, uint64_t length) {
  agc_carried_slot slot = {.offset = offset, .length = length, .format = AGC_CARRIED_FORMAT};
  return slot;
}

static bool fits(uint64_t offset, uint64_t length, uint64_t file_size) {
  agc_carried_slot slot = slot_at(offset, length);
  return !agc_carried_check(&slot, file_size);
}

static const char *split(const void *bytes, size_t size, int argc, char **argv, agc_front_end *fe) {
  uint8_t *data = agc_alloc_atomic(size);
  if (size) memcpy(data, bytes, size);
  agc_carried_slot slot = slot_at(0, size);
  slot.crc = agc_zlib_crc32(0, data, size);
  return agc_carried_split(&slot, data, program_name, argc, argv, fe);
}

static void test_slot(void) {
  agc_carried_slot slot;
  assert(!agc_carried(&slot));
}

static void test_bounds(void) {
  assert(fits(100, 50, 150) && fits(100, 50, 151) && fits(0, 0, 0));
  assert(!fits(100, 50, 149) && !fits(151, 0, 150) && !fits(0, 1, 0));
  assert(!fits(UINT64_MAX, 1, 150) && !fits(UINT64_MAX - 7, 8, 150) && !fits(UINT64_MAX, 0, 150));
  assert(!fits(1, UINT64_MAX, UINT64_MAX) && !fits(16, UINT64_C(1) << 40, 150));
  assert(fits(1, 256 * MIB, 257 * MIB) && !fits(1, 256 * MIB + 1, 257 * MIB));
  agc_carried_slot slot = slot_at(0, 0);
  slot.format = AGC_CARRIED_FORMAT + 1;
  assert(agc_carried_check(&slot, 150));
}

static void test_split(void) {
  static const char bytes[] = "\2\0\0\0\6\0\0\0--seed\0\0\0\0"
                              "\3\0\0\0\1\0\0\0\2\0\0\0abcAGCB";
  size_t size = sizeof bytes - 1, image_end = size - 4;
  agc_front_end fe;
  assert(!split(bytes, size, 3, words, &fe));
  assert(fe.option_count == 4 && strcmp(fe.options[0], "--program-name") == 0 && fe.options[1] == program_name);
  assert(strcmp(fe.options[2], "--seed") == 0 && strcmp(fe.options[3], "") == 0);
  assert(fe.program_len == 4 && memcmp(fe.program, "AGCB", 4) == 0);
  assert(fe.image_len == 15 && memcmp(fe.image, "\3\0\0\0\1\0\0\0\2\0\0\0abc", 15) == 0);
  assert(fe.argument_count == 2 && fe.arguments[0] == first && fe.arguments[1] == second);
  for (size_t cut = 0; cut < size; cut++) assert(!split(bytes, cut, 3, words, &fe) == (cut >= image_end));

  char *none[] = {NULL};
  assert(!split(bytes, size, 0, none, &fe) && fe.argument_count == 0);

  agc_carried_slot slot = slot_at(0, size);
  slot.crc = agc_zlib_crc32(0, (const uint8_t *)bytes, size) ^ 1;
  assert(agc_carried_split(&slot, (const uint8_t *)bytes, program_name, 1, words, &fe));
}

static void test_bad_options(void) {
  agc_front_end fe;
  uint8_t many[4 + 4 * AGC_FRONT_END_MAX_OPTIONS + sizeof(agc_aot_image_head)] = {AGC_FRONT_END_MAX_OPTIONS};
  assert(!split(many, sizeof many, 1, words, &fe) && !fe.program_len && !fe.image);
  many[0]++;
  assert(split(many, sizeof many, 1, words, &fe));
  assert(split("\377\377\377\377", 4, 1, words, &fe));
  assert(split("\1\0\0\0\377\377\377\377ab", 10, 1, words, &fe));
  assert(split("\1\0\0\0\3\0\0\0a\0b", 11, 1, words, &fe));
}

static void test_bad_image(void) {
  agc_front_end fe;
  assert(!split("\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0AGCB", 20, 1, words, &fe) && !fe.image && fe.program_len == 4);
  assert(split("\0\0\0\0\0\0\0\0\1\0\0\0\0\0\0\0AGCB", 20, 1, words, &fe));
  assert(!split("\0\0\0\0\4\0\0\0\0\0\0\0\0\0\0\0abcd", 20, 1, words, &fe) && fe.program_len == 0);
  assert(split("\0\0\0\0\5\0\0\0\0\0\0\0\0\0\0\0abcd", 20, 1, words, &fe));
  assert(split("\0\0\0\0\377\377\377\377\0\0\0\0\0\0\0\0abcd", 20, 1, words, &fe));
}

int main(void) {
  agc_init();
  test_slot();
  test_bounds();
  test_split();
  test_bad_options();
  test_bad_image();
  puts("carried: ok");
  return 0;
}
