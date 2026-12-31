/*
 * The kernels of a run (vm/agentica_aot.h has the contract): the check of a library's table against the program, one
 * entry into a kernel with its steps, depth and end, and the counters of the aot trace. vm/interp.c decides where a
 * kernel is entered and applies its result. Core layer. Design: docs/vm/05-values-execution-builtins.md §6.5.
 */
#include "aot.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(agc_aot_value) == sizeof(agc_value) && offsetof(agc_aot_value, tag) == offsetof(agc_value, tag) &&
                 offsetof(agc_aot_value, as) == offsetof(agc_value, as),
               "agc_aot_value is agc_value");
_Static_assert((int)AGC_AOT_VOID == (int)AGC_T_VOID && (int)AGC_AOT_BOOL == (int)AGC_T_BOOL &&
                 (int)AGC_AOT_INT == (int)AGC_T_INT && (int)AGC_AOT_FLOAT == (int)AGC_T_FLOAT &&
                 (int)AGC_AOT_LIST == (int)AGC_T_LIST && (int)AGC_AOT_BYTES == (int)AGC_T_BYTES,
               "the tags are those of agc_tag");
_Static_assert(AGC_AOT_COST_BYTES == AGC_COST_BYTES, "a kernel charges what the builtins charge");

/* One entry: `call` first, as `more` gets a pointer to it. `given` is the steps given so far, `cost` the turn cost
   that was given back, `ended` that the turn has to end (a stop, a cancel, the end of the run). */
typedef struct {
  agc_aot_call call;
  agc_vm *vm;
  int64_t window, given, cost, stop, polls;
  bool ended;
} entry;

static bool is_pass(const agc_program *p, agc_instr in) {
  return in.op == AGC_OP_CALL_BUILTIN &&
         strcmp(p->builtins[(uint32_t)in.b | ((uint32_t)in.c << 16)]->name, "Task.pass") == 0;
}

static bool same_function(const agc_program *p, const agc_aot_function *k) {
  if (k->function >= p->function_count || k->function == p->entry || !k->enter || !k->points || !k->point_count)
    return false;
  const agc_function *f = &p->functions[k->function];
  if (k->params != f->params || f->captures || k->registers != f->registers || k->registers > AGC_AOT_REGISTERS ||
      k->instructions != f->count || k->point_count > f->count || k->points[0] != 0)
    return false;
  for (uint32_t j = 1; j < k->point_count; j++)
    if (k->points[j] <= k->points[j - 1] || k->points[j] >= f->count || !is_pass(p, f->code[k->points[j] - 1]))
      return false;
  return true;
}

bool agc_aot_fits(const agc_program *program, const agc_aot_library *library, const uint8_t *fingerprint, char *why) {
  if (library->version != AGC_AOT_VERSION || library->value_size != sizeof(agc_value)) {
    snprintf(why, AGC_AOT_WHY, "it is of contract %" PRIu32 " with values of %" PRIu32 " bytes, not %d with %zu",
             library->version, library->value_size, AGC_AOT_VERSION, sizeof(agc_value));
    return false;
  }
  if (memcmp(library->fingerprint, fingerprint, AGC_AOT_FINGERPRINT) != 0) {
    snprintf(why, AGC_AOT_WHY, "it is of another program or release");
    return false;
  }
  if (library->count > program->function_count) {
    snprintf(why, AGC_AOT_WHY, "it has %" PRIu32 " kernels for %" PRIu32 " functions", library->count,
             program->function_count);
    return false;
  }
  return true;
}

agc_aot *agc_aot_new(const agc_program *program, uint32_t count, agc_aot_fill *fill, const agc_trace *trace, char *why) {
  /* As many as FILL can write, whatever the count says. */
  agc_aot_function *table = agc_alloc(agc_size_mul((size_t)program->function_count + 1, sizeof *table));
  fill(table);
  _Atomic(const agc_aot_function *) *kernels =
    agc_alloc_atomic(agc_size_mul(program->function_count, sizeof *kernels));
  for (uint32_t k = 0; k < program->function_count; k++) atomic_init(&kernels[k], NULL);
  uint32_t next = 0;
  for (uint32_t j = 0; j < count; j++) {
    const agc_aot_function *k = &table[j];
    if (k->function < next || !same_function(program, k)) {
      snprintf(why, AGC_AOT_WHY, "its kernel %" PRIu32 " is not of function %" PRIu32 " of the program", j,
               k->function);
      return NULL;
    }
    atomic_init(&kernels[k->function], k);
    next = k->function + 1;
  }
  agc_aot *aot = agc_alloc(sizeof *aot);
  aot->kernels = kernels;
  aot->program = program;
  aot->trace = trace;
  aot->table = table;
  /* At least 64 bytes between the numbers of two schedulers. */
  aot->stride = (size_t)count + 8;
  return aot;
}

void agc_aot_use(agc_runtime *rt, agc_aot *aot) {
  rt->aot = aot;
  if (!rt->jit) rt->jit = agc_jit_idle(aot->program, aot->trace);
  aot->left_out = agc_alloc_atomic(agc_size_mul(aot->program->function_count, sizeof *aot->left_out));
  aot->owed = agc_alloc_atomic(agc_size_mul(aot->program->function_count, sizeof *aot->owed));
  for (uint32_t k = 0; k < aot->program->function_count; k++) {
    atomic_init(&aot->owed[k], 0);
    if (agc_aot_at(aot, k)) aot->left_out[k] = agc_jit_leave_out(rt->jit, k);
  }
  size_t debts = agc_size_mul((size_t)rt->schedulers, aot->stride);
  aot->debts = agc_alloc_atomic(agc_size_mul(debts, sizeof *aot->debts));
  memset(aot->debts, 0, debts * sizeof *aot->debts);
}

/* What stopped a kernel would mostly stop it again, and each frame of a deep recursion would then do the work under it
   once more: so a function gives up once. A scheduler that is in the kernel goes on, and one that comes back after a
   pass finds none and interprets. */
static bool drop(agc_runtime *rt, uint32_t function) {
  agc_aot *aot = rt->aot;
  if (!atomic_exchange_explicit(&aot->kernels[function], NULL, memory_order_relaxed)) return false;
  agc_jit_let_in(rt->jit, function, aot->left_out[function]);
  return true;
}

/* Entering a kernel costs some 70 ns more than entering JIT code, and its C wins them back in 75 to 100 steps (x86-64,
   loops and recursions of Int and Float). So an entry owes ENTRY_STEPS less the steps that it did, and a function that
   owes DEBT_LIMIT, 20000 entries that did nothing, lost about 1.5 ms: time enough for one whose work grows. */
#define ENTRY_STEPS 80
#define DEBT_LIMIT ((int64_t)20000 * ENTRY_STEPS)

/* Whether FUNCTION, whose frame is on top of T, would run as JIT code without its kernel. `on` compiles one without a
   loop of its own, such as a recursion, only for a caller that has code. A native frame below is a call of it as a
   block, which the caller under that frame started; a tail call took the frame of its caller, which is then unknown.
   A guess that only the speed depends on: a caller that has code may still run in the interpreter this time. */
static bool jit_takes(const agc_runtime *rt, const agc_task *t, uint32_t function) {
  const agc_jit *jit = rt->jit;
  agc_jit_left_out was = rt->aot->left_out[function];
  if (atomic_load_explicit(&jit->spent, memory_order_relaxed)) return false;
  if (!was.native_only) return !was.skip;
  if (t->frames[t->frame_count - 1].tail) return false;
  size_t below = t->frame_count - 1;
  if (below && t->frames[below - 1].native) {
    if (!was.skip) return true;
    below--;
  }
  if (!below || t->frames[below - 1].native) return false;
  return atomic_load_explicit(&jit->code[t->frames[below - 1].function], memory_order_relaxed) != NULL;
}

/* Adds what this scheduler counted for KERNEL, of the frame on top, to the sum of all. Large entries pay for small
   ones, so a function is dropped only when all its entries together were slower than the JIT's. One that would go to
   the interpreter, which is slower from some 20 steps on, keeps its kernel and starts again with no debt. */
static __attribute__((noinline)) void settle(agc_vm *vm, const agc_aot_function *kernel, int64_t *debt) {
  agc_runtime *rt = vm->rt;
  agc_aot *aot = rt->aot;
  uint32_t function = kernel->function;
  int64_t owed = atomic_fetch_add_explicit(&aot->owed[function], *debt, memory_order_relaxed) + *debt;
  *debt = 0;
  if (owed < DEBT_LIMIT) return;
  if (!jit_takes(rt, vm->task, function)) {
    atomic_store_explicit(&aot->owed[function], 0, memory_order_relaxed);
    return;
  }
  if (!drop(rt, function)) return;
  const agc_string *name = aot->program->functions[function].name;
  AGC_TRACE(aot->trace, AGC_TRACE_AOT, "kernel dropped function=%.*s why=few steps an entry",
            agc_trace_len(name->bytes), name->data);
}

/* One entry that did STEPS. One that ended at a Task.pass costs nothing: the turn costs more. */
static inline void weigh(agc_vm *vm, const agc_aot_function *kernel, bool returned, int64_t steps) {
  const agc_aot *aot = vm->rt->aot;
  int64_t *debt = &aot->debts[vm->index * aot->stride + (size_t)(kernel - aot->table)];
  *debt += (returned ? ENTRY_STEPS : 0) - steps;
  if (*debt <= -DEBT_LIMIT || *debt >= DEBT_LIMIT) settle(vm, kernel, debt);
}

static void give_cost_back(entry *e) {
  e->call.left += e->call.cost;
  e->cost += e->call.cost;
  e->call.cost = 0;
}

/* `more` of the contract. The timers of this scheduler fire here, and a task that it woke goes to another one, as while
   a callback of native code holds it: a Task.map deadline must reach the kernel that it cancels. */
static bool more(agc_aot_call *call) {
  entry *e = (entry *)call;
  agc_vm *vm = e->vm;
  agc_runtime *rt = vm->rt;
  give_cost_back(e);
  if (e->polls++ == e->stop) return false;
  if (rt->schedulers > 1) agc_task_nested_boundary(vm);
  e->ended = atomic_load_explicit(&rt->over, memory_order_acquire) || agc_io_stop_signal() ||
             atomic_load_explicit(&vm->task->cancelled, memory_order_acquire) ||
             atomic_load_explicit(&vm->task->link_origin, memory_order_acquire);
  if (e->ended) return false;
  int64_t left = atomic_load(&rt->steps_left), want = e->window - call->left, got;
  do {
    got = left < want ? left : want;
    if (call->left + got < 0) return false;
  } while (!atomic_compare_exchange_weak(&rt->steps_left, &left, left - got));
  vm->turn_taken += got;
  e->given += got;
  call->left += got;
  call->kept += got;
  return true;
}

/* Without --max-steps the budget starts at INT64_MAX and no run brings it near half. */
static int64_t window_of(const agc_runtime *rt) {
  if (rt->aot->testing) return 1;
  return rt->schedulers > 1 && atomic_load(&rt->steps_left) < INT64_MAX / 2 ? AGC_TURN_STEPS : AGC_AOT_WINDOW;
}

static uint32_t depth_of(const agc_vm *vm, const agc_frame *frame) {
  size_t used = (size_t)frame->base + AGC_AOT_REGISTERS;
  size_t depth = used < AGC_MAX_REGISTERS ? (AGC_MAX_REGISTERS - used) / AGC_AOT_REGISTERS : 0;
  uint32_t room = vm->rt->max_depth - vm->task->depth;
  if (depth > room) depth = room;
  return depth < AGC_AOT_DEPTH ? (uint32_t)depth : AGC_AOT_DEPTH;
}

static void count(agc_aot *aot, const agc_aot_function *kernel, agc_aot_status status, int64_t polls, uint64_t ns) {
  atomic_fetch_add_explicit(&aot->entries, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&aot->polls, (uint64_t)polls, memory_order_relaxed);
  if (status == AGC_AOT_PASS) atomic_fetch_add_explicit(&aot->passes, 1, memory_order_relaxed);
  if (status == AGC_AOT_GIVE_UP) atomic_fetch_add_explicit(&aot->give_ups, 1, memory_order_relaxed);
  uint64_t longest = atomic_load_explicit(&aot->longest_ns, memory_order_relaxed);
  while (ns > longest)
    if (atomic_compare_exchange_weak_explicit(&aot->longest_ns, &longest, ns, memory_order_relaxed,
                                              memory_order_relaxed)) {
      atomic_store_explicit(&aot->longest, kernel->function, memory_order_relaxed);
      break;
    }
}

agc_aot_status agc_aot_run(agc_vm *vm, const agc_aot_function *kernel, agc_value *result) {
  agc_aot *aot = vm->rt->aot;
  agc_task *t = vm->task;
  agc_frame *frame = &t->frames[t->frame_count - 1];
  entry e = {.call = {.pc = frame->pc, .depth = depth_of(vm, frame), .tail = frame->tail, .more = more,
                       .find = memchr},
             .vm = vm, .window = window_of(vm->rt), .stop = -1};
  if (aot->testing) {
    atomic_fetch_add(&vm->rt->steps_left, vm->batch);
    vm->turn_taken -= vm->batch;
    vm->batch = 0;
    uint64_t number = atomic_fetch_add_explicit(&aot->tested, 1, memory_order_relaxed);
    if (aot->stops) e.stop = (int64_t)(number % (uint64_t)aot->stops);
  }
  /* A short call runs on the steps that the turn holds and writes no shared line. */
  e.given = e.call.left = e.call.kept = vm->batch;
  bool tracing = AGC_TRACE_ON(aot->trace, AGC_TRACE_AOT);
  uint64_t began = tracing ? agc_trace_now() : 0;
#if AGC_LEAF_CHECK
  vm->in_code = true;
#endif
  agc_aot_status status = kernel->enter(&e.call, (agc_aot_value *)(void *)(t->regs + frame->base));
#if AGC_LEAF_CHECK
  vm->in_code = false;
#endif
  give_cost_back(&e);
  if (tracing) count(aot, kernel, status, e.polls, agc_trace_now() - began);
  vm->batch = status == AGC_AOT_GIVE_UP ? e.call.kept : e.call.left;
  /* The time that the kernel took: also the cost of what a give-up leaves to do again, and its steps up to the last
     call of `more` (those after it are not known). */
  int64_t cost = vm->rt->no_turn_cost ? 0 : e.cost;
  vm->turn_cost_used += cost;
  vm->turn_left = e.ended ? 0 : vm->turn_left - (e.given - e.call.left) - cost;
  if (status != AGC_AOT_GIVE_UP && !aot->testing) weigh(vm, kernel, status == AGC_AOT_RETURN, e.given - e.call.left);
  if (status == AGC_AOT_RETURN) {
    *result = agc_word_value(e.call.result.tag, (uint64_t)e.call.result.as.i);
    return status;
  }
  frame->pc = e.call.pc;
  frame->tail = e.call.tail;
  if (status == AGC_AOT_GIVE_UP && !e.ended && !aot->testing) drop(vm->rt, kernel->function);
  return status;
}

static bool is_point(const agc_aot_function *kernel, uint32_t pc) {
  uint32_t k = 0;
  while (k < kernel->point_count && kernel->points[k] < pc) k++;
  return k < kernel->point_count && kernel->points[k] == pc;
}

compiled_result agc_aot_enter(agc_vm *vm) {
  const agc_task *t = vm->task;
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  const agc_aot_function *kernel = agc_aot_at(vm->rt->aot, frame->function);
  if (!kernel || t->callbacks || !is_point(kernel, frame->pc)) return COMPILED_NONE;
  return agc_aot_turn(vm, kernel);
}

void agc_aot_report(const agc_aot *aot) {
  uint64_t entries = atomic_load_explicit(&aot->entries, memory_order_relaxed);
  if (!entries) return;
  const agc_string *name = aot->program->functions[atomic_load_explicit(&aot->longest, memory_order_relaxed)].name;
  AGC_TRACE(aot->trace, AGC_TRACE_AOT,
            "run entries=%" PRIu64 " passes=%" PRIu64 " give_ups=%" PRIu64 " polls=%" PRIu64 " longest_us=%" PRIu64
            " function=%.*s",
            entries, atomic_load_explicit(&aot->passes, memory_order_relaxed),
            atomic_load_explicit(&aot->give_ups, memory_order_relaxed),
            atomic_load_explicit(&aot->polls, memory_order_relaxed),
            atomic_load_explicit(&aot->longest_ns, memory_order_relaxed) / 1000, agc_trace_len(name->bytes),
            name->data);
}
