/*
 * The program that a copy of the binary carries at its end (`agentica build --exe`): the slot that says where it is,
 * the check of the slot, and the split of the program's bytes into options, image of kernels and bytecode. agentica.c
 * reads the file and runs the program. Driver header.
 * Design: docs/vm/08-loader-and-cli.md ("The carried program").
 */
#ifndef AGC_CARRIED_H
#define AGC_CARRIED_H

#include "port.h"

/* The payload format that this binary reads. */
#define AGC_CARRIED_FORMAT 2

/* What the builder patches in its copy of the binary, little-endian. The magic, "AGENTICA-CARRIED", is in the file
 * exactly once: the builder finds the slot by it, so no source that the binary embeds may spell it whole. Every number
 * is 0 in the normal binary. */
typedef struct {
  char magic[16];
  /* From the start of the file, and the length of the program's bytes. */
  uint64_t offset, length;
  /* The CRC-32 of these bytes, which finds damage and is no protection against an attacker. */
  uint32_t crc, format;
} agc_carried_slot;

/* Copies the numbers of the slot of this binary to *SLOT; false when it is empty, as in the normal binary. A slot with
 * any number set is not empty: a damaged one must not turn a program into the command line of agentica. */
bool agc_carried(agc_carried_slot *slot);

/* Why the program of SLOT cannot be in a file of FILE_SIZE bytes, or NULL. Nothing is read or allocated before it. */
const char *agc_carried_check(const agc_carried_slot *slot, uint64_t file_size);

/* Splits DATA, the slot->length bytes of the program: a u32 count of options, each option as a u32 length and its
 * bytes, then the image of its kernels with an agc_aot_image_head first (vm/services.h), whose size is 0 without one,
 * then the .agcb to the end. *FE gets the hand-off that the front end would make: the options after
 * `--program-name NAME`, the image and the bytecode (pointers into DATA), and every word after the first of argv as an
 * argument. NULL, or why the bytes are damaged. */
const char *agc_carried_split(const agc_carried_slot *slot, const uint8_t *data, const char *name, int argc,
                              char **argv, agc_front_end *fe);

#endif
