/* The contract of vm/agentica_aot.h. With no argument it checks the header against vm/value.h. With a compiled program
   and the library of its kernels (tests/test_aot.py builds both) it runs each case of stdin (read_case) in the
   interpreter alone and in the kernel with a small VM around it, and prints a line for each: the outcome and the steps.
   Where the kernel gives up, the real interpreter goes on from the frame that it left. */
#include "../agentica_aot.h"
#include "../core.h"
#include "../digest.h"
#include "test_support.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

_Static_assert(sizeof(agc_aot_value) == sizeof(agc_value) && offsetof(agc_aot_value, tag) == offsetof(agc_value, tag) &&
                 offsetof(agc_aot_value, as) == offsetof(agc_value, as),
               "agc_aot_value is agc_value");
_Static_assert((int)AGC_AOT_VOID == (int)AGC_T_VOID && (int)AGC_AOT_BOOL == (int)AGC_T_BOOL &&
                 (int)AGC_AOT_INT == (int)AGC_T_INT && (int)AGC_AOT_FLOAT == (int)AGC_T_FLOAT,
               "the tags are those of agc_tag");

#define MAX_ARGUMENTS AGC_AOT_REGISTERS

/* budget is that of --max-steps, window the steps between two calls of `more` and depth the cap of nested C calls. The
   call number `stop` of `more` says stop (-1: none). The passes before `from` run in the interpreter, and after the pass
   `to` it goes on (-1: never). */
typedef struct {
  uint32_t function, max_depth, depth;
  int64_t budget, window, stop, from, to;
  uint32_t argc;
  agc_value argv[MAX_ARGUMENTS];
} aot_case;

typedef struct {
  agc_aot_call call;
  agc_vm *vm;
  int64_t window, stop, polls;
  const char *bottom;
  int64_t stack;
} entry;

static bool more(agc_aot_call *call) {
  entry *e = (entry *)call;
  char here = 0;
  int64_t used = (int64_t)((uintptr_t)e->bottom - (uintptr_t)&here);
  if (used > e->stack) e->stack = used;
  if (e->polls++ == e->stop) return false;
  int64_t budget = atomic_load(&e->vm->rt->steps_left);
  int64_t want = e->window - call->left;
  int64_t given = want < budget ? want : budget;
  if (call->left + given < 0) return false;
  atomic_fetch_sub(&e->vm->rt->steps_left, given);
  call->left += given;
  call->kept += given;
  return true;
}

/* Every NaN is one value: which bits an operator gives it depends on the C compiler, and no program sees them
   (Float.to_bits). */
static void print_value(agc_value v) {
  if (v.tag == AGC_T_FLOAT && v.as.f != v.as.f) printf("nan");
  else printf("%" PRIu32 ":%" PRIu64, v.tag, agc_value_word(v));
}

static void print_stack(const agc_stack *stack) {
  printf(" omitted=%" PRIu64, stack->omitted);
  for (uint32_t k = 0; k < stack->count; k++) {
    const agc_stack_line *line = &stack->lines[k];
    printf(",%" PRIu32 "@%" PRIu32 "x%" PRIu32 "%s", line->function, line->span, line->repeat,
           line->tail ? "t" : "");
  }
}

/* One turn of the interpreter. False when the run is over, which is printed. */
static bool turn(agc_vm *vm, agc_task *t) {
  volatile bool failed = true;
  volatile agc_turn_result r = AGC_TURN_DONE;
  agc_turn_begin(vm);
  if (AGC_CATCH(vm->turn) == 0) {
    vm->in_turn = true;
    r = agc_run_turn(vm);
    failed = false;
  }
  vm->in_turn = false;
  agc_turn_finish(vm);
  if (failed) {
    const agc_outcome *o = vm->outcome;
    printf("%s span=%" PRIu32 " tail=%d", o->code, o->span, t->frames[0].tail);
    print_stack(&o->stack);
    return false;
  }
  if (r == AGC_TURN_DONE) print_value(t->result);
  return r != AGC_TURN_DONE;
}

static bool at_pass(const agc_program *p, const agc_task *t) {
  const agc_frame *frame = &t->frames[0];
  if (t->frame_count != 1 || frame->pc == 0) return false;
  agc_instr in = p->functions[frame->function].code[frame->pc - 1];
  return in.op == AGC_OP_CALL_BUILTIN &&
         strcmp(p->builtins[(uint32_t)in.b | ((uint32_t)in.c << 16)]->name, "Task.pass") == 0;
}

static const agc_aot_function *kernel_of(const agc_aot_library *library, uint32_t function) {
  for (uint32_t k = 0; k < library->count; k++)
    if (library->functions[k].function == function) return &library->functions[k];
  return NULL;
}

static void check_kernel(const agc_program *p, const agc_aot_function *kernel) {
  assert(kernel->function < p->function_count);
  const agc_function *f = &p->functions[kernel->function];
  assert(kernel->params == f->params && kernel->registers == f->registers && kernel->instructions == f->count);
  assert(kernel->point_count > 0 && kernel->points[0] == 0);
  for (uint32_t k = 1; k < kernel->point_count; k++)
    assert(kernel->points[k] > kernel->points[k - 1] && kernel->points[k] < f->count);
}

/* A pc where the interpreter can go on: one where bytecode enters, or the STEP of a loop head. */
static void check_point(const agc_program *p, const agc_aot_function *kernel, uint32_t pc) {
  const agc_function *f = &p->functions[kernel->function];
  assert(pc < f->count);
  for (uint32_t k = 0; k < kernel->point_count; k++)
    if (kernel->points[k] == pc) return;
  assert(agc_plain_op(f->code[pc].op) == AGC_OP_STEP);
}

static void begin(agc_vm *vm, const agc_program *p, const aot_case *c) {
  agc_vm_init(vm, p, stdout, stderr, c->budget);
  vm->rt->max_depth = c->max_depth;
  agc_task_enter(vm, vm->task, c->function);
  assert(c->argc == p->functions[c->function].params);
  if (c->argc) memcpy(vm->task->regs, c->argv, c->argc * sizeof(agc_value));
}

static void run_bytecode(const agc_program *p, const aot_case *c) {
  agc_vm vm;
  begin(&vm, p, c);
  while (turn(&vm, vm.task)) {}
  printf(" steps=%" PRId64 "\n", c->budget - atomic_load(&vm.rt->steps_left));
}

static void run_kernel(const agc_program *p, const agc_aot_function *kernel, const aot_case *c) {
  agc_vm vm;
  begin(&vm, p, c);
  agc_task *t = vm.task;
  agc_frame *frame = &t->frames[0];
  int64_t passes = 0, polls = 0, gave_up = 0, stack = 0;
  char bottom = 0;
  bool over = false, bytecode = !kernel;
  while (!over && !bytecode && passes < c->from) {
    over = !turn(&vm, t);
    if (!over && at_pass(p, t)) passes++;
  }
  while (!over && !bytecode) {
    uint32_t room = c->max_depth - t->depth;
    entry e = {.call = {.pc = frame->pc, .depth = room < c->depth ? room : c->depth, .tail = frame->tail, .more = more},
               .vm = &vm, .window = c->window, .stop = -1, .bottom = &bottom};
    more(&e.call); /* the first window is no poll */
    e.polls = polls;
    e.stop = c->stop;
    agc_aot_status status = kernel->enter(&e.call, (agc_aot_value *)(void *)(t->regs + frame->base));
    int64_t back = status == AGC_AOT_GIVE_UP ? e.call.kept : e.call.left;
    assert(back >= 0);
    atomic_fetch_add(&vm.rt->steps_left, back);
    polls = e.polls;
    if (e.stack > stack) stack = e.stack;
    if (status == AGC_AOT_RETURN) {
      print_value((agc_value){e.call.result.tag, {.i = e.call.result.as.i}});
      over = true;
      break;
    }
    check_point(p, kernel, e.call.pc);
    frame->pc = e.call.pc;
    frame->tail = e.call.tail;
    if (status == AGC_AOT_PASS) passes++;
    else gave_up++;
    bytecode = status == AGC_AOT_GIVE_UP || passes == c->to;
  }
  uint32_t pc = over ? 0 : frame->pc;
  int64_t before = atomic_load(&vm.rt->steps_left);
  while (!over) over = !turn(&vm, t);
  int64_t after = atomic_load(&vm.rt->steps_left);
  printf(" steps=%" PRId64 "; passes=%" PRId64 " polls=%" PRId64 " gave_up=%" PRId64 " pc=%" PRIu32 " bytecode=%" PRId64
         " c_stack=%" PRId64 "\n",
         c->budget - after, passes, polls, gave_up, pc, before - after, stack);
}

static bool read_case(char *line, aot_case *c) {
  memset(c, 0, sizeof *c);
  int used = 0;
  if (sscanf(line, "%" SCNu32 " %" SCNd64 " %" SCNu32 " %" SCNd64 " %" SCNu32 " %" SCNd64 " %" SCNd64 " %" SCNd64 "%n",
             &c->function, &c->budget, &c->max_depth, &c->window, &c->depth, &c->stop, &c->from, &c->to, &used) != 8)
    return false;
  for (char *word = strtok(line + used, " \n"); word; word = strtok(NULL, " \n")) {
    uint32_t tag;
    uint64_t payload;
    if (c->argc == MAX_ARGUMENTS || sscanf(word, "%" SCNu32 ":%" SCNu64, &tag, &payload) != 2) return false;
    c->argv[c->argc++] = agc_word_value(tag, payload);
  }
  return true;
}

static size_t u32_at(const uint8_t *data, size_t at) {
  return (size_t)data[at] | (size_t)data[at + 1] << 8 | (size_t)data[at + 2] << 16 | (size_t)data[at + 3] << 24;
}

/* The fingerprint of a file that agc_load took, as the contract says it. Moves the tables of data over the sources. */
static void fingerprint_of(uint8_t *data, size_t size, unsigned char out[AGC_DIGEST_MAX_BYTES]) {
  size_t header = 8 + 4 + u32_at(data, 8), at = header;
  size_t texts = 2 * u32_at(data, at);
  at += 4;
  for (size_t k = 0; k < texts; k++) at += 4 + u32_at(data, at);
  at += 4 + 20 * u32_at(data, at);
  assert(at < size);
  memmove(data + header, data + at, size - at);
  assert(agc_digest(AGC_DIGEST_SHA256, data, header + size - at, out) == AGC_AOT_FINGERPRINT);
}

static agc_program *load(const char *path, unsigned char fingerprint[AGC_DIGEST_MAX_BYTES]) {
  FILE *f = fopen(path, "rb");
  assert(f && fseek(f, 0, SEEK_END) == 0);
  long size = ftell(f);
  assert(size > 0);
  rewind(f);
  uint8_t *data = malloc((size_t)size);
  assert(data && fread(data, 1, (size_t)size, f) == (size_t)size);
  fclose(f);
  agc_program *p = NULL;
  char error[256] = "";
  if (!agc_load(data, (size_t)size, &p, error, sizeof error)) {
    fprintf(stderr, "%s: %s\n", path, error);
    exit(2);
  }
  fingerprint_of(data, (size_t)size, fingerprint);
  free(data);
  return p;
}

int main(int argc, char **argv) {
  agc_init();
  if (argc == 1) {
    puts("aot tests passed");
    return 0;
  }
  if (argc != 3) {
    fputs("usage: aot-test [PROGRAM.agcb LIBRARY] < CASES\n", stderr);
    return 2;
  }
  /* The collector scans static data; the program must outlive every case. */
  static agc_program *program;
  unsigned char fingerprint[AGC_DIGEST_MAX_BYTES];
  program = load(argv[1], fingerprint);
  uv_lib_t shared;
  if (uv_dlopen(argv[2], &shared) != 0) {
    fprintf(stderr, "%s\n", uv_dlerror(&shared));
    return 2;
  }
  void *symbol = NULL;
  if (uv_dlsym(&shared, "agentica_aot", &symbol) != 0) return 2;
  const agc_aot_library *library = symbol;
  assert(library->version == AGC_AOT_VERSION && library->value_size == sizeof(agc_value));
  if (memcmp(library->fingerprint, fingerprint, AGC_AOT_FINGERPRINT) != 0) {
    fputs("the library is of another program\n", stderr);
    return 3;
  }
  for (uint32_t k = 0; k < library->count; k++) check_kernel(program, &library->functions[k]);
  static char line[8192];
  while (fgets(line, sizeof line, stdin)) {
    aot_case c;
    if (!read_case(line, &c) || c.function >= program->function_count) {
      fprintf(stderr, "bad case\n");
      return 2;
    }
    run_bytecode(program, &c);
    run_kernel(program, kernel_of(library, c.function), &c);
  }
  uv_dlclose(&shared);
  return 0;
}
