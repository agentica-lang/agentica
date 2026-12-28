/*
 * The interpreter: agc_run_turn runs one turn of the current task (yield,
 * parked or done) under the step and cost budgets. It also runs frames,
 * registers, calls, TAIL_CALL, TRY, Int rules, closures and the List callback
 * builtins. Core layer. Design: docs/vm/05-values-execution-builtins.md §6.
 */
#include "aot.h"
#include "core.h"
#include "jit/jit.h"
#include "list_impl.h"

#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <string.h>
#if AGC_LEAF_CHECK
#include <stdio.h>
#endif

/* An opcode helper (agc_op_* in core.h) is defined inline and always inlined into turn_loop. core.h declares it
   without `inline`, so this definition is also its one external definition (C11 6.7.4p7), which a JIT calls; core.h
   must stay included before the definitions. clang's -Wstatic-in-inline (under -Wpedantic) is a false positive here,
   as the definition is not an inline definition. */
#define OP_HELPER inline __attribute__((always_inline))

/* The lookup of MAP_GET and the constructor and update opcodes, written once for the turn loop and their agc_op_*
   functions, which a JIT calls. Macros, not inline helpers: inlining a helper changed the register allocation of
   plain_turn (make layout-check). */
#define OP_MAP_GET(vm, map, key, found) agc_map_get((vm), agc_as_map((vm), (map)), (key), &(found))
#define OP_MAP(dst, vm, R, b, count)                                                            \
  do {                                                                                          \
    agc_map *m_ = agc_as_map((vm), (vm)->rt->empty_map);                                        \
    for (uint32_t k_ = 0; k_ < (count); k_++)                                                   \
      m_ = agc_map_put((vm), m_, (R)[(uint32_t)(b) + 2 * k_], (R)[(uint32_t)(b) + 2 * k_ + 1]); \
    (dst) = agc_map_value(m_);                                                                  \
  } while (0)
/* STRUCT_WITH: OLD is the receiver in R[b] and R[b+1..] the new values, in the order of U's fields. The loader checked
   the field indexes against the struct's field count. Every C creator of a struct goes through agc_builtin_struct, so
   a receiver of the declared type has that count; OP_UPDATE_FITS keeps the invariant at the write (as
   agc_struct_def_of does) so a field index can never leave the copy. The copy is linear in the field count (up to
   65535), unlike a STRUCT whose fields the program wrote one by one, so it is charged by size as CONCAT is. */
#define FOREIGN_UPDATE "invalid bytecode: struct update of another struct"
#define OP_UPDATE_FITS(old, u, structs) ((old)->type == (u)->type && (old)->n == (structs)[(u)->type].count)
#define OP_STRUCT_WITH(dst, vm, R, b, old, u)                                                                \
  do {                                                                                                       \
    agc_struct *st_ = agc_new_struct((old)->type, (old)->n);                                                 \
    memcpy(st_->fields, (old)->fields, (size_t)(old)->n * sizeof(agc_value));                                \
    for (uint32_t k_ = 0; k_ < (u)->count; k_++) st_->fields[(u)->fields[k_]] = (R)[(uint32_t)(b) + 1 + k_]; \
    (dst) = agc_struct_value(st_);                                                                           \
    agc_charge_bytes((vm), (size_t)(old)->n * sizeof(agc_value));                                            \
  } while (0)
#define OP_LIST(vm, R, b, count) \
  ((count) ? agc_list_value(agc_list_from_array(&(R)[b], (count))) : (vm)->rt->empty_list)
#define OP_STRUCT(dst, R, b, type, count)                                           \
  do {                                                                              \
    uint32_t n_ = (count);                                                          \
    agc_struct *st_ = agc_new_struct((type), n_);                                   \
    for (uint32_t k_ = 0; k_ < n_; k_++) st_->fields[k_] = (R)[(uint32_t)(b) + k_]; \
    (dst) = agc_struct_value(st_);                                                  \
  } while (0)
#define OP_ENUM(dst, R, b, v, variant)                                                       \
  do {                                                                                       \
    const agc_variant_def *v_ = (v);                                                         \
    if (v_->arity == 0) {                                                                    \
      (dst) = agc_enum_value(v_->shared);                                                    \
    } else {                                                                                 \
      agc_enum *e_ = agc_new_enum((variant), v_->arity);                                     \
      for (uint32_t k_ = 0; k_ < v_->arity; k_++) e_->payload[k_] = (R)[(uint32_t)(b) + k_]; \
      (dst) = agc_enum_value(e_);                                                            \
    }                                                                                        \
  } while (0)
#define OP_CLOSURE(dst, R, a, function, captures)                                    \
  do {                                                                               \
    uint32_t n_ = (captures);                                                        \
    agc_fn *f_ = agc_new_fn((function), n_);                                         \
    for (uint32_t k_ = 0; k_ < n_; k_++) f_->captured[k_] = (R)[(uint32_t)(a) + k_]; \
    (dst) = agc_fn_value(f_);                                                        \
  } while (0)

/* SORT_INT also sorts Refs, by their numbers (below 2^63, so in the Int order), and UInt64 values, as unsigned. */
typedef enum { SORT_INT, SORT_FLOAT, SORT_TEXT } sort_kind;

/* The result of one run_compiled call: no code ran, the turn yields or parks/done, an unsupported instruction is left
   for the opcode switch, or the new top frame (after a CALL, TAIL_CALL, CALL_VALUE or RETURN exit, or an exit from a
   native call) reloads. */
typedef enum { COMPILED_NONE, COMPILED_YIELD, COMPILED_PARKED, COMPILED_ONE, COMPILED_RELOAD, COMPILED_DONE } compiled_result;

typedef struct {
  uint64_t key;
  uint64_t item;
} sort_entry;

struct agc_native {
  agc_native_kind kind;
  uint32_t span;
  bool started;
  bool more;
  size_t count;
  int64_t cur, last, dir;
  agc_value list, fn, acc, item;
  agc_list_cursor items;
  agc_list_builder out;
  agc_value *kept;
  agc_stepper *stepper;
  /* Made by start_native or start_stepper, which nothing but its frame reaches, so finish_native frees it. The barrier
     of a callback of native code is part of its level's stack and is not. */
  bool owned;
  /* The kept items an evacuation has seen (agc_native_evac). */
  size_t kept_evacuated;
};

/* The native frame under a callback's frame (agc_task_run_nested). The callback returns into it, and its step keeps
   the value and ends the turn, so the turn loop stops there and never runs the frames below, which are copies of the
   outer turn's, kept only for stack traces. It has no `evac` hook: only the start and the end of a turn evacuate
   (run_task), and the barrier is on no stack then. */
typedef struct {
  agc_stepper stepper;
  agc_value value;
  bool done;
} nested_barrier;

/* The stack of one level of callbacks of a task (agc_task.nested): the frame and register arrays, which keep the size
   the callbacks of a native call grew them to, and the barrier and its native frame, all made at the level's first
   callback and reused by the next ones. When the native call returns, the arrays are cleared, or let go when they
   grew (agc_task_clear_nested). */
struct agc_nested_stack {
  agc_frame *frames;
  uint32_t frame_capacity;
  agc_value *regs;
  size_t reg_capacity;
  nested_barrier barrier;
  agc_native native;
};

/* Where a failure or an exit jumps: the catch of a builtin that compiled code calls, which hands it on outside
   compiled code (run_compiled), else the turn's or the run's target. */
static _Noreturn void unwind(agc_vm *vm) {
  agc_catch_buf *jit_catch = vm->jit_catch;
  if (jit_catch) {
    vm->jit_catch = NULL;
    AGC_THROW(*jit_catch);
  }
#if AGC_LEAF_CHECK
  if (vm->in_code) agc_internal_abort("a failure would longjmp across compiled code");
#endif
  if (vm->in_turn) AGC_THROW(vm->turn);
  AGC_THROW(vm->fail);
}

static _Noreturn void raise_failure(agc_vm *vm) {
  agc_stack_capture(vm, vm->outcome);
  unwind(vm);
}

/* A frame of the run of prelude frames: a function with the prelude flag,
   or a native frame (List.map and the like running a block) that a prelude frame called, which is transparent to the
   rule. Natives never sit on natives, since a native calls its callback through a frame of its own. */
static bool in_prelude_run(const agc_program *p, const agc_task *t, uint32_t at) {
  const agc_frame *frame = &t->frames[at];
  if (frame->native) {
    /* One step down is enough: a native never sits on a native, so the frame below is a function frame. */
    if (at == 0 || t->frames[at - 1].native) return false;
    frame = &t->frames[at - 1];
  }
  return frame->function < p->function_count && p->functions[frame->function].prelude;
}

/* The span a runtime error is reported at. In the user's code it is the span the instruction gave. While a prelude
   function runs, the span of its own instructions is the fixed place of its file, which tells the user nothing, so the
   error moves to the call the user wrote: the call of the outermost frame of the innermost run of prelude frames. When
   argument is not negative and that call is a CALL of the function with argument spans (the loader checked their
   range), the error is reported at the span of that argument, as a builtin does with span + 1 + i. With no frame of
   the user below the run (a crafted file that flags main, or the entry of a task) the span stays what it was. */
static uint32_t report_span(const agc_vm *vm, uint32_t span, int64_t argument) {
  const agc_task *t = vm->task;
  if (!t || !t->frames || t->frame_count == 0 || t->frame_count > t->frame_capacity) return span;
  const agc_program *p = vm->rt->program;
  uint32_t top = t->frame_count - 1;
  if (!in_prelude_run(p, t, top)) return span;
  uint32_t outer = top;
  while (outer > 0 && in_prelude_run(p, t, outer - 1)) outer--;
  if (outer == 0) return span;
  const agc_frame *caller = &t->frames[outer - 1];
  if (caller->native) return caller->native->span;
  if (caller->function >= p->function_count) return span;
  const agc_function *fn = &p->functions[caller->function];
  if (caller->pc == 0 || caller->pc > fn->count) return span;
  uint32_t call = fn->spans[caller->pc - 1];
  const agc_frame *callee = &t->frames[outer];
  const agc_instr *in = &fn->code[caller->pc - 1];
  uint32_t target = (uint32_t)in->b | ((uint32_t)in->c << 16);
  if (argument >= 0 && !callee->tail && in->op == AGC_OP_CALL && target == callee->function &&
      (uint64_t)argument < p->functions[callee->function].params)
    return call + 1 + (uint32_t)argument;
  return call;
}

void agc_fail(agc_vm *vm, const char *code, const char *message, uint32_t span) {
  agc_outcome *o = vm->outcome;
  o->kind = AGC_FAILED;
  o->code = code;
  o->message = message;
  o->message_len = strlen(message);
  o->text = NULL;
  o->span = report_span(vm, span, -1);
  raise_failure(vm);
}

void agc_fail_text(agc_vm *vm, const char *code, const agc_string *message, uint32_t span) {
  agc_fail_argument(vm, code, message, -1, span);
}

/* Inlined in both callers, so agc_fail_again below plain_turn does not move it (make layout-check). */
static inline __attribute__((always_inline)) agc_outcome *text_failure(agc_vm *vm, const char *code,
                                                                       const agc_string *message, uint32_t span) {
  agc_outcome *o = vm->outcome;
  o->kind = AGC_FAILED;
  o->code = code;
  o->text = message;
  o->message = message->data;
  o->message_len = message->bytes;
  o->span = span;
  return o;
}

void agc_fail_argument(agc_vm *vm, const char *code, const agc_string *message, int64_t argument, uint32_t span) {
  text_failure(vm, code, message, report_span(vm, span, argument));
  raise_failure(vm);
}

void agc_exit(agc_vm *vm, int64_t code) {
  vm->outcome->kind = AGC_EXITED;
  vm->outcome->exit_code = code;
  unwind(vm);
}

void agc_stop(agc_vm *vm, int sig) {
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_SCHED, "stop signal=%d", sig);
  agc_exit(vm, 128 + sig);
}

agc_task *agc_new_task(agc_vm *vm) {
  agc_task *t = agc_alloc(sizeof(agc_task));
  t->id = atomic_fetch_add(&vm->rt->next_task_id, 1);
  t->state = AGC_TASK_READY;
  t->result = agc_void();
  return t;
}

/* A scheduler context of RT: every one is made here, because a zeroed timer heap would say a timer is due at once
   (agc_timers in port.h). Its failures go to its own record until agc_vm_init points the first context at rt. */
void agc_vm_init_context(agc_vm *vm, agc_runtime *rt) {
  memset(vm, 0, sizeof *vm);
  vm->rt = rt;
  vm->outcome = &vm->own;
  atomic_init(&vm->timers.next_due, UINT64_MAX);
}

void agc_vm_init(agc_vm *vm, const agc_program *program, FILE *out, FILE *err, int64_t max_steps) {
  agc_runtime *rt = agc_alloc(sizeof(agc_runtime));
  rt->program = program;
  rt->out.file = out;
  rt->out.fd = -1;
  rt->err.file = err;
  rt->err.fd = -1;
  atomic_init(&rt->steps_left, max_steps);
  rt->in.fd = -1;
  rt->flush_timeout = AGC_FLUSH_TIMEOUT_MS;
  rt->hash_key[0] = 0x0706050403020100ULL;
  rt->hash_key[1] = 0x0f0e0d0c0b0a0908ULL;
  rt->args = agc_list_value(agc_list_from_array(NULL, 0));
  rt->empty_list = agc_list_value(agc_list_from_array(NULL, 0));
  /* A Set is the map under another tag, so the empty Map and Set are one object. */
  agc_map *empty = agc_new_map();
  rt->empty_map = agc_map_value(empty);
  rt->empty_set = agc_set_value(empty);
  rt->empty_string = agc_new_string(0, 0);
  rt->error_struct = agc_error_struct(program);
  rt->kinds = agc_error_kinds();
  for (size_t c = 0; c < AGC_ASCII_CHARS; c++) {
    char ch = (char)c;
    rt->chars[c] = agc_make_string(&ch, 1, 1);
  }
  atomic_init(&rt->next_task_id, 1);
  atomic_init(&rt->next_ref, 0);
  rt->runq = agc_runq_new();
  rt->sync = agc_lock_new("sync");
  rt->out.lock = agc_lock_new("stdout");
  rt->err.lock = agc_lock_new("stderr");
  agc_log_init(&rt->log);
  agc_trace_parse(&rt->trace, NULL, 2);
  rt->schedulers = 1;
  rt->max_depth = AGC_DEFAULT_DEPTH;
  agc_vm_init_context(vm, rt);
  vm->outcome = &rt->outcome;
  rt->main = vm->task = agc_new_task(vm);
  agc_random_seed(&vm->task->random, 0);
}

void agc_charge(agc_vm *vm, uint64_t units) {
  agc_task *t = vm->task;
  uint64_t room = (uint64_t)INT64_MAX - (uint64_t)t->turn_cost;
  t->turn_cost += (int64_t)(units < room ? units : room);
}

void agc_charge_bytes(agc_vm *vm, size_t bytes) { agc_charge(vm, bytes / AGC_COST_BYTES); }

static void sync_budget(agc_vm *vm) {
  int64_t spent = vm->stop_set - vm->next_stop;
  vm->turn_left -= spent;
  vm->batch -= spent;
  vm->stop_set = vm->next_stop;
}

static void set_counter(agc_vm *vm) {
  int64_t c = vm->turn_left < vm->batch ? vm->turn_left : vm->batch;
  /* With the profile on, no STEP takes the fast path in the loop, so step_slow sees each one and counts it. */
  if (c < 0 || AGC_PROFILE_ON(vm)) c = 0;
#ifdef AGC_NO_GC
  /* Past the soft allocation limit the next STEP takes the slow path, which ends the run (agc_alloc_limit_check). */
  if (agc_alloc_over_limit()) c = 0;
#endif
  vm->next_stop = vm->stop_set = c;
}

static void take_steps(agc_vm *vm, int64_t want) {
  int64_t left = atomic_load(&vm->rt->steps_left);
  int64_t got;
  do {
    got = left < want ? left : want;
  } while (!atomic_compare_exchange_weak(&vm->rt->steps_left, &left, left - got));
  vm->batch += got;
  vm->turn_taken += got;
}

static void end_turn_now(agc_vm *vm) {
  vm->yield = true;
  vm->next_stop = vm->stop_set = 0;
}

void agc_turn_begin(agc_vm *vm) {
  vm->turn_left = AGC_TURN_STEPS;
  vm->batch = 0;
  vm->turn_taken = 0;
  vm->turn_cost_used = 0;
  vm->yield = false;
  take_steps(vm, AGC_TURN_STEPS);
  set_counter(vm);
}

/* Ends the turn and returns the steps it spent, which the scheduler adds to the task's count. */
uint64_t agc_turn_finish(agc_vm *vm) {
  sync_budget(vm);
  uint64_t spent = (uint64_t)(vm->turn_taken - vm->batch);
  if (vm->batch > 0) atomic_fetch_add(&vm->rt->steps_left, vm->batch);
  vm->batch = 0;
  vm->turn_taken = 0;
  vm->next_stop = vm->stop_set = 0;
  return spent;
}

/* The steps the running task has spent: those of its finished turns and those of this one so far. Steps count only
   STEP instructions and the steps the interpreter and builtins count, so the number is the same on every run of the
   same work, with or without the profile. */
uint64_t agc_task_steps(const agc_vm *vm) {
  int64_t pending = vm->stop_set - vm->next_stop;
  return vm->task->steps + (uint64_t)(vm->turn_taken - vm->batch + pending);
}

/* The profile hooks (AGENTICA_VM_TRACE=profile) are out of line and cold. The loop itself is built twice, with and
 * without the hooks (turn_loop), so a run without the profile has the code it had before. */
#define PROFILE_HOOK __attribute__((noinline, cold))

/* True when frame AT of T is the native frame that runs STEPPER: a Profile.measure whose block has not returned. */
bool agc_frame_runs(const agc_task *t, uint32_t at, const agc_stepper *stepper) {
  if (at >= t->frame_count) return false;
  const agc_native *st = t->frames[at].native;
  return st && st->kind == AGC_NATIVE_STEPPER && st->stepper == stepper;
}

/* The name of FRAME in a folded stack: a function, the builtin of a native frame, or the label of a Profile.measure.
   A native frame always sits on the function frame CALLER whose CALL_BUILTIN started it, and that frame's pc is just
   past the call, so the builtin's index is read there and the native frame need not keep it. The barrier of a callback
   of native code sits on the frame that called Native.call, so it reads as that builtin. */
static uint64_t frame_code(const agc_vm *vm, const agc_frame *frame, const agc_frame *caller) {
  const agc_native *st = frame->native;
  if (!st) return AGC_PROFILE_CODE(AGC_PROFILE_FUNCTION, frame->function);
  if (st->kind == AGC_NATIVE_STEPPER && st->stepper->step == agc_profile_measure_step)
    return AGC_PROFILE_CODE(AGC_PROFILE_LABEL, agc_profile_measure_label(st->stepper));
  const agc_program *p = vm->rt->program;
  if (!caller || caller->native || caller->function >= p->function_count || caller->pc == 0 ||
      caller->pc > p->functions[caller->function].count)
    return AGC_PROFILE_CODE(AGC_PROFILE_BUILTIN, UINT32_MAX);
  const agc_instr *in = &p->functions[caller->function].code[caller->pc - 1];
  if (in->op != AGC_OP_CALL_BUILTIN) return AGC_PROFILE_CODE(AGC_PROFILE_BUILTIN, UINT32_MAX);
  return AGC_PROFILE_CODE(AGC_PROFILE_BUILTIN, (uint32_t)in->b | ((uint32_t)in->c << 16));
}

/* Frame K, counted from the outermost, of the N frames of T: its own and, under callbacks of native code that run now,
   those of the segments below (agc_frame_segment). *CALLER is set to the frame under it, or NULL. */
static const agc_frame *stack_frame(const agc_task *t, uint32_t n, uint32_t k, const agc_frame **caller) {
  agc_frame_segment level = {t->frames, t->frame_count, t->below};
  uint32_t first = n - level.count;
  while (k < first) {
    // cchecker: ignore CC-TIDY-CLANG-ANALYZER-CORE-NULLDEREFERENCE: N counts every segment, so one is below
    level = *level.below;
    first -= level.count;
  }
  uint32_t at = k - first;
  const agc_frame_segment *under = level.below;
  *caller = at > 0 ? &level.frames[at - 1] : under && under->count ? &under->frames[under->count - 1] : NULL;
  return &level.frames[at];
}

/* One sample of the folded output: the frames of the running task, outermost first, with WEIGHT steps. A stack deeper
   than AGC_PROFILE_FRAMES keeps its outer and inner halves around one "..." frame. */
static void profile_sample(agc_vm *vm, uint64_t weight) {
  const agc_task *t = vm->task;
  uint64_t *codes = vm->profile->frames;
  uint32_t n = t->frame_count, kept = 0, half = AGC_PROFILE_FRAMES / 2;
  for (const agc_frame_segment *s = t->below; s; s = s->below) n += s->count;
  for (uint32_t k = 0; k < n; k++) {
    if (n > AGC_PROFILE_FRAMES && k == half) {
      codes[kept++] = AGC_PROFILE_CODE(AGC_PROFILE_CUT, 0);
      k = n - (AGC_PROFILE_FRAMES - half - 1);
    }
    const agc_frame *caller;
    const agc_frame *frame = stack_frame(t, n, k, &caller);
    codes[kept++] = frame_code(vm, frame, caller);
  }
  agc_profile_add_stack(vm->profile, codes, kept, weight);
}

/* The first RAN steps of a STEP of N, or of one pass of a native loop, go to the function that runs them. With folded output, every
   `every` steps of the run take a sample, weighted by the steps it stands for. */
static PROFILE_HOOK void profile_steps(agc_vm *vm, int64_t n, int64_t ran) {
  const agc_task *t = vm->task;
  if (t->frame_count == 0) return;
  agc_profile *profile = vm->profile;
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  profile->steps[frame->native ? profile->functions : frame->function] += (uint64_t)ran;
  if (profile->cover && !frame->native)
    agc_cover_step(profile->cover, &vm->rt->program->functions[frame->function], frame->pc, n, ran);
  if (!profile->every) return;
  if ((uint64_t)ran < profile->left) {
    profile->left -= (uint64_t)ran;
    return;
  }
  uint64_t over = (uint64_t)ran - profile->left;
  profile->left = profile->every - over % profile->every;
  profile_sample(vm, (1 + over / profile->every) * profile->every);
}

static PROFILE_HOOK void profile_call(agc_vm *vm, uint32_t function) { vm->profile->calls[function]++; }

static PROFILE_HOOK void profile_builtin_call(agc_vm *vm, uint32_t id) {
  vm->profile->builtin_calls[id]++;
  vm->profile->builtin_native++;
}

/* The count of one instruction and of its pair with the one before it in the frame (*BEFORE, AGC_OP_COUNT for none).
   It runs once per instruction, so it is inline: only the copy of turn_loop that has `profiling` true calls it. An
   opcode out of range is left to the loop's own failure. */
static inline __attribute__((always_inline)) void profile_op(agc_profile *profile, uint32_t *before, uint32_t op) {
  if (op >= AGC_OP_COUNT) return;
  profile->ops[op]++;
  if (*before < AGC_OP_COUNT) profile->pairs[*before * AGC_OP_COUNT + op]++;
  *before = op;
}

/* The call of a builtin. Once the VM is shared (agc_share) a builtin whose row is marked `shared` runs with rt->sync
 * held, so the task tree, the waiter lists, the handles and the logger table are seen by one scheduler at a time. The lock is not held when the builtin returns: a builtin that must wait registers the wait and returns,
 * and the task parks outside the lock. A builtin that fails leaves the lock to agc_sync_reset. */
static inline agc_value call_builtin(agc_vm *vm, const agc_builtin *b, agc_value *args, uint32_t span) {
  if (__builtin_expect(vm->rt->shared, 0) && b->shared) {
    agc_sync_take(vm);
    agc_value result = b->fn(vm, args, span);
    agc_sync_drop(vm);
    return result;
  }
  return b->fn(vm, args, span);
}

#if AGC_LEAF_CHECK
/* The call of a leaf builtin (agc_builtin.leaf), checked: any work that the generic tail of CALL_BUILTIN would have
   handled stops the run. */
static inline agc_value call_leaf(agc_vm *vm, const agc_builtin *b, agc_value *args, uint32_t span) {
  agc_call_rule rule = agc_call_rule_take(vm);
  agc_value result = b->fn(vm, args, span);
  agc_call_rule_check(vm, &rule, b, true);
  return result;
}
#else
/* The call of a leaf builtin (agc_builtin.leaf). A leaf row is never shared, so the caller takes no lock; a leaf that
   reads shared state takes rt->sync and drops it itself (agc_builtin.leaf). */
static inline agc_value call_leaf(agc_vm *vm, const agc_builtin *b, agc_value *args, uint32_t span) {
  return b->fn(vm, args, span);
}
#endif

/* A builtin call with its count and time: the time of the call itself, so a builtin that parks is timed until it
 * does. A LEAF call goes through call_leaf, so the check of the leaf rule runs under the profile too. */
static PROFILE_HOOK agc_value profile_builtin(agc_vm *vm, const agc_builtin *b, uint32_t id, agc_value *args,
                                              uint32_t span, bool leaf) {
  /* A profile of --coverage alone writes no report: it skips the clock. */
  bool timed = vm->profile->report;
  uint64_t began = timed ? agc_trace_now() : 0;
  agc_value result = leaf ? call_leaf(vm, b, args, span) : call_builtin(vm, b, args, span);
  vm->profile->builtin_calls[id]++;
  if (timed) vm->profile->builtin_ns[id] += agc_trace_now() - began;
  return result;
}

/* The budget stops inside a STEP of N: the steps up to and including the one it stops at ran, the rest did not. */
static __attribute__((noinline, cold)) _Noreturn void step_limit(agc_vm *vm, int64_t n, uint32_t span) {
  if (AGC_PROFILE_ON(vm)) profile_steps(vm, n, vm->batch + 1);
  agc_fail(vm, "RUNTIME-STEP-LIMIT", "execution step budget exhausted", span + (uint32_t)vm->batch);
}

static void step_slow(agc_vm *vm, int64_t n, uint32_t span) {
#ifdef AGC_NO_GC
  agc_alloc_limit_check();
#endif
  sync_budget(vm);
  if (vm->batch < n) take_steps(vm, n - vm->batch + AGC_TURN_STEPS);
  if (vm->batch < n) step_limit(vm, n, span);
  if (AGC_PROFILE_ON(vm)) profile_steps(vm, n, n);
  vm->batch -= n;
  vm->turn_left -= n;
  if (vm->turn_left <= 0) {
    end_turn_now(vm);
    return;
  }
  set_counter(vm);
}

static void count_step(agc_vm *vm, uint32_t span) {
  if (vm->next_stop > 1) {
    vm->next_stop--;
    return;
  }
  step_slow(vm, 1, span);
}

/* One step for a builtin that starts work of its own, as the interpreter counts one for each callback it makes. */
void agc_count_step(agc_vm *vm, uint32_t span) { count_step(vm, span); }

bool agc_step_turn(agc_vm *vm, uint32_t span) {
  count_step(vm, span);
  return vm->yield;
}

static bool apply_cost(agc_vm *vm) {
  int64_t c = vm->task->turn_cost;
  vm->task->turn_cost = 0;
  if (vm->rt->no_turn_cost) return false;
  vm->turn_cost_used = vm->turn_cost_used < INT64_MAX - c ? vm->turn_cost_used + c : INT64_MAX;
  sync_budget(vm);
  vm->turn_left = vm->turn_left > INT64_MIN + c ? vm->turn_left - c : INT64_MIN;
  if (vm->turn_left <= 0) {
    end_turn_now(vm);
    return true;
  }
  set_counter(vm);
  return false;
}

bool agc_turn_charge(agc_vm *vm) { return vm->task->turn_cost && apply_cost(vm); }

#define FIRST_REGISTERS 15
#define FIRST_FRAMES 7

/* A stack array grows through 2^k - 1 items, from FIRST: with the byte that libgc adds to each object for interior
   pointers, an array of 2^k items of 16 or 32 bytes took the next size class, and from 2 KB on twice its size. A task
   starts with a small stack (a monitor's wrap runs in a task of its own, #2142) and grows it as it calls deeper.
   Out of line, so the clamp does not move plain_turn (make layout-check); only a grow calls it. */
static __attribute__((noinline)) size_t stack_capacity(size_t capacity, size_t first, size_t needed) {
  if (!capacity) capacity = first;
  while (capacity < needed) capacity = capacity * 2 + 1;
  return capacity > AGC_MAX_REGISTERS ? AGC_MAX_REGISTERS : capacity;
}

static void ensure_registers(agc_vm *vm, agc_task *t, size_t needed, uint32_t span) {
  if (needed <= t->reg_capacity) return;
  if (needed > AGC_MAX_REGISTERS) agc_fail(vm, "RUNTIME-STACK-OVERFLOW", "call depth limit exceeded", span);
  size_t capacity = stack_capacity(t->reg_capacity, FIRST_REGISTERS, needed);
  agc_value *regs = agc_alloc(agc_size_mul(capacity, sizeof(agc_value)));
  if (t->reg_capacity) memcpy(regs, t->regs, t->reg_capacity * sizeof(agc_value));
  t->regs = regs;
  t->reg_capacity = capacity;
}

static agc_frame *new_frame(agc_task *t) {
  if (t->frame_count == t->frame_capacity) {
    uint32_t capacity = (uint32_t)stack_capacity(t->frame_capacity, FIRST_FRAMES, (size_t)t->frame_count + 1);
    agc_frame *frames = agc_alloc(agc_size_mul(capacity, sizeof(agc_frame)));
    if (t->frame_count) memcpy(frames, t->frames, t->frame_count * sizeof(agc_frame));
    t->frames = frames;
    t->frame_capacity = capacity;
  }
  return &t->frames[t->frame_count++];
}

static void push_frame(agc_vm *vm, agc_task *t, uint32_t function, uint32_t base, uint32_t ret, uint32_t span) {
  if (t->depth >= vm->rt->max_depth) agc_fail(vm, "RUNTIME-STACK-OVERFLOW", "call depth limit exceeded", span);
  ensure_registers(vm, t, (size_t)base + vm->rt->program->functions[function].registers, span);
  agc_frame *frame = new_frame(t);
  frame->function = function;
  frame->pc = 0;
  frame->base = base;
  frame->ret = ret;
  frame->tail = false;
  frame->native = NULL;
  t->depth++;
}

static void call_value(agc_vm *vm, agc_task *t, agc_value value, uint32_t window, const agc_value *args, uint32_t argc,
                       uint32_t ret, uint32_t span) {
  const agc_program *p = vm->rt->program;
  const agc_fn *fn = agc_as_fn(vm, value);
  /* agc_fn_takes, written out: the call made gcc lay out this hot function another way. */
  if (fn->function >= p->function_count || p->functions[fn->function].params != argc ||
      p->functions[fn->function].captures != fn->n)
    agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: function value does not match its call", span);
  /* The one profile test left in a normal build: these two entries are shared by both copies of the turn loop. */
  if (AGC_PROFILE_ON(vm)) profile_call(vm, fn->function);
  push_frame(vm, t, fn->function, window, ret, span);
  agc_value *R = t->regs + window;
  if (args) memcpy(R, args, (size_t)argc * sizeof(agc_value));
  if (fn->n) memcpy(R + argc, fn->captured, (size_t)fn->n * sizeof(agc_value));
}

void agc_task_call(agc_vm *vm, agc_task *t, agc_value fn, uint32_t window, const agc_value *args, uint32_t argc,
                   uint32_t ret, uint32_t span) {
  call_value(vm, t, fn, window, args, argc, ret, span);
}

void agc_task_enter(agc_vm *vm, agc_task *t, uint32_t function) {
  /* Like call_value: a profile test that a normal build still pays, once per task start. */
  if (AGC_PROFILE_ON(vm)) profile_call(vm, function);
  push_frame(vm, t, function, 0, 0, 0);
}

static void finish_native(agc_vm *vm, agc_value result) {
  agc_task *t = vm->task;
  agc_frame *frame = &t->frames[t->frame_count - 1];
  agc_native *st = frame->native;
  uint32_t base = frame->base;
  frame->native = NULL;
  t->frame_count--;
  t->regs[base] = result;
  /* RESULT is built: a filter's list copied its kept items, and the callers of finish_native return without reading
     the state again. */
  if (st->owned) {
    if (st->kind == AGC_NATIVE_FILTER) agc_free(st->kept);
    agc_free(st);
  }
  if (t->turn_cost) apply_cost(vm);
}

static uint64_t int_order(int64_t i) { return (uint64_t)i ^ ((uint64_t)1 << 63); }

static uint64_t float_order(double d) {
  if (isnan(d)) return UINT64_MAX;
  if (d == 0) d = 0;
  uint64_t bits;
  memcpy(&bits, &d, sizeof bits);
  return (bits >> 63) ? ~bits : bits | ((uint64_t)1 << 63);
}

static bool entry_less(sort_kind kind, const sort_entry *x, const sort_entry *y) {
  if (kind != SORT_TEXT) return x->key < y->key;
  const agc_string *a = (const agc_string *)(uintptr_t)x->key, *b = (const agc_string *)(uintptr_t)y->key;
  size_t n = a->bytes < b->bytes ? a->bytes : b->bytes;
  int order = n ? memcmp(a->data, b->data, n) : 0;
  return order < 0 || (order == 0 && a->bytes < b->bytes);
}

static sort_entry *sort_entries(agc_vm *vm, const agc_list *keys, size_t n, sort_kind kind, bool carry) {
  size_t bytes = agc_size_mul(n, sizeof(sort_entry));
  sort_entry *entries = kind == SORT_TEXT ? agc_alloc(bytes) : agc_alloc_atomic(bytes);
  agc_list_cursor cursor;
  agc_value key;
  bool unsigned_keys = agc_is(agc_list_get(keys, 0), AGC_T_UINT64);
  agc_list_cursor_begin(&cursor, keys, 0);
  for (size_t k = 0; agc_list_cursor_next(&cursor, &key); k++) {
    entries[k].item = carry ? agc_value_word(key) : k;
    if (kind == SORT_INT && unsigned_keys)
      entries[k].key = agc_as_uint64(vm, key);
    else if (kind == SORT_INT)
      entries[k].key = int_order(agc_is(key, AGC_T_REF) ? (int64_t)agc_as_ref(vm, key) : agc_as_int(vm, key));
    else if (kind == SORT_FLOAT)
      entries[k].key = float_order(agc_as_float(vm, key));
    else
      entries[k].key = (uint64_t)(uintptr_t)agc_as_string(vm, key);
  }
  return entries;
}

/* 1 when the keys never decrease, -1 when each is below the one before, else 0 */
static int sort_direction(sort_kind kind, const sort_entry *entries, size_t n) {
  bool up = true, down = true;
  for (size_t k = 1; k < n && (up || down); k++) {
    bool below = entry_less(kind, &entries[k], &entries[k - 1]);
    up = up && !below;
    down = down && below;
  }
  return up ? 1 : down ? -1 : 0;
}

static const sort_entry *sort_merge(sort_kind kind, sort_entry *from, sort_entry *to, size_t n) {
  for (size_t width = 1; width < n; width *= 2) {
    for (size_t lo = 0; lo < n; lo += 2 * width) {
      size_t mid = n - lo < width ? n : lo + width;
      size_t hi = n - mid < width ? n : mid + width;
      size_t i = lo, j = mid, k = lo;
      while (i < mid && j < hi) to[k++] = entry_less(kind, &from[j], &from[i]) ? from[j++] : from[i++];
      while (i < mid) to[k++] = from[i++];
      while (j < hi) to[k++] = from[j++];
    }
    sort_entry *swap = from;
    from = to;
    to = swap;
  }
  return from;
}

agc_value agc_sort_by_keys(agc_vm *vm, const agc_list *items, const agc_list *keys) {
  size_t n = agc_list_len(items);
  if (n < 2) return agc_list_value((agc_list *)items);
  uint64_t rounds = 0;
  for (size_t width = 1; width < n; width *= 2) rounds++;
  agc_charge(vm, (uint64_t)n * rounds);
  agc_value first = agc_list_get(keys, 0);
  sort_kind kind = agc_is(first, AGC_T_STRING) ? SORT_TEXT : agc_is(first, AGC_T_FLOAT) ? SORT_FLOAT : SORT_INT;
  bool carry = items == keys && agc_list_kind(items);
  sort_entry *entries = sort_entries(vm, keys, n, kind, carry);
  int direction = sort_direction(kind, entries, n);
  if (direction > 0) return agc_list_value((agc_list *)items);
  if (direction < 0) return agc_list_value(agc_list_reverse(items));
  size_t bytes = agc_size_mul(n, sizeof(sort_entry));
  sort_entry *scratch = kind == SORT_TEXT ? agc_alloc(bytes) : agc_alloc_atomic(bytes);
  const sort_entry *order = sort_merge(kind, entries, scratch, n);
  agc_list_builder sorted;
  agc_list_builder_sized(&sorted, n);
  if (carry) {
    uint32_t tag = agc_list_kind(items);
    for (size_t k = 0; k < n; k++) agc_list_builder_push(&sorted, agc_word_value(tag, order[k].item));
  } else {
    for (size_t k = 0; k < n; k++) agc_list_builder_push(&sorted, list_get(items, order[k].item));
  }
  return agc_list_value(agc_list_builder_finish(&sorted));
}

static bool counting(agc_native_kind kind) {
  return kind == AGC_NATIVE_RANGE_EACH || kind == AGC_NATIVE_TIMES || kind == AGC_NATIVE_UPTO ||
         kind == AGC_NATIVE_DOWNTO;
}

static void resume_stepper(agc_vm *vm) {
  agc_task *t = vm->task;
  agc_frame *frame = &t->frames[t->frame_count - 1];
  agc_native *st = frame->native;
  uint32_t base = frame->base;
  bool locked = !st->stepper->unlocked;
  if (locked) agc_sync_take(vm);
  agc_step next = st->stepper->step(vm, st->stepper, t->regs[base]);
  if (locked) agc_sync_drop(vm);
  /* An unlocked step locks its own sections (port.h) and must return with them closed, a park included. */
  else if (vm->sync_depth)
    agc_fail(vm, "RUNTIME-INTERNAL", "an unlocked step returned holding rt->sync", st->span);
  switch (next.kind) {
    case AGC_STEP_CALL:
    case AGC_STEP_CALL2:
    case AGC_STEP_CALL0: {
      count_step(vm, st->span);
      agc_value args[2] = {next.value, next.second};
      agc_value fn = agc_is(next.fn, AGC_T_VOID) ? st->fn : next.fn;
      uint32_t argc = next.kind == AGC_STEP_CALL2 ? 2 : next.kind == AGC_STEP_CALL0 ? 0 : 1;
      call_value(vm, t, fn, base + 1, args, argc, base, st->span);
      t->turn_cost++;
      apply_cost(vm);
      return;
    }
    case AGC_STEP_WAIT:
      if (!t->parking) agc_fail(vm, "RUNTIME-INTERNAL", "a step waited without parking", st->span);
      t->park_reg = base;
      return;
    case AGC_STEP_YIELD:
      /* The caller of resume_native returns AGC_TURN_YIELD when vm->yield is set; without it, it would run the
         native frame as bytecode. The frame stays, and the next turn resumes the step with a Void `last`. */
      if (!vm->yield) agc_fail(vm, "RUNTIME-INTERNAL", "a step yielded with turn left", st->span);
      t->regs[base] = agc_void();
      return;
    case AGC_STEP_END: finish_native(vm, next.value); return;
  }
}

static void resume_native(agc_vm *vm) {
  agc_task *t = vm->task;
  agc_frame *frame = &t->frames[t->frame_count - 1];
  agc_native *st = frame->native;
  uint32_t base = frame->base;
  if (st->kind == AGC_NATIVE_STEPPER) {
    resume_stepper(vm);
    return;
  }
  if (counting(st->kind)) {
    if (!st->more) {
      finish_native(vm, agc_void());
      return;
    }
    count_step(vm, st->span);
    agc_value arg = agc_int(st->cur);
    st->more = st->cur != st->last;
    if (st->more) st->cur += st->dir;
    call_value(vm, t, st->fn, base + 1, &arg, 1, base, st->span);
    return;
  }
  if (st->started) {
    agc_value got = t->regs[base];
    switch (st->kind) {
      case AGC_NATIVE_MAP:
      case AGC_NATIVE_SORT_BY: agc_list_builder_push(&st->out, got); break;
      case AGC_NATIVE_FILTER:
        if (agc_as_bool(vm, got)) st->kept[st->count++] = st->item;
        break;
      case AGC_NATIVE_ANY:
        if (agc_as_bool(vm, got)) {
          finish_native(vm, agc_bool(true));
          return;
        }
        break;
      case AGC_NATIVE_ALL:
        if (!agc_as_bool(vm, got)) {
          finish_native(vm, agc_bool(false));
          return;
        }
        break;
      case AGC_NATIVE_REDUCE: st->acc = got; break;
      default: break;
    }
  }
  st->started = true;
  if (agc_list_cursor_next(&st->items, &st->item)) {
    agc_value args[2];
    uint32_t argc = 0;
    if (st->kind == AGC_NATIVE_REDUCE) args[argc++] = st->acc;
    args[argc++] = st->item;
    call_value(vm, t, st->fn, base + 1, args, argc, base, st->span);
    t->turn_cost++;
    apply_cost(vm);
    return;
  }
  agc_value result = agc_void();
  switch (st->kind) {
    case AGC_NATIVE_MAP: result = agc_list_value(agc_list_builder_finish(&st->out)); break;
    case AGC_NATIVE_FILTER: result = agc_list_value(agc_list_from_array(st->kept, st->count)); break;
    case AGC_NATIVE_ANY: result = agc_bool(false); break;
    case AGC_NATIVE_ALL: result = agc_bool(true); break;
    case AGC_NATIVE_REDUCE: result = st->acc; break;
    case AGC_NATIVE_SORT_BY:
      result = agc_sort_by_keys(vm, agc_as_list(vm, st->list), agc_list_builder_finish(&st->out));
      break;
    default: break;
  }
  finish_native(vm, result);
}

static void push_native(agc_vm *vm, agc_native *st, uint32_t base) {
  agc_frame *frame = new_frame(vm->task);
  frame->function = 0;
  frame->pc = 0;
  frame->base = base;
  frame->ret = base;
  frame->tail = false;
  frame->native = st;
  resume_native(vm);
}

static void start_native(agc_vm *vm, agc_native_kind kind, uint32_t base, uint32_t span) {
  agc_native *st = agc_alloc(sizeof(agc_native));
  const agc_value *args = vm->task->regs + base;
  st->owned = true;
  st->kind = kind;
  st->span = span;
  if (counting(kind)) {
    st->dir = 1;
    if (kind == AGC_NATIVE_RANGE_EACH) {
      st->more = agc_range_bounds(agc_as_range(vm, args[0]), &st->cur, &st->last);
      st->fn = args[1];
    } else if (kind == AGC_NATIVE_TIMES) {
      int64_t n = agc_as_int(vm, args[0]);
      st->more = n > 0;
      st->cur = 0;
      st->last = st->more ? n - 1 : 0;
      st->fn = args[1];
    } else {
      st->cur = agc_as_int(vm, args[0]);
      st->last = agc_as_int(vm, args[1]);
      st->fn = args[2];
      if (kind == AGC_NATIVE_DOWNTO) st->dir = -1;
      st->more = kind == AGC_NATIVE_DOWNTO ? st->cur >= st->last : st->cur <= st->last;
    }
    agc_as_fn(vm, st->fn);
  } else {
    st->list = args[0];
    if (kind == AGC_NATIVE_REDUCE) {
      st->acc = args[1];
      st->fn = args[2];
    } else {
      st->fn = args[1];
    }
    const agc_list *items = agc_as_list(vm, st->list);
    size_t len = agc_list_len(items);
    agc_as_fn(vm, st->fn);
    agc_list_cursor_begin(&st->items, items, 0);
    if (kind == AGC_NATIVE_MAP || kind == AGC_NATIVE_SORT_BY) agc_list_builder_sized(&st->out, len);
    if (kind == AGC_NATIVE_FILTER) st->kept = agc_alloc(agc_size_mul(len, sizeof(agc_value)));
  }
  push_native(vm, st, base);
}

/* The stepper that agc_task_call_block names. Never written: start_stepper only compares its address. */
static const agc_stepper call_block = {0};

void agc_task_call_block(agc_vm *vm) { vm->task->stepper = (agc_stepper *)(uintptr_t)&call_block; }

static void start_stepper(agc_vm *vm, const agc_builtin *b, uint32_t base, uint32_t span) {
  agc_task *t = vm->task;
  if (t->stepper == &call_block) {
    /* The block's frame returns straight to the call's register; the step and the turn cost are a stepper call's. */
    t->stepper = NULL;
    count_step(vm, span);
    call_value(vm, t, t->regs[base + b->arity - 1], base + 1, NULL, 0, base, span);
    t->turn_cost++;
    apply_cost(vm);
    return;
  }
  agc_native *st = agc_alloc(sizeof(agc_native));
  st->owned = true;
  st->kind = AGC_NATIVE_STEPPER;
  st->span = span;
  st->stepper = t->stepper;
  st->fn = t->regs[base + b->arity - 1];
  t->stepper = NULL;
  /* A stepper with no block (the terminals of Lazy) names the function of each call in its step. */
  if (st->stepper->no_block)
    st->fn = agc_void();
  else
    agc_as_fn(vm, st->fn);
  push_native(vm, st, base);
}

static void replace_frame(agc_vm *vm, uint32_t function, uint32_t window, uint32_t span) {
  agc_task *t = vm->task;
  agc_frame *frame = &t->frames[t->frame_count - 1];
  const agc_function *callee = &vm->rt->program->functions[function];
  ensure_registers(vm, t, (size_t)frame->base + callee->registers, span);
  agc_value *R = t->regs + frame->base;
  memmove(R, R + window, (size_t)callee->params * sizeof(agc_value));
  frame->function = function;
  frame->pc = 0;
  frame->tail = true;
}

/* The failed try of a block that a Lazy terminal called (TRY_STEP, docs/vm/03-ir-and-bytecode.md §4.2): the error
   goes back to that terminal as for TRY, marked as an escape, so the terminal ends the pipeline with it instead of
   taking it as the block's value. The frame below must be the stepper of a Lazy terminal (agc_stepper.lazy); any other
   native frame, such as File.each_line, Profile.measure or List.map, is bytecode the front end never writes. Out of
   line and only on the failure path, so TRY and the loop keep their shape. */
static __attribute__((noinline, cold)) void mark_escape(agc_vm *vm, agc_task *t, uint32_t span) {
  agc_native *below = t->frame_count >= 2 ? t->frames[t->frame_count - 2].native : NULL;
  if (!below || below->kind != AGC_NATIVE_STEPPER || !below->stepper->lazy)
    agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: try-step outside a Lazy block", span);
  below->stepper->escaped = true;
}

static bool return_value(agc_vm *vm, agc_value result) {
  agc_task *t = vm->task;
  uint32_t ret = t->frames[t->frame_count - 1].ret;
  t->frame_count--;
  t->depth--;
  if (t->frame_count == 0) {
    t->result = result;
    return false;
  }
  t->regs[ret] = result;
  if (t->frames[t->frame_count - 1].native) resume_native(vm);
  return true;
}

/* Shared by the interpreted CALL case and the JIT's CALL boundary exit. The generated function has returned before
   this can grow the frame or register arrays or fail with agc_fail. */
static void call_instruction(agc_vm *vm, agc_task *t, uint32_t function, uint32_t base, uint16_t window, uint32_t span,
                             bool profiling) {
  if (profiling) profile_call(vm, function);
  push_frame(vm, t, function, base + window, base + window, span);
}

/* Shared by the interpreted RETURN case and the JIT's RETURN boundary exit. */
static bool return_instruction(agc_vm *vm, agc_value result) { return return_value(vm, result); }

static inline __attribute__((always_inline)) bool tags_are(const agc_value *a, const agc_value *b, agc_tag tag) {
  return a->tag == (uint32_t)tag && b->tag == (uint32_t)tag;
}

/* 1 when the values are equal, 0 when not, -1 for a pair of values that has no equality (hand-made bytecode): never a
   raw truthy int from libc, which -1 would be mistaken for. The tag tests come first, so the checked accessors after
   them never fail (the compiler drops their second test). Kept out of line, as gcc built it before the helpers took
   pointers: the turn loop is sensitive to its register use. */
static __attribute__((noinline)) int equal_values(agc_vm *vm, const agc_value *x, const agc_value *y) {
  if (tags_are(x, y, AGC_T_INT)) return agc_as_int(vm, *x) == agc_as_int(vm, *y);
  if (tags_are(x, y, AGC_T_FLOAT)) return agc_as_float(vm, *x) == agc_as_float(vm, *y);
  if (tags_are(x, y, AGC_T_UINT64)) return agc_as_uint64(vm, *x) == agc_as_uint64(vm, *y);
  if (tags_are(x, y, AGC_T_NIL)) return 1;
  if (tags_are(x, y, AGC_T_STRING)) return agc_same_string(vm, agc_as_string(vm, *x), agc_as_string(vm, *y));
  if (tags_are(x, y, AGC_T_RANGE)) {
    const agc_range *a = agc_as_range(vm, *x), *b = agc_as_range(vm, *y);
    return a->start == b->start && a->end == b->end && a->exclusive == b->exclusive;
  }
  if (tags_are(x, y, AGC_T_BOOL)) return agc_as_bool(vm, *x) == agc_as_bool(vm, *y);
  if (tags_are(x, y, AGC_T_FLOAT32)) return agc_as_float32(vm, *x) == agc_as_float32(vm, *y);
  return -1;
}

/* equal_values for SAME: values of two tags are never the same, a NaN is the same as a NaN, and 0.0 is not the same
   as -0.0. */
static inline int same_doubles(double a, double b) {
  /* isnan and signbit return any nonzero int (mingw-w64's isnan gives -1), so each is turned into 0 or 1. */
  return isnan(a) ? isnan(b) != 0 : a == b && (signbit(a) != 0) == (signbit(b) != 0);
}

/* same_values of two values of one tag that is not Float: Float32 as Float, the rest by equal_values. Out of line, so
   that Float32 adds no code to SAME in the turn loop. */
static __attribute__((noinline)) int same_other(agc_vm *vm, const agc_value *x, const agc_value *y) {
  if (agc_is(*x, AGC_T_FLOAT32)) return same_doubles(agc_as_float32(vm, *x), agc_as_float32(vm, *y));
  return equal_values(vm, x, y);
}

static int same_values(agc_vm *vm, const agc_value *x, const agc_value *y) {
  if (x->tag != y->tag) return 0;
  if (agc_is(*x, AGC_T_FLOAT)) return same_doubles(agc_as_float(vm, *x), agc_as_float(vm, *y));
  return same_other(vm, x, y);
}

OP_HELPER agc_status agc_op_add_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  int64_t result;
  if (!tags_are(a, b, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  if (__builtin_add_overflow(agc_as_int(vm, *a), agc_as_int(vm, *b), &result)) return AGC_STATUS_OVERFLOW;
  *dst = agc_int(result);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_sub_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  int64_t result;
  if (!tags_are(a, b, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  if (__builtin_sub_overflow(agc_as_int(vm, *a), agc_as_int(vm, *b), &result)) return AGC_STATUS_OVERFLOW;
  *dst = agc_int(result);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_mul_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  int64_t result;
  if (!tags_are(a, b, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  if (__builtin_mul_overflow(agc_as_int(vm, *a), agc_as_int(vm, *b), &result)) return AGC_STATUS_OVERFLOW;
  *dst = agc_int(result);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_div_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  int64_t dividend = agc_as_int(vm, *a), divisor = agc_as_int(vm, *b);
  if (divisor == 0) return AGC_STATUS_DIVISION_BY_ZERO;
  if (dividend == INT64_MIN && divisor == -1) return AGC_STATUS_OVERFLOW;
  *dst = agc_int(dividend / divisor);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_mod_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  int64_t dividend = agc_as_int(vm, *a), divisor = agc_as_int(vm, *b);
  if (divisor == 0) return AGC_STATUS_DIVISION_BY_ZERO;
  *dst = agc_int(divisor == -1 ? 0 : dividend % divisor);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_neg_i(agc_vm *vm, agc_value *dst, const agc_value *a) {
  if (!agc_is(*a, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  int64_t integer = agc_as_int(vm, *a);
  if (integer == INT64_MIN) return AGC_STATUS_OVERFLOW;
  *dst = agc_int(-integer);
  return AGC_STATUS_OK;
}

/* The _F opcodes on two Float32s: the operation in double, then one rounding to binary32. For + - * / that is the
   binary32 nearest the exact result: the operands are binary32 values and binary64 has 53 >= 2 * 24 + 2 bits
   (Figueroa, 1995); a subnormal binary32 sum is exact, and a product or quotient is a normal double. Any other pair is
   the wrong tag, a Float with a Float32 too. */
static __attribute__((noinline, cold)) agc_status float32_op(agc_vm *vm, agc_value *dst, const agc_value *a,
                                                             const agc_value *b, agc_opcode op) {
  if (!agc_is(*b, AGC_T_FLOAT32)) return AGC_STATUS_WRONG_TAG;
  double y = agc_as_float32(vm, *b);
  if (op == AGC_OP_DIV_F && y == 0) return AGC_STATUS_DIVISION_BY_ZERO;
  if (!agc_is(*a, AGC_T_FLOAT32)) return AGC_STATUS_WRONG_TAG;
  double x = agc_as_float32(vm, *a);
  switch (op) {
    case AGC_OP_ADD_F: *dst = agc_float32(agc_round_f32(x + y)); break;
    case AGC_OP_SUB_F: *dst = agc_float32(agc_round_f32(x - y)); break;
    case AGC_OP_MUL_F: *dst = agc_float32(agc_round_f32(x * y)); break;
    case AGC_OP_DIV_F: *dst = agc_float32(agc_round_f32(x / y)); break;
    case AGC_OP_LT_F: *dst = agc_bool(x < y); break;
    case AGC_OP_LE_F: *dst = agc_bool(x <= y); break;
    default: return AGC_STATUS_WRONG_TAG;
  }
  return AGC_STATUS_OK;
}

static __attribute__((noinline, cold)) agc_status float32_neg(agc_vm *vm, agc_value *dst, const agc_value *a) {
  if (!agc_is(*a, AGC_T_FLOAT32)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_float32(-agc_as_float32(vm, *a));
  return AGC_STATUS_OK;
}

static inline __attribute__((always_inline)) agc_status float_add(agc_vm *vm, agc_value *dst, const agc_value *a,
                                                                     const agc_value *b) {
  if (!tags_are(a, b, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_float(agc_as_float(vm, *a) + agc_as_float(vm, *b));
  return AGC_STATUS_OK;
}

static inline __attribute__((always_inline)) agc_status float_sub(agc_vm *vm, agc_value *dst, const agc_value *a,
                                                                     const agc_value *b) {
  if (!tags_are(a, b, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_float(agc_as_float(vm, *a) - agc_as_float(vm, *b));
  return AGC_STATUS_OK;
}

static inline __attribute__((always_inline)) agc_status float_mul(agc_vm *vm, agc_value *dst, const agc_value *a,
                                                                     const agc_value *b) {
  if (!tags_are(a, b, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_float(agc_as_float(vm, *a) * agc_as_float(vm, *b));
  return AGC_STATUS_OK;
}

/* The divisor is checked first, so a zero divisor fails with RUNTIME-DIVISION-BY-ZERO whatever the left operand. */
static inline __attribute__((always_inline)) agc_status float_div(agc_vm *vm, agc_value *dst, const agc_value *a,
                                                                 const agc_value *b) {
  if (!agc_is(*b, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  double divisor = agc_as_float(vm, *b);
  if (divisor == 0) return AGC_STATUS_DIVISION_BY_ZERO;
  if (!agc_is(*a, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_float(agc_as_float(vm, *a) / divisor);
  return AGC_STATUS_OK;
}

static inline __attribute__((always_inline)) agc_status float_neg(agc_vm *vm, agc_value *dst, const agc_value *a) {
  if (!agc_is(*a, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_float(-agc_as_float(vm, *a));
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_lt_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(agc_as_int(vm, *a) < agc_as_int(vm, *b));
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_le_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(agc_as_int(vm, *a) <= agc_as_int(vm, *b));
  return AGC_STATUS_OK;
}

static inline __attribute__((always_inline)) agc_status float_lt(agc_vm *vm, agc_value *dst, const agc_value *a,
                                                                     const agc_value *b) {
  if (!tags_are(a, b, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(agc_as_float(vm, *a) < agc_as_float(vm, *b));
  return AGC_STATUS_OK;
}

static inline __attribute__((always_inline)) agc_status float_le(agc_vm *vm, agc_value *dst, const agc_value *a,
                                                                     const agc_value *b) {
  if (!tags_are(a, b, AGC_T_FLOAT)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(agc_as_float(vm, *a) <= agc_as_float(vm, *b));
  return AGC_STATUS_OK;
}

/* The _F opcodes as a JIT calls them: two Floats inline, two Float32s on the cold path. The turn loop inlines the
   float_* helpers alone and leaves the Float32s to float_failed, so its code is the code of Float alone. */
#define FLOAT_ENTRY(name, helper, op)                                                                \
  agc_status name(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {              \
    agc_status status = helper(vm, dst, a, b);                                                       \
    return status == AGC_STATUS_WRONG_TAG ? float32_op(vm, dst, a, b, op) : status;                  \
  }
FLOAT_ENTRY(agc_op_add_f, float_add, AGC_OP_ADD_F)
FLOAT_ENTRY(agc_op_sub_f, float_sub, AGC_OP_SUB_F)
FLOAT_ENTRY(agc_op_mul_f, float_mul, AGC_OP_MUL_F)
FLOAT_ENTRY(agc_op_div_f, float_div, AGC_OP_DIV_F)
FLOAT_ENTRY(agc_op_lt_f, float_lt, AGC_OP_LT_F)
FLOAT_ENTRY(agc_op_le_f, float_le, AGC_OP_LE_F)
#undef FLOAT_ENTRY

agc_status agc_op_neg_f(agc_vm *vm, agc_value *dst, const agc_value *a) {
  agc_status status = float_neg(vm, dst, a);
  return status == AGC_STATUS_WRONG_TAG ? float32_neg(vm, dst, a) : status;
}

/* The operators of UInt64: no overflow wraps, and a result outside 0 to 2^64 - 1 is AGC_STATUS_OVERFLOW. */
OP_HELPER agc_status agc_op_add_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  uint64_t result;
  if (!tags_are(a, b, AGC_T_UINT64)) return AGC_STATUS_WRONG_TAG;
  if (__builtin_add_overflow(agc_as_uint64(vm, *a), agc_as_uint64(vm, *b), &result)) return AGC_STATUS_OVERFLOW;
  *dst = agc_uint64(result);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_sub_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  uint64_t result;
  if (!tags_are(a, b, AGC_T_UINT64)) return AGC_STATUS_WRONG_TAG;
  if (__builtin_sub_overflow(agc_as_uint64(vm, *a), agc_as_uint64(vm, *b), &result)) return AGC_STATUS_OVERFLOW;
  *dst = agc_uint64(result);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_mul_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  uint64_t result;
  if (!tags_are(a, b, AGC_T_UINT64)) return AGC_STATUS_WRONG_TAG;
  if (__builtin_mul_overflow(agc_as_uint64(vm, *a), agc_as_uint64(vm, *b), &result)) return AGC_STATUS_OVERFLOW;
  *dst = agc_uint64(result);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_div_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_UINT64)) return AGC_STATUS_WRONG_TAG;
  uint64_t divisor = agc_as_uint64(vm, *b);
  if (divisor == 0) return AGC_STATUS_DIVISION_BY_ZERO;
  *dst = agc_uint64(agc_as_uint64(vm, *a) / divisor);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_mod_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_UINT64)) return AGC_STATUS_WRONG_TAG;
  uint64_t divisor = agc_as_uint64(vm, *b);
  if (divisor == 0) return AGC_STATUS_DIVISION_BY_ZERO;
  *dst = agc_uint64(agc_as_uint64(vm, *a) % divisor);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_lt_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_UINT64)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(agc_as_uint64(vm, *a) < agc_as_uint64(vm, *b));
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_le_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_UINT64)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(agc_as_uint64(vm, *a) <= agc_as_uint64(vm, *b));
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_eq(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  int equal = equal_values(vm, a, b);
  if (equal < 0) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(equal);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_ne(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  int equal = equal_values(vm, a, b);
  if (equal < 0) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(!equal);
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_same(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  int same = same_values(vm, a, b);
  if (same < 0) return AGC_STATUS_WRONG_TAG;
  *dst = agc_bool(same);
  return AGC_STATUS_OK;
}

#if AGC_JIT_HOST
_Static_assert(offsetof(agc_list, len) == AGC_JIT_LIST_LEN && sizeof(((agc_list *)0)->len) == 8 &&
                 offsetof(agc_list, kind) == AGC_JIT_LIST_KIND && sizeof(((agc_list *)0)->kind) == 4 &&
                 offsetof(agc_list, tail) == AGC_JIT_LIST_TAIL && LIST_MASK == AGC_JIT_LIST_MASK,
               "compiled LIST_LEN and LIST_GET read the list at these offsets");
#endif

OP_HELPER agc_status agc_op_list_len(agc_vm *vm, agc_value *dst, const agc_value *list) {
  if (!agc_is(*list, AGC_T_LIST)) return AGC_STATUS_WRONG_TAG;
  *dst = agc_int((int64_t)list_len(agc_as_list(vm, *list)));
  return AGC_STATUS_OK;
}

OP_HELPER agc_status agc_op_list_get(agc_vm *vm, agc_value *dst, const agc_value *list, const agc_value *index) {
  if (!agc_is(*list, AGC_T_LIST) || !agc_is(*index, AGC_T_INT)) return AGC_STATUS_WRONG_TAG;
  const agc_list *l = agc_as_list(vm, *list);
  int64_t x = agc_as_int(vm, *index);
  if (x < 0 || (uint64_t)x >= list_len(l)) return AGC_STATUS_INDEX_OUT_OF_RANGE;
  *dst = list_at(l, (size_t)x);
  return AGC_STATUS_OK;
}

/* CONCAT joins two Strings and charges the joined bytes, as the interpreter's case did; the caller applies the cost.
   Any other pair is hand-made bytecode (the checker keeps `+` to two Strings or two numbers), so it is WRONG_TAG and
   dst is left alone. The two String pointers are read before dst is written, so dst may be an operand. */
OP_HELPER agc_status agc_op_concat(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b) {
  if (!tags_are(a, b, AGC_T_STRING)) return AGC_STATUS_WRONG_TAG;
  const agc_string *x = agc_as_string(vm, *a), *y = agc_as_string(vm, *b);
  agc_string *joined = agc_concat(x, y);
  agc_charge_bytes(vm, joined->bytes);
  *dst = agc_string_value(joined);
  return AGC_STATUS_OK;
}

/* TO_TEXT prints any value through the checked text form, which charges a compound, String or Json form itself;
   the caller applies the cost. A Void at the top level or inside a list, map value, set, struct, enum or Result is
   hand-made bytecode (the checker rejects a Void value with CHECK-VOID-VALUE), and so is an Error whose message is
   not a String (a STRUCT of the Error type with any registers): the checked form reports both instead of failing,
   so the helper answers WRONG_TAG with dst left alone. Structs and enums come from loader-checked
   instructions, and a Json never holds a non-finite Float (JSON.parse and JSON.from refuse those), so on a loaded
   program the checked form fails for nothing else here. Unlike EQ, which answers shallow pairs without walking them
   (equal_values returns -1 past Ints, Floats, Nils, Strings, Ranges and Bools), TO_TEXT walks and formats
   arbitrarily deep values; the check keeps that walk inside the helper's status contract. */
OP_HELPER agc_status agc_op_to_text(agc_vm *vm, agc_value *dst, const agc_value *v) {
  if (agc_is(*v, AGC_T_VOID)) return AGC_STATUS_WRONG_TAG;
  int64_t cost = vm->task->turn_cost;
  agc_string *text;
  if (!agc_text_checked(vm, *v, &text)) {
    /* The partial walk may have charged key re-hashes; a failing helper leaves the cost alone. */
    vm->task->turn_cost = cost;
    return AGC_STATUS_WRONG_TAG;
  }
  *dst = agc_string_value(text);
  return AGC_STATUS_OK;
}

static _Noreturn void index_out_of_range(agc_vm *vm, int64_t index, size_t len, uint32_t span) {
  char text[96];
  int n = snprintf(text, sizeof text, "index %" PRId64 " is outside a list of length %zu", index, len);
  char *message = agc_alloc_atomic((size_t)n + 1);
  memcpy(message, text, (size_t)n + 1);
  agc_fail(vm, "RUNTIME-INDEX-OUT-OF-RANGE", message, span);
}

static _Noreturn void key_not_found(agc_vm *vm, agc_value key, uint32_t span) {
  static const char before[] = "key ", after[] = " is not in the map";
  const agc_string *form = agc_debug(vm, key);
  size_t len = agc_size_add(agc_size_add(sizeof before - 1, form->bytes), sizeof after);
  char *message = agc_alloc_atomic(len);
  memcpy(message, before, sizeof before - 1);
  memcpy(message + sizeof before - 1, form->data, form->bytes);
  memcpy(message + sizeof before - 1 + form->bytes, after, sizeof after);
  agc_fail(vm, "RUNTIME-KEY-NOT-FOUND", message, span);
}

__attribute__((noinline, cold)) _Noreturn void agc_op_fail(agc_vm *vm, agc_status status, const agc_value *a,
                                                            const agc_value *b, uint32_t span) {
  switch (status) {
    case AGC_STATUS_OVERFLOW:
      agc_fail(vm, "RUNTIME-INTEGER-OVERFLOW", "Int result is outside the 64-bit range", span);
    case AGC_STATUS_DIVISION_BY_ZERO: agc_fail(vm, "RUNTIME-DIVISION-BY-ZERO", "division by zero", span);
    case AGC_STATUS_INDEX_OUT_OF_RANGE:
      assert(a && b);
      index_out_of_range(vm, agc_as_int(vm, *b), list_len(agc_as_list(vm, *a)), span);
    case AGC_STATUS_WRONG_TAG: agc_wrong_tag(vm);
    case AGC_STATUS_FOREIGN_UPDATE: agc_fail(vm, "RUNTIME-INTERNAL", FOREIGN_UPDATE, 0);
    case AGC_STATUS_KEY_NOT_FOUND:
      assert(b);
      key_not_found(vm, *b, span);
    case AGC_STATUS_OK:
    case AGC_STATUS_COUNT: break;
  }
  agc_fail(vm, "RUNTIME-INTERNAL", "an opcode helper failed with no error", span);
}

/* agc_op_fail for the running instruction of the interpreter, read back from the top frame (frame->pc is written
   before each instruction runs), so the hot loop passes only the status and keeps no operand live for the cold call.
   Only the statuses of LIST_GET and MAP_GET need the operands. The overflow of a UInt64 opcode has its own message
   here, for the failures that compiled code reports (unsigned_op reports those of the interpreter). */
static __attribute__((noinline, cold)) _Noreturn void op_failed(agc_vm *vm, agc_status status) {
  const agc_task *t = vm->task;
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  const agc_function *f = &vm->rt->program->functions[frame->function];
  agc_instr in = f->code[frame->pc - 1];
  const agc_value *R = t->regs + frame->base;
  bool operands = status == AGC_STATUS_INDEX_OUT_OF_RANGE || status == AGC_STATUS_KEY_NOT_FOUND;
  if (status == AGC_STATUS_OVERFLOW && in.op >= AGC_OP_ADD_U && in.op <= AGC_OP_LE_U)
    agc_fail(vm, "RUNTIME-INTEGER-OVERFLOW", "UInt64 result is outside 0 to 18446744073709551615",
             f->spans[frame->pc - 1]);
  agc_op_fail(vm, status, operands ? &R[in.b] : NULL, operands ? &R[in.c] : NULL, f->spans[frame->pc - 1]);
}

/* The instruction that is running, read back from the frame as op_failed reads it, and its registers in *regs. */
static inline agc_instr current_instr(agc_vm *vm, agc_value **regs) {
  const agc_task *t = vm->task;
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  *regs = t->regs + frame->base;
  return vm->rt->program->functions[frame->function].code[frame->pc - 1];
}

/* A Float opcode of the turn loop whose operands are not Floats: two Float32s give their result, and anything else is
   the failure of the instruction. */
static __attribute__((noinline, cold)) void float_failed(agc_vm *vm, agc_status status) {
  if (status == AGC_STATUS_WRONG_TAG) {
    agc_value *R;
    agc_instr in = current_instr(vm, &R);
    status = in.op == AGC_OP_NEG_F ? float32_neg(vm, &R[in.a], &R[in.b])
                                   : float32_op(vm, &R[in.a], &R[in.b], &R[in.c], (agc_opcode)in.op);
    if (status == AGC_STATUS_OK) return;
  }
  op_failed(vm, status);
}

/* A UInt64 opcode of the turn loop, out of line so that the loop keeps the code of the Int and Float opcodes. */
static __attribute__((noinline)) void unsigned_op(agc_vm *vm) {
  agc_value *R;
  agc_instr in = current_instr(vm, &R);
  agc_status status;
  switch ((agc_opcode)in.op) {
    case AGC_OP_ADD_U: status = agc_op_add_u(vm, &R[in.a], &R[in.b], &R[in.c]); break;
    case AGC_OP_SUB_U: status = agc_op_sub_u(vm, &R[in.a], &R[in.b], &R[in.c]); break;
    case AGC_OP_MUL_U: status = agc_op_mul_u(vm, &R[in.a], &R[in.b], &R[in.c]); break;
    case AGC_OP_DIV_U: status = agc_op_div_u(vm, &R[in.a], &R[in.b], &R[in.c]); break;
    case AGC_OP_MOD_U: status = agc_op_mod_u(vm, &R[in.a], &R[in.b], &R[in.c]); break;
    case AGC_OP_LT_U: status = agc_op_lt_u(vm, &R[in.a], &R[in.b], &R[in.c]); break;
    default: status = agc_op_le_u(vm, &R[in.a], &R[in.b], &R[in.c]); break;
  }
  if (status == AGC_STATUS_OVERFLOW) {
    const agc_frame *frame = &vm->task->frames[vm->task->frame_count - 1];
    const agc_function *f = &vm->rt->program->functions[frame->function];
    agc_fail(vm, "RUNTIME-INTEGER-OVERFLOW", "UInt64 result is outside 0 to 18446744073709551615",
             f->spans[frame->pc - 1]);
  }
  if (status != AGC_STATUS_OK) op_failed(vm, status);
}

/* The turn ends in a wait (docs/vm/10-io-multicore.md §10.2.3). The state stays PARKING (or WOKEN): the scheduler
   decides about the cancel flag and the trace first, and then publishes PARKED with agc_task_commit_park (agc_task_end_turn
   reads the flag once more after it). */
static agc_turn_result park_task(agc_task *t) {
  t->parking = false;
  return AGC_TURN_PARKED;
}

/* The frame transition of a CALL, TAIL_CALL or CALL_VALUE exit of run_compiled at instruction OUT.pc of F, whose
   frame (at BASE) is on top: a CALL pushes the callee's frame as the interpreter's CALL does, and a CALL_VALUE (in
   vm/jit/jit.c, so that no code is added here) the frame of the function value as its CALL_VALUE does; a TAIL_CALL
   replaces the top frame (a natively called one too, as the exit unwound the native calls) as the interpreter's
   TAIL_CALL does, with no step, turn cost or depth. Each may grow the arrays or fail as it does there. Returns the
   callee. Out of line so that run_compiled keeps its size: the turn loops after it keep their addresses, and so
   --jit off its code layout. */
static __attribute__((noinline)) uint32_t call_exit(agc_vm *vm, agc_jit *jit, const agc_function *f, agc_jit_exit out,
                                                    uint32_t base) {
  if (out.status == AGC_JIT_EXIT_CALL_VALUE) return agc_jit_call_value_exit(vm, jit, f, out, base);
  agc_instr in = f->code[out.pc];
  uint32_t function = (uint32_t)in.b | ((uint32_t)in.c << 16);
  if (AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT)) agc_jit_count_transition(jit);
  if (out.status == AGC_JIT_EXIT_TAIL_CALL)
    replace_frame(vm, function, in.a, f->spans[out.pc]);
  else
    call_instruction(vm, vm->task, function, base, in.a, f->spans[out.pc], false);
  return function;
}

/* Runs the top frame in compiled code (vm/jit/jit.h) when its function has some, from frame->pc, and handles the
   exits as the interpreter would handle the instruction at the exit's pc: a slow STEP runs step_slow, a turn cost is
   applied, and a failure is raised here, outside compiled code. An exit from a natively called function comes with
   that function's frame on top, which is the frame the exit is about from then on. CALL, TAIL_CALL, CALL_VALUE and
   RETURN use the shared frame handlers and go on in the code of the new top frame when it has code, else reload;
   other unsupported instructions return to the opcode switch at frame->pc, after a reload when the top frame is not
   FRAME any more (the reload enters the code at that instruction, which exits again at once). A block call (a builtin
   row with a native kind, such as `filter`) starts here too, as a leaf builtin is called here: its native frame calls
   the block, whose frames go on in the block's code, and each RETURN of the block resumes the native frame. A function
   that `on` compiled for native calls only is entered here only to resume it, or at its first instruction when a
   native frame called it (a block whose call began in a turn that ended). Only the jit copy of the turn loop calls
   it; nothing here changes that loop, whose plain copy's machine code follows every edit of it. */
static __attribute__((noinline)) AGC_JIT_CALLER compiled_result run_compiled(agc_vm *vm, agc_jit *jit,
                                                                             agc_frame *frame) {
  agc_task *t = vm->task;
  if (!frame->pc && agc_jit_native_only(jit, frame->function) && (frame == t->frames || !frame[-1].native))
    return COMPILED_NONE;
  agc_jit_code code = agc_jit_code_of(jit, frame->function, frame->pc);
  const agc_program *p = vm->rt->program;
  const agc_function *f = &p->functions[frame->function];
  if (!code || frame->pc >= f->count) return COMPILED_NONE;
  agc_frame *const entry = frame;
  agc_value *R = t->regs + frame->base;
  uint32_t pc = frame->pc, depth = t->frame_count;
  for (;;) {
    agc_jit_sync();
#if AGC_LEAF_CHECK
    vm->in_code = true;
#endif
    agc_jit_exit out = code(vm, R, p->constants, pc);
#if AGC_LEAF_CHECK
    vm->in_code = false;
#endif
    if (__builtin_expect(t->frame_count != depth, 0) || frame->tail) {
      /* A block call that compiled code started (agc_jit_block_start) left its native frame on top, with the block's
         value in the frame's register, for the step that may fail, take a slow step or sort: here, outside compiled
         code, as the interpreter's RETURN resumes it. The frame count always changed: the native frame sits above the
         frame the code was entered with. Its steps never park. */
      if (out.status == AGC_JIT_EXIT_RESUME) {
        resume_native(vm);
        return vm->yield ? COMPILED_YIELD : COMPILED_RELOAD;
      }
      /* Native calls are on the frames, not on the C stack any more, and a native tail call (which sets the frame's
         tail flag) may have made the frame another function's: the exit is the top frame's, whose function was called
         or tail-called natively, so it has code. */
      depth = t->frame_count;
      frame = &t->frames[depth - 1];
      f = &p->functions[frame->function];
      R = t->regs + frame->base;
      code = atomic_load_explicit(&jit->code[frame->function], memory_order_acquire);
    }
    frame->pc = pc = out.pc + 1;
    switch (out.status) {
      case AGC_JIT_EXIT_STEP:
        step_slow(vm, f->code[out.pc].a, f->spans[out.pc]);
        if (vm->yield) return COMPILED_YIELD;
        break;
      case AGC_JIT_EXIT_COST:
        if (apply_cost(vm)) return COMPILED_YIELD;
        break;
      /* A builtin that compiled code called (agc_jit_call_builtin) returned and ended the turn, or failed: its
         failure, recorded with the stack of that moment, goes on to the turn's target from here. */
      case AGC_JIT_EXIT_YIELD: return COMPILED_YIELD;
      case AGC_JIT_EXIT_RAISE: unwind(vm);
      /* The callee's frame is on top (call_exit), and goes on in its code when it has some, else reloads. */
      case AGC_JIT_EXIT_CALL:
      case AGC_JIT_EXIT_TAIL_CALL:
      case AGC_JIT_EXIT_CALL_VALUE: {
        uint32_t function = call_exit(vm, jit, f, out, frame->base);
        code = agc_jit_callee_code(jit, function, false);
        if (!code) return COMPILED_RELOAD;
        pc = 0;
        break;
      }
      case AGC_JIT_EXIT_RETURN: {
        agc_instr in = f->code[out.pc];
        if (AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT)) agc_jit_count_transition(jit);
        if (!return_instruction(vm, R[in.a])) return COMPILED_DONE;
        if (t->parking) return COMPILED_PARKED;
        if (vm->yield) return COMPILED_YIELD;
        /* The caller goes on in its code when it has some; a native frame or a caller without code reloads. */
        const agc_frame *top = &t->frames[t->frame_count - 1];
        code = top->native ? NULL : atomic_load_explicit(&jit->code[top->function], memory_order_acquire);
        if (!code || top->pc >= p->functions[top->function].count) return COMPILED_RELOAD;
        pc = top->pc;
        break;
      }
      case AGC_JIT_EXIT_INTERPRET: {
        /* A leaf builtin is called here, as the interpreter's CALL_BUILTIN calls it, and the code goes on after it:
           a leaf never parks, yields, charges cost or touches the frames, so nothing else of the turn loop runs. */
        agc_instr in = f->code[out.pc];
        uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
        const agc_builtin *b = in.op == AGC_OP_CALL_BUILTIN ? p->builtins[bx] : NULL;
        bool tracing = AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT);
        if (b && b->leaf) {
          if (tracing) agc_jit_count_leaf(jit);
          R[in.a] = call_leaf(vm, b, R + in.a, f->spans[out.pc]);
          break;
        }
        /* A block call starts as the interpreter's CALL_BUILTIN starts it, with frame->pc already past the call (the
           stack trace and the return read it). Its native frame has called the block (the frame on top now, which goes
           on in its code when it has some), or, for no item, written the result and gone, and the code goes on after
           the call. The native frame counts the steps and the turn cost of each call of the block. */
        if (b && b->native) {
          if (tracing) agc_jit_count_block(jit);
          start_native(vm, b->native, frame->base + in.a, f->spans[out.pc]);
          if (vm->yield) return COMPILED_YIELD;
          if (t->frame_count == depth) break;
          const agc_frame *top = &t->frames[t->frame_count - 1];
          code = top->native ? NULL : agc_jit_callee_code(jit, top->function, true);
          if (!code) return COMPILED_RELOAD;
          /* No `top->pc >= count` test, unlike RETURN: the block's frame is new, at pc 0, and the loader rejects an
             empty function. */
          pc = top->pc;
          break;
        }
        frame->pc = out.pc;
        if (frame != entry) return COMPILED_RELOAD;
        if (tracing) agc_jit_count_exit(jit, frame->function, out.pc);
        return COMPILED_ONE;
      }
      default: op_failed(vm, (agc_status)out.status);
    }
    /* The top frame may have changed (a RETURN into a native frame may even push another one, and a block call
       pushes two or none), and new_frame and push_frame may have moved the frames and the register file. */
    depth = t->frame_count;
    frame = &t->frames[depth - 1];
    f = &p->functions[frame->function];
    R = t->regs + frame->base;
  }
}

/* The span of the running instruction, read only where a failure or a call needs it. */
#define SPAN spans[pc - 1]

/* An opcode helper's status turned into the failure of the running instruction (op_failed). */
#define CHECK(status)                                                                     \
  do {                                                                                    \
    agc_status status_ = (status);                                                        \
    if (__builtin_expect(status_ != AGC_STATUS_OK, 0)) op_failed(vm, status_);            \
  } while (0)
#define BINARY(helper) CHECK(helper(vm, &R[in.a], &R[in.b], &R[in.c]))
#define FLOAT_BINARY(helper)                                                                              \
  do {                                                                                                    \
    agc_status status_ = helper(vm, &R[in.a], &R[in.b], &R[in.c]);                                        \
    if (__builtin_expect(status_ != AGC_STATUS_OK, 0)) float_failed(vm, status_);                         \
  } while (0)
#define UNARY(helper) CHECK(helper(vm, &R[in.a], &R[in.b]))

/* The second instruction of a fused pair, fetched as the loop fetches one. */
#define FUSED_NEXT()                              \
  do {                                            \
    in = code[pc++];                              \
    bx = (uint32_t)in.b | ((uint32_t)in.c << 16); \
    frame->pc = pc;                               \
  } while (0)

/* The STEP half of a fused instruction (AGC_FUSED_STEP_*, written by the loader on a STEP whose next instruction has
   that opcode). It is STEP itself: the same fast path, and the same slow path, which may stop the run at the STEP's
   span or yield with frame->pc on the next instruction, before it runs, so the resumed task runs it alone. Then the
   next instruction is fetched as the loop would fetch it, and its case runs it with a direct jump instead of a second
   dispatch. */
#define FUSED_STEP()                        \
  do {                                      \
    if (vm->next_stop > in.a) {             \
      vm->next_stop -= in.a;                \
    } else {                                \
      step_slow(vm, in.a, SPAN);            \
      if (vm->yield) return AGC_TURN_YIELD; \
    }                                       \
    FUSED_NEXT();                           \
  } while (0)

/* The CONST half of a fused instruction (AGC_FUSED_CONST_*): the CONST's own write, kept because a later instruction
   may read the register, then the next instruction (an Int operator or a compare, which may read the constant there)
   fetched as above, so its failure has its own span and frame->pc. */
#define FUSED_CONST()                \
  do {                               \
    R[in.a] = p->constants[bx];      \
    FUSED_NEXT();                    \
  } while (0)

/* The turn loop keeps the state of the top frame in locals (its code, spans, register window and next pc) and
 * reloads them (`reload`) only after an instruction that can change which frame runs or move the frames or the
 * registers: CALL, CALL_VALUE, TAIL_CALL, RETURN, a failing TRY, and a builtin that starts a native frame. A
 * builtin that returns normally cannot move them: push_frame, replace_frame and new_frame are called only from this
 * file, on the task that runs, and a builtin never pushes a frame of the running task (Task.spawn pushes the
 * child's). frame->pc is still written before each instruction runs, as the stack trace of a failure, a park and a
 * yield read it. The plain copy, the profiling copy and the jit copy (--jit on or always; it enters compiled code at
 * each reload) are three copies of this loop, so the plain copy has no test of the JIT at all. A run with a library of
 * kernels (vm/aot.h) has the fourth, which looks for a kernel at each reload: a call, a return, the start of a turn. */
static inline __attribute__((always_inline)) agc_turn_result turn_loop(agc_vm *vm, bool profiling, bool jitting,
                                                                       bool kernels) {
  const agc_program *p = vm->rt->program;
  agc_task *t = vm->task;
  if (t->frame_count == 0) return AGC_TURN_DONE;
  if (t->frames[t->frame_count - 1].native) {
    resume_native(vm);
    if (t->parking) return park_task(t);
    if (vm->yield) return AGC_TURN_YIELD;
  }
  agc_frame *frame;
  const agc_instr *code;
  const uint32_t *spans;
  agc_value *R;
  uint32_t base, pc;
  /* Only the profiling copy uses these; the plain copy drops them. */
  agc_profile *profile = profiling ? vm->profile : NULL;
  uint32_t before = AGC_OP_COUNT;
  /* Only the jit copy uses it: the pc after an instruction that compiled code left to the interpreter, where the loop
     enters the code again. An instruction that changes the frame reloads first, which clears it; one that jumps
     elsewhere leaves it unmet until the loop comes by. */
  uint32_t resume = UINT32_MAX;
reload:
  if (profiling) {
    profile->reloads++;
    before = AGC_OP_COUNT;
  }
  frame = &t->frames[t->frame_count - 1];
  if (kernels && agc_aot_looks(vm->rt->aot, t, frame->function)) {
    agc_aot_next next = agc_aot_enter(vm);
    if (next == AGC_AOT_RELOAD) goto reload;
    if (next == AGC_AOT_YIELD) return AGC_TURN_YIELD;
    if (next == AGC_AOT_PARKED) return park_task(t);
    if (next == AGC_AOT_DONE) return AGC_TURN_DONE;
  }
  if (jitting) {
    resume = UINT32_MAX;
    if ((!kernels || vm->rt->jit) && agc_jit_may_run(vm->rt->jit, frame->function)) {
      compiled_result ran = run_compiled(vm, vm->rt->jit, frame);
      if (ran == COMPILED_YIELD) return AGC_TURN_YIELD;
      if (ran == COMPILED_PARKED) return park_task(t);
      if (ran == COMPILED_DONE) return AGC_TURN_DONE;
      if (ran == COMPILED_RELOAD) goto reload;
      if (ran == COMPILED_ONE) resume = frame->pc + 1;
    }
  }
  code = p->functions[frame->function].code;
  spans = p->functions[frame->function].spans;
  base = frame->base;
  R = t->regs + base;
  pc = frame->pc;
  for (;;) {
    /* A stale resume is harmless: reload rebuilds code, spans, base, R and
       pc from the frame, so landing on this pc by another path just enters
       the code at the frame's instruction. */
    if (jitting && pc == resume) {
      frame->pc = pc;
      goto reload;
    }
    agc_instr in = code[pc];
    if (profiling) {
      /* The profiling copy runs a fused STEP, CONST or FIELD as the plain one, and its next instruction as one of its
         own, so the opcode and pair counts describe the program's bytecode, the same with or without fusing. */
      in.op = (uint16_t)agc_plain_op(in.op);
      profile_op(profile, &before, in.op);
    }
    uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
    pc++;
    frame->pc = pc;
    switch (in.op) {
      case AGC_OP_MOVE:
      op_move:
        R[in.a] = R[in.b];
        break;
      case AGC_OP_CONST:
      op_const:
        R[in.a] = p->constants[bx];
        break;
      case AGC_OP_GLOBAL:
      op_global: {
        /* The loader checked bx against global_count. A zeroed slot has tag AGC_T_VOID, and no module constant
           has type Void, so it means "never set": only a hand-made
           file reads one (or a slot it unset with GLOBAL_SET of a Void). */
        agc_value g = p->globals[bx];
        if (g.tag == AGC_T_VOID)
          agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: global read before it was set", SPAN);
        R[in.a] = g;
        break;
      }
      case AGC_OP_GLOBAL_SET:
        /* The one write to a loaded program. The loader allows it only in the entry function, which has no
           backward jump and cannot be called, so each GLOBAL_SET runs at most once, in the main task, before
           main. Later readers, on this thread or any other, see a table that is never written again
           (agc_program.globals). */
        p->globals[bx] = R[in.a];
        break;
      case AGC_OP_STEP:
        if (vm->next_stop > in.a) {
          vm->next_stop -= in.a;
          break;
        }
        step_slow(vm, in.a, SPAN);
        if (vm->yield) return AGC_TURN_YIELD;
        break;
      case AGC_FUSED_STEP_MOVE: FUSED_STEP(); goto op_move;
      case AGC_FUSED_STEP_CONST: FUSED_STEP(); goto op_const;
      case AGC_FUSED_STEP_FIELD: FUSED_STEP(); goto op_field;
      case AGC_FUSED_STEP_LIST_GET: FUSED_STEP(); goto op_list_get;
      case AGC_FUSED_STEP_IS_VARIANT: FUSED_STEP(); goto op_is_variant;
      case AGC_FUSED_STEP_GLOBAL: FUSED_STEP(); goto op_global;
      case AGC_FUSED_STEP_ARITH_I: FUSED_STEP(); goto op_arith_i;
      case AGC_FUSED_STEP_LT_I: FUSED_STEP(); goto op_lt_i;
      case AGC_FUSED_STEP_RETURN: FUSED_STEP(); goto op_return;
      case AGC_FUSED_STEP_CONST_ARITH_I: FUSED_STEP(); goto op_const_arith_i;
      case AGC_FUSED_STEP_CONST_DIV_I: FUSED_STEP(); goto op_const_div_i;
      case AGC_FUSED_STEP_CONST_MOD_I: FUSED_STEP(); goto op_const_mod_i;
      case AGC_FUSED_STEP_CONST_LT_I: FUSED_STEP(); goto op_const_lt_i;
      case AGC_FUSED_STEP_CONST_LE_I: FUSED_STEP(); goto op_const_le_i;
      case AGC_FUSED_STEP_CONST_EQ: FUSED_STEP(); goto op_const_eq;
      case AGC_FUSED_STEP_CONST_NE: FUSED_STEP(); goto op_const_ne;
      case AGC_FUSED_STEP_FIELD_FIELD: FUSED_STEP(); goto op_field_field;
      case AGC_FUSED_FIELD_FIELD:
      op_field_field: {
        /* `field d a i; field d d j`, without the write of the struct in the middle, which nothing else reads. A
           failed check runs the two reads alone, so each one fails as it does unfused. */
        const agc_struct *st = R[in.b].as.p;
        if (__builtin_expect(R[in.b].tag != AGC_T_STRUCT || in.c >= st->n, 0)) goto op_field;
        const agc_value *middle = &st->fields[in.c];
        const agc_struct *inner = middle->as.p;
        uint32_t index = code[pc].c;
        if (__builtin_expect(middle->tag != AGC_T_STRUCT || index >= inner->n, 0)) goto op_field;
        pc++;
        R[in.a] = inner->fields[index];
        break;
      }
      case AGC_FUSED_CONST_ARITH_I:
      op_const_arith_i:
        FUSED_CONST();
        goto op_arith_i;
      case AGC_FUSED_CONST_DIV_I:
      op_const_div_i:
        FUSED_CONST();
        goto op_div_i;
      case AGC_FUSED_CONST_MOD_I:
      op_const_mod_i:
        FUSED_CONST();
        goto op_mod_i;
      case AGC_FUSED_CONST_LT_I:
      op_const_lt_i:
        FUSED_CONST();
        goto op_lt_i;
      case AGC_FUSED_CONST_LE_I:
      op_const_le_i:
        FUSED_CONST();
        goto op_le_i;
      case AGC_FUSED_CONST_EQ:
      op_const_eq:
        FUSED_CONST();
        goto op_eq;
      case AGC_FUSED_CONST_NE:
      op_const_ne:
        FUSED_CONST();
        goto op_ne;
      case AGC_OP_ADD_I:
      case AGC_OP_SUB_I:
      case AGC_OP_MUL_I:
      op_arith_i: {
        if (in.op == AGC_OP_ADD_I)
          BINARY(agc_op_add_i);
        else if (in.op == AGC_OP_SUB_I)
          BINARY(agc_op_sub_i);
        else
          BINARY(agc_op_mul_i);
        break;
      }
      case AGC_OP_DIV_I:
      op_div_i:
        BINARY(agc_op_div_i);
        break;
      case AGC_OP_MOD_I:
      op_mod_i:
        BINARY(agc_op_mod_i);
        break;
      case AGC_OP_NEG_I:
        UNARY(agc_op_neg_i);
        break;
      case AGC_OP_ADD_F: FLOAT_BINARY(float_add); break;
      case AGC_OP_SUB_F: FLOAT_BINARY(float_sub); break;
      case AGC_OP_MUL_F: FLOAT_BINARY(float_mul); break;
      case AGC_OP_DIV_F: FLOAT_BINARY(float_div); break;
      case AGC_OP_NEG_F: {
        agc_status status_ = float_neg(vm, &R[in.a], &R[in.b]);
        if (__builtin_expect(status_ != AGC_STATUS_OK, 0)) float_failed(vm, status_);
        break;
      }
      case AGC_OP_LT_F: FLOAT_BINARY(float_lt); break;
      case AGC_OP_LE_F: FLOAT_BINARY(float_le); break;
      case AGC_OP_CONCAT:
        BINARY(agc_op_concat);
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      case AGC_OP_TO_TEXT:
        UNARY(agc_op_to_text);
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      case AGC_OP_INSPECT:
        R[in.a] = agc_string_value(agc_debug(vm, R[in.b]));
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      case AGC_OP_LIST:
        R[in.a] = OP_LIST(vm, R, in.b, in.c);
        break;
      case AGC_OP_LIST_LEN: UNARY(agc_op_list_len); break;
      case AGC_OP_LIST_GET:
      op_list_get:
        BINARY(agc_op_list_get);
        break;
      case AGC_OP_MAP:
        OP_MAP(R[in.a], vm, R, in.b, in.c);
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      case AGC_OP_MAP_GET: {
        agc_value found;
        if (!OP_MAP_GET(vm, R[in.b], R[in.c], found)) key_not_found(vm, R[in.c], SPAN);
        R[in.a] = found;
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      }
      case AGC_OP_STRUCT: OP_STRUCT(R[in.a], R, in.b, in.c, p->structs[in.c].count); break;
      case AGC_OP_STRUCT_WITH: {
        const agc_update_def *u = &p->updates[in.c];
        const agc_struct *old = agc_as_struct(vm, R[in.b]);
        if (!OP_UPDATE_FITS(old, u, p->structs))
          agc_fail(vm, "RUNTIME-INTERNAL", FOREIGN_UPDATE, 0);
        OP_STRUCT_WITH(R[in.a], vm, R, in.b, old, u);
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      }
      case AGC_OP_FIELD:
      op_field: {
        const agc_struct *st = agc_as_struct(vm, R[in.b]);
        if (in.c >= st->n) agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: field index out of range", 0);
        R[in.a] = st->fields[in.c];
        break;
      }
      case AGC_OP_ENUM: OP_ENUM(R[in.a], R, in.b, &p->variants[in.c], in.c); break;
      case AGC_OP_IS_VARIANT:
      op_is_variant:
        R[in.a] = agc_bool(agc_as_enum(vm, R[in.b])->variant == in.c);
        break;
      case AGC_OP_JUMP_VARIANT: {
        /* The loader checked that the c instructions after this one are JUMPs, with the default path after them. */
        uint32_t k = agc_as_enum(vm, R[in.a])->variant - in.b;
        if (k < in.c) {
          agc_instr jump = code[pc + k];
          pc = (uint32_t)jump.b | ((uint32_t)jump.c << 16);
        } else {
          pc += in.c;
        }
        break;
      }
      case AGC_OP_ADD_U:
      case AGC_OP_SUB_U:
      case AGC_OP_MUL_U:
      case AGC_OP_DIV_U:
      case AGC_OP_MOD_U:
      case AGC_OP_LT_U:
      case AGC_OP_LE_U: unsigned_op(vm); break;
      case AGC_OP_NO_MATCH: agc_no_match(vm, R[in.a], SPAN);
      case AGC_OP_PAYLOAD: {
        const agc_enum *e = agc_as_enum(vm, R[in.b]);
        if (in.c >= e->n) agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: payload index out of range", 0);
        R[in.a] = e->payload[in.c];
        break;
      }
      case AGC_OP_SAME:
        BINARY(agc_op_same);
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      case AGC_OP_NOT: R[in.a] = agc_bool(!agc_as_bool(vm, R[in.b])); break;
      case AGC_OP_LT_I:
      op_lt_i:
        BINARY(agc_op_lt_i);
        break;
      case AGC_OP_LE_I:
      op_le_i:
        BINARY(agc_op_le_i);
        break;
      case AGC_OP_EQ:
      op_eq:
        BINARY(agc_op_eq);
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      case AGC_OP_NE:
      op_ne:
        BINARY(agc_op_ne);
        if (t->turn_cost && apply_cost(vm)) return AGC_TURN_YIELD;
        break;
      case AGC_OP_JUMP: pc = bx; break;
      case AGC_OP_JUMP_IF_FALSE:
        if (!agc_as_bool(vm, R[in.a])) pc = bx;
        break;
      case AGC_OP_JUMP_IF_TRUE:
        if (agc_as_bool(vm, R[in.a])) pc = bx;
        break;
      case AGC_OP_CALL:
        call_instruction(vm, t, bx, base, in.a, SPAN, profiling);
        goto reload;
      case AGC_OP_CALL_VALUE: {
        uint32_t at = base + in.a;
        call_value(vm, t, R[in.a], at + 1, NULL, in.b, at, SPAN);
        goto reload;
      }
      case AGC_OP_CLOSURE: OP_CLOSURE(R[in.a], R, in.a, bx, p->functions[bx].captures); break;
      case AGC_OP_TAIL_CALL:
        if (profiling) profile_call(vm, bx);
        replace_frame(vm, bx, in.a, SPAN);
        goto reload;
      case AGC_OP_RANGE:
        R[in.a] = agc_range_value(agc_as_int(vm, R[in.b]), agc_as_int(vm, R[(uint32_t)in.b + 1]), in.c != 0);
        break;
      case AGC_OP_RANGE_BOUNDS: {
        int64_t first, last;
        bool more = agc_range_bounds(agc_as_range(vm, R[in.b]), &first, &last);
        R[in.a] = agc_int(first);
        R[(uint32_t)in.a + 1] = agc_int(last);
        R[(uint32_t)in.a + 2] = agc_bool(more);
        break;
      }
      case AGC_OP_CALL_BUILTIN: {
        agc_value *args = R + in.a;
        const agc_builtin *b = p->builtins[bx];
        if (b->leaf) {
          if (profiling) profile->builtin_leaf++;
          args[0] = profiling ? profile_builtin(vm, b, bx, args, SPAN, true) : call_leaf(vm, b, args, SPAN);
          break;
        }
        if (b->native) {
          if (profiling) profile_builtin_call(vm, bx);
          start_native(vm, b->native, base + in.a, SPAN);
          if (vm->yield) return AGC_TURN_YIELD;
          goto reload;
        }
        if (profiling) profile->builtin_tail++;
        uint64_t units = 0;
        if (b->cost == AGC_COST_SIZE)
          for (uint32_t k = 0; k < b->arity; k++) units += agc_value_units(args[k]);
        agc_value result = profiling ? profile_builtin(vm, b, bx, args, SPAN, false) : call_builtin(vm, b, args, SPAN);
        if (t->stepper) {
          start_stepper(vm, b, base + in.a, SPAN);
          if (t->parking) return park_task(t);
          if (vm->yield) return AGC_TURN_YIELD;
          goto reload;
        }
        if (t->parking) {
          if (t->retry) frame->pc = pc - 1;
          t->park_reg = base + in.a;
          return park_task(t);
        }
        args[0] = result;
        if (b->cost == AGC_COST_SIZE) agc_charge(vm, units + agc_value_units(result));
        if (t->turn_cost) apply_cost(vm);
        if (vm->yield) return AGC_TURN_YIELD;
        break;
      }
      case AGC_OP_RETURN:
      op_return:
        if (!return_instruction(vm, R[in.a])) return AGC_TURN_DONE;
        if (t->parking) return park_task(t);
        if (vm->yield) return AGC_TURN_YIELD;
        goto reload;
      case AGC_OP_TRY:
      case AGC_OP_TRY_STEP: {
        const agc_result *r = agc_as_result(vm, R[in.b]);
        if (r->ok) {
          R[in.a] = r->value;
        } else {
          if (in.op == AGC_OP_TRY_STEP)
            mark_escape(vm, t, SPAN);
          else if (t->frame_count == 1 && t == vm->rt->main)
            agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: try in the entry function", SPAN);
          if (!return_value(vm, R[in.b])) return AGC_TURN_DONE;
          if (t->parking) return park_task(t);
          if (vm->yield) return AGC_TURN_YIELD;
          goto reload;
        }
        break;
      }
      case AGC_OP_IS_OK: R[in.a] = agc_bool(agc_as_result(vm, R[in.b])->ok); break;
      case AGC_OP_RESULT_VALUE: R[in.a] = agc_as_result(vm, R[in.b])->value; break;
      default: agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: unknown opcode", 0);
    }
  }
}

#undef UNARY
#undef BINARY
#undef CHECK
#undef FUSED_CONST
#undef FUSED_STEP
#undef FUSED_NEXT
#undef SPAN

/* The copies of the turn loop are functions of their own: the compiler lays out blocks and allocates registers
   for each function apart, so a change to the JIT's copy, or to the choice in agc_run_turn, does not reshape the plain
   one. With the three copies in agc_run_turn, a change to the jit copy alone made case 7% slower with --jit off, and
   with the plain copy inline there, one more test before it changed a third of its instructions. */
static __attribute__((noinline)) agc_turn_result jit_turn(agc_vm *vm) { return turn_loop(vm, false, true, false); }
static __attribute__((noinline)) agc_turn_result profile_turn(agc_vm *vm) { return turn_loop(vm, true, false, false); }
static __attribute__((noinline)) agc_turn_result plain_turn(agc_vm *vm) { return turn_loop(vm, false, false, false); }

static __attribute__((noinline)) agc_turn_result kernel_turn(agc_vm *vm) { return turn_loop(vm, false, true, true); }

/* The profile counts the bytecode's instructions, so a profiled run never runs compiled code. A run with a JIT runs
   the plain copy, the one of --jit off, for the turns agc_jit_turn turns down while no code is published. */
agc_turn_result agc_run_turn(agc_vm *vm) {
  if (AGC_PROFILE_ON(vm)) return profile_turn(vm);
  if (vm->rt->aot) return kernel_turn(vm);
  if (vm->rt->jit && agc_jit_turn(vm->rt->jit, vm)) return jit_turn(vm);
  return plain_turn(vm);
}

/* The end of a case that no arm matched: the checker makes every case exhaustive, so only a checker bug or a crafted
   file gets here (NO_MATCH, docs/vm/03-ir-and-bytecode.md §4.2). */
__attribute__((noinline, cold)) _Noreturn void agc_no_match(agc_vm *vm, agc_value value, uint32_t span) {
  static const char before[] = "no case arm matches ";
  const agc_string *form = agc_debug(vm, value);
  size_t len = agc_size_add(sizeof before, form->bytes);
  char *message = agc_alloc_atomic(len);
  memcpy(message, before, sizeof before - 1);
  memcpy(message + sizeof before - 1, form->data, form->bytes);
  message[len - 1] = '\0';
  agc_fail(vm, "RUNTIME-CASE-NO-MATCH", message, span);
}

agc_status agc_op_map(agc_vm *vm, agc_value *dst, const agc_value *pairs, uint32_t count) {
  for (size_t k = 0; k < count; k++) {
    agc_value key = pairs[2 * k];
    if (!agc_key_tag(key)) return AGC_STATUS_WRONG_TAG;
  }
  OP_MAP(*dst, vm, pairs, 0, count);
  return AGC_STATUS_OK;
}

agc_status agc_op_struct_with(agc_vm *vm, agc_value *dst, const agc_value *window, const agc_update_def *u) {
  if (!agc_is(window[0], AGC_T_STRUCT)) return AGC_STATUS_WRONG_TAG;
  const agc_struct *old = agc_as_struct(vm, window[0]);
  if (!OP_UPDATE_FITS(old, u, vm->rt->program->structs)) return AGC_STATUS_FOREIGN_UPDATE;
  OP_STRUCT_WITH(*dst, vm, window, 0, old, u);
  return AGC_STATUS_OK;
}

agc_call_rule agc_call_rule_take(const agc_vm *vm) {
  const agc_task *t = vm->task;
  return (agc_call_rule){.cost = t->turn_cost,
                         .stop = vm->next_stop,
                         .left = vm->turn_left,
                         .frames = t->frame_count,
                         .depth = vm->sync_depth,
                         .yielded = vm->yield,
                         .retry = t->retry};
}

static const char *call_rule_broken(const agc_vm *vm, const agc_call_rule *was, bool leaf) {
  const agc_task *t = vm->task;
  if (t->parking || t->retry != was->retry) return "parked";
  if (t->stepper) return "started a stepper";
  if (t->frame_count != was->frames) return "moved the frames";
  if (vm->sync_depth != was->depth) return "left rt->sync taken";
  if (!leaf) return NULL;
  if (t->turn_cost != was->cost) return "charged turn cost";
  if (vm->next_stop != was->stop || vm->turn_left != was->left || vm->yield != was->yielded)
    return "counted a step or asked to yield";
  return NULL;
}

void agc_call_rule_check(const agc_vm *vm, const agc_call_rule *was, const agc_builtin *b, bool leaf) {
  const char *what = call_rule_broken(vm, was, leaf);
  if (!what) return;
  char detail[160];
  (void)snprintf(detail, sizeof detail, "builtin %s/%" PRIu32 " is marked %s but %s", b->name, b->arity,
                 b->leaf ? "leaf" : "direct", what);
  agc_internal_abort(detail);
}

agc_status agc_op_map_get(agc_vm *vm, agc_value *dst, const agc_value *map, const agc_value *key) {
  if (!agc_is(*map, AGC_T_MAP) || !agc_key_tag(*key)) return AGC_STATUS_WRONG_TAG;
  agc_value found;
  if (!OP_MAP_GET(vm, *map, *key, found)) return AGC_STATUS_KEY_NOT_FOUND;
  *dst = found;
  return AGC_STATUS_OK;
}

void agc_op_list(agc_vm *vm, agc_value *dst, const agc_value *items, uint32_t count) {
  *dst = OP_LIST(vm, items, 0, count);
}

void agc_op_closure(agc_value *window, uint32_t function, uint32_t captures) {
  OP_CLOSURE(window[0], window, 0, function, captures);
}

void agc_op_struct(agc_value *dst, const agc_value *fields, uint32_t type, uint32_t count) {
  OP_STRUCT(*dst, fields, 0, type, count);
}

void agc_op_enum(agc_value *dst, const agc_value *payload, const agc_variant_def *v, uint32_t variant) {
  OP_ENUM(*dst, payload, 0, v, variant);
}

/* True when the RETURN of RESULT by the block frame of FUNCTION into the native frame ST below it only makes ST call
   the block again, with the same function value: resume_native would neither end the call nor fail, take a slow step
   or park. So the block's value decides nothing yet (a Bool for filter, any? and all?, and not the one that ends any?
   or all?), an item is left, and a counting call (times, upto, downto, each of a Range) has its step on the fast
   path. A stepper is never one: its step may lock, park or name another function. */
static bool block_goes_on(agc_vm *vm, const agc_native *st, agc_value result, uint32_t function) {
  /* The tag tests keep agc_as_fn and agc_as_bool from failing here, under compiled code. */
  if (!agc_is(st->fn, AGC_T_FN) || agc_as_fn(vm, st->fn)->function != function) return false;
  /* Only the kinds handled by agc_jit_block_return: a kind added later takes the RETURN exit until it is. */
  switch (st->kind) {
    case AGC_NATIVE_RANGE_EACH:
    case AGC_NATIVE_TIMES:
    case AGC_NATIVE_UPTO:
    case AGC_NATIVE_DOWNTO: return st->more && vm->next_stop > 1;
    case AGC_NATIVE_FILTER:
      if (!agc_is(result, AGC_T_BOOL)) return false;
      break;
    case AGC_NATIVE_ANY:
      if (!agc_is(result, AGC_T_BOOL) || agc_as_bool(vm, result)) return false;
      break;
    case AGC_NATIVE_ALL:
      if (!agc_is(result, AGC_T_BOOL) || !agc_as_bool(vm, result)) return false;
      break;
    case AGC_NATIVE_MAP:
    case AGC_NATIVE_SORT_BY:
    case AGC_NATIVE_REDUCE:
    case AGC_NATIVE_EACH: break;
    default: return false;
  }
  return st->items.index < agc_list_len(st->items.list);
}

/* The RETURN of RESULT at no native depth in compiled code (vm/jit/jit.h) when the frame below is the native frame of a
   block call that calls the block again (block_goes_on). It does what the interpreter's RETURN does there
   (return_value, then resume_native and its call_value) in place: the next call's frame would take the same slot with
   the same function, base, ret and depth, and its registers fit already (the first call grew them), so the frame
   starts over at instruction 0 with the next arguments and the captures of the function value in its registers.
   Nothing here can fail: call_value's checks passed for the same function value and argument count at the first
   call, and compiled code never runs with the profile on. A counting call takes its step on the fast path; a list
   call charges the turn cost of a call, which may end the turn. Returns the frame's registers, for the code to go on
   at instruction 0 (or at AGC_JIT_PC_RESTART's YIELD exit), or NULL with nothing done, for the RETURN exit. Below plain_turn and out of line, so the turn
   loops keep their code. */
__attribute__((noinline)) agc_value *agc_jit_block_return(agc_vm *vm, const agc_value *result) {
  agc_task *t = vm->task;
  uint32_t n = t->frame_count;
  if (n < 2 || !t->frames[n - 2].native) return NULL;
  agc_frame *frame = &t->frames[n - 1];
  /* A frame that a native tail call reached runs another function's code than the one run_compiled entered, and
     run_compiled reloads that code after an exit only while the tail flag is set, which this would clear. */
  if (frame->tail) return NULL;
  agc_native *st = t->frames[n - 2].native;
  /* Read first: RESULT may be one of the registers that the next arguments overwrite. */
  agc_value got = *result;
  if (!block_goes_on(vm, st, got, frame->function)) return NULL;
  t->regs[frame->ret] = got;
  agc_value *R = t->regs + frame->base;
  uint32_t argc = 0;
  if (counting(st->kind)) {
    vm->next_stop--;
    R[argc++] = agc_int(st->cur);
    st->more = st->cur != st->last;
    if (st->more) st->cur += st->dir;
  } else {
    if (st->kind == AGC_NATIVE_MAP || st->kind == AGC_NATIVE_SORT_BY)
      agc_list_builder_push(&st->out, got);
    else if (st->kind == AGC_NATIVE_FILTER && agc_as_bool(vm, got))
      st->kept[st->count++] = st->item;
    else if (st->kind == AGC_NATIVE_REDUCE)
      st->acc = got;
    agc_list_cursor_next(&st->items, &st->item);
    if (st->kind == AGC_NATIVE_REDUCE) R[argc++] = st->acc;
    R[argc++] = st->item;
  }
  const agc_fn *fn = agc_as_fn(vm, st->fn);
  if (fn->n) memcpy(R + argc, fn->captured, (size_t)fn->n * sizeof(agc_value));
  frame->pc = 0;
  /* As push_frame leaves it (the flag is clear already: see above); stack traces read it. */
  frame->tail = false;
  if (!counting(st->kind)) {
    t->turn_cost++;
    apply_cost(vm);
  }
  return R;
}

/* True when resume_native steps the block call ST on without anything that may fail, take a slow step or park, once
   the block returned GOT: it then calls the block again (call_value, whose checks passed at the first call) or ends
   the call (finish_native). So a counting call has its step on the fast path, the value that filter, any? and all?
   read is a Bool, and sort_by has an item left, as its end sorts, which may fail. Only the kinds that
   agc_jit_block_start starts; a stepper never is one. */
static bool block_steps_natively(const agc_vm *vm, const agc_native *st, agc_value got) {
  switch (st->kind) {
    case AGC_NATIVE_RANGE_EACH:
    case AGC_NATIVE_TIMES:
    case AGC_NATIVE_UPTO:
    case AGC_NATIVE_DOWNTO: return !st->more || vm->next_stop > 1;
    case AGC_NATIVE_FILTER:
    case AGC_NATIVE_ANY:
    case AGC_NATIVE_ALL: return agc_is(got, AGC_T_BOOL);
    case AGC_NATIVE_SORT_BY: return st->items.index < agc_list_len(st->items.list);
    case AGC_NATIVE_MAP:
    case AGC_NATIVE_REDUCE:
    case AGC_NATIVE_EACH: return true;
    default: return false;
  }
}

/* What agc_jit_block_start and agc_jit_block_next answer once the native frame took its step, given N, the frame
   count with that frame on top: AGC_STATUS_OK when the call ended (the result in the caller's register), or
   AGC_JIT_EXIT_YIELD when that also ended the turn; CODE, the code of the block whose frame it pushed, or
   AGC_JIT_BLOCK_RESTART when the turn charge of that call ended the turn. */
static uint64_t block_answer(const agc_vm *vm, uint32_t n, agc_jit_code code) {
  if (vm->task->frame_count < n) return vm->yield ? AGC_JIT_EXIT_YIELD : AGC_STATUS_OK;
  return vm->yield ? AGC_JIT_BLOCK_RESTART : (uint64_t)(uintptr_t)code;
}

uint64_t agc_jit_block_start(agc_vm *vm, agc_value *args, const agc_builtin *b, uint64_t where) {
  agc_task *t = vm->task;
  const agc_program *p = vm->rt->program;
  agc_native_kind kind = b->native;
  /* The tags that start_native reads, so it cannot fail; the block, and its arguments, as call_value checks them. */
  agc_value block;
  uint32_t argc = 1;
  switch (kind) {
    case AGC_NATIVE_RANGE_EACH:
      if (!agc_is(args[0], AGC_T_RANGE)) return AGC_JIT_EXIT_INTERPRET;
      block = args[1];
      break;
    case AGC_NATIVE_TIMES:
      if (!agc_is(args[0], AGC_T_INT)) return AGC_JIT_EXIT_INTERPRET;
      block = args[1];
      break;
    case AGC_NATIVE_UPTO:
    case AGC_NATIVE_DOWNTO:
      if (!agc_is(args[0], AGC_T_INT) || !agc_is(args[1], AGC_T_INT)) return AGC_JIT_EXIT_INTERPRET;
      block = args[2];
      break;
    case AGC_NATIVE_REDUCE:
      if (!agc_is(args[0], AGC_T_LIST)) return AGC_JIT_EXIT_INTERPRET;
      block = args[2];
      argc = 2;
      break;
    case AGC_NATIVE_SORT_BY:
      /* An empty list sorts at once (block_steps_natively). */
      if (!agc_is(args[0], AGC_T_LIST) || !agc_list_len(agc_as_list(vm, args[0]))) return AGC_JIT_EXIT_INTERPRET;
      block = args[1];
      break;
    case AGC_NATIVE_MAP:
    case AGC_NATIVE_FILTER:
    case AGC_NATIVE_ANY:
    case AGC_NATIVE_ALL:
    case AGC_NATIVE_EACH:
      if (!agc_is(args[0], AGC_T_LIST)) return AGC_JIT_EXIT_INTERPRET;
      block = args[1];
      break;
    default: return AGC_JIT_EXIT_INTERPRET;
  }
  if (!agc_is(block, AGC_T_FN)) return AGC_JIT_EXIT_INTERPRET;
  const agc_fn *fn = agc_as_fn(vm, block);
  if (!agc_fn_takes(p, fn, argc)) return AGC_JIT_EXIT_INTERPRET;
  const agc_function *callee = &p->functions[fn->function];
  /* ARGS is R + a of the frame on top, inside the register file: the native frame's base, the block's after it. */
  size_t base = (size_t)(args - t->regs);
  if (t->frame_capacity - t->frame_count < 2 || t->depth >= vm->rt->max_depth ||
      base + 1 + callee->registers > t->reg_capacity)
    return AGC_JIT_EXIT_INTERPRET;
  /* A counting call counts the step of its first call first: on the fast path only. */
  if (counting(kind) && vm->next_stop <= 1) return AGC_JIT_EXIT_INTERPRET;
  agc_jit_code code = agc_jit_callee_code(vm->rt->jit, fn->function, true);
  if (!code) return AGC_JIT_EXIT_INTERPRET;
  /* As run_compiled starts a block call after the INTERPRET exit, with the caller's pc past the call. */
  t->frames[t->frame_count - 1].pc = (uint32_t)where;
  uint32_t n = t->frame_count + 1;
  start_native(vm, kind, (uint32_t)base, (uint32_t)(where >> 32));
  return block_answer(vm, n, code);
}

uint64_t agc_jit_block_next(agc_vm *vm) {
  agc_task *t = vm->task;
  uint32_t n = t->frame_count;
  const agc_frame *top = &t->frames[n - 1];
  const agc_native *st = top->native;
  /* The block's native RETURN popped its frame, and every frame it pushed above was popped before: the frame on top is
     the native frame that agc_jit_block_start pushed. */
  if (!st) agc_internal_abort("a native block call lost its native frame");
  if (!block_steps_natively(vm, st, t->regs[top->base])) {
    /* Counted here, below plain_turn: run_compiled's RESUME case keeps its few bytes (make layout-check). */
    if (AGC_TRACE_ON(vm->rt->jit->trace, AGC_TRACE_JIT)) agc_jit_count_transition(vm->rt->jit);
    return AGC_JIT_EXIT_RESUME;
  }
  /* The block's code was published at agc_jit_block_start, and code is never taken back. */
  agc_jit_code code =
    atomic_load_explicit(&vm->rt->jit->code[agc_as_fn(vm, st->fn)->function], memory_order_acquire);
  resume_native(vm);
  return block_answer(vm, n, code);
}

/* Whether the frame whose kernel gave up (t->aot_off) has returned. The function of a kernel has no compiled code, so its
   return reloads. A frame at its place is another one only at the start of a call: a frame starts over with its tail
   flag set, and a turn never ends before its first instruction, a STEP. */
static bool gave_up_returned(const agc_task *t, const agc_frame *top) {
  return t->frame_count < t->aot_off || (t->frame_count == t->aot_off && top->pc == 0 && !top->tail);
}

static bool is_point(const agc_aot_function *kernel, uint32_t pc) {
  uint32_t k = 0;
  while (k < kernel->point_count && kernel->points[k] < pc) k++;
  return k < kernel->point_count && kernel->points[k] == pc;
}

/* The top frame at a reload of the turn loop: enters its kernel when it has one that takes its pc, and does with the
   result what the interpreter does at a RETURN or a Task.pass. Below plain_turn, as agc_jit_block_return. */
__attribute__((noinline)) agc_aot_next agc_aot_enter(agc_vm *vm) {
  agc_task *t = vm->task;
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  const agc_aot_function *kernel = vm->rt->aot->kernels[frame->function];
  if (t->callbacks) return AGC_AOT_INTERPRET;
  if (t->aot_off && gave_up_returned(t, frame)) t->aot_off = 0;
  if (t->aot_off || !kernel || !is_point(kernel, frame->pc)) return AGC_AOT_INTERPRET;
  sync_budget(vm);
  agc_value result;
  agc_aot_status status = agc_aot_run(vm, kernel, &result);
  if (status == AGC_AOT_PASS) {
    end_turn_now(vm);
    return AGC_AOT_YIELD;
  }
  set_counter(vm);
  if (status == AGC_AOT_GIVE_UP) return AGC_AOT_INTERPRET;
  if (!return_value(vm, result)) return AGC_AOT_DONE;
  if (t->parking) return AGC_AOT_PARKED;
  return vm->yield ? AGC_AOT_YIELD : AGC_AOT_RELOAD;
}

/* The most callbacks of native code that run one inside the other in a task: each holds C's frames and a turn loop on
   the thread's stack, which --max-depth does not bound. */
#define MAX_NESTED_CALLBACKS 128

/* The nested run is cold: in .text.unlikely it leaves plain_turn where it was in .text (make layout-check). */
#define NESTED __attribute__((cold))

/* The largest register and frame arrays that a level keeps cleared between native calls: sizes that ensure_registers
   and new_frame give (stack_capacity). */
#define NESTED_KEPT_REGISTERS 255
#define NESTED_KEPT_FRAMES 63

static NESTED agc_step nested_step(agc_vm *vm, agc_stepper *self, agc_value last) {
  nested_barrier *b = (nested_barrier *)self;
  b->value = last;
  b->done = true;
  sync_budget(vm);
  end_turn_now(vm);
  return (agc_step){.kind = AGC_STEP_YIELD};
}

/* Whether the nested run of T stops at a turn boundary: the task is cancelled, or the run is over. */
static NESTED bool nested_stops(const agc_vm *vm, agc_task *t) {
  return atomic_load_explicit(&t->cancelled, memory_order_acquire) ||
         atomic_load_explicit(&vm->rt->over, memory_order_acquire);
}

/* What the scheduler does between turns that other tasks wait on, while a callback holds it: the timers that are due
   fire (a task parked on this scheduler waits on them), and a task woken onto this scheduler (its runnext slot) goes to
   the shared queue, where another scheduler takes it. A print that waits inside a callback does it too
   (vm/output.c). */
NESTED void agc_task_nested_boundary(agc_vm *vm) {
  (void)agc_timers_run(vm);
  agc_task *next = vm->runnext;
  if (!next) return;
  vm->runnext = NULL;
  agc_runq_push(vm->rt->runq, next);
}

/* The part of agc_task_run_nested that a failure leaves by longjmp: true when the callback has returned, false when it
   stopped at a turn boundary (nested_stops). */
static NESTED bool run_nested(agc_vm *vm, agc_task *t, nested_barrier *b, agc_value fn, const agc_value *args,
                              uint32_t argc, uint32_t span) {
  call_value(vm, t, fn, 1, args, argc, 0, span);
  count_step(vm, span);
  while (!b->done) {
    agc_turn_result r = vm->yield ? AGC_TURN_YIELD : agc_run_turn(vm);
    if (b->done) break;
    /* The barrier keeps the task from ending, and agc_task_parking from parking. */
    if (r != AGC_TURN_YIELD) agc_fail(vm, "RUNTIME-INTERNAL", "a callback of native code left its frames", span);
    t->steps += agc_turn_finish(vm);
    if (agc_io_signals_pending()) (void)agc_signals_deliver(vm);
    int sig = agc_io_stop_signal();
    if (sig) agc_stop(vm, sig);
    agc_task_nested_boundary(vm);
    if (nested_stops(vm, t)) return false;
    agc_turn_begin(vm);
  }
  return true;
}

/* The stack of level LEVEL of T's callbacks, made at its first use. */
static NESTED __attribute__((noinline)) agc_nested_stack *nested_stack_of(agc_task *t, uint32_t level) {
  if (!t->nested) t->nested = agc_alloc(MAX_NESTED_CALLBACKS * sizeof *t->nested);
  agc_nested_stack *ns = t->nested[level];
  if (ns) return ns;
  ns = t->nested[level] = agc_alloc(sizeof *ns);
  ns->frame_capacity = NESTED_KEPT_FRAMES;
  ns->frames = agc_alloc(agc_size_mul(ns->frame_capacity, sizeof(agc_frame)));
  ns->barrier.stepper.step = nested_step;
  ns->barrier.stepper.unlocked = true;
  ns->barrier.stepper.no_block = true;
  ns->native.kind = AGC_NATIVE_STEPPER;
  ns->native.stepper = &ns->barrier.stepper;
  ns->native.fn = agc_void();
  return ns;
}

/* The failure of a callback past MAX_NESTED_CALLBACKS, kept in *FAILED and not raised: C's frames are on the stack, so
   the caller raises it once C has returned. */
static NESTED void too_deep(agc_vm *vm, uint32_t span, agc_outcome *failed) {
  agc_outcome kept = *vm->outcome;
  agc_outcome *o = vm->outcome;
  o->kind = AGC_FAILED;
  o->code = "RUNTIME-STACK-OVERFLOW";
  o->message = "callbacks of native code nest too deep";
  o->message_len = strlen(o->message);
  o->text = NULL;
  o->span = span;
  agc_stack_capture(vm, o);
  *failed = *o;
  *vm->outcome = kept;
}

// cchecker: ignore CC-PATH-LOCK-NOT-HELD: drops what the caller and the callback hold, by sync_depth and stream_lock
NESTED bool agc_task_run_nested(agc_vm *vm, agc_value fn, const agc_value *args, uint32_t argc, uint32_t span,
                                agc_value *result, agc_outcome *failed) {
  agc_task *t = vm->task;
  if (t->callbacks >= MAX_NESTED_CALLBACKS) {
    too_deep(vm, span, failed);
    return false;
  }
  agc_nested_stack *ns = nested_stack_of(t, t->callbacks);
  /* What the outer turn has, given back on the way out. None of it changes after the setjmp below. */
  agc_frame *frames = t->frames;
  uint32_t frame_count = t->frame_count, frame_capacity = t->frame_capacity, depth = t->depth;
  agc_value *regs = t->regs;
  size_t reg_capacity = t->reg_capacity;
  agc_stepper *stepper = t->stepper;
  int64_t turn_cost = t->turn_cost;
  agc_catch_buf *jit_catch = vm->jit_catch;
  bool in_turn = vm->in_turn, in_code = vm->in_code;
  uint32_t sync_depth = vm->sync_depth;
  agc_lock *stream_lock = vm->stream_lock;
  agc_outcome outcome = *vm->outcome;
  agc_catch_buf turn;
  memcpy(turn, vm->turn, sizeof turn);
  agc_frame_segment below = {frames, frame_count, t->below};

  /* The level's own arrays: the outer turn loop (and compiled code) keep pointers into the task's. */
  t->frames = ns->frames;
  t->frame_capacity = ns->frame_capacity;
  t->frame_count = 0;
  t->regs = ns->regs;
  t->reg_capacity = ns->reg_capacity;
  t->below = &below;
  t->stepper = NULL;
  t->turn_cost = 0;
  ns->barrier.done = false;
  ns->barrier.value = agc_void();
  ns->native.span = span;
  agc_frame *barrier = new_frame(t);
  barrier->function = 0;
  barrier->pc = 0;
  barrier->base = 0;
  barrier->ret = 0;
  barrier->tail = false;
  barrier->native = &ns->native;

  /* A native call runs C without rt->sync, so it is not held here; were it held, it would be let go while the callback
     runs, so other schedulers go on, and the callback's own builtins take it as at the top of a turn. */
  if (sync_depth) {
    vm->sync_depth = 0;
    agc_lock_drop_shared(vm->rt->sync);
  }
  vm->jit_catch = NULL;
  vm->in_code = false;
  vm->in_turn = true;
  t->callbacks++;
  /* Volatile: set after the setjmp and read after a longjmp to it. */
  volatile bool ok = false;
  if (AGC_CATCH(vm->turn) == 0) {
    ok = run_nested(vm, t, &ns->barrier, fn, args, argc, span);
    if (ok)
      *result = ns->barrier.value;
    else
      *failed = (agc_outcome){.kind = AGC_DONE};
  } else {
    *failed = *vm->outcome;
  }
  t->callbacks--;
  if (vm->stream_lock != stream_lock) {
    if (vm->stream_lock) agc_lock_drop(vm->stream_lock);
    vm->stream_lock = stream_lock;
  }
  if (vm->sync_depth) {
    vm->sync_depth = 0;
    agc_lock_drop_shared(vm->rt->sync);
    if (vm->wake_owed) agc_io_wake_main(vm);
  }
  if (sync_depth) {
    agc_lock_take_shared(vm->rt->sync);
    vm->sync_depth = sync_depth;
  }
  /* The arrays may have grown: the level keeps them, with no values of this run that would stay alive with the task. */
  ns->frames = t->frames;
  ns->frame_capacity = t->frame_capacity;
  ns->regs = t->regs;
  ns->reg_capacity = t->reg_capacity;
  t->below = below.below;
  t->frames = frames;
  t->frame_count = frame_count;
  t->frame_capacity = frame_capacity;
  t->depth = depth;
  t->regs = regs;
  t->reg_capacity = reg_capacity;
  t->stepper = stepper;
  t->turn_cost = turn_cost;
  t->parking = t->retry = false;
  vm->jit_catch = jit_catch;
  vm->in_code = in_code;
  vm->in_turn = in_turn;
  memcpy(vm->turn, turn, sizeof turn);
  *vm->outcome = outcome;
  /* The outer turn goes on with what is left of the budget, as the barrier, or a failure, may have ended the turn,
     and ends after the native call when the task was cancelled (also by the callback) or the run is over. */
  sync_budget(vm);
  vm->yield = false;
  set_counter(vm);
  if (nested_stops(vm, t)) end_turn_now(vm);
  return ok;
}

/* The level that the native call used is the one at t->callbacks; a deeper one was cleared when the native call that
   used it returned. Past MAX_NESTED_CALLBACKS no callback ran (too_deep). Arrays that a deep callback grew are let go
   (the next callback makes them again), so the clear costs the same after it as before. */
NESTED void agc_task_clear_nested(agc_task *t) {
  agc_nested_stack *ns = t->callbacks < MAX_NESTED_CALLBACKS && t->nested ? t->nested[t->callbacks] : NULL;
  if (!ns) return;
  if (ns->reg_capacity > NESTED_KEPT_REGISTERS) {
    ns->regs = NULL;
    ns->reg_capacity = 0;
  } else if (ns->regs) {
    memset(ns->regs, 0, ns->reg_capacity * sizeof *ns->regs);
  }
  if (ns->frame_capacity > NESTED_KEPT_FRAMES) {
    ns->frames = NULL;
    ns->frame_capacity = 0;
  } else if (ns->frames) {
    memset(ns->frames, 0, ns->frame_capacity * sizeof *ns->frames);
  }
  memset(&ns->barrier.value, 0, sizeof ns->barrier.value);
}

NESTED _Noreturn void agc_raise(agc_vm *vm, const agc_outcome *failed) {
  *vm->outcome = *failed;
  unwind(vm);
}

/* A failure that happened in another task and reaches this one (a link): its span is already the reported one, and its
   stack is the original's, or none. Below plain_turn, so it does not move the loop of --jit off (make layout-check). */
void agc_fail_again(agc_vm *vm, const char *code, const agc_string *message, uint32_t span, const agc_stack *stack) {
  agc_outcome *o = text_failure(vm, code, message, span);
  if (stack)
    o->stack = *stack;
  else
    o->stack.shown = false;
  unwind(vm);
}

/* BddScenario.budget: the run has `steps` left from here, the steps this turn holds included, as a run started with
   --max-steps has. Other schedulers' turns may give back a few they held (at most a turn each, or the window
   of a kernel, vm/agentica_aot.h). */
void agc_steps_reset(agc_vm *vm, int64_t steps) {
  sync_budget(vm);
  atomic_store(&vm->rt->steps_left, steps > vm->batch ? steps - vm->batch : 0);
}

/* The kept items of a filter since the last evacuation, written in place like the builder's. */
void agc_native_evac(agc_evac *e, agc_native *st) {
  if (st->stepper) st->stepper->evac(e, st->stepper);
  agc_evac_value(e, &st->list);
  agc_evac_value(e, &st->fn);
  agc_evac_value(e, &st->acc);
  agc_evac_value(e, &st->item);
  agc_list_cursor_evac(e, &st->items);
  agc_list_builder_evac(e, &st->out);
  if (st->kind == AGC_NATIVE_FILTER && st->kept) {
    for (size_t k = st->kept_evacuated; k < st->count; k++) agc_evac_value(e, &st->kept[k]);
    st->kept_evacuated = st->count;
  }
}
