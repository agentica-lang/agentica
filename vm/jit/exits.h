/*
 * The constants that the interpreter, the policy of the JIT (jit.c) and both code generators share: why compiled code
 * stopped, the pcs that are not of an instruction, and the limits of native calls. They are apart from jit.h for
 * asmjit_emit.cc, which is C++ and reads no other header of the VM than this and its own. Core layer.
 */
#ifndef AGC_JIT_EXITS_H
#define AGC_JIT_EXITS_H

#include <stdint.h>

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

/* The pc of an exit taken by a frame that starts over at instruction 0 (agc_jit_block_return): run_compiled sets the
   top frame's pc to the exit's pc + 1, which wraps to 0. */
#define AGC_JIT_PC_RESTART UINT32_MAX
/* What agc_jit_block_start and agc_jit_block_next answer besides exits: start over, and the lowest code address. */
#define AGC_JIT_BLOCK_RESTART 255
#define AGC_JIT_BLOCK_CODE 4096

/* The most native calls nested on the C stack: about 80 bytes each in the code of walk.c, and in AsmJit's up to about
   1.3 KB, with a place for every tracked register as an Int and as a Float. A deeper CALL exits, which
   unwinds them all; a native TAIL_CALL nests nothing. */
#define AGC_JIT_NATIVE_DEPTH 256
/* The most arguments of a native TAIL_CALL: its code moves each one, so a callee with more (the loader allows 65,534)
   takes the TAIL_CALL exit instead, and the code of one TAIL_CALL stays small, as the compile budget counts it as one
   instruction. */
#define AGC_JIT_TAIL_PARAMS 32

#endif
