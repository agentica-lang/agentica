/*
 * The VM's side of the kernels of vm/agentica_aot.h, whose first comment is the contract: the library of a run and one
 * entry into a kernel (vm/aot.c, core), the opening of a library (vm/aot_library.c, driver), and what the turn loop does
 * around an entry (vm/interp.c). Core header. Design: docs/vm/05-values-execution-builtins.md §6.5.
 */
#ifndef AGC_AOT_H
#define AGC_AOT_H

#include "agentica_aot.h"
#include "core.h"

#define AGC_AOT_WHY 512

/* The library of a run. `kernels` is by function index, NULL for a function without one; it points into the library,
   which stays open until the process ends. The counters are those of the aot trace, and `longest` the function of the
   entry that held its scheduler for `longest_ns`. */
typedef struct agc_aot {
  const agc_aot_function **kernels;
  const agc_program *program;
  const agc_trace *trace;
  /* Test-only (agc_launch_vm): with `testing` a kernel asks for steps at every loop head, and after a give-up the next
     call enters again; entry number N gives up at its (N mod `stops`)-th question, at none when `stops` is 0. */
  bool testing;
  int64_t stops;
  _Atomic uint64_t tested, entries, passes, give_ups, polls, longest_ns;
  _Atomic uint32_t longest;
} agc_aot;

/* The library of PROGRAM when its table is that of the program with this FINGERPRINT (AGC_AOT_FINGERPRINT bytes), else
   NULL with the reason in WHY (AGC_AOT_WHY bytes). */
agc_aot *agc_aot_new(const agc_program *program, const agc_aot_library *library, const uint8_t *fingerprint,
                     const agc_trace *trace, char *why);

/* agc_aot_new of the library in the file at PATH for the program that agc_load took from the N bytes at BYTECODE. */
agc_aot *agc_aot_open(const agc_program *program, const uint8_t *bytecode, size_t n, const char *path,
                      const agc_trace *trace, char *why);

/* Whether the turn loop has to call agc_aot_enter for the frame on top, a call of FUNCTION. */
static inline bool agc_aot_looks(const agc_aot *aot, const agc_task *t, uint32_t function) {
  return aot->kernels[function] || t->aot_off;
}

/* One entry into KERNEL at the top frame of the running task, whose steps the caller has counted (vm->batch and
   vm->turn_left are right, the counter is not used until the caller sets it again). AGC_AOT_RETURN writes *RESULT and
   leaves the frame; after the other two the frame is where the interpreter goes on. Never fails. */
agc_aot_status agc_aot_run(agc_vm *vm, const agc_aot_function *kernel, agc_value *result);

/* What the turn loop does after agc_aot_enter (vm/interp.c): interpret the frame on top, load the new one, or end the
   turn. */
typedef enum { AGC_AOT_INTERPRET, AGC_AOT_RELOAD, AGC_AOT_YIELD, AGC_AOT_PARKED, AGC_AOT_DONE } agc_aot_next;
agc_aot_next agc_aot_enter(agc_vm *vm);

/* The lines of the aot trace at the end of a run. */
void agc_aot_report(const agc_aot *aot);

#endif
