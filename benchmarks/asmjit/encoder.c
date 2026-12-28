/*
 * Spike: the time to encode the same instructions with the emitter of our JIT (vm/jit/emit_x64.c, included whole) and
 * with AsmJit's Assembler (encoder_asmjit.cc). The mix is that of an ADD_I: a tag check, a load, an add, an overflow
 * jump and two stores, 6 instructions. Built and run by hand; the commands are in the commit that adds it.
 */
#include "../../vm/jit/emit_x64.c"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

void *agc_alloc_atomic(size_t n) { return malloc(n); }
size_t agc_size_mul(size_t a, size_t b) { return a * b; }
size_t asmjit_encode(uint32_t blocks);

static size_t encode(uint32_t blocks) {
  agc_emitter e = {0};
  for (uint32_t k = 0; k < blocks; k++) {
    compare_imm8(&e, false, REGS, TAG(k % 40), 3);
    load(&e, RAX, REGS, WORD(k % 40));
    op_mem(&e, true, 0x03, RAX, REGS, WORD(k % 40 + 1));
    size_t over = jump_to_patch(&e, CC_O);
    store_imm(&e, REGS, TAG(k % 40 + 2), 3);
    store(&e, REGS, WORD(k % 40 + 2), RAX);
    land(&e, over);
  }
  size_t n = e.len;
  free(e.code);
  return n;
}

static double run(size_t (*f)(uint32_t), uint32_t blocks, size_t *bytes) {
  struct timespec a, b;
  int times = 20000;
  *bytes = f(blocks);
  clock_gettime(CLOCK_MONOTONIC, &a);
  for (int k = 0; k < times; k++) *bytes += f(blocks) - *bytes;
  clock_gettime(CLOCK_MONOTONIC, &b);
  return ((double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec)) / times;
}

int main(void) {
  for (int round = 0; round < 3; round++) {
    size_t ours, theirs;
    double x = run(encode, 64, &ours), y = run(asmjit_encode, 64, &theirs);
    printf("384 instructions: ours %.0f ns %zu bytes, asmjit %.0f ns %zu bytes\n", x, ours, y, theirs);
  }
}
