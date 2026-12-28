/*
 * The boundary between the C of the JIT and its machine code generator (vm/jit/emit.cc, C++ on AsmJit): plain types, so
 * that the C++ reads no header of the VM. lower.c turns a function's bytecode into agc_emit_instr, with what is known
 * about its registers; emit.cc writes the code of each one. Private to vm/jit/ and the C tests. Core layer.
 */
#ifndef AGC_JIT_EMIT_H
#define AGC_JIT_EMIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Why compiled code stopped, besides a failure of agc_status; jit.h says what the interpreter does for each. */
enum {
  AGC_JIT_EXIT_STEP = 16,
  AGC_JIT_EXIT_COST,
  AGC_JIT_EXIT_INTERPRET,
  AGC_JIT_EXIT_CALL,
  AGC_JIT_EXIT_RETURN,
  AGC_JIT_EXIT_RETURNED,
  AGC_JIT_EXIT_YIELD,
  AGC_JIT_EXIT_RAISE,
  AGC_JIT_EXIT_TAIL_CALL,
  AGC_JIT_EXIT_CALL_VALUE,
  AGC_JIT_EXIT_RESUME,
  AGC_JIT_EXIT_TAILED
};

/* The most native calls nested on the C stack. A deeper CALL exits, which unwinds them all. */
#define AGC_JIT_NATIVE_DEPTH 256
/* The most arguments of a native TAIL_CALL: its code moves each one, so a callee with more takes the exit instead, and
   the code of one TAIL_CALL stays small, as the compile budget counts it as one instruction. */
#define AGC_JIT_TAIL_PARAMS 32
/* The pc of an exit taken by a frame that starts at instruction 0: run_compiled sets the frame's pc to the exit's + 1. */
#define AGC_JIT_PC_RESTART UINT32_MAX
/* The answers of agc_jit_block_start and agc_jit_block_next that are no exit and no code address (jit.h). */
#define AGC_JIT_BLOCK_RESTART 255
#define AGC_JIT_BLOCK_CODE 4096

/* The agc_tag values that the generator knows (lower.c checks them against value.h). */
enum {
  EMIT_T_VOID = 0, EMIT_T_NIL = 1, EMIT_T_BOOL = 2, EMIT_T_INT = 3, EMIT_T_FLOAT = 4, EMIT_T_STRING = 5, EMIT_T_LIST = 6,
  EMIT_T_STRUCT = 8, EMIT_T_ENUM = 9, EMIT_T_RESULT = 10, EMIT_T_BYTES = 27, EMIT_T_FLOAT32 = 34, EMIT_T_UNKNOWN = 0xFF
};

typedef enum {
  EMIT_SKIP,     /* no code: never reached, or part of the instruction before it */
  EMIT_LEAVE,    /* the exit STATUS */
  EMIT_STEP,     /* `x`: its steps */
  EMIT_MOVE, EMIT_CONST, EMIT_GLOBAL,
  EMIT_ADD, EMIT_SUB, EMIT_MUL, EMIT_DIV, EMIT_MOD, EMIT_NEG, EMIT_LT, EMIT_LE,
  EMIT_EQ, EMIT_NE,
  EMIT_FADD, EMIT_FSUB, EMIT_FMUL, EMIT_FDIV, EMIT_FNEG, EMIT_FLT, EMIT_FLE,
  EMIT_TO_FLOAT, /* Float.from_int */
  EMIT_NOT, EMIT_IS_VARIANT, EMIT_IS_OK,
  EMIT_LENGTH,   /* of the list or Bytes (tag `x`) in R[b]; another tag leaves with `status` */
  EMIT_BYTES_AT, EMIT_LIST_GET,
  EMIT_FIELD,    /* `x`: the reads after it that are joined to it */
  EMIT_PAYLOAD, EMIT_RESULT_VALUE, EMIT_TRY,
  EMIT_HELPER,   /* p(vm, &R[a], &R[b][, &R[c]]), an opcode helper with a status */
  EMIT_MAKE,     /* p([vm, ]&R[a][, &R[b]], x[, q]), by its flags */
  EMIT_PLAIN,    /* agc_jit_call_plain of the row `p` once the checks of its arguments (`tb`, `tc`, EMIT_ONE_CHAR) pass */
  EMIT_BUILTIN, EMIT_LEAF, EMIT_BLOCK, /* the row `p`; `q`: its span and pc + 1 */
  EMIT_CALL,     /* function `x`, whose code slot is `p`, with `q` registers */
  EMIT_CALL_VALUE, /* `x`: its arguments */
  EMIT_TAIL_CALL, EMIT_TAIL_SELF, /* as CALL; `n` arguments at `at` */
  EMIT_JUMP, EMIT_BRANCH, /* to `x`; BRANCH when the Bool in R[a] is EMIT_WHEN */
  EMIT_JUMP_VARIANT, /* `p`: its `c` targets, from variant `b` on */
  EMIT_RETURN
} agc_emit_op;

enum {
  EMIT_TWO = 1,      /* HELPER takes R[c] */
  EMIT_CHARGED = 2,  /* HELPER may leave a turn cost, which leaves to be applied */
  EMIT_WITH_VM = 4,  /* MAKE: vm comes first */
  EMIT_WITH_B = 8,   /* MAKE: &R[b] */
  EMIT_WITH_Q = 16,  /* MAKE: q comes last */
  EMIT_STATUS = 32,  /* MAKE answers a status */
  EMIT_WHEN = 64,
  EMIT_ONE_CHAR = 128,
  EMIT_Q_FIRST = 128 /* MAKE: q comes before x */
};

/* One instruction of the bytecode. `tb` and `tc` are the tags that R[b] and R[c] are known to hold before it (of a
   BRANCH, a RETURN and a JUMP_VARIANT, `tb` is that of R[a]), `result` the tag that R[a] has after it. With `guard`, the
   code checks that tag itself, and leaves after the instruction when the value has another one: `result` is then only
   what later instructions need. `target`: a jump lands here; `entry`: the interpreter may enter here. `at` and `n` are
   the registers that it reads as a window. */
typedef struct {
  uint8_t op, flags, tb, tc, result, status;
  bool guard, target, entry;
  uint16_t a, b, c;
  uint32_t at, n, x;
  uint64_t p, q;
} agc_emit_instr;

/* What holds before an instruction, as sets of the tracked registers: the live ones, and those known to be an Int, a
   Bool or a Float. */
typedef struct {
  uint64_t live, ints, bools, floats;
} agc_emit_facts;

#define AGC_EMIT_TRACKED 64
typedef struct {
  const agc_emit_instr *code;
  const agc_emit_facts *facts;  /* count + 1 of them */
  uint32_t count, tracked, max_depth;
  uint16_t registers[AGC_EMIT_TRACKED]; /* the tracked ones, in order */
  const uint8_t *slots;                 /* of each register, its place there or AGC_EMIT_TRACKED */
  bool floats;    /* no value of the program is a Float32: a Float operator needs Floats, else it leaves */
  bool exact;     /* the program reads leftovers of calls: a frame that ends holds each value as the interpreter's */
  bool counted;   /* a loop without calls: next_stop stays in a machine register */
  uint64_t counter; /* the JIT, when its trace counts tail calls; else 0 */
} agc_emit_function;

/* The offsets of the fields that the code reads and the functions that it calls, filled by lower.c. */
typedef struct {
  int32_t next_stop, task, yield;                                               /* agc_vm */
  int32_t frame_count, frame_capacity, depth, reg_capacity, regs, frames, turn_cost; /* agc_task */
  int32_t function, pc, base, ret, tail, native;                                /* agc_frame */
  int32_t struct_n, struct_fields, enum_n, enum_variant, enum_payload, result_ok, result_value, string_chars;
  int32_t list_len, list_kind, list_tail, bytes_data;
  uint32_t list_mask, overflow, division_by_zero, wrong_tag;
  uint64_t eq, ne, list_get, call_builtin, call_leaf, call_plain, call_value, block_start, block_next, block_return,
    count_tail, float_ops[7]; /* FADD to FLE */
} agc_emit_layout;

/* Writes the code of F into memory that PLACE gives for its size, and returns that size, or 0 when it failed. It calls
   PLACE once, at the end. The code is position independent. */
size_t agc_emit(const agc_emit_function *f, const agc_emit_layout *layout, uint8_t *(*place)(void *to, size_t size),
                void *to);

#ifdef __cplusplus
}
#endif
#endif
