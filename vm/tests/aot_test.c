/* The contract of vm/agentica_aot.h: with no argument, the header against vm/value.h. With a program and the library of
   its kernels (tests/test_aot.py) each case of stdin (read_case) runs in the interpreter and in the kernel, which the
   interpreter goes on from after a give-up, and a line for each has the outcome and the steps. `image` takes the kernels
   from the image of the library (vm/aot_image.c), copied to memory as the JIT writes its code. */
#include "../aot.h"
#include "../services.h"
#include "test_support.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
  int64_t window, stop, polls, cost;
  const char *bottom;
  int64_t stack;
} entry;

static int64_t take_cost(agc_aot_call *call) {
  int64_t cost = call->cost;
  call->left += cost;
  call->cost = 0;
  return cost;
}

static bool more(agc_aot_call *call) {
  entry *e = (entry *)call;
  e->cost += take_cost(call);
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

/* One turn of the interpreter, whose turn cost is added to COST. False when the run is over, which is printed. */
static bool turn(agc_vm *vm, agc_task *t, int64_t *cost) {
  volatile bool failed = true;
  volatile agc_turn_result r = AGC_TURN_DONE;
  agc_turn_begin(vm);
  if (AGC_CATCH(vm->turn) == 0) {
    vm->in_turn = true;
    r = agc_run_turn(vm);
    failed = false;
  }
  vm->in_turn = false;
  *cost += vm->turn_cost_used;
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
  int64_t cost = 0;
  while (turn(&vm, vm.task, &cost)) {}
  printf(" steps=%" PRId64 "; cost=%" PRId64 "\n", c->budget - atomic_load(&vm.rt->steps_left), cost);
}

static void run_kernel(const agc_program *p, const agc_aot_function *kernel, const aot_case *c) {
  agc_vm vm;
  begin(&vm, p, c);
  agc_task *t = vm.task;
  agc_frame *frame = &t->frames[0];
  int64_t passes = 0, polls = 0, gave_up = 0, stack = 0, cost = 0;
  char bottom = 0;
  bool over = false, bytecode = !kernel;
  while (!over && !bytecode && passes < c->from) {
    over = !turn(&vm, t, &cost);
    if (!over && at_pass(p, t)) passes++;
  }
  while (!over && !bytecode) {
    uint32_t room = c->max_depth - t->depth;
    entry e = {.call = {.pc = frame->pc, .depth = room < c->depth ? room : c->depth, .tail = frame->tail, .more = more,
                        .find = memchr},
               .vm = &vm, .window = c->window, .stop = -1, .bottom = &bottom};
    more(&e.call); /* the first window is no poll */
    e.polls = polls;
    e.stop = c->stop;
    agc_aot_status status = kernel->enter(&e.call, (agc_aot_value *)(void *)(t->regs + frame->base));
    cost += e.cost + take_cost(&e.call);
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
  while (!over) over = !turn(&vm, t, &cost);
  int64_t after = atomic_load(&vm.rt->steps_left);
  printf(" steps=%" PRId64 "; passes=%" PRId64 " polls=%" PRId64 " gave_up=%" PRId64 " pc=%" PRIu32 " bytecode=%" PRId64
         " c_stack=%" PRId64 " cost=%" PRId64 "\n",
         c->budget - after, passes, polls, gave_up, pc, before - after, stack, cost);
}

/* TAG:PAYLOAD at *TEXT, which it moves on. */
static agc_value read_scalar(char **text) {
  uint32_t tag = (uint32_t)strtoul(*text, text, 10);
  assert(**text == ':');
  return agc_word_value(tag, strtoull(*text + 1, text, 10));
}

/* `[HOW:COUNT` and then each item as `,TAG:PAYLOAD`. HOW is how the list was made: 0 at once, 1 item by item, 2 with
   its items as whole values, 3 as a slice of a longer one, 4 as Float32s, which no List[Float] has. */
static agc_value read_list(char *text) {
  long how = strtol(text + 1, &text, 10);
  size_t n = strtoull(text + 1, &text, 10);
  agc_value *items = agc_alloc(agc_size_mul(n + 1, sizeof *items));
  for (size_t k = 0; k < n; k++) {
    assert(*text == ',');
    text++;
    items[k] = read_scalar(&text);
  }
  assert(!*text);
  if (how == 4) {
    float *narrow = agc_alloc_atomic((n + 1) * sizeof *narrow);
    for (size_t k = 0; k < n; k++) narrow[k] = (float)items[k].as.f;
    return agc_list_value(agc_list_of_float32(narrow, n));
  }
  agc_list *l = agc_list_from_array(items, how == 1 ? 0 : n);
  for (size_t k = 0; how == 1 && k < n; k++) l = agc_list_append(l, items[k]);
  if (how == 2 && n) l = agc_list_set(agc_list_set(l, 0, agc_bool(true)), 0, items[0]);
  if (how == 3) l = agc_list_slice(agc_list_concat(agc_list_repeat(agc_int(1), 37), l), 37, n);
  assert(agc_list_len(l) == n);
  return agc_list_value(l);
}

/* `b` and two hexadecimal digits for each byte. */
static agc_value read_bytes(const char *text) {
  size_t n = strlen(text + 1) / 2;
  uint8_t *data = agc_alloc_atomic(n + 1);
  for (size_t k = 0; k < n; k++) assert(sscanf(text + 1 + 2 * k, "%2" SCNx8, &data[k]) == 1);
  return agc_bytes_value(agc_make_bytes(data, n));
}

static bool read_case(char *line, aot_case *c) {
  memset(c, 0, sizeof *c);
  int used = 0;
  if (sscanf(line, "%" SCNu32 " %" SCNd64 " %" SCNu32 " %" SCNd64 " %" SCNu32 " %" SCNd64 " %" SCNd64 " %" SCNd64 "%n",
             &c->function, &c->budget, &c->max_depth, &c->window, &c->depth, &c->stop, &c->from, &c->to, &used) != 8)
    return false;
  for (char *word = strtok(line + used, " \n"); word; word = strtok(NULL, " \n")) {
    if (c->argc == MAX_ARGUMENTS) return false;
    c->argv[c->argc++] = *word == '[' ? read_list(word) : *word == 'b' ? read_bytes(word) : read_scalar(&word);
  }
  return true;
}

static uint8_t *read_file(const char *path, size_t *size) {
  FILE *f = fopen(path, "rb");
  assert(f && fseek(f, 0, SEEK_END) == 0);
  long end = ftell(f);
  assert(end > 0);
  rewind(f);
  uint8_t *data = malloc((size_t)end);
  assert(data && fread(data, 1, (size_t)end, f) == (size_t)end);
  fclose(f);
  *size = (size_t)end;
  return data;
}

static agc_aot *open_image(const agc_program *program, const char *path, char *why) {
  const agc_bytes *taken = agc_aot_image(path, why, AGC_AOT_WHY);
  if (!taken) return NULL;
  agc_aot_image_head head;
  memcpy(&head, taken->data, sizeof head);
  assert(taken->len == sizeof head + head.size);
  size_t page = agc_jit_mem_page(), size = (head.size + page - 1) / page * page;
  uint8_t *pages = agc_jit_mem_reserve(size);
  assert(pages && agc_jit_mem_open(pages, size));
  memcpy(pages, taken->data + sizeof head, head.size);
  assert(agc_jit_mem_seal(pages, size));
  const agc_aot_library *library = (const void *)(pages + head.library);
  const void *at = pages + head.fill;
  agc_aot_fill *fill;
  memcpy(&fill, &at, sizeof fill);
  return agc_aot_new(program, library->count, fill, NULL, why);
}

int main(int argc, char **argv) {
  agc_init();
  if (argc == 1) {
    puts("aot tests passed");
    return 0;
  }
  bool image = argc == 4 && strcmp(argv[3], "image") == 0;
  if (argc != 3 && !image) {
    fputs("usage: aot-test [PROGRAM.agcb LIBRARY [image]] < CASES\n", stderr);
    return 2;
  }
  size_t size = 0;
  uint8_t *data = read_file(argv[1], &size);
  /* The collector scans static data; the program must outlive every case. */
  static agc_program *program;
  static agc_aot *aot;
  char why[AGC_AOT_WHY] = "";
  if (!agc_load(data, size, &program, why, sizeof why)) {
    fprintf(stderr, "%s: %s\n", argv[1], why);
    return 2;
  }
  aot = image ? open_image(program, argv[2], why) : agc_aot_open(program, data, size, argv[2], NULL, why);
  free(data);
  if (!aot) {
    fprintf(stderr, "%s\n", why);
    return 3;
  }
  static char line[1 << 20];
  while (fgets(line, sizeof line, stdin)) {
    aot_case c;
    if (!read_case(line, &c) || c.function >= program->function_count) {
      fprintf(stderr, "bad case\n");
      return 2;
    }
    run_bytecode(program, &c);
    run_kernel(program, aot->kernels[c.function], &c);
  }
  return 0;
}
