/*
 * The VM's side of the kernels of vm/agentica_aot.h, whose first comment is the contract: the library of a run and one
 * entry into a kernel (vm/aot.c, core), the opening of a library or of its image (vm/aot_library.c, driver), and what
 * the turn loop does around an entry (vm/interp.c). Core header. Design: docs/vm/05-values-execution-builtins.md §6.5.
 */
#ifndef AGC_AOT_H
#define AGC_AOT_H

#include "agentica_aot.h"
#include "core.h"
#include "jit/jit.h"

#define AGC_AOT_WHY 512

/* The library of a run, which stays open until the process ends. `kernels` is by function index, NULL for a function
   without one, and points into `table`, the kernels as the library gave them. `left_out` is what the JIT had decided
   for a function with a kernel. The counters are those of the aot trace, and `longest` the function of the entry that
   held its scheduler for `longest_ns`.
   `debts` has a row of `stride` numbers for each scheduler, which alone uses it, by the place in `table`: the steps by
   which the entries of a kernel fell short of what an entry costs. `owed`, by function index, is their sum over the
   schedulers, brought up to date by large amounts (settle in vm/aot.c). */
typedef struct agc_aot {
  _Atomic(const agc_aot_function *) *kernels;
  agc_jit_left_out *left_out;
  const agc_program *program;
  const agc_trace *trace;
  const agc_aot_function *table;
  int64_t *debts;
  size_t stride;
  _Atomic int64_t *owed;
  /* Test-only (agc_launch_vm): with `testing` a kernel asks for steps at every loop head and is never dropped;
     entry number N gives up at its (N mod `stops`)-th question, at none when `stops` is 0. */
  bool testing;
  int64_t stops;
  _Atomic uint64_t tested, entries, passes, give_ups, polls, longest_ns;
  _Atomic uint32_t longest;
} agc_aot;

/* Whether LIBRARY is one of this VM for the program with this FINGERPRINT (AGC_AOT_FINGERPRINT bytes), so its code may
   run; false with the reason in WHY (AGC_AOT_WHY bytes). */
bool agc_aot_fits(const agc_program *program, const agc_aot_library *library, const uint8_t *fingerprint, char *why);

/* The library of PROGRAM from one that fits, when the COUNT kernels that FILL gives are of the program, else NULL with
   the reason in WHY. */
agc_aot *agc_aot_new(const agc_program *program, uint32_t count, agc_aot_fill *fill, const agc_trace *trace, char *why);

/* agc_aot_fits and agc_aot_new of the library in the file at PATH, for the program that agc_load took from the N bytes at
   BYTECODE. */
agc_aot *agc_aot_open(const agc_program *program, const uint8_t *bytecode, size_t n, const char *path,
                      const agc_trace *trace, char *why);

/* The same of the image of a library, SIZE bytes at IMAGE with its agc_aot_image_head first (vm/services.h), which come
   from a file that is not trusted. The code runs in a copy that stays until the process ends. */
agc_aot *agc_aot_open_image(const agc_program *program, const uint8_t *bytecode, size_t n, const uint8_t *image,
                            size_t size, const agc_trace *trace, char *why);

/* Before the run, after rt->jit and rt->schedulers are set: the turn loop finds the kernels where it enters compiled
   code (run_compiled in vm/interp.c), so a run without a JIT gets one that compiles nothing. */
void agc_aot_use(agc_runtime *rt, agc_aot *aot);

/* The kernel of FUNCTION, NULL without one or once it was dropped. */
static inline const agc_aot_function *agc_aot_at(const agc_aot *aot, uint32_t function) {
  return atomic_load_explicit(&aot->kernels[function], memory_order_relaxed);
}

/* One entry into KERNEL at the top frame of the running task, whose steps the caller has counted (vm->batch and
   vm->turn_left are right, the counter is not used until the caller sets it again). AGC_AOT_RETURN writes *RESULT and
   leaves the frame; after the other two the frame is where the interpreter goes on. A kernel that gave up is dropped for
   the rest of the run, unless the turn has to end: its function runs as if the library had none. So is one whose entries
   do too few steps to pay for themselves, when its function would run as JIT code. Never fails. */
agc_aot_status agc_aot_run(agc_vm *vm, const agc_aot_function *kernel, agc_value *result);

/* The top frame at a reload of the turn loop: enters its kernel when it has one that takes its pc. COMPILED_NONE: go on
   in the code that the JIT has for it, or the interpreter. */
compiled_result agc_aot_enter(agc_vm *vm);
compiled_result agc_aot_turn(agc_vm *vm, const agc_aot_function *kernel);

/* The lines of the aot trace at the end of a run. */
void agc_aot_report(const agc_aot *aot);

#endif
