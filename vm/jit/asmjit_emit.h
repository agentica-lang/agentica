/*
 * The boundary between the C of the JIT and its machine code generator (vm/jit/asmjit_emit.cc, C++ on AsmJit): plain
 * types, so that the C++ reads no header of the VM. asmjit_lower.c turns a function's bytecode into agc_asm_instr, with
 * what is known about its registers; asmjit_emit.cc writes the code of each one. Private to vm/jit/ and the C tests.
 * Core layer.
 */
#ifndef AGC_JIT_ASMJIT_EMIT_H
#define AGC_JIT_ASMJIT_EMIT_H

#include "exits.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The agc_tag values that the generator knows (asmjit_lower.c checks them against value.h). */
enum {
  ASM_T_VOID = 0, ASM_T_NIL = 1, ASM_T_BOOL = 2, ASM_T_INT = 3, ASM_T_FLOAT = 4, ASM_T_STRING = 5, ASM_T_LIST = 6,
  ASM_T_STRUCT = 8, ASM_T_ENUM = 9, ASM_T_RESULT = 10, ASM_T_BYTES = 27, ASM_T_FLOAT32 = 34, ASM_T_UNKNOWN = 0xFF
};

typedef enum {
  ASM_SKIP,     /* no code: never reached, or part of the instruction before it */
  ASM_LEAVE,    /* the exit STATUS */
  ASM_STEP,     /* `x`: its steps */
  ASM_MOVE, ASM_CONST, ASM_GLOBAL,
  ASM_ADD, ASM_SUB, ASM_MUL, ASM_DIV, ASM_MOD, ASM_NEG, ASM_LT, ASM_LE,
  ASM_EQ, ASM_NE,
  ASM_FADD, ASM_FSUB, ASM_FMUL, ASM_FDIV, ASM_FNEG, ASM_FLT, ASM_FLE,
  ASM_TO_FLOAT, /* Float.from_int */
  ASM_NOT, ASM_IS_VARIANT, ASM_IS_OK,
  ASM_LENGTH,   /* of the list or Bytes (tag `x`) in R[b]; another tag leaves with `status` */
  ASM_BYTES_AT, ASM_LIST_GET,
  ASM_FIELD,    /* `x`: the reads after it that are joined to it */
  ASM_PAYLOAD, ASM_RESULT_VALUE, ASM_TRY,
  ASM_HELPER,   /* p(vm, &R[a], &R[b][, &R[c]]), an opcode helper with a status */
  ASM_MAKE,     /* p([vm, ]&R[a][, &R[b]], x[, q]), by its flags */
  ASM_PLAIN,    /* agc_jit_call_plain of the row `p` once the checks of its arguments (`tb`, `tc`, ASM_ONE_CHAR) pass */
  ASM_BUILTIN, ASM_LEAF, ASM_BLOCK, /* the row `p`; `q`: its span and pc + 1 */
  ASM_CALL,     /* function `x`, whose code slot is `p`, with `q` registers */
  ASM_CALL_VALUE, /* `x`: its arguments */
  ASM_TAIL_CALL, ASM_TAIL_SELF, /* as CALL; `n` arguments at `at` */
  ASM_JUMP, ASM_BRANCH, /* to `x`; BRANCH when the Bool in R[a] is ASM_WHEN */
  ASM_JUMP_VARIANT, /* its `c` targets, from variant `b` on, at `targets` + its pc; the others go to `x` */
  ASM_RETURN
} agc_asm_op;

enum {
  ASM_TWO = 1,      /* HELPER takes R[c] */
  ASM_CHARGED = 2,  /* HELPER may leave a turn cost, which leaves to be applied */
  ASM_WITH_VM = 4,  /* MAKE: vm comes first */
  ASM_WITH_B = 8,   /* MAKE: &R[b] */
  ASM_WITH_Q = 16,  /* MAKE: q comes last */
  ASM_STATUS = 32,  /* MAKE answers a status */
  ASM_WHEN = 64,
  ASM_ONE_CHAR = 128,
  ASM_Q_FIRST = 128 /* MAKE: q comes before x */
};

/* One instruction of the bytecode. What the generator may count on:
   - `tb` and `tc`: the tags of the registers that it reads (asm_reads_a, _b and _c) before it, checked on every path
     here and by the stub of every entry, or UNKNOWN; in a PLAIN, the tags that its arguments must have, VOID for any.
     Only a tracked register has one, and one that the instruction cannot take has become an ASM_LEAVE. The generator
     does not take them on trust: it keeps its own record of what its code checked (State::known), and gives the
     function up when the two do not agree.
   - `result`: the tag of R[a] after it. With `guard` it is a guess from what later instructions need: the code checks
     it and leaves after the instruction when the value has another one.
   - `target`: a jump lands here. `entry`: the interpreter may enter here, with any value in any register.
   - `at` and `n`: the registers that it reads as a window. */
typedef struct {
  uint8_t op, flags, tb, tc, result, status;
  bool guard, target, entry;
  uint16_t a, b, c;
  uint32_t at, n, x;
  uint64_t p, q;
} agc_asm_instr;

/* The registers that T reads as operands: `tb` is the tag of R[a] or R[b], `tc` that of R[c]. */
static inline bool asm_reads_a(const agc_asm_instr *t) {
  return t->op == ASM_BRANCH || t->op == ASM_RETURN || t->op == ASM_JUMP_VARIANT;
}
static inline bool asm_reads_b(const agc_asm_instr *t) {
  return t->op == ASM_MOVE || (t->op >= ASM_ADD && t->op <= ASM_HELPER);
}
static inline bool asm_reads_c(const agc_asm_instr *t) {
  if (t->op == ASM_HELPER) return t->flags & ASM_TWO;
  return (t->op >= ASM_ADD && t->op <= ASM_FLE && t->op != ASM_NEG && t->op != ASM_FNEG) || t->op == ASM_BYTES_AT ||
         t->op == ASM_LIST_GET;
}

/* What holds before an instruction, as sets of the tracked registers. `live`: those that a later instruction, or the
   interpreter after an exit, may read before they are written; it may have too many, never too few. `ints`, `bools` and
   `floats`: those that hold an Int, a Bool or a Float on every path, set only at instruction 0, targets and entries.
   Some are guesses, which the start of the function and the stub of an entry check for the live ones. */
typedef struct {
  uint64_t live, ints, bools, floats;
} agc_asm_facts;

#define AGC_ASM_TRACKED 64
typedef struct {
  const agc_asm_instr *code;
  const agc_asm_facts *facts;  /* count + 1 of them */
  uint32_t count, tracked, max_depth;
  uint16_t registers[AGC_ASM_TRACKED]; /* the tracked ones, in order */
  const uint8_t *slots;                 /* of each register, its place there or AGC_ASM_TRACKED */
  const uint32_t *targets; /* of the JUMP_VARIANTs; a field of its own, since the collector does not scan `code` */
  const uint8_t *states;   /* the tag of each tracked register at each jump target, or NULL when none is known; */
  const uint32_t *row;     /* that of instruction pc starts at states + row[pc] * (tracked + 1) */
  bool floats;    /* a guess that the program has no Float32: a Float operator then leaves after a value that is no
                     Float, so its operands are Floats in the code after it. Wrong, it costs time, not a result */
  bool exact;     /* a function of the program may read what a call or an earlier frame left in its registers: every
                     value lives, and a frame that ends holds what the interpreter's does */
  bool counted;   /* the function has a loop, and its innermost ones call nothing: next_stop is in a machine register
                     (`left`) between calls. There may be calls outside those loops; C reads and changes the one in
                     memory, which is the right one from before_call to after_call */
  bool synchronize; /* new code is not known to every core when its slot shows it: a call of one takes care of that */
  uint64_t counter; /* the JIT, when its trace counts tail calls; else 0 */
} agc_asm_function;

/* The offsets of the fields that the code reads and the functions that it calls, filled by asmjit_lower.c. */
typedef struct {
  int32_t next_stop, task, yield;                                               /* agc_vm */
  int32_t frame_count, frame_capacity, depth, reg_capacity, regs, frames, turn_cost; /* agc_task */
  int32_t function, pc, base, ret, tail, native;                                /* agc_frame */
  int32_t struct_n, struct_fields, enum_n, enum_variant, enum_payload, result_ok, result_value, string_chars;
  int32_t list_len, list_kind, list_tail, bytes_data;
  uint32_t list_mask, overflow, division_by_zero, wrong_tag;
  uint64_t eq, ne, list_get, call_builtin, call_leaf, call_plain, call_value, block_start, block_next, block_return,
    count_tail, float_ops[7]; /* FADD to FLE */
} agc_asm_layout;

/* Why there is no code: "nodes" and "joins" (it takes too much memory or time), "unproved" (`tb`, `tc` or `states` claim
   what the code did not check), "size" (PLACE gave nothing) or "error" (of AsmJit). `work`: what the compile cost in
   units of the budget of vm/jit/jit.c, with or without code; for ordinary code about no more than its instructions. */
typedef struct {
  const char *why;
  uint64_t work;
} agc_asm_report;

/* Writes the code of F into memory that PLACE gives for its size, and returns that size, or 0 with the reason in REPORT.
   It calls PLACE once, at the end. The code is position independent. */
size_t agc_asm_emit(const agc_asm_function *f, const agc_asm_layout *layout, uint8_t *(*place)(void *to, size_t size),
                void *to, agc_asm_report *report);

#ifdef __cplusplus
}
#endif
#endif
