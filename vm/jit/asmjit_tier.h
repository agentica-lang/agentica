/* Spike: a tier on AsmJit's Compiler for loops on Int, Float and Bool (make AGENTICA_TIER=asmjit, x86-64 Linux). The C
   side (asmjit_tier.c) finds what fits and the types and lives of the registers; asmjit_emit.cc writes the code, which
   is entered as a kernel of vm/agentica_aot.h. */
#ifndef AGENTICA_ASMJIT_TIER_H
#define AGENTICA_ASMJIT_TIER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { TIER_UNSET = 0xFF, TIER_MIXED = 0xFE, TIER_VOID = 0, TIER_BOOL = 2, TIER_INT = 3, TIER_FLOAT = 4 };

typedef enum {
  TIER_DEAD, TIER_NOP, TIER_MOVE, TIER_CONST, TIER_STEP, TIER_ADD, TIER_SUB, TIER_MUL, TIER_DIV, TIER_MOD, TIER_NEG,
  TIER_NOT, TIER_LT, TIER_LE, TIER_EQ, TIER_NE, TIER_TO_FLOAT, TIER_JUMP, TIER_JUMP_FALSE, TIER_JUMP_TRUE, TIER_RETURN
} tier_op;

/* `type` is that of the operands. `live_in` and `live_out` are sets of registers. */
typedef struct {
  uint8_t op, type, d, a, b;
  bool head, target;
  int32_t steps;
  uint32_t to;
  uint64_t imm, live_in, live_out;
  const uint8_t *types;
} tier_instr;

/* `bound[pc]` of a loop head, and of pc 0: the most steps from there to the next one or to a return. */
typedef struct {
  const tier_instr *code;
  const int32_t *bound;
  bool in_memory; /* for the measure: every register of the bytecode stays in the frame, as in our JIT */
  bool only_idiv; /* for the measure: no shifts for a divisor that is a power of two */
  uint32_t count, registers, call_left, call_kept, call_pc, call_result;
} tier_function;

enum { TIER_REGISTERS = 64, TIER_BOUND = 1000 };

/* The size of the code of F, 0 when it did not fit; agc_tier_copy moves it to its place and frees it. */
size_t agc_tier_emit(const tier_function *f, void **emitted);
bool agc_tier_copy(void *emitted, void *place, size_t size);

#ifdef __cplusplus
}
#endif
#endif
