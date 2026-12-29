/*
 * The JIT (vm/jit/): the x86-64 bytes of known instructions, compiled functions run directly (results, steps, exits,
 * failures, native calls, calls of function values, tail calls, direct builtins, map reads, lists, closures, globals,
 * structs, enums, `try`), block calls that start their block again in place, sealed code memory packed up to its cap,
 * the compile budget's stop, one copy made by racing threads, the `on` decision, and what the perf map refuses.
 */
#include "../jit/jit.h"
#include "test_program.h"
#include "test_support.h"

#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#define MAX_CODE 32

typedef struct {
  agc_program program;
  agc_function fn;
  agc_instr code[MAX_CODE];
  uint32_t spans[MAX_CODE];
  agc_value constants[4];
} one_function;

/* Four functions, each returning its index, in PROGRAM, compiled with `always`. */
enum { FOUR = 4 };
typedef struct {
  agc_program program;
  agc_function fns[FOUR];
  agc_instr code[FOUR][2];
  uint32_t spans[2];
  agc_value constants[FOUR];
} four_functions;

enum { BLOCK_ITEMS = 1000 };

/* The program of block_calls_in_place. main: sum = [1..1000].reduce(0) do |acc, x| acc + x end, Test.record(sum), then [1..1000].map with a block that
   adds its capture 100, Test.record of that list. */
typedef struct {
  agc_function fns[3];
  agc_instr code[3][MAX_CODE];
  uint32_t spans[3][MAX_CODE];
  agc_span span_table[16];
  agc_test_source source;
  agc_value constants[8];
  const agc_builtin *builtins[3];
  agc_program program;
} block_program;

/* Programs of a few functions with many registers: function 0 is main, and
   function 3 is `start_at`. */
enum { WIDE_CODE = 400, WIDE_REGISTERS = 80 };
typedef struct {
  agc_function fns[4];
  agc_instr code[4][WIDE_CODE];
  uint32_t spans[4][WIDE_CODE];
  agc_span span_table[64];
  agc_test_source source;
  agc_value constants[20];
  const agc_builtin *builtins[3];
  agc_struct_def structs[1]; /* of one field, and its update */
  uint32_t fields[1];
  agc_update_def updates[1];
  agc_program program;
} wide_program;
typedef struct {
  uint32_t pc;
  agc_value regs[WIDE_REGISTERS];
} start_point;
/* The shapes of joins_have_a_limit, and the most instructions of one. */
enum { JOIN_BRANCHES, JOIN_EXITS, JOIN_TALL, JOIN_TALL_ENTRY, JOIN_ONE_LABEL, JOIN_SHAPES, MOST_JOINS_CODE = 90000 };

/* The program of string_code_calls. main: R1 = the String constant, R1 = R1.code (span 3), Test.record(R1)
   (span 4), return. */
typedef struct {
  agc_function fns[1];
  agc_instr code[1][MAX_CODE];
  uint32_t spans[1][MAX_CODE];
  agc_span span_table[8];
  agc_test_source source;
  agc_value constants[1];
  const agc_builtin *builtins[2];
  agc_program program;
} code_program;

static agc_vm vm;

/* The code memory test runs on every machine that has a JIT or will have one, emitter or not: a function that
   returns 42 (mov eax, 42; ret on x86-64, mov w0, #42; ret on arm64), and the mappings it lives in. */
#if defined(__x86_64__) || defined(_M_X64)
#define CODE_MEMORY_TEST 1
static const uint8_t forty_two[] = {0xB8, 42, 0, 0, 0, 0xC3};
#elif defined(__aarch64__)
#define CODE_MEMORY_TEST 1
static const uint8_t forty_two[] = {0x40, 0x05, 0x80, 0x52, 0xC0, 0x03, 0x5F, 0xD6};
#else
#define CODE_MEMORY_TEST 0
#endif

#if CODE_MEMORY_TEST
#ifdef __linux__
/* The range and the permissions ("rw-p", "r-xp") of the mapping of /proc/self/maps that holds P; false if none does. */
static bool mapping_of(const void *p, unsigned long *lo, unsigned long *hi, char perms[8]) {
  FILE *maps = fopen("/proc/self/maps", "r");
  assert(maps);
  char line[512];
  bool found = false;
  while (!found && fgets(line, sizeof line, maps))
    found = sscanf(line, "%lx-%lx %7s", lo, hi, perms) == 3 && (uintptr_t)p >= *lo && (uintptr_t)p < *hi;
  fclose(maps);
  return found;
}
#endif

/* True when the mapping that holds P has the permissions WANT, Linux only. */
static bool mapped_as(const void *p, const char *want) {
#ifdef __linux__
  unsigned long lo, hi;
  char perms[8];
  return mapping_of(p, &lo, &hi, perms) && strcmp(perms, want) == 0;
#else
  (void)p;
  (void)want;
  return true;
#endif
}

/* A reservation has no access; a page of it is opened writable, filled and sealed read-execute, and the next page
   keeps no access. */
static AGC_JIT_CALLER void code_memory(void) {
  size_t page = agc_jit_mem_page();
  assert(page >= 4096 && (page & (page - 1)) == 0 && AGC_JIT_CODE_CAP % page == 0);
  uint8_t *pages = agc_jit_mem_reserve(2 * page);
  assert(pages && mapped_as(pages, "---p") && mapped_as(pages + page, "---p"));
  assert(agc_jit_mem_open(pages, page));
  assert(mapped_as(pages, "rw-p") && mapped_as(pages + page, "---p"));
  memcpy(pages, forty_two, sizeof forty_two);
  assert(agc_jit_mem_seal(pages, page));
  assert(mapped_as(pages, "r-xp") && mapped_as(pages + page, "---p"));
  int (*fn)(void) = (int (*)(void))(uintptr_t)pages;
  assert(fn() == 42);
  agc_jit_mem_unmap(pages, 2 * page);
}
#endif

#if AGC_JIT_HOST
/* The tests of x86-64 encodings and sizes; vm/tests/jit_a64_test.c checks the arm64 words. */
#if defined(__x86_64__) || defined(_M_X64)
#define X64 1
#else
#define X64 0
#endif

/* Which generator writes the code of start_jit: main runs the tests first with the default one, then with AsmJit in a
   build that has it. */
static bool with_asmjit;

static agc_jit *start_jit(const agc_program *program, agc_jit_mode mode, const agc_trace *trace) {
  agc_jit *jit = agc_jit_new(program, mode, trace);
  if (jit) jit->asmjit = with_asmjit;
  return jit;
}

/* Compiles FUNCTION of P and wants TEXT in the jit trace; whether there is code. */
static bool traced(const agc_program *p, uint32_t function, const char *text) {
  FILE *file = tmpfile();
  assert(file);
  agc_trace trace = {.mask = AGC_TRACE_JIT, .fd = fileno(file)};
  bool code = agc_jit_code_of(start_jit(p, AGC_JIT_ALWAYS, &trace), function, 0);
  char lines[1024];
  rewind(file);
  size_t n = fread(lines, 1, sizeof lines - 1, file);
  lines[n] = 0;
  fclose(file);
  assert(strstr(lines, text));
  return code;
}

/* A function that the search for leftovers does not finish (MAX_LEFTOVER_WORDS of asmjit_lower.c): more than a thousand
   jump targets, with as many words of registers. */
static agc_function too_wide_to_search(void) {
  enum { TARGETS = 1100 };
  agc_function f = {.name = agc_make_string("wide", 4, 4), .registers = UINT16_MAX, .count = TARGETS + 1};
  f.code = agc_alloc_atomic(f.count * sizeof *f.code);
  f.spans = agc_alloc(f.count * sizeof *f.spans);
  for (uint32_t k = 0; k < TARGETS; k++) f.code[k] = (agc_instr){AGC_OP_JUMP_IF_TRUE, 0, (uint16_t)(k + 1), 0};
  f.code[TARGETS] = (agc_instr){AGC_OP_RETURN, 0, 0, 0};
  return f;
}

/* N, as a count of the JIT's trace counters (transitions, turns, leaves): a build with the trace points compiled out
   (make TRACE=0, the vm-trace-off check) counts nothing. */
#define TRACE_COUNT(n) (AGC_TRACE_BUILD ? (uint64_t)(n) : 0)

/* The tag and the 8-byte payload: bytes 4 to 7 are padding that the constructors leave unset. */
static bool same_bits(agc_value x, agc_value y) { return x.tag == y.tag && agc_value_word(x) == agc_value_word(y); }

static void emit(one_function *f, uint32_t op, uint32_t a, uint32_t b, uint32_t c) {
  assert(f->fn.count < MAX_CODE);
  f->code[f->fn.count++] = (agc_instr){(uint16_t)op, (uint16_t)a, (uint16_t)b, (uint16_t)c};
}

/* F with the COUNT instructions at CODE and nothing else. */
static void function_of(one_function *f, const agc_instr *code, int count) {
  memset(f, 0, sizeof *f);
  for (int i = 0; i < count; i++) emit(f, code[i].op, code[i].a, code[i].b, code[i].c);
}

static void program_of(one_function *f) {
  f->fn.name = agc_make_string("f", 1, 1);
  f->fn.registers = 8;
  f->fn.code = f->code;
  f->fn.spans = f->spans;
  f->constants[0] = agc_int(0);
  f->constants[1] = agc_int(1);
  f->constants[2] = agc_float(2.0);
  f->constants[3] = agc_bool(true);
  f->program.functions = &f->fn;
  f->program.function_count = 1;
  f->program.constants = f->constants;
  f->program.constant_count = 4;
}

static agc_jit_code compile(one_function *f) {
  static const agc_trace quiet = {0};
  program_of(f);
  agc_jit *jit = start_jit(&f->program, AGC_JIT_ALWAYS, &quiet);
  assert(jit);
  return agc_jit_code_of(jit, 0, 0);
}

static void expect_exit(agc_jit_exit got, uint32_t status, uint32_t pc) {
  if (got.status != status || got.pc != pc)
    fprintf(stderr, "jit-test: exit got status=%" PRIu32 " pc=%" PRIu32 ", want status=%" PRIu32 " pc=%" PRIu32 "\n",
            got.status, got.pc, status, pc);
  assert(got.status == status && got.pc == pc);
}

/* The Float instructions R3 = R1 op R2 on known Floats: no tag check and no call. */
static void float_bytes(void) {
  uint8_t tags[4] = {AGC_T_FLOAT, AGC_T_FLOAT, AGC_T_FLOAT, AGC_T_FLOAT};
  agc_emitter e;
  agc_emit_begin(&e, 1);
  e.tags = tags;
  e.tag_count = 4;
  size_t start = e.len;
  static const agc_opcode ops[] = {AGC_OP_ADD_F, AGC_OP_SUB_F, AGC_OP_MUL_F, AGC_OP_LT_F, AGC_OP_LE_F, AGC_OP_NEG_F};
  for (size_t k = 0; k < sizeof ops / sizeof ops[0]; k++)
    agc_emit_float(&e, ops[k], 0, (agc_instr){0, 3, 1, 2}, 0);
#define ARITHMETIC(op)                                                                       \
  0xf2, 0x41, 0x0f, 0x10, 0x84, 0x24, 0x18, 0, 0, 0,     /* movsd xmm0, [r12 + 24] */        \
    0xf2, 0x41, 0x0f, op, 0x84, 0x24, 0x28, 0, 0, 0,     /* OP xmm0, [r12 + 40] */           \
    0xf2, 0x41, 0x0f, 0x11, 0x84, 0x24, 0x38, 0, 0, 0 /* movsd [r12 + 56], xmm0 */
#define COMPARE(setcc)                                                                       \
  0xf2, 0x41, 0x0f, 0x10, 0x84, 0x24, 0x28, 0, 0, 0,     /* movsd xmm0, [r12 + 40] */        \
    0x66, 0x41, 0x0f, 0x2e, 0x84, 0x24, 0x18, 0, 0, 0,   /* ucomisd xmm0, [r12 + 24] */      \
    0x0f, setcc, 0xc0, 0x0f, 0xb6, 0xc0,                 /* SETCC al; movzx eax, al */       \
    0x49, 0xc7, 0x84, 0x24, 0x30, 0, 0, 0, 2, 0, 0, 0,   /* mov qword [r12 + 48], 2 */       \
    0x49, 0x89, 0x84, 0x24, 0x38, 0, 0, 0             /* mov [r12 + 56], rax */
  static const uint8_t want[] = {
    ARITHMETIC(0x58), ARITHMETIC(0x5c), ARITHMETIC(0x59), /* addsd, subsd, mulsd */
    COMPARE(0x97), COMPARE(0x93),                         /* seta, setae */
    0x49, 0x8b, 0x84, 0x24, 0x18, 0, 0, 0,                /* mov rax, [r12 + 24] */
    0x48, 0x0f, 0xba, 0xf8, 63,                           /* btc rax, 63 */
    0x49, 0x89, 0x84, 0x24, 0x38, 0, 0, 0,                /* mov [r12 + 56], rax */
  };
#undef ARITHMETIC
#undef COMPARE
  _Static_assert(AGC_T_BOOL == 2, "the tag in the bytes above");
  assert(e.len - start == sizeof want && memcmp(e.code + start, want, sizeof want) == 0);
}

/* The encodings, checked against an assembler (objdump -D -b binary -mi386:x86-64). */
static void bytes(void) {
  agc_emitter e;
  agc_emit_begin(&e, 1);
  /* The entry from C jumps over the tail entry (jmp rel32) and the native entry (push rbx first). */
  assert(e.code[0] == 0xEB && e.code[AGC_JIT_TAIL_ENTRY] == 0xE9 && e.code[AGC_JIT_NATIVE_ENTRY] == 0x53);
  size_t start = e.len;
  agc_emit_move(&e, 1, 2);
  static const uint8_t move[] = {
    0x49, 0x8b, 0x94, 0x24, 0x20, 0, 0, 0, /* mov rdx, [r12 + 32] */
    0x49, 0x89, 0x94, 0x24, 0x10, 0, 0, 0, /* mov [r12 + 16], rdx */
    0x49, 0x8b, 0x84, 0x24, 0x28, 0, 0, 0, /* mov rax, [r12 + 40] */
    0x49, 0x89, 0x84, 0x24, 0x18, 0, 0, 0, /* mov [r12 + 24], rax */
  };
  assert(e.len - start == sizeof move && memcmp(e.code + start, move, sizeof move) == 0);
  start = e.len;
  agc_emit_const(&e, 3, 1);
  static const uint8_t constant[] = {
    0x49, 0x8b, 0x95, 0x10, 0, 0, 0,       /* mov rdx, [r13 + 16] */
    0x49, 0x8b, 0x85, 0x18, 0, 0, 0,       /* mov rax, [r13 + 24] */
    0x49, 0x89, 0x94, 0x24, 0x30, 0, 0, 0, /* mov [r12 + 48], rdx */
    0x49, 0x89, 0x84, 0x24, 0x38, 0, 0, 0, /* mov [r12 + 56], rax */
  };
  assert(e.len - start == sizeof constant && memcmp(e.code + start, constant, sizeof constant) == 0);
  start = e.len;
  agc_emit_step(&e, 3, 0);
  uint8_t at = (uint8_t)offsetof(agc_vm, next_stop);
  const uint8_t step[] = {
    0x48, 0x8b, 0x83, at, 0, 0, 0, /* mov rax, [rbx + next_stop] */
    0x48, 0x3d, 3, 0, 0, 0,        /* cmp rax, 3 */
    0x0f, 0x8e, 0, 0, 0, 0,        /* jle exit (written by agc_emit_end) */
    0x48, 0x2d, 3, 0, 0, 0,        /* sub rax, 3 */
    0x48, 0x89, 0x83, at, 0, 0, 0, /* mov [rbx + next_stop], rax */
  };
  assert(e.len - start == sizeof step && memcmp(e.code + start, step, sizeof step) == 0);
  /* A constant whose offset does not fit 32 bits keeps the function interpreted. */
  agc_emit_const(&e, 0, UINT32_MAX);
  assert(agc_emit_end(&e) == 0);
  float_bytes();
  /* R4 = R3 + R1 right after R3 = R1 + R2, with R1 and R3 known Ints: no tag check, and R3 comes from rax. An entry
     at that instruction goes through a stub that loads R3 first. */
  uint8_t tags[8];
  memset(tags, AGC_JIT_TAG_UNKNOWN, sizeof tags);
  agc_emit_begin(&e, 2);
  e.tags = tags;
  e.tag_count = 8;
  agc_emit_label(&e, 0);
  agc_emit_int(&e, AGC_OP_ADD_I, (agc_instr){AGC_OP_ADD_I, 3, 1, 2}, 0);
  tags[1] = tags[3] = AGC_T_INT;
  agc_emit_label(&e, 1);
  start = e.len;
  agc_emit_int(&e, AGC_OP_ADD_I, (agc_instr){AGC_OP_ADD_I, 4, 3, 1}, 1);
  static const uint8_t add[] = {
    0x49, 0x03, 0x84, 0x24, 0x18, 0, 0, 0,             /* add rax, [r12 + 24] */
    0x0f, 0x80, 0, 0, 0, 0,                            /* jo exit */
    0x49, 0xc7, 0x84, 0x24, 0x40, 0, 0, 0, 3, 0, 0, 0, /* mov qword [r12 + 64], 3 */
    0x49, 0x89, 0x84, 0x24, 0x48, 0, 0, 0,             /* mov [r12 + 72], rax */
  };
  _Static_assert(AGC_T_INT == 3, "the tag in the bytes above");
  assert(e.len - start == sizeof add && memcmp(e.code + start, add, sizeof add) == 0);
  size_t direct = start, size = agc_emit_end(&e);
  static const uint8_t reload[] = {0x49, 0x8b, 0x84, 0x24, 0x38, 0, 0, 0, 0xe9}; /* mov rax, [r12 + 56]; jmp */
  size_t stub = e.labels[1];
  assert(size && stub > direct && memcmp(e.code + stub, reload, sizeof reload) == 0);
  int32_t rel;
  memcpy(&rel, e.code + stub + sizeof reload, sizeof rel);
  assert(stub + sizeof reload + 4 + (size_t)(int64_t)rel == direct);
}

/* A CALL that cannot be native and a RETURN not called natively take their exits, and a TAIL_CALL of a function past
   the program's table (hand-made code) leaves for the interpreter. */
static AGC_JIT_CALLER void call_return_exits(void) {
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_CALL, 0, 0, 0);
  emit(&f, AGC_OP_RETURN, 0, 0, 0);
  emit(&f, AGC_OP_TAIL_CALL, 1, 1, 0);
  agc_jit_code code = compile(&f);
  assert(code);
  agc_value R[8] = {agc_int(42)};
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_CALL, 0);
  expect_exit(code(&vm, R, f.constants, 1), AGC_JIT_EXIT_RETURN, 1);
  expect_exit(code(&vm, R, f.constants, 2), AGC_JIT_EXIT_INTERPRET, 2);
  assert(same_bits(R[0], agc_int(42)));
}

/* The task T runs function 0 in FRAMES (room for 2, one in use) with the 8 registers REGS. */
static void run_on(agc_task *t, agc_frame *frames, agc_value *regs) {
  t->frames = frames;
  t->frame_capacity = 2;
  t->frame_count = t->depth = 1;
  t->regs = regs;
  t->reg_capacity = 8;
}

static agc_value truth(agc_vm *v, agc_value *args, uint32_t span) {
  (void)v;
  (void)args;
  (void)span;
  return agc_bool(true);
}

/* A tag that an instruction checked is not checked again in its block, and is checked again after anything that may
   have changed the register: a jump target, an opcode helper, a builtin and a call. Each function checks R1 as an Int
   at instruction 0 and reads it as an Int again at instruction 2, where it holds a Bool by then. */
static AGC_JIT_CALLER void known_tags(void) {
  static const agc_builtin row = {"Test.truth", 0, truth, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false};
  const agc_builtin *rows[1] = {&row};
  agc_task *t = vm.task, saved = *vm.task;
  agc_frame frames[2] = {{.function = 0}};
  agc_value R[8];
  run_on(t, frames, R);
  vm.turn_left = vm.batch = vm.next_stop = vm.stop_set = 1000;
  static const agc_instr between[3] = {
    {AGC_OP_TO_TEXT, 1, 1, 0}, {AGC_OP_CALL_BUILTIN, 1, 0, 0}, {AGC_OP_CALL, 1, 9, 0}};
  for (int k = 0; k < 3; k++) {
    one_function f;
    memset(&f, 0, sizeof f);
    emit(&f, AGC_OP_ADD_I, 3, 1, 1);
    emit(&f, between[k].op, between[k].a, between[k].b, between[k].c);
    emit(&f, AGC_OP_ADD_I, 3, 1, 1);
    emit(&f, AGC_OP_RETURN, 3, 0, 0);
    f.program.builtins = rows;
    f.program.builtin_count = 1;
    agc_jit_code code = compile(&f);
    assert(code);
    memset(R, 0, sizeof R);
    R[1] = agc_int(4);
    frames[0].pc = 0;
    t->turn_cost = 0;
    agc_jit_exit out = code(&vm, R, f.constants, 0);
    if (between[k].op == AGC_OP_CALL) {
      /* The call leaves (function 9 is past the table); its callee's result lands in R1. */
      expect_exit(out, AGC_JIT_EXIT_CALL, 1);
      R[1] = agc_bool(true);
      out = code(&vm, R, f.constants, 2);
    }
    expect_exit(out, AGC_STATUS_WRONG_TAG, 2);
    /* Nothing reads the first R3, so AsmJit's code may leave it out of the frame. */
    assert((with_asmjit || same_bits(R[3], agc_int(8))) && !agc_is(R[1], AGC_T_INT));
  }
  /* The loop's second pass reads R1 at its jump target, after the MOVE made it a Bool. AsmJit's code sees that at the
     MOVE already, and leaves after it for the interpreter to go on. */
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_ADD_I, 3, 1, 1);
  emit(&f, AGC_OP_STEP, 1, 0, 0);
  emit(&f, AGC_OP_ADD_I, 3, 1, 1);
  emit(&f, AGC_OP_MOVE, 1, 2, 0);
  emit(&f, AGC_OP_JUMP, 0, 1, 0);
  agc_jit_code code = compile(&f);
  assert(code);
  R[1] = agc_int(4);
  R[2] = agc_bool(true);
  agc_jit_exit out = code(&vm, R, f.constants, 0);
  if (with_asmjit) expect_exit(out, AGC_JIT_EXIT_INTERPRET, 4);
  else expect_exit(out, AGC_STATUS_WRONG_TAG, 2);
  assert(same_bits(R[1], agc_bool(true)));
  *t = saved;
  vm.next_stop = 1000;
}

static AGC_JIT_CALLER void values_between_instructions(bool entered) {
  /* Each instruction that reads rax in the default generator's code, after R3 = R1 + R2 left R3 there: run whole (R3 is 12), then, with ENTERED, entered at
     the instruction with ENTRY in R3. R5 is a list of 0, 10, ..., 150. */
  static const struct {
    agc_instr in;
    int64_t whole, entry, after;
    bool truth;
  } reads[] = {
    {{AGC_OP_DIV_I, 4, 3, 1}, 1, 100, 14, false},   {{AGC_OP_MOD_I, 4, 3, 1}, 5, 100, 2, false},
    {{AGC_OP_EQ, 4, 3, 1}, 0, 7, 1, true},          {{AGC_OP_NE, 4, 3, 1}, 1, 7, 0, true},
    {{AGC_OP_ADD_I, 4, 1, 3}, 19, 100, 107, false}, {{AGC_OP_MUL_I, 4, 1, 3}, 84, 100, 700, false},
    {{AGC_OP_MOVE, 4, 3, 0}, 12, 100, 100, false},  {{AGC_OP_LIST_GET, 4, 5, 3}, 120, 2, 20, false},
  };
  agc_value tens[16];
  for (int64_t k = 0; k < 16; k++) tens[k] = agc_int(10 * k);
  agc_value R[8];
  one_function f;
  vm.task->turn_cost = 0;
  for (size_t k = 0; k < sizeof reads / sizeof reads[0]; k++) {
    memset(&f, 0, sizeof f);
    emit(&f, AGC_OP_ADD_I, 3, 1, 2);
    emit(&f, reads[k].in.op, reads[k].in.a, reads[k].in.b, reads[k].in.c);
    emit(&f, AGC_OP_RETURN, 4, 0, 0);
    agc_jit_code code = compile(&f);
    assert(code);
    memset(R, 0, sizeof R);
    R[1] = agc_int(7);
    R[2] = agc_int(5);
    R[5] = agc_list_value(agc_list_from_array(tens, 16));
    expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 2);
    assert(same_bits(R[4], reads[k].truth ? agc_bool(reads[k].whole) : agc_int(reads[k].whole)));
    if (!entered) continue;
    R[3] = agc_int(reads[k].entry);
    expect_exit(code(&vm, R, f.constants, 1), AGC_JIT_EXIT_RETURN, 2);
    assert(same_bits(R[4], reads[k].truth ? agc_bool(reads[k].after) : agc_int(reads[k].after)));
  }
}

/* A payload that the instruction before left in a machine register is read from the frame's register when the code
   is entered at the instruction that uses it, as after an exit: nothing but the frame's registers carries over. */
static AGC_JIT_CALLER void entries_inside_a_block(void) {
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_ADD_I, 3, 1, 2);
  emit(&f, AGC_OP_ADD_I, 4, 3, 1);
  emit(&f, AGC_OP_LT_I, 5, 4, 1);
  emit(&f, AGC_OP_JUMP_IF_FALSE, 5, 6, 0);
  emit(&f, AGC_OP_MOVE, 6, 1, 0);
  emit(&f, AGC_OP_ADD_I, 4, 6, 6);
  emit(&f, AGC_OP_RETURN, 4, 0, 0);
  agc_jit_code code = compile(&f);
  assert(code);
  agc_value R[8] = {agc_nil(), agc_int(5), agc_int(7)};
  if (with_asmjit) {
    /* No exit comes back inside this block, so there is no entry: a start answers INTERPRET, with nothing changed. */
    for (uint32_t pc = 1; pc < 6; pc++) {
      expect_exit(code(&vm, R, f.constants, pc), AGC_JIT_EXIT_INTERPRET, pc);
      assert(same_bits(R[1], agc_int(5)) && same_bits(R[4], (agc_value){0}));
    }
  }
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 6);
  if (with_asmjit) {
    assert(same_bits(R[4], agc_int(17)));
    values_between_instructions(false);
    return;
  }
  assert(same_bits(R[3], agc_int(12)) && same_bits(R[4], agc_int(17)) && same_bits(R[5], agc_bool(false)));
  R[3] = agc_int(100);
  expect_exit(code(&vm, R, f.constants, 1), AGC_JIT_EXIT_RETURN, 6);
  assert(same_bits(R[4], agc_int(105)));
  R[4] = agc_int(1);
  expect_exit(code(&vm, R, f.constants, 2), AGC_JIT_EXIT_RETURN, 6);
  assert(same_bits(R[5], agc_bool(true)) && same_bits(R[4], agc_int(10)));
  R[4] = agc_int(1);
  R[5] = agc_bool(false);
  expect_exit(code(&vm, R, f.constants, 3), AGC_JIT_EXIT_RETURN, 6);
  assert(same_bits(R[4], agc_int(1)));
  R[5] = agc_bool(true);
  expect_exit(code(&vm, R, f.constants, 3), AGC_JIT_EXIT_RETURN, 6);
  assert(same_bits(R[4], agc_int(10)));
  R[6] = agc_int(21);
  expect_exit(code(&vm, R, f.constants, 5), AGC_JIT_EXIT_RETURN, 6);
  assert(same_bits(R[4], agc_int(42)));
  values_between_instructions(true);
}

/* JUMP_VARIANT on R1 with first variant B and three entries (targets 5, 5 and 6): each variant returns at its
   target, any other at the instruction after the table (pc 4), and a value that is not an enum leaves for the
   interpreter at the instruction. A table that is not all JUMPs (hand-made code) leaves for the interpreter too. */
static AGC_JIT_CALLER void variant_jumps(void) {
  for (uint32_t b = 0; b < 2; b++) {
    one_function f;
    memset(&f, 0, sizeof f);
    emit(&f, AGC_OP_JUMP_VARIANT, 1, b, 3);
    emit(&f, AGC_OP_JUMP, 0, 5, 0);
    emit(&f, AGC_OP_JUMP, 0, 5, 0);
    emit(&f, AGC_OP_JUMP, 0, 6, 0);
    emit(&f, AGC_OP_RETURN, 2, 0, 0);
    emit(&f, AGC_OP_RETURN, 3, 0, 0);
    emit(&f, AGC_OP_RETURN, 4, 0, 0);
    agc_jit_code code = compile(&f);
    assert(code);
    static const uint32_t returns_at[] = {5, 5, 6, 4, 4};
    for (uint32_t k = 0; k < 5; k++) {
      agc_value R[8] = {0};
      R[1] = agc_enum_value(agc_new_enum(b + k, 0));
      expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, returns_at[k]);
    }
    if (b) {
      agc_value R[8] = {0};
      R[1] = agc_enum_value(agc_new_enum(0, 0));
      expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 4);
    }
    agc_value R[8] = {agc_nil(), agc_int(3)};
    expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
  }
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_JUMP_VARIANT, 1, 0, 2);
  emit(&f, AGC_OP_JUMP, 0, 3, 0);
  emit(&f, AGC_OP_MOVE, 2, 1, 0);
  emit(&f, AGC_OP_RETURN, 2, 0, 0);
  agc_jit_code code = compile(&f);
  assert(code);
  agc_value R[8] = {agc_nil(), agc_enum_value(agc_new_enum(0, 0))};
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
}

/* total = 0 + 1 + ... + (n - 1) for n in R0, with the STEP of the loop at pc 2. */
static void sum_loop(one_function *f) {
  memset(f, 0, sizeof *f);
  emit(f, AGC_OP_CONST, 1, 0, 0);
  emit(f, AGC_OP_CONST, 2, 0, 0);
  emit(f, AGC_OP_STEP, 1, 0, 0);
  emit(f, AGC_OP_LT_I, 3, 1, 0);
  emit(f, AGC_OP_JUMP_IF_FALSE, 3, 9, 0);
  emit(f, AGC_OP_ADD_I, 2, 2, 1);
  emit(f, AGC_FUSED_CONST_ARITH_I, 4, 1, 0);
  emit(f, AGC_OP_ADD_I, 1, 1, 4);
  emit(f, AGC_OP_JUMP, 0, 2, 0);
  emit(f, AGC_OP_RETURN, 2, 0, 0);
}

/* The code of function 0 of PROGRAM, compiled with `always` once function 1 has code; *JIT is the run's JIT. */
static agc_jit_code first_two(agc_program *program, agc_jit **jit) {
  static const agc_trace quiet = {0};
  *jit = start_jit(program, AGC_JIT_ALWAYS, &quiet);
  assert(*jit && agc_jit_code_of(*jit, 1, 0));
  agc_jit_code code = agc_jit_code_of(*jit, 0, 0);
  assert(code);
  return code;
}

/* Function 0 calls function 1, which adds 1 to its argument, natively: the frame is pushed and popped in compiled code
   and the result lands in the caller's window. A STEP exit inside the callee comes out of the caller with the callee's
   frame on top, and a task without room for the frame takes the CALL exit with nothing pushed. */
static AGC_JIT_CALLER void native_calls(void) {
  static agc_instr caller[] = {{AGC_OP_CALL, 2, 1, 0}, {AGC_OP_RETURN, 2, 0, 0}};
  static agc_instr callee[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 1, 1, 0}, {AGC_OP_ADD_I, 0, 0, 1}, {AGC_OP_RETURN, 0, 0, 0}};
  static uint32_t spans[4] = {0};
  agc_value constants[2] = {agc_int(0), agc_int(1)};
  agc_function fns[2] = {
    {.name = agc_make_string("caller", 6, 6), .registers = 4, .code = caller, .spans = spans, .count = 2},
    {.name = agc_make_string("callee", 6, 6), .registers = 2, .code = callee, .spans = spans, .count = 4},
  };
  agc_program program = {.functions = fns, .function_count = 2, .constants = constants, .constant_count = 2};
  agc_jit *jit;
  agc_jit_code code = first_two(&program, &jit);
  agc_task *t = vm.task, saved = *vm.task;
  agc_frame frames[2] = {{.function = 0}};
  agc_value regs[8] = {0};
  run_on(t, frames, regs);
  regs[2] = agc_int(41);
  vm.next_stop = 1000;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(regs[2], agc_int(42)) && t->frame_count == 1 && t->depth == 1 && frames[0].pc == 1);
  assert(vm.next_stop == 999);
  vm.next_stop = 1;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_STEP, 0);
  assert(t->frame_count == 2 && t->depth == 2 && frames[0].pc == 1);
  assert(frames[1].function == 1 && frames[1].pc == 0 && frames[1].base == 2 && frames[1].ret == 2 &&
         !frames[1].tail && !frames[1].native);
  t->frame_count = t->depth = 1;
  t->frame_capacity = 1;
  vm.next_stop = 1000;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_CALL, 0);
  assert(t->frame_count == 1 && t->depth == 1);
  t->frame_capacity = 2;
  t->reg_capacity = 3;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_CALL, 0);
  assert(t->frame_count == 1);
  /* The callee's window ends exactly at the end of the register file. */
  t->reg_capacity = 4;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(regs[2], agc_int(43)) && t->frame_count == 1);
  *t = saved;
  vm.next_stop = 1000;
}

static int syncs;
static bool not_registered(void) { return false; }
static bool registered(void) { return true; }
static bool count_sync(void) {
  syncs++;
  return true;
}
/* A SYNC_CORE that fails after the registration worked. */
static bool fail_sync(void) {
  syncs++;
  return false;
}

#if defined(__aarch64__)
/* Whether CODE, of a function whose first call is a native CALL, synchronizes the fetch (isb) between the load of the
   callee's code (ldar) and the call (blr). */
static bool synchronizes(agc_jit_code code) {
  const uint8_t *at = (const uint8_t *)(uintptr_t)code;
  bool synchronized = false;
  for (size_t k = 0; k < 4096; k += 4) {
    uint32_t word;
    memcpy(&word, at + k, 4);
    if ((word & 0xFFFFFC1Fu) == 0xD63F0000u) return synchronized;
    synchronized = word == 0xD5033FDFu || (synchronized && (word & 0xFFFFFC00u) != 0xC8DFFC00u);
  }
  abort();
}
#endif

/* The JIT decides once, at the start, whether seals synchronize every core (Linux arm64 with membarrier): a failed
   registration leaves seals alone and each native call with its isb; a working one runs the sync at each seal and
   drops the isb. Both run the native call of native_calls. A sync that fails is a failed seal: nothing is published,
   and nothing is compiled any more. */
static AGC_JIT_CALLER void sync_choice(void) {
  static agc_instr caller[] = {{AGC_OP_CALL, 2, 1, 0}, {AGC_OP_RETURN, 2, 0, 0}};
  static agc_instr callee[] = {{AGC_OP_CONST, 1, 1, 0}, {AGC_OP_ADD_I, 0, 0, 1}, {AGC_OP_RETURN, 0, 0, 0}};
  static uint32_t spans[3] = {0};
  static const agc_trace quiet = {0};
  agc_value constants[2] = {agc_int(0), agc_int(1)};
  agc_function fns[2] = {
    {.name = agc_make_string("caller", 6, 6), .registers = 4, .code = caller, .spans = spans, .count = 2},
    {.name = agc_make_string("callee", 6, 6), .registers = 2, .code = callee, .spans = spans, .count = 3},
  };
  agc_program program = {.functions = fns, .function_count = 2, .constants = constants, .constant_count = 2};
  for (int works = 0; works < 2; works++) {
    agc_jit *jit = start_jit(&program, AGC_JIT_ALWAYS, &quiet);
    assert(jit);
    syncs = 0;
    agc_jit_use_sync(jit, works ? registered : not_registered, count_sync);
    assert(works ? jit->sync_cores == count_sync : !jit->sync_cores);
    assert(agc_jit_code_of(jit, 1, 0));
    agc_jit_code code = agc_jit_code_of(jit, 0, 0);
    assert(code && syncs == (works ? 2 : 0));
#if defined(__aarch64__)
    assert(synchronizes(code) == !works);
#endif
    agc_task saved = *vm.task;
    agc_frame frames[2] = {{.function = 0}};
    agc_value regs[8] = {[2] = agc_int(41)};
    run_on(vm.task, frames, regs);
    expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 1);
    assert(same_bits(regs[2], agc_int(42)) && vm.task->frame_count == 1);
    *vm.task = saved;
  }
  agc_jit *jit = start_jit(&program, AGC_JIT_ALWAYS, &quiet);
  syncs = 0;
  agc_jit_use_sync(jit, registered, fail_sync);
  assert(!agc_jit_code_of(jit, 1, 0) && syncs == 1 && !atomic_load(&jit->code[1]) && !agc_jit_may_run(jit, 1));
  assert(atomic_load(&jit->used) > 0 && jit->cap == atomic_load(&jit->used));
  assert(!agc_jit_code_of(jit, 0, 0) && syncs == 1 && !agc_jit_may_run(jit, 0));
}

/* Function 0 calls function 1 natively with n in R2; function 1 tail-calls function 2 (sum) with (n, 0), which adds n,
   n - 1, ..., 1 by tail-calling itself, and returns the sum to function 0's R2. A native tail call keeps the frame's
   base, ret and depth and marks it tail, as replace_frame does; a callee without code, or a register file without room
   for its registers, takes the TAIL_CALL exit with the caller's frame and its window as they were. A STEP exit inside
   the chain comes out with the tail-called frame on top, and a million tail calls never grow the C stack. */
static AGC_JIT_CALLER void native_tail_calls(void) {
  static agc_instr outer[] = {{AGC_OP_CALL, 2, 1, 0}, {AGC_OP_RETURN, 2, 0, 0}};
  static agc_instr start[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_MOVE, 2, 0, 0}, {AGC_OP_CONST, 3, 0, 0}, {AGC_OP_TAIL_CALL, 2, 2, 0}};
  static agc_instr sum[] = {
    {AGC_OP_STEP, 1, 0, 0},  {AGC_OP_CONST, 2, 0, 0}, {AGC_OP_EQ, 3, 0, 2},    {AGC_OP_JUMP_IF_FALSE, 3, 5, 0},
    {AGC_OP_RETURN, 1, 0, 0}, {AGC_OP_CONST, 4, 1, 0}, {AGC_OP_SUB_I, 4, 0, 4}, {AGC_OP_ADD_I, 5, 1, 0},
    {AGC_OP_TAIL_CALL, 4, 2, 0}};
  static uint32_t spans[9] = {0};
  agc_value constants[2] = {agc_int(0), agc_int(1)};
  agc_function fns[3] = {
    {.name = agc_make_string("outer", 5, 5), .registers = 4, .code = outer, .spans = spans, .count = 2},
    {.name = agc_make_string("start", 5, 5), .registers = 4, .params = 1, .code = start, .spans = spans, .count = 4},
    {.name = agc_make_string("sum", 3, 3), .registers = 6, .params = 2, .code = sum, .spans = spans, .count = 9},
  };
  agc_program program = {.functions = fns, .function_count = 3, .constants = constants, .constant_count = 2};
  agc_task *t = vm.task, saved = *vm.task;
  agc_value regs[8] = {0};
  agc_frame frames[2] = {{.function = 0}};
  run_on(t, frames, regs);
  agc_jit *jit;
  agc_jit_code code = first_two(&program, &jit);
  /* sum has no code yet. */
  regs[2] = agc_int(10);
  vm.next_stop = 1000;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_TAIL_CALL, 3);
  assert(t->frame_count == 2 && t->depth == 2 && frames[1].function == 1 && !frames[1].tail);
  assert(same_bits(regs[2], agc_int(10)) && same_bits(regs[4], agc_int(10)) && same_bits(regs[5], agc_int(0)));
  assert(agc_jit_code_of(jit, 2, 0));
  /* sum's 6 registers from base 2 would pass a register file of 7. */
  t->frame_count = t->depth = 1;
  t->reg_capacity = 7;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_TAIL_CALL, 3);
  assert(t->frame_count == 2 && frames[1].function == 1 && !frames[1].tail && same_bits(regs[2], agc_int(10)));
  /* They end exactly at the end of a file of 8: 1 STEP of start and 11 of sum, no exit until outer's RETURN. */
  t->frame_count = t->depth = 1;
  t->reg_capacity = 8;
  vm.next_stop = 1000;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(regs[2], agc_int(55)) && t->frame_count == 1 && t->depth == 1 && vm.next_stop == 1000 - 12);
  /* The fourth STEP of sum is the slow one: three self tail calls ran. */
  regs[2] = agc_int(10);
  vm.next_stop = 5;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_STEP, 0);
  assert(t->frame_count == 2 && t->depth == 2 && frames[0].pc == 1);
  assert(frames[1].function == 2 && frames[1].pc == 0 && frames[1].base == 2 && frames[1].ret == 2 && frames[1].tail &&
         !frames[1].native);
  assert(same_bits(regs[2], agc_int(7)) && same_bits(regs[3], agc_int(27)));
  /* A million tail calls in one run of the code. */
  t->frame_count = t->depth = 1;
  regs[2] = agc_int(1000000);
  vm.next_stop = INT64_MAX;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(regs[2], agc_int(500000500000)) && t->frame_count == 1 && t->depth == 1);
  *t = saved;
  vm.next_stop = 1000;
}

/* A TAIL_CALL of a callee with more than AGC_JIT_TAIL_PARAMS arguments takes the TAIL_CALL exit, even a self one with
   room for its registers, and its code is a few bytes, however many arguments (65,534 at most); a self TAIL_CALL like
   that is no loop for `on`. */
static AGC_JIT_CALLER void wide_tail_calls(void) {
  agc_emitter e;
  agc_jit_code none = NULL;
  agc_instr call = {AGC_OP_TAIL_CALL, 1, 0, 0};
  size_t size[3];
  for (int k = 0; k < 3; k++) {
    agc_emit_begin(&e, 1);
    size_t start = e.len;
    uint32_t params = k == 2 ? AGC_JIT_TAIL_PARAMS : 65534;
    agc_emit_tail_call(&e, call, 0, k == 1, (uint64_t)(uintptr_t)&none, params, params + 1, 0);
    size[k] = e.len - start;
  }
  /* The exits are one jump; a callee of AGC_JIT_TAIL_PARAMS arguments gets their moves, at least 32 bytes each on
     x86-64 and 16 (four instructions) on arm64. */
  assert(size[0] <= 8 && size[1] <= 8 && size[2] > (size_t)(X64 ? 32 : 16) * AGC_JIT_TAIL_PARAMS);
  /* A self TAIL_CALL (no native call needed) of 33 arguments exits with the frame as it was. */
  static agc_instr wide[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 1, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static uint32_t spans[3] = {0};
  agc_value constants[1] = {agc_int(0)};
  uint32_t many = AGC_JIT_TAIL_PARAMS + 1;
  agc_function fns[1] = {{.name = agc_make_string("wide", 4, 4), .registers = many + 1, .params = many, .code = wide,
                          .spans = spans, .count = 3}};
  agc_program program = {.functions = fns, .function_count = 1, .constants = constants, .constant_count = 1};
  static const agc_trace quiet = {0};
  agc_jit *jit = start_jit(&program, AGC_JIT_ALWAYS, &quiet);
  agc_jit_code code = jit ? agc_jit_code_of(jit, 0, 0) : NULL;
  assert(code);
  agc_task *t = vm.task, saved = *vm.task;
  agc_value regs[64] = {0};
  agc_frame frames[2] = {{.function = 0}};
  run_on(t, frames, regs);
  t->reg_capacity = 64;
  regs[0] = agc_int(99);
  regs[1] = agc_int(7);
  vm.next_stop = 1000;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_TAIL_CALL, 1);
  assert(t->frame_count == 1 && frames[0].function == 0 && !frames[0].tail && same_bits(regs[0], agc_int(99)));
  *t = saved;
  bool callable[1], looped[1], calling[1];
  agc_jit_settle(&program, callable, looped, calling);
  assert(!looped[0]);
  if (!with_asmjit) return;
  /* AsmJit's code of the most arguments that the loader allows is as small. */
  fns[0].params = 65534;
  fns[0].registers = 65535;
  const uint8_t *bytes = NULL;
  uint64_t work;
  size_t wide_size = agc_asmjit_compile(jit, &fns[0], &bytes, &work);
  assert(bytes && wide_size && wide_size < 2048);
}

/* A caller that reads what a call left above its result (#807): a number that the callee
   made and nothing there needs any more, in R3, which held a number of the caller's before (after a CALL_VALUE: the
   callee's R0), or in R4 (after a CALL: its R1). The last CALL is of a function that tail-calls function 1. */
static AGC_JIT_CALLER void leftovers_with(uint32_t first) {
  static const agc_trace quiet = {0};
  static agc_instr callee[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_ADD_I, 1, 0, 0}, {AGC_OP_ADD_I, 0, 1, 1}, {AGC_OP_RETURN, 1, 0, 0}};
  agc_instr passes_on[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_ADD_I, 1, 0, 0},
                           {AGC_OP_TAIL_CALL, 1, (uint16_t)(first + 1), 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static uint32_t spans[5] = {0};
  agc_value constants[1] = {agc_int(0)};
  static const struct {
    agc_instr call;
    int64_t want; /* the result plus the leftover: 80 + 160, 80 + 80 and 160 + 160 */
  } cases[] = {{{AGC_OP_CALL_VALUE, 2, 1, 0}, 240}, {{AGC_OP_CALL, 3, 1, 0}, 160}, {{AGC_OP_CALL, 3, 2, 0}, 320}};
  const agc_program *saved_program = vm.rt->program;
  agc_jit *saved_jit = vm.rt->jit;
  agc_task *t = vm.task, saved = *vm.task;
  for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
    bool value = cases[k].call.op == AGC_OP_CALL_VALUE;
    uint16_t result = value ? 2 : 3, left = value ? 3 : 4;
    agc_instr call = cases[k].call;
    if (!value) call.b = (uint16_t)(call.b + first);
    agc_instr caller[] = {{AGC_OP_ADD_I, 3, 0, 0}, call, {AGC_OP_ADD_I, 1, result, left}, {AGC_OP_RETURN, 1, 0, 0}};
    agc_function fns[4] = {
      too_wide_to_search(),
      {.name = agc_make_string("caller", 6, 6), .registers = 5, .params = 1, .code = caller, .spans = spans, .count = 4},
      {.name = agc_make_string("callee", 6, 6), .registers = 2, .params = 1, .code = callee, .spans = spans, .count = 4},
      {.name = agc_make_string("passes", 6, 6), .registers = 2, .params = 1, .code = passes_on, .spans = spans, .count = 4},
    };
    agc_program program = {.functions = fns + 1 - first, .function_count = 3 + first, .constants = constants, .constant_count = 1};
    if (with_asmjit) assert(traced(&program, first, first ? " asmjit leftovers=limit " : " asmjit leftovers=read "));
    agc_jit *jit = start_jit(&program, AGC_JIT_ALWAYS, &quiet);
    assert(jit);
    agc_jit_code code = agc_jit_code_of(jit, first, 0);
    assert(code && agc_jit_code_of(jit, first + 1, 0) && agc_jit_code_of(jit, first + 2, 0));
    assert(!with_asmjit || atomic_load(&jit->asmjit_program) & AGC_ASMJIT_LEFTOVERS);
    vm.rt->program = &program;
    vm.rt->jit = jit;
    agc_frame frames[2] = {{.function = first}};
    agc_value regs[8] = {agc_int(20), agc_int(0), agc_fn_value(agc_new_fn(first + 1, 0))};
    run_on(t, frames, regs);
    vm.next_stop = 1000;
    expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 3);
    assert(same_bits(regs[1], agc_int(cases[k].want)));
  }
  *t = saved;
  vm.rt->program = saved_program;
  vm.rt->jit = saved_jit;
  vm.next_stop = 1000;
}
/* Also with a function before them on which the search for leftovers gives up. */
static void leftovers_of_calls(void) {
  leftovers_with(0);
  leftovers_with(1);
}

/* Code that no path reaches, which AsmJit's register allocator cannot take (drop_unreached): a block after a loop
   without an end that jumps back into it, a block whose only jump comes from such a block, a loop that starts below its
   body, and a jump on a constant. Each function is compiled, and the reached part runs. */
static AGC_JIT_CALLER void unreached_code(void) {
  static const struct {
    agc_instr code[8];
    uint32_t status, pc;
  } cases[] = {
    {{{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_ADD_I, 1, 1, 2}, {AGC_OP_JUMP, 0, 0, 0}, {AGC_OP_ADD_I, 1, 1, 1},
      {AGC_OP_JUMP, 0, 0, 0}, {AGC_OP_JUMP, 0, 3, 0}},
     AGC_JIT_EXIT_STEP, 0},
    {{{AGC_OP_JUMP, 0, 4, 0}, {AGC_OP_JUMP, 0, 3, 0}, {AGC_OP_JUMP, 0, 1, 0}, {AGC_OP_JUMP, 0, 4, 0},
      {AGC_OP_RETURN, 1, 0, 0}},
     AGC_JIT_EXIT_RETURN, 4},
    {{{AGC_OP_JUMP, 0, 3, 0}, {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_ADD_I, 1, 1, 2}, {AGC_OP_LT_I, 4, 1, 3},
      {AGC_OP_JUMP_IF_TRUE, 4, 1, 0}, {AGC_OP_RETURN, 1, 0, 0}},
     AGC_JIT_EXIT_RETURN, 5},
    {{{AGC_OP_CONST, 4, 3, 0}, {AGC_OP_JUMP_IF_FALSE, 4, 4, 0}, {AGC_OP_ADD_I, 1, 1, 2}, {AGC_OP_JUMP, 0, 5, 0},
      {AGC_OP_JUMP, 0, 2, 0}, {AGC_OP_RETURN, 1, 0, 0}},
     AGC_JIT_EXIT_RETURN, 5},
  };
  one_function f;
  for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
    function_of(&f, cases[k].code, 8);
    vm.next_stop = 10;
    agc_jit_code code = compile(&f);
    assert(code);
    agc_value R[8] = {agc_nil(), agc_int(5), agc_int(2), agc_int(9)};
    expect_exit(code(&vm, R, f.constants, 0), cases[k].status, cases[k].pc);
  }
  vm.next_stop = 1000;
}

/* Function 0 calls the function value in R2 with R3 as its argument: function 1, which adds its capture to it into its
   R1. The call is native once function 1 has code (agc_jit_call_value pushes the frame, base 3 and result to R2, with
   the capture after the argument) and the result lands in R2, while R3, the callee's R0, keeps what the callee left
   there, as the interpreter's RETURN leaves it (#807: hand-made bytecode may read it after the call). A callee without
   code yet, a task without room for the frame, its registers or one more depth, and a value that does not match the
   call take the CALL_VALUE exit with nothing pushed, for run_compiled to call it, or fail, as the interpreter does. */
static AGC_JIT_CALLER void call_values(void) {
  static const agc_trace quiet = {0};
  static agc_instr caller[] = {{AGC_OP_CALL_VALUE, 2, 1, 0}, {AGC_OP_RETURN, 2, 0, 0}};
  static agc_instr callee[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_ADD_I, 1, 0, 1}, {AGC_OP_RETURN, 1, 0, 0}};
  static uint32_t spans[3] = {0};
  agc_value constants[1] = {agc_int(0)};
  agc_function fns[2] = {
    {.name = agc_make_string("caller", 6, 6), .registers = 4, .code = caller, .spans = spans, .count = 2},
    {.name = agc_make_string("callee", 6, 6), .registers = 2, .params = 1, .captures = 1, .code = callee,
     .spans = spans, .count = 3},
  };
  agc_program program = {.functions = fns, .function_count = 2, .constants = constants, .constant_count = 1};
  agc_jit *jit = start_jit(&program, AGC_JIT_ALWAYS, &quiet);
  assert(jit);
  agc_jit_code code = agc_jit_code_of(jit, 0, 0);
  assert(code);
  const agc_program *saved_program = vm.rt->program;
  agc_jit *saved_jit = vm.rt->jit;
  vm.rt->program = &program;
  vm.rt->jit = jit;
  agc_task *t = vm.task, saved = *vm.task;
  agc_frame frames[2] = {{.function = 0}};
  agc_value regs[8] = {0};
  run_on(t, frames, regs);
  agc_fn *adder = agc_new_fn(1, 1);
  adder->captured[0] = agc_int(100);
  agc_value fn = agc_fn_value(adder);
  vm.next_stop = 1000;
  /* Function 1 has no code yet. */
  regs[2] = fn;
  regs[3] = agc_int(41);
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_CALL_VALUE, 0);
  assert(t->frame_count == 1 && t->depth == 1 && same_bits(regs[2], fn));
  assert(agc_jit_code_of(jit, 1, 0));
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(regs[2], agc_int(141)) && t->frame_count == 1 && t->depth == 1 && frames[0].pc == 1);
  /* AsmJit's code leaves the callee's values there only for a program that reads them (leftovers_of_calls). */
  assert(with_asmjit || (same_bits(regs[3], agc_int(41)) && same_bits(regs[4], agc_int(141))));
  assert(vm.next_stop == 999);
  regs[2] = fn;
  regs[3] = agc_int(41);
  vm.next_stop = 1;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_STEP, 0);
  assert(t->frame_count == 2 && t->depth == 2 && frames[0].pc == 1);
  assert(frames[1].function == 1 && frames[1].pc == 0 && frames[1].base == 3 && frames[1].ret == 2 &&
         !frames[1].tail && !frames[1].native);
  assert(same_bits(regs[3], agc_int(41)) && same_bits(regs[4], agc_int(100)));
  t->frame_count = t->depth = 1;
  vm.next_stop = 1000;
  /* No room for the frame, the callee's registers (3 + 2 of them) or one more depth. */
  t->frame_capacity = 1;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_CALL_VALUE, 0);
  assert(t->frame_count == 1 && t->depth == 1);
  t->frame_capacity = 2;
  t->reg_capacity = 4;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_CALL_VALUE, 0);
  t->depth = vm.rt->max_depth;
  t->reg_capacity = 5;
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_CALL_VALUE, 0);
  assert(t->frame_count == 1 && t->depth == vm.rt->max_depth);
  /* The callee's registers end exactly at the end of the register file. */
  t->depth = 1;
  regs[3] = agc_int(41);
  expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(regs[2], agc_int(141)) && t->frame_count == 1 && t->depth == 1);
  /* Not a function value, another arity, another capture count, a function past the table (hand-made code). */
  agc_value wrong[4] = {agc_int(5), agc_fn_value(agc_new_fn(0, 0)), agc_fn_value(agc_new_fn(1, 0)),
                        agc_fn_value(agc_new_fn(2, 0))};
  for (size_t k = 0; k < 4; k++) {
    regs[2] = wrong[k];
    expect_exit(code(&vm, regs, constants, 0), AGC_JIT_EXIT_CALL_VALUE, 0);
    assert(t->frame_count == 1 && t->depth == 1 && same_bits(regs[2], wrong[k]));
  }
  *t = saved;
  vm.rt->program = saved_program;
  vm.rt->jit = saved_jit;
  vm.next_stop = 1000;
}

static agc_value adds(agc_vm *v, agc_value *args, uint32_t span) {
  (void)span;
  agc_charge(v, 5);
  return agc_int(agc_as_int(v, args[0]) + agc_as_int(v, args[1]));
}

static agc_value refuses(agc_vm *v, agc_value *args, uint32_t span) {
  (void)args;
  agc_fail(v, "RUNTIME-TEST", "refused", span + 1);
}

static agc_value subtracts(agc_vm *v, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int(agc_as_int(v, args[0]) - agc_as_int(v, args[1]));
}

/* A CALL_BUILTIN of a direct row runs in compiled code (agc_jit_call_builtin): the result in the window, the top
   frame's pc after the call, the turn cost applied; a cost that ends the turn leaves with YIELD after the result is
   written; a failure is caught and leaves with RAISE, the failure recorded at the builtin's span and the window left
   alone. A row that is not direct takes the INTERPRET exit, and so does a leaf row at native depth 0
   (native_leaf_calls). */
static AGC_JIT_CALLER void direct_calls(void) {
  static const agc_builtin add_row = {"Test.adds", 2, adds, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false};
  static const agc_builtin fail_row = {"Test.refuses", 0, refuses, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false};
  static const agc_builtin tail_row = {"Test.adds", 2, adds, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false};
  static const agc_builtin leaf_row = {"Test.subtracts", 2, subtracts, AGC_NATIVE_NONE, AGC_COST_NONE,
                                       false, true, false, false};
  static one_function fs[4];
  const agc_builtin *rows[4] = {&add_row, &fail_row, &tail_row, &leaf_row};
  agc_task *t = vm.task, saved = *vm.task;
  agc_outcome outcome = *vm.outcome;
  agc_frame frames[1] = {{.function = 0}};
  t->frames = frames;
  t->frame_capacity = t->frame_count = t->depth = 1;
  agc_jit_code code[4];
  for (uint16_t k = 0; k < 4; k++) {
    memset(&fs[k], 0, sizeof fs[k]);
    emit(&fs[k], AGC_OP_CALL_BUILTIN, 1, k, 0);
    emit(&fs[k], AGC_OP_RETURN, 1, 0, 0);
    fs[k].spans[0] = 7;
    fs[k].program.builtins = rows;
    fs[k].program.builtin_count = 4;
    code[k] = compile(&fs[k]);
    assert(code[k]);
  }
  agc_value R[4] = {agc_nil(), agc_int(2), agc_int(40), agc_nil()};
  vm.turn_left = vm.batch = vm.next_stop = vm.stop_set = 1000;
  expect_exit(code[0](&vm, R, NULL, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[1], agc_int(42)) && frames[0].pc == 1 && t->turn_cost == 0 && vm.turn_left == 995 && !vm.yield);
  R[1] = agc_int(2);
  vm.turn_left = 3;
  expect_exit(code[0](&vm, R, NULL, 0), AGC_JIT_EXIT_YIELD, 0);
  assert(same_bits(R[1], agc_int(42)) && vm.yield && t->turn_cost == 0);
  vm.yield = false;
  R[1] = agc_int(2);
  frames[0].pc = 0;
  /* agc_fail reads the program of the run for the span. */
  vm.rt->program = &fs[1].program;
  expect_exit(code[1](&vm, R, NULL, 0), AGC_JIT_EXIT_RAISE, 0);
  assert(vm.outcome->kind == AGC_FAILED && strcmp(vm.outcome->code, "RUNTIME-TEST") == 0 && vm.outcome->span == 8);
  assert(same_bits(R[1], agc_int(2)) && frames[0].pc == 1 && !vm.jit_catch);
  /* Where a longjmp may cross compiled code (rt->jit_unwinds), the same failure sets no catch and jumps from the
     builtin to the turn's target. */
  if (AGC_JIT_UNWINDS) {
    *vm.outcome = outcome;
    frames[0].pc = 0;
    bool in_turn = vm.in_turn;
    vm.rt->jit_unwinds = vm.in_turn = true;
    volatile bool jumped = false;
    if (AGC_CATCH(vm.turn) == 0)
      (void)code[1](&vm, R, NULL, 0);
    else
      jumped = true;
    vm.rt->jit_unwinds = false;
    vm.in_turn = in_turn;
    assert(jumped && vm.outcome->kind == AGC_FAILED && strcmp(vm.outcome->code, "RUNTIME-TEST") == 0);
    assert(vm.outcome->span == 8 && same_bits(R[1], agc_int(2)) && frames[0].pc == 1 && !vm.jit_catch);
  }
  vm.rt->program = NULL;
  expect_exit(code[2](&vm, R, NULL, 0), AGC_JIT_EXIT_INTERPRET, 0);
  expect_exit(code[3](&vm, R, NULL, 0), AGC_JIT_EXIT_INTERPRET, 0);
  *vm.outcome = outcome;
  *t = saved;
  vm.next_stop = 1000;
}

/* Function 0 calls function 1 natively, whose CALL_BUILTIN of a leaf row (agc_jit_call_leaf) runs in compiled code:
   the result in the callee's window, its frame's pc after the call, nothing charged even with no turn left, and the
   RETURN native, so the native call is never unwound. Entered at native depth 0, the same code takes the INTERPRET
   exit at the call instead, for run_compiled to call the leaf. A leaf that fails under the native call leaves with
   RAISE, the callee's frame on top and the failure at the builtin's span. */
static AGC_JIT_CALLER void native_leaf_calls(void) {
  static const agc_builtin rows[2] = {
    {"Test.subtracts", 2, subtracts, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
    {"Test.refuses", 0, refuses, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false}};
  agc_task *t = vm.task, saved = *vm.task;
  agc_outcome outcome = *vm.outcome;
  int64_t left = vm.turn_left;
  for (uint16_t k = 0; k < 2; k++) {
    agc_instr caller[] = {{AGC_OP_CALL, 2, 1, 0}, {AGC_OP_RETURN, 2, 0, 0}};
    agc_instr callee[] = {{AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
    uint32_t spans[2] = {7, 0};
    const agc_builtin *table[1] = {&rows[k]};
    agc_function fns[2] = {
      {.name = agc_make_string("caller", 6, 6), .registers = 4, .code = caller, .spans = spans, .count = 2},
      {.name = agc_make_string("callee", 6, 6), .registers = 2, .code = callee, .spans = spans, .count = 2},
    };
    agc_program program = {.functions = fns, .function_count = 2, .builtins = table, .builtin_count = 1};
    agc_jit *jit;
    agc_jit_code code = first_two(&program, &jit);
    agc_frame frames[2] = {{.function = 0}};
    agc_value regs[8] = {0};
    run_on(t, frames, regs);
    regs[2] = agc_int(50);
    regs[3] = agc_int(8);
    vm.turn_left = 1;
    vm.rt->program = &program;
    if (k == 0) {
      expect_exit(code(&vm, regs, NULL, 0), AGC_JIT_EXIT_RETURN, 1);
      assert(same_bits(regs[2], agc_int(42)) && t->frame_count == 1 && t->turn_cost == 0 && vm.turn_left == 1);
      agc_jit_code alone = agc_jit_code_of(jit, 1, 0);
      expect_exit(alone(&vm, regs + 2, NULL, 0), AGC_JIT_EXIT_INTERPRET, 0);
      assert(same_bits(regs[2], agc_int(42)));
    } else {
      expect_exit(code(&vm, regs, NULL, 0), AGC_JIT_EXIT_RAISE, 0);
      assert(t->frame_count == 2 && frames[1].function == 1 && frames[1].pc == 1 && !vm.jit_catch);
      assert(vm.outcome->kind == AGC_FAILED && strcmp(vm.outcome->code, "RUNTIME-TEST") == 0 && vm.outcome->span == 8);
      assert(same_bits(regs[2], agc_int(50)));
    }
    vm.rt->program = NULL;
    *vm.outcome = outcome;
  }
  *t = saved;
  vm.turn_left = left;
}

static agc_value counts(agc_vm *v, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int((int64_t)agc_as_string(v, args[0])->chars * 10);
}

/* R1 = ROW(ARG, SECOND), then RETURN R1, compiled and run at native depth 0 with one unit of the turn left: the exit,
   with R1 in *OUT. A plain leaf charges nothing, so the turn is as it was. With MOVED, SECOND starts in R3 and a MOVE
   puts it in R2 first, so the call finds it in rax on x86-64. */
static AGC_JIT_CALLER agc_jit_exit plain_call_with(const agc_builtin *row, agc_value arg, agc_value second, bool moved,
                                                   agc_value *out) {
  static one_function f;
  const agc_builtin *rows[1] = {row};
  memset(&f, 0, sizeof f);
  if (moved) emit(&f, AGC_OP_MOVE, 2, 3, 0);
  emit(&f, AGC_OP_CALL_BUILTIN, 1, 0, 0);
  emit(&f, AGC_OP_RETURN, 1, 0, 0);
  f.program.builtins = rows;
  f.program.builtin_count = 1;
  agc_jit_code code = compile(&f);
  assert(code);
  agc_task *t = vm.task, saved = *vm.task;
  agc_frame frames[1] = {{.function = 0}};
  t->frames = frames;
  t->frame_capacity = t->frame_count = t->depth = 1;
  int64_t left = vm.turn_left;
  vm.turn_left = 1;
  agc_value R[4] = {agc_nil(), arg, moved ? agc_nil() : second, moved ? second : agc_nil()};
  agc_jit_exit got = code(&vm, R, NULL, 0);
  assert(t->turn_cost == 0 && vm.turn_left == 1);
  *out = R[1];
  vm.turn_left = left;
  *t = saved;
  return got;
}

static AGC_JIT_CALLER agc_jit_exit plain_call(const agc_builtin *row, agc_value arg, agc_value *out) {
  return plain_call_with(row, arg, agc_nil(), false, out);
}

/* The rows of plain_leaves are leaf rows of the builtin tables or direct rows that charge nothing, and only those get
   checks; a one-character check follows a String tag check of the same argument. Such a row runs in compiled
   code at native depth 0 too (agc_jit_call_plain): the result in the window and nothing charged, while an argument
   with another tag takes the INTERPRET exit at the call, its window left alone. */
static AGC_JIT_CALLER void plain_leaf_calls(void) {
  size_t plain = 0;
  for (size_t t = 0; t < agc_builtin_table_count; t++)
    for (size_t i = 0; i < *agc_builtin_tables[t].count; i++) {
      const agc_builtin *b = &agc_builtin_tables[t].entries[i];
      const agc_jit_plain *checks = agc_jit_plain_of(b);
      if (checks) plain++;
      assert(!checks || b->leaf || (b->direct && b->cost == AGC_COST_NONE));
      assert(!checks || !checks->one_char || checks->tags[0] == AGC_T_STRING);
    }
  assert(plain == 10);
  static const agc_builtin row = {"String.length", 1, counts, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false};
  static const agc_builtin not_leaf = {"String.length", 1, counts, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false};
  assert(agc_jit_plain_of(&row) && !agc_jit_plain_of(&not_leaf));
  agc_value got;
  expect_exit(plain_call(&row, agc_string_value(agc_make_string("abc", 3, 3)), &got), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(got, agc_int(30)));
  expect_exit(plain_call(&row, agc_int(30), &got), AGC_JIT_EXIT_INTERPRET, 0);
  assert(same_bits(got, agc_int(30)));
}

static AGC_JIT_CALLER void loops_and_steps(void) {
  one_function f;
  sum_loop(&f);
  agc_jit_code code = compile(&f);
  assert(code);
  agc_value R[8] = {agc_int(10)};
  vm.next_stop = 1000;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 9);
  assert(same_bits(R[2], agc_int(45)) && vm.next_stop == 1000 - 11);
  /* The STEP takes its fast path while next_stop is above its count, as the interpreter's: from 3, two passes, then
     the exit for the slow path at the STEP, and the code goes on from the next instruction. */
  R[0] = agc_int(10);
  vm.next_stop = 3;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_STEP, 2);
  assert(vm.next_stop == 1 && same_bits(R[1], agc_int(2)));
  vm.next_stop = 1000;
  expect_exit(code(&vm, R, f.constants, 3), AGC_JIT_EXIT_RETURN, 9);
  assert(same_bits(R[2], agc_int(45)));
  /* A wrong tag on the compare leaves at its pc. */
  R[0] = agc_nil();
  expect_exit(code(&vm, R, f.constants, 0), AGC_STATUS_WRONG_TAG, 3);
}

/* R3 = R1 op R2, then RETURN R3: runs the two compiled instructions on X and Y, and answers the exit. */
static AGC_JIT_CALLER agc_jit_exit run_two(agc_opcode op, agc_value x, agc_value y, agc_value *R) {
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, op, 3, 1, 2);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  agc_jit_code code = compile(&f);
  assert(code);
  memset(R, 0, 8 * sizeof *R);
  R[1] = x;
  R[2] = y;
  R[3] = agc_nil();
  return code(&vm, R, f.constants, 0);
}

/* R3 = R1 op R2, then RETURN R3: the exit for each case, and R3 left alone on a failure. */
static AGC_JIT_CALLER void binary(agc_opcode op, agc_value x, agc_value y, uint32_t status, agc_value want) {
  agc_value R[8];
  agc_value mark = agc_nil();
  agc_jit_exit out = run_two(op, x, y, R);
  if (status == AGC_STATUS_OK) {
    /* AsmJit's code of a program that makes no Float32 counts on that: it leaves after the helper took one. */
    bool leaves = with_asmjit && agc_is(x, AGC_T_FLOAT32);
    expect_exit(out, leaves ? AGC_JIT_EXIT_INTERPRET : AGC_JIT_EXIT_RETURN, 1);
    assert(same_bits(R[3], want));
  } else {
    expect_exit(out, status, 0);
    assert(same_bits(R[3], mark));
  }
}

/* R3 = the String OP made of R1 (and R2): string results compare by bytes, not by word, and the turn cost stays
   empty for these short forms, so the code goes on to the RETURN. */
static AGC_JIT_CALLER void text_binary(agc_opcode op, agc_value x, agc_value y, const char *want) {
  agc_value R[8];
  vm.task->turn_cost = 0;
  expect_exit(run_two(op, x, y, R), AGC_JIT_EXIT_RETURN, 1);
  assert(agc_is(R[3], AGC_T_STRING) && vm.task->turn_cost == 0);
  const agc_string *s = agc_as_string(&vm, R[3]);
  size_t n = strlen(want);
  assert(s->bytes == n && memcmp(s->data, want, n) == 0);
}

/* R3 = the String OP printed for the value R1 holds, with the TO_TEXT-only function: the code leaves for the
   interpreter to apply the charge, which is the text's own bytes. */
static AGC_JIT_CALLER void text_cost(agc_jit_code code, one_function *f, agc_value *R, agc_value v) {
  R[1] = v;
  R[3] = agc_nil();
  vm.task->turn_cost = 0;
  expect_exit(code(&vm, R, f->constants, 0), AGC_JIT_EXIT_COST, 0);
  assert(agc_is(R[3], AGC_T_STRING));
  assert(vm.task->turn_cost == (int64_t)(agc_as_string(&vm, R[3])->bytes / AGC_COST_BYTES));
}

static AGC_JIT_CALLER void int_rules(void) {
  agc_value max = agc_int(INT64_MAX), min = agc_int(INT64_MIN), one = agc_int(1), zero = agc_int(0);
  agc_value minus = agc_int(-1), any = agc_nil();
  binary(AGC_OP_ADD_I, agc_int(40), agc_int(2), AGC_STATUS_OK, agc_int(42));
  binary(AGC_OP_ADD_I, max, one, AGC_STATUS_OVERFLOW, any);
  binary(AGC_OP_SUB_I, min, one, AGC_STATUS_OVERFLOW, any);
  binary(AGC_OP_SUB_I, agc_int(2), agc_int(5), AGC_STATUS_OK, agc_int(-3));
  binary(AGC_OP_MUL_I, max, agc_int(2), AGC_STATUS_OVERFLOW, any);
  binary(AGC_OP_MUL_I, agc_int(-6), agc_int(7), AGC_STATUS_OK, agc_int(-42));
  binary(AGC_OP_DIV_I, agc_int(7), agc_int(-2), AGC_STATUS_OK, agc_int(-3));
  binary(AGC_OP_DIV_I, one, zero, AGC_STATUS_DIVISION_BY_ZERO, any);
  binary(AGC_OP_DIV_I, min, minus, AGC_STATUS_OVERFLOW, any);
  binary(AGC_OP_DIV_I, agc_int(9), minus, AGC_STATUS_OK, agc_int(-9));
  binary(AGC_OP_MOD_I, agc_int(-7), agc_int(2), AGC_STATUS_OK, agc_int(-1));
  binary(AGC_OP_MOD_I, min, minus, AGC_STATUS_OK, zero);
  binary(AGC_OP_MOD_I, one, zero, AGC_STATUS_DIVISION_BY_ZERO, any);
  binary(AGC_OP_LT_I, min, max, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_LE_I, one, one, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_LT_I, one, one, AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_ADD_I, one, agc_float(1.0), AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_EQ, one, one, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_NE, one, zero, AGC_STATUS_OK, agc_bool(true));
  /* Pairs other than two Ints go through agc_op_eq and agc_op_ne. */
  binary(AGC_OP_EQ, agc_bool(true), agc_bool(true), AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_NE, agc_nil(), agc_nil(), AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_EQ, one, agc_float(1.0), AGC_STATUS_WRONG_TAG, any);
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_NEG_I, 3, 1, 0);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  agc_jit_code code = compile(&f);
  agc_value R[8] = {agc_nil(), min, agc_nil(), agc_nil()};
  expect_exit(code(&vm, R, f.constants, 0), AGC_STATUS_OVERFLOW, 0);
  R[1] = agc_int(5);
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[3], agc_int(-5)));
}

/* R[first] OP a constant, or the constant OP R[first], for Ints around the ones that an instruction can hold and the ends, and for registers whose
   place in the frame an instruction may not reach. */
static AGC_JIT_CALLER void constants_at_the_limits(void) {
  static const int64_t limits[] = {0,        1,         2,         4095,      4096,          4097,      0xfff000,  0x1000000,
                                   -1,       -2,        -4095,     -4096,     -4097,         -0x1000000, 0x7fffffff, 0x80000000,
                                   -0x80000001LL, 0x100000001, 3037000500, INT64_MAX, INT64_MIN};
  static const agc_opcode ops[] = {AGC_OP_ADD_I, AGC_OP_SUB_I, AGC_OP_MUL_I, AGC_OP_DIV_I, AGC_OP_MOD_I, AGC_OP_LT_I,
                                   AGC_OP_LE_I,  AGC_OP_EQ,    AGC_OP_NE};
  static const uint32_t firsts[] = {0, 1022, 2046, 5000};
  static const agc_trace quiet = {0};
  static agc_value R[5008];
  enum { LIMITS = sizeof limits / sizeof limits[0], OPS = sizeof ops / sizeof ops[0] };
  for (uint32_t k = 0; k < 8u * OPS * LIMITS; k++) {
    bool left = k % 2; /* the constant is the first operand */
    uint32_t first = firsts[k / 2 % 4];
    agc_opcode op = ops[k / 8 % OPS];
    int64_t constant = limits[k / 8 / OPS];
    one_function f;
    memset(&f, 0, sizeof f);
    emit(&f, AGC_OP_CONST, first + 1, 0, 0);
    emit(&f, op, first + 2, first + left, first + !left);
    emit(&f, AGC_OP_RETURN, first + 2, 0, 0);
    program_of(&f);
    f.fn.registers = (uint16_t)(first + 3);
    f.constants[0] = agc_int(constant);
    agc_jit_code code = agc_jit_code_of(start_jit(&f.program, AGC_JIT_ALWAYS, &quiet), 0, 0);
    assert(code);
    for (uint32_t n = 0; n < LIMITS; n++) {
      int64_t given = limits[n], x = left ? constant : given, y = left ? given : constant, z = 0;
      uint32_t status = AGC_JIT_EXIT_RETURN;
      agc_value want = agc_bool(op == AGC_OP_LT_I ? x < y : op == AGC_OP_LE_I ? x <= y : (x == y) == (op == AGC_OP_EQ));
      if (op == AGC_OP_ADD_I && __builtin_add_overflow(x, y, &z)) status = AGC_STATUS_OVERFLOW;
      if (op == AGC_OP_SUB_I && __builtin_sub_overflow(x, y, &z)) status = AGC_STATUS_OVERFLOW;
      if (op == AGC_OP_MUL_I && __builtin_mul_overflow(x, y, &z)) status = AGC_STATUS_OVERFLOW;
      if (op == AGC_OP_DIV_I || op == AGC_OP_MOD_I) {
        if (y == 0) status = AGC_STATUS_DIVISION_BY_ZERO;
        else if (op == AGC_OP_MOD_I) z = y == -1 ? 0 : x % y;
        else if (x == INT64_MIN && y == -1) status = AGC_STATUS_OVERFLOW;
        else z = x / y;
      }
      if (k / 8 % OPS < 5) want = agc_int(z);
      R[first] = agc_int(given);
      expect_exit(code(&vm, R, f.constants, 0), status, status == AGC_JIT_EXIT_RETURN ? 2 : 1);
      assert(same_bits(R[first], agc_int(given)) && (status != AGC_JIT_EXIT_RETURN || same_bits(R[first + 2], want)));
    }
  }
}

/* A jump right after a compare of Floats, one of them perhaps a NaN, in both senses. */
static AGC_JIT_CALLER void float_jumps(void) {
  static const double values[] = {1.0, 2.0, -INFINITY, 0.0, -0.0, NAN};
  static const agc_opcode ops[] = {AGC_OP_LT_F, AGC_OP_LE_F, AGC_OP_EQ, AGC_OP_NE};
  for (uint32_t k = 0; k < 8; k++) {
    agc_opcode op = ops[k / 2];
    const agc_instr code[] = {{AGC_OP_ADD_F, 1, 1, 1}, {AGC_OP_ADD_F, 2, 2, 2}, {op, 3, 1, 2},
                              {k % 2 ? AGC_OP_JUMP_IF_TRUE : AGC_OP_JUMP_IF_FALSE, 3, 5, 0},
                              {AGC_OP_RETURN, 1, 0, 0}, {AGC_OP_RETURN, 2, 0, 0}};
    one_function f;
    function_of(&f, code, 6);
    agc_jit_code run = compile(&f);
    for (uint32_t n = 0; n < 36; n++) {
      double x = values[n / 6], y = values[n % 6];
      bool yes = op == AGC_OP_LT_F ? x < y : op == AGC_OP_LE_F ? x <= y : (x == y) == (op == AGC_OP_EQ);
      agc_value R[8] = {agc_nil(), agc_float(x), agc_float(y)};
      expect_exit(run(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, yes == k % 2 ? 5 : 4);
    }
  }
}

/* The Float operators and compares on registers of unknown tags: two Floats inline; two Float32s, a zero divisor and a
   wrong tag through the helper, with its status. */
static AGC_JIT_CALLER void float_rules(void) {
  agc_value nan = agc_float(NAN), two = agc_float(2.0), any = agc_nil(), narrow = agc_float32(1.5);
  binary(AGC_OP_ADD_F, agc_float(0.5), two, AGC_STATUS_OK, agc_float(2.5));
  binary(AGC_OP_MUL_F, agc_float(-0.0), two, AGC_STATUS_OK, agc_float(-0.0));
  binary(AGC_OP_DIV_F, agc_float(1.0), agc_float(1e-310), AGC_STATUS_OK, agc_float(1.0 / 1e-310));
  binary(AGC_OP_NEG_F, two, any, AGC_STATUS_OK, agc_float(-2.0));
  binary(AGC_OP_LT_F, nan, two, AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_LE_F, two, two, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_SUB_F, narrow, narrow, AGC_STATUS_OK, agc_float32(0));
  binary(AGC_OP_NEG_F, narrow, any, AGC_STATUS_OK, agc_float32(-1.5F));
  binary(AGC_OP_LE_F, narrow, narrow, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_DIV_F, agc_float(1.0), agc_float(-0.0), AGC_STATUS_DIVISION_BY_ZERO, any);
  binary(AGC_OP_DIV_F, agc_int(1), agc_float(0.0), AGC_STATUS_DIVISION_BY_ZERO, any);
  binary(AGC_OP_ADD_F, two, agc_int(1), AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_LT_F, narrow, two, AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_NEG_F, agc_int(1), any, AGC_STATUS_WRONG_TAG, any);
  /* A result of the helper is a Float32, which the next instruction may not take for a Float. */
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_NEG_F, 3, 1, 0);
  emit(&f, AGC_OP_ADD_F, 4, 3, 3);
  emit(&f, AGC_OP_ADD_F, 5, 4, 4);
  emit(&f, AGC_OP_RETURN, 5, 0, 0);
  agc_value R[8] = {any, narrow};
  if (with_asmjit) {
    expect_exit(compile(&f)(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 1);
    assert(same_bits(R[3], agc_float32(-1.5F)));
    return;
  }
  expect_exit(compile(&f)(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 3);
  assert(same_bits(R[5], agc_float32(-6.0F)));
}

/* Float instructions in a block, from R1 and R2 at pc 0: the exit, and the value of one register then. The result may
   go to an operand, the operand may be in a machine register, and the tag known for a register may be stale. */
static AGC_JIT_CALLER void float_blocks(void) {
  agc_value x = agc_float(1.5), y = agc_float(4.0), nil = agc_nil(), seven = agc_int(7);
  const struct {
    agc_instr code[3];
    agc_value first, second;
    uint32_t status, pc, r;
    agc_value want;
  } cases[] = {
    {{{AGC_OP_NEG_F, 1, 1, 0}, {AGC_OP_RETURN, 1, 0, 0}}, x, y, AGC_JIT_EXIT_RETURN, 1, 1, agc_float(-1.5)},
    {{{AGC_OP_ADD_F, 1, 1, 2}, {AGC_OP_RETURN, 1, 0, 0}}, x, y, AGC_JIT_EXIT_RETURN, 1, 1, agc_float(5.5)},
    {{{AGC_OP_SUB_F, 2, 1, 2}, {AGC_OP_RETURN, 2, 0, 0}}, x, y, AGC_JIT_EXIT_RETURN, 1, 2, agc_float(-2.5)},
    {{{AGC_OP_LT_F, 1, 1, 2}, {AGC_OP_RETURN, 1, 0, 0}}, x, y, AGC_JIT_EXIT_RETURN, 1, 1, agc_bool(true)},
    {{{AGC_OP_MOVE, 3, 1, 0}, {AGC_OP_NEG_F, 4, 3, 0}, {AGC_OP_RETURN, 4, 0, 0}},
     x, y, AGC_JIT_EXIT_RETURN, 2, 4, agc_float(-1.5)},
    {{{AGC_OP_ADD_I, 3, 1, 1}, {AGC_OP_ADD_F, 1, 2, 2}, {AGC_OP_ADD_I, 3, 1, 1}},
     seven, y, AGC_STATUS_WRONG_TAG, 2, 3, agc_int(14)},
    {{{AGC_OP_CONST, 1, 2, 0}, {AGC_OP_NEG_F, 3, 1, 0}, {AGC_OP_RETURN, 3, 0, 0}},
     x, y, AGC_JIT_EXIT_RETURN, 2, 3, agc_float(-2.0)},
    {{{AGC_OP_CONST, 1, 2, 0}, {AGC_OP_ADD_F, 3, 1, 2}}, x, seven, AGC_STATUS_WRONG_TAG, 1, 3, nil},
    {{{AGC_OP_CONST, 1, 2, 0}, {AGC_OP_DIV_F, 3, 1, 2}}, x, agc_float(-0.0), AGC_STATUS_DIVISION_BY_ZERO, 1, 3, nil},
  };
  one_function f;
  for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
    function_of(&f, cases[k].code, 3);
    agc_value R[8] = {nil, cases[k].first, cases[k].second, nil, nil};
    expect_exit(compile(&f)(&vm, R, f.constants, 0), cases[k].status, cases[k].pc);
    assert(same_bits(R[cases[k].r], cases[k].want));
  }
  /* LT_F of known Floats leaves its Bool in a machine register for the jump, where the code may also be entered. */
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_CONST, 1, 2, 0);
  emit(&f, AGC_OP_ADD_F, 2, 2, 1);
  emit(&f, AGC_OP_LT_F, 3, 1, 2);
  emit(&f, AGC_OP_JUMP_IF_FALSE, 3, 5, 0);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  emit(&f, AGC_OP_RETURN, 1, 0, 0);
  agc_jit_code code = compile(&f);
  agc_value R[8] = {nil, nil, y, nil};
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 4);
  if (with_asmjit) return; /* no entry there */
  R[3] = agc_bool(false);
  expect_exit(code(&vm, R, f.constants, 3), AGC_JIT_EXIT_RETURN, 5);
}

/* The instructions that call their opcode helper: the C code's results and statuses; then the list reads. */
static AGC_JIT_CALLER void helpers(void) {
  agc_value two = agc_float(2.0), any = agc_nil();
  agc_value items[3] = {agc_int(7), agc_int(8), agc_int(9)};
  agc_value list = agc_list_value(agc_list_from_array(items, 3));
  agc_value hello = agc_string_value(agc_make_string("hello, ", 7, 7));
  agc_value world = agc_string_value(agc_make_string("world", 5, 5));
  agc_value pair[2] = {agc_int(7), agc_int(8)};
  agc_value list_of_two = agc_list_value(agc_list_from_array(pair, 2));
  binary(AGC_OP_SAME, agc_int(1), agc_int(1), AGC_STATUS_OK, agc_bool(true));
  /* UInt64: values above 2^63 stay unsigned, overflow and a zero divisor keep their statuses, and an Int operand is a
     wrong tag. */
  agc_value top = agc_uint64(UINT64_MAX), half = agc_uint64((uint64_t)1 << 63), three = agc_uint64(3);
  binary(AGC_OP_ADD_U, half, agc_uint64(5), AGC_STATUS_OK, agc_uint64(((uint64_t)1 << 63) + 5));
  binary(AGC_OP_ADD_U, top, agc_uint64(1), AGC_STATUS_OVERFLOW, any);
  binary(AGC_OP_SUB_U, three, agc_uint64(4), AGC_STATUS_OVERFLOW, any);
  binary(AGC_OP_SUB_U, top, half, AGC_STATUS_OK, agc_uint64(((uint64_t)1 << 63) - 1));
  binary(AGC_OP_MUL_U, half, agc_uint64(2), AGC_STATUS_OVERFLOW, any);
  binary(AGC_OP_MUL_U, agc_uint64(UINT64_MAX / 3), three, AGC_STATUS_OK, top);
  binary(AGC_OP_DIV_U, top, three, AGC_STATUS_OK, agc_uint64(UINT64_MAX / 3));
  binary(AGC_OP_DIV_U, three, agc_uint64(0), AGC_STATUS_DIVISION_BY_ZERO, any);
  binary(AGC_OP_MOD_U, top, agc_uint64(10), AGC_STATUS_OK, agc_uint64(UINT64_MAX % 10));
  binary(AGC_OP_MOD_U, three, agc_uint64(0), AGC_STATUS_DIVISION_BY_ZERO, any);
  binary(AGC_OP_LT_U, three, half, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_LT_U, half, three, AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_LE_U, top, top, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_ADD_U, three, agc_int(1), AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_LT_U, agc_int(1), three, AGC_STATUS_WRONG_TAG, any);
  /* CONCAT joins, TO_TEXT prints: results, a wrong tag and Void leaving R3 alone. */
  text_binary(AGC_OP_CONCAT, hello, world, "hello, world");
  binary(AGC_OP_CONCAT, hello, agc_int(1), AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_CONCAT, agc_int(1), world, AGC_STATUS_WRONG_TAG, any);
  text_binary(AGC_OP_TO_TEXT, agc_int(-42), any, "-42");
  text_binary(AGC_OP_TO_TEXT, agc_float(1.5), any, "1.5");
  text_binary(AGC_OP_TO_TEXT, hello, any, "hello, ");
  text_binary(AGC_OP_TO_TEXT, list_of_two, any, "[7, 8]");
  binary(AGC_OP_TO_TEXT, agc_void(), any, AGC_STATUS_WRONG_TAG, any);
  /* A Void nested in a list or a map value fails compiled TO_TEXT at its pc, leaving R3 alone, as without the JIT. */
  agc_value hole_items[2] = {agc_int(1), agc_void()};
  binary(AGC_OP_TO_TEXT, agc_list_value(agc_list_from_array(hole_items, 2)), any, AGC_STATUS_WRONG_TAG, any);
  agc_map *hole_map =
      agc_map_put(&vm, agc_new_map(), agc_string_value(agc_make_string("a", 1, 1)), agc_void());
  binary(AGC_OP_TO_TEXT, agc_map_value(hole_map), any, AGC_STATUS_WRONG_TAG, any);
  /* Valid compounds print through compiled TO_TEXT; short ones charge nothing. */
  agc_map *ok_map = agc_map_put(&vm, agc_new_map(), agc_string_value(agc_make_string("a", 1, 1)), agc_int(1));
  text_binary(AGC_OP_TO_TEXT, agc_map_value(ok_map), any, "{\"a\": 1}");
  text_binary(AGC_OP_TO_TEXT, agc_result_value(true, agc_int(1)), any, "ok(1)");
  agc_map *two_set = agc_map_put(&vm, agc_new_map(), agc_int(1), agc_nil());
  two_set = agc_map_put(&vm, two_set, agc_int(2), agc_nil());
  text_binary(AGC_OP_TO_TEXT, agc_set_value(two_set), any, "Set[1, 2]");
  /* Record and enum shapes walk their defs from the runtime's program before the check reports a nested Void. */
  agc_test_shapes shapes;
  agc_test_shapes_init(&shapes);
  const agc_program *saved = vm.rt->program;
  vm.rt->program = &shapes.program;
  agc_struct *hole_struct = agc_new_struct(0, 1);
  hole_struct->fields[0] = agc_void();
  binary(AGC_OP_TO_TEXT, agc_struct_value(hole_struct), any, AGC_STATUS_WRONG_TAG, any);
  agc_struct *ok_struct = agc_new_struct(0, 1);
  ok_struct->fields[0] = agc_int(1);
  text_binary(AGC_OP_TO_TEXT, agc_struct_value(ok_struct), any, "S(x: 1)");
  agc_enum *hole_enum = agc_new_enum(1, 2);
  hole_enum->payload[0] = agc_int(1);
  hole_enum->payload[1] = agc_void();
  binary(AGC_OP_TO_TEXT, agc_enum_value(hole_enum), any, AGC_STATUS_WRONG_TAG, any);
  agc_enum *ok_enum = agc_new_enum(0, 1);
  ok_enum->payload[0] = agc_int(7);
  text_binary(AGC_OP_TO_TEXT, agc_enum_value(ok_enum), any, "E.v(7)");
  agc_enum *unit_enum = agc_new_enum(0, 1);
  unit_enum->payload[0] = agc_void();
  text_binary(AGC_OP_TO_TEXT, agc_enum_value(unit_enum), any, "E.v()");
  vm.rt->program = saved;
  binary(AGC_OP_LIST_LEN, list, any, AGC_STATUS_OK, agc_int(3));
  binary(AGC_OP_LIST_LEN, agc_int(3), any, AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_LIST_GET, list, agc_int(2), AGC_STATUS_OK, agc_int(9));
  binary(AGC_OP_LIST_GET, list, agc_int(3), AGC_STATUS_INDEX_OUT_OF_RANGE, any);
  binary(AGC_OP_LIST_GET, list, agc_int(-1), AGC_STATUS_INDEX_OUT_OF_RANGE, any);
  binary(AGC_OP_LIST_GET, list, two, AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_LIST_GET, agc_int(3), agc_int(0), AGC_STATUS_WRONG_TAG, any);
  binary(AGC_OP_LIST_GET, vm.rt->empty_list, agc_int(0), AGC_STATUS_INDEX_OUT_OF_RANGE, any);
  /* The tail is read inline in both item layouts (Ints or Floats as 8 bytes, any other list as agc_values), and the
     trie of a list above 32 items, or a list of Float32s (4-byte items), through the helper. */
  agc_value floats[2] = {agc_float(1.5), agc_float(-0.0)};
  binary(AGC_OP_LIST_GET, agc_list_value(agc_list_from_array(floats, 2)), agc_int(1), AGC_STATUS_OK, agc_float(-0.0));
  agc_value narrow[40];
  for (int64_t k = 0; k < 40; k++) narrow[k] = agc_float32(k * 0.25 - 3.0);
  agc_value narrow_tail = agc_list_value(agc_list_from_array(narrow, 2));
  agc_value narrow_long = agc_list_value(agc_list_from_array(narrow, 40));
  binary(AGC_OP_LIST_GET, narrow_tail, agc_int(1), AGC_STATUS_OK, agc_float32(-2.75));
  binary(AGC_OP_LIST_GET, narrow_long, agc_int(3), AGC_STATUS_OK, agc_float32(-2.25));
  binary(AGC_OP_LIST_GET, narrow_long, agc_int(39), AGC_STATUS_OK, agc_float32(6.75));
  binary(AGC_OP_LIST_GET, narrow_tail, agc_int(2), AGC_STATUS_INDEX_OUT_OF_RANGE, any);
  agc_value mixed[3] = {agc_int(7), hello, agc_float(1.5)};
  agc_value mixed_list = agc_list_value(agc_list_from_array(mixed, 3));
  binary(AGC_OP_LIST_GET, mixed_list, agc_int(0), AGC_STATUS_OK, agc_int(7));
  binary(AGC_OP_LIST_GET, mixed_list, agc_int(1), AGC_STATUS_OK, hello);
  binary(AGC_OP_LIST_GET, mixed_list, agc_int(2), AGC_STATUS_OK, agc_float(1.5));
  enum { LONG = 70 };
  agc_value ints[LONG], values[LONG];
  for (int64_t k = 0; k < LONG; k++) ints[k] = values[k] = agc_int(k * 3);
  values[LONG - 1] = hello;
  agc_value long_ints = agc_list_value(agc_list_from_array(ints, LONG));
  agc_value long_values = agc_list_value(agc_list_from_array(values, LONG));
  static const int64_t at[] = {0, 31, 32, 63, 64, 68};
  for (size_t k = 0; k < sizeof at / sizeof at[0]; k++) {
    binary(AGC_OP_LIST_GET, long_ints, agc_int(at[k]), AGC_STATUS_OK, agc_int(at[k] * 3));
    binary(AGC_OP_LIST_GET, long_values, agc_int(at[k]), AGC_STATUS_OK, agc_int(at[k] * 3));
  }
  binary(AGC_OP_LIST_GET, long_values, agc_int(LONG - 1), AGC_STATUS_OK, hello);
  binary(AGC_OP_LIST_GET, long_ints, agc_int(LONG), AGC_STATUS_INDEX_OUT_OF_RANGE, any);
  binary(AGC_OP_LIST_GET, long_ints, agc_int(INT64_MIN), AGC_STATUS_INDEX_OUT_OF_RANGE, any);
  binary(AGC_OP_LIST_LEN, long_values, any, AGC_STATUS_OK, agc_int(LONG));
  /* List.size is read by the code itself; another tag leaves for the interpreter with the window as it was. */
  const agc_builtin *size = agc_find_builtin((const uint8_t *)"List.size", 9, 1);
  assert(size && agc_jit_plain_of(size) && agc_jit_plain_of(size)->inline_kind == AGC_JIT_LIST_SIZE);
  agc_value got;
  expect_exit(plain_call(size, long_ints, &got), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(got, agc_int(LONG)));
  expect_exit(plain_call(size, two, &got), AGC_JIT_EXIT_INTERPRET, 0);
  assert(same_bits(got, two));
  /* So are Bytes.length and Bytes.at; an index outside the bytes (a negative one too) or a wrong tag leaves for the
     interpreter, which fails as it does, the window as it was. */
  const agc_builtin *length = agc_find_builtin((const uint8_t *)"Bytes.length", 12, 1);
  const agc_builtin *byte_at = agc_find_builtin((const uint8_t *)"Bytes.at", 8, 2);
  assert(length && agc_jit_plain_of(length)->inline_kind == AGC_JIT_BYTES_LENGTH);
  assert(byte_at && agc_jit_plain_of(byte_at)->inline_kind == AGC_JIT_BYTES_AT);
  agc_value bytes = agc_bytes_value(agc_make_bytes((const uint8_t *)"\x00\x7f\xff", 3));
  expect_exit(plain_call(length, bytes, &got), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(got, agc_int(3)));
  expect_exit(plain_call(length, long_ints, &got), AGC_JIT_EXIT_INTERPRET, 0);
  static const int64_t bytes_at[][2] = {{0, 0}, {1, 127}, {2, 255}};
  for (size_t k = 0; k < sizeof bytes_at / sizeof bytes_at[0]; k++) {
    expect_exit(plain_call_with(byte_at, bytes, agc_int(bytes_at[k][0]), false, &got), AGC_JIT_EXIT_RETURN, 1);
    assert(same_bits(got, agc_int(bytes_at[k][1])));
    expect_exit(plain_call_with(byte_at, bytes, agc_int(bytes_at[k][0]), true, &got), AGC_JIT_EXIT_RETURN, 2);
    assert(same_bits(got, agc_int(bytes_at[k][1])));
  }
  static const int64_t outside[] = {3, -1, INT64_MIN};
  for (size_t k = 0; k < sizeof outside / sizeof outside[0]; k++) {
    expect_exit(plain_call_with(byte_at, bytes, agc_int(outside[k]), false, &got), AGC_JIT_EXIT_INTERPRET, 0);
    assert(same_bits(got, bytes));
  }
  expect_exit(plain_call_with(byte_at, bytes, agc_float(1.0), false, &got), AGC_JIT_EXIT_INTERPRET, 0);
  expect_exit(plain_call_with(byte_at, two, agc_int(0), false, &got), AGC_JIT_EXIT_INTERPRET, 0);
  /* An inline row never becomes a plain call, which has no catch: Bytes.at fails past its checks. */
  agc_emitter e;
  agc_emit_begin(&e, 1);
  agc_emit_label(&e, 0);
  agc_emit_plain_leaf(&e, (agc_instr){AGC_OP_CALL_BUILTIN, 1, 0, 0}, 0, (uint64_t)(uintptr_t)byte_at, 0,
                      agc_jit_plain_of(byte_at));
  assert(e.failed && agc_emit_end(&e) == 0);
}

/* The reads without a helper (R3 = R1 read at index or variant 2): a wrong tag or an index past the count leaves for
   the interpreter at the instruction, R3 untouched, and the interpreter fails as it does without the JIT. */
static AGC_JIT_CALLER void reads(void) {
  agc_value any = agc_nil(), x = agc_int(5), y = agc_float(1.5);
  agc_struct *wide = agc_new_struct(0, 3), *narrow = agc_new_struct(0, 2);
  wide->fields[0] = wide->fields[1] = narrow->fields[0] = narrow->fields[1] = any;
  wide->fields[2] = x;
  agc_enum *v2 = agc_new_enum(2, 3), *v1 = agc_new_enum(1, 1);
  v2->payload[0] = v2->payload[1] = v1->payload[0] = any;
  v2->payload[2] = y;
  uint32_t out = AGC_JIT_EXIT_INTERPRET;
  binary(AGC_OP_NOT, agc_bool(true), any, AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_NOT, agc_bool(false), any, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_NOT, agc_word_value(AGC_T_BOOL, 2), any, AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_NOT, x, any, out, any);
  binary(AGC_OP_FIELD, agc_struct_value(wide), any, AGC_STATUS_OK, x);
  binary(AGC_OP_FIELD, agc_struct_value(narrow), any, out, any);
  binary(AGC_OP_FIELD, agc_enum_value(v2), any, out, any);
  binary(AGC_OP_PAYLOAD, agc_enum_value(v2), any, AGC_STATUS_OK, y);
  binary(AGC_OP_PAYLOAD, agc_enum_value(v1), any, out, any);
  binary(AGC_OP_IS_VARIANT, agc_enum_value(v2), any, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_IS_VARIANT, agc_enum_value(v1), any, AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_IS_VARIANT, agc_struct_value(wide), any, out, any);
  binary(AGC_OP_IS_OK, agc_result_value(true, x), any, AGC_STATUS_OK, agc_bool(true));
  binary(AGC_OP_IS_OK, agc_result_value(false, x), any, AGC_STATUS_OK, agc_bool(false));
  binary(AGC_OP_RESULT_VALUE, agc_result_value(false, y), any, AGC_STATUS_OK, y);
  binary(AGC_OP_RESULT_VALUE, y, any, out, any);
  /* TRY gives an ok Result's value; an error (which returns from the frame) or a wrong tag leaves for the
     interpreter. */
  static const agc_opcode tries[] = {AGC_OP_TRY, AGC_OP_TRY_STEP};
  for (size_t k = 0; k < 2; k++) {
    agc_opcode op = tries[k];
    binary(op, agc_result_value(true, y), any, AGC_STATUS_OK, y);
    binary(op, agc_result_value(false, y), any, out, any);
    binary(op, x, any, out, any);
  }
}

/* R0 = R1.2.2 writes R0 once: a failed check of either read leaves at the first one with R0 untouched, and an entry at
   the second leaves there. A jump to the second read keeps its own code. */
static AGC_JIT_CALLER void joined_reads(void) {
  one_function f = {0}, g = {0};
  emit(&f, AGC_FUSED_FIELD_FIELD, 0, 1, 2);
  emit(&f, AGC_OP_FIELD, 0, 0, 2);
  emit(&f, AGC_OP_RETURN, 0, 0, 0);
  agc_jit_code code = compile(&f);
  agc_struct *inner = agc_new_struct(0, 3), *outer = agc_new_struct(0, 3), *narrow = agc_new_struct(0, 2);
  for (size_t k = 0; k < 3; k++) inner->fields[k] = outer->fields[k] = agc_int((int64_t)k);
  narrow->fields[0] = narrow->fields[1] = agc_nil();
  const agc_value middles[] = {agc_struct_value(inner), agc_struct_value(narrow), agc_int(7)};
  for (size_t k = 0; k < 3; k++) {
    outer->fields[2] = middles[k];
    agc_value R[8] = {agc_nil(), agc_struct_value(outer)};
    expect_exit(code(&vm, R, f.constants, 0), k ? AGC_JIT_EXIT_INTERPRET : AGC_JIT_EXIT_RETURN, k ? 0 : 2);
    assert(same_bits(R[0], k ? agc_nil() : agc_int(2)));
  }
  agc_value R[8] = {agc_nil(), agc_struct_value(outer)};
  outer->fields[2] = middles[0];
  outer->n = 2;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
  R[0] = middles[0];
  expect_exit(code(&vm, R, f.constants, 1), AGC_JIT_EXIT_INTERPRET, 1);

  emit(&g, AGC_OP_JUMP, 0, 2, 0);
  emit(&g, AGC_FUSED_FIELD_FIELD, 0, 1, 2);
  emit(&g, AGC_OP_FIELD, 0, 0, 2);
  emit(&g, AGC_OP_RETURN, 0, 0, 0);
  expect_exit(compile(&g)(&vm, R, g.constants, 0), AGC_JIT_EXIT_RETURN, 3);
  assert(same_bits(R[0], agc_int(2)));

  /* An index and an offset past the 12-bit immediates of arm64. */
  one_function wide = {0};
  emit(&wide, AGC_FUSED_FIELD_FIELD, 0, 1, 5000);
  emit(&wide, AGC_OP_FIELD, 0, 0, 5000);
  emit(&wide, AGC_OP_RETURN, 0, 0, 0);
  code = compile(&wide);
  inner = agc_new_struct(0, 5001);
  outer = agc_new_struct(0, 5001);
  for (size_t k = 0; k < 5001; k++) inner->fields[k] = outer->fields[k] = agc_int((int64_t)k);
  outer->fields[5000] = agc_struct_value(inner);
  R[0] = agc_nil();
  R[1] = agc_struct_value(outer);
  expect_exit(code(&vm, R, wide.constants, 0), AGC_JIT_EXIT_RETURN, 2);
  assert(same_bits(R[0], agc_int(5000)));
  inner->n = 5000;
  R[0] = agc_nil();
  expect_exit(code(&vm, R, wide.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
  assert(same_bits(R[0], agc_nil()));
}

/* A String compare charges its bytes to the task's turn cost, and the code leaves for the interpreter to apply it. */
static AGC_JIT_CALLER void string_cost(void) {
  char text[200];
  memset(text, 'a', sizeof text);
  agc_value x = agc_string_value(agc_make_string(text, sizeof text, sizeof text));
  agc_value y = agc_string_value(agc_make_string(text, sizeof text, sizeof text));
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_EQ, 3, 1, 2);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  agc_jit_code code = compile(&f);
  agc_value R[8] = {agc_nil(), x, y, agc_nil()};
  vm.task->turn_cost = 0;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_COST, 0);
  assert(same_bits(R[3], agc_bool(true)) && vm.task->turn_cost == sizeof text / AGC_COST_BYTES);
  vm.task->turn_cost = 0;
}

/* A join and a print charge their bytes to the task's turn cost, and the code leaves for the interpreter to apply
   it, as it does after a String compare. */
static AGC_JIT_CALLER void string_build_cost(void) {
  char text[200];
  memset(text, 'a', sizeof text);
  agc_value big = agc_string_value(agc_make_string(text, sizeof text, sizeof text));
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_CONCAT, 3, 1, 2);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  agc_jit_code code = compile(&f);
  agc_value R[8] = {agc_nil(), big, big, agc_nil()};
  vm.task->turn_cost = 0;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_COST, 0);
  assert(agc_as_string(&vm, R[3])->bytes == 2 * sizeof text);
  assert(vm.task->turn_cost == (int64_t)(2 * sizeof text / AGC_COST_BYTES));
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_TO_TEXT, 3, 1, 0);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  code = compile(&f);
  /* A print of a String charges nothing (it comes back as it was); a compound form charges its bytes. */
  R[1] = big;
  R[3] = agc_nil();
  vm.task->turn_cost = 0;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[3], big) && vm.task->turn_cost == 0);
  agc_value many[100];
  for (size_t k = 0; k < 100; k++) many[k] = agc_int((int64_t)k);
  text_cost(code, &f, R, agc_list_value(agc_list_from_array(many, 100)));
  /* An int-keyed map prints through compiled TO_TEXT the same way: a COST exit with the text's own charge. */
  agc_map *big_map = agc_new_map();
  for (size_t k = 0; k < 100; k++)
    big_map = agc_map_put(&vm, big_map, agc_int((int64_t)k), agc_int((int64_t)k));
  text_cost(code, &f, R, agc_map_value(big_map));
  vm.task->turn_cost = 0;
}

/* MAP_GET reads a key in compiled code; a missing key or a wrong tag leaves with its status at the instruction, R3
   untouched. A String key charges its bytes, a missing one too, and the code leaves for the interpreter to apply them.
   LIST builds the window's values, or gives the run's empty List. */
static AGC_JIT_CALLER void maps_and_lists(void) {
  char text[200];
  memset(text, 'k', sizeof text);
  agc_value one = agc_int(1), ten = agc_int(10), any = agc_nil();
  agc_value key = agc_string_value(agc_make_string(text, sizeof text, sizeof text));
  agc_value same_key = agc_string_value(agc_make_string(text, sizeof text, sizeof text));
  agc_value other_key = agc_string_value(agc_make_string(text, sizeof text - 1, sizeof text - 1));
  agc_map *m = agc_map_put(&vm, agc_new_map(), one, ten);
  m = agc_map_put(&vm, m, key, agc_int(20));
  agc_value map = agc_map_value(m);
  uint32_t missing = AGC_STATUS_KEY_NOT_FOUND, wrong = AGC_STATUS_WRONG_TAG;
  vm.task->turn_cost = 0;
  binary(AGC_OP_MAP_GET, map, one, AGC_STATUS_OK, ten);
  binary(AGC_OP_MAP_GET, map, agc_int(2), missing, any);
  binary(AGC_OP_MAP_GET, agc_int(3), one, wrong, any);
  binary(AGC_OP_MAP_GET, map, agc_float(1.0), wrong, any);
  binary(AGC_OP_MAP_GET, agc_set_value(m), one, wrong, any);
  assert(vm.task->turn_cost == 0);
  agc_value R[8];
  expect_exit(run_two(AGC_OP_MAP_GET, map, same_key, R), AGC_JIT_EXIT_COST, 0);
  assert(same_bits(R[3], agc_int(20)) && vm.task->turn_cost >= (int64_t)(sizeof text / AGC_COST_BYTES));
  vm.task->turn_cost = 0;
  expect_exit(run_two(AGC_OP_MAP_GET, map, other_key, R), missing, 0);
  assert(same_bits(R[3], any) && vm.task->turn_cost >= (int64_t)((sizeof text - 1) / AGC_COST_BYTES));
  vm.task->turn_cost = 0;
  expect_exit(run_two(AGC_OP_LIST, one, ten, R), AGC_JIT_EXIT_RETURN, 1);
  const agc_list *l = agc_as_list(&vm, R[3]);
  assert(agc_list_len(l) == 2 && same_bits(agc_list_get(l, 0), one) && same_bits(agc_list_get(l, 1), ten));
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_LIST, 3, 1, 0);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  agc_jit_code code = compile(&f);
  R[3] = any;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[3], vm.rt->empty_list));
  /* MAP's helper: Int keys build the Map in order, the later of two equal keys winning. A key it cannot hash (a
     Float, here after a String key that would charge) leaves before anything is charged or written. */
  agc_value pairs[4] = {one, ten, one, agc_int(11)}, dst = any;
  assert(agc_jit_map(&vm, &dst, pairs, 2) == AGC_STATUS_OK && vm.task->turn_cost == 0);
  agc_value found;
  assert(agc_map_get(&vm, agc_as_map(&vm, dst), one, &found) && same_bits(found, agc_int(11)));
  pairs[0] = key;
  pairs[2] = agc_float(1.5);
  dst = any;
  assert(agc_jit_map(&vm, &dst, pairs, 2) == AGC_STATUS_WRONG_TAG && same_bits(dst, any));
  assert(vm.task->turn_cost == 0);
}

/* CLOSURE makes, in compiled code, a function value of bx that holds the CAPTURES registers from R[a] on. */
static AGC_JIT_CALLER void closures(void) {
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_CLOSURE, 3, 0, 0);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  f.fn.captures = 2;
  agc_jit_code code = compile(&f);
  agc_value R[8];
  memset(R, 0, sizeof R);
  R[3] = agc_int(7);
  R[4] = agc_string_value(agc_make_string("held", 4, 4));
  agc_value held = R[4];
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 1);
  const agc_fn *fn = agc_as_fn(&vm, R[3]);
  assert(fn->function == 0 && fn->n == 2);
  assert(same_bits(fn->captured[0], agc_int(7)) && same_bits(fn->captured[1], held) && same_bits(R[4], held));
}

/* GLOBAL reads its slot when it runs, and an unset one (tag Void) leaves for the interpreter, R3 untouched. STRUCT and
   ENUM build their values from the window at R1 in compiled code; a variant without a payload gives its shared value.
   An index past the program's tables (hand-made code) leaves for the interpreter. */
static AGC_JIT_CALLER void globals_structs_enums(void) {
  /* globals[1] is zeroed: tag Void, a slot never set. */
  agc_value globals[2] = {agc_int(1)}, any = agc_nil(), R[8];
  agc_struct_def structs[1] = {{.count = 2}};
  agc_variant_def variants[2] = {{.arity = 0, .shared = agc_new_enum(0, 0)}, {.arity = 2}};
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_GLOBAL, 3, 1, 0);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  f.program.globals = globals;
  f.program.global_count = 2;
  agc_jit_code code = compile(&f);
  memset(R, 0, sizeof R);
  R[3] = any;
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
  assert(same_bits(R[3], any));
  globals[1] = agc_int(9);
  expect_exit(code(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[3], agc_int(9)));
  f.program.global_count = 1;
  expect_exit(compile(&f)(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
  agc_value x = agc_int(5), y = agc_float(1.5);
  static const agc_opcode makes[] = {AGC_OP_STRUCT, AGC_OP_ENUM};
  for (size_t k = 0; k < 2; k++) {
    agc_opcode op = makes[k];
    for (uint32_t c = 0; c < 2; c++) {
      memset(&f, 0, sizeof f);
      emit(&f, op, 3, 1, c);
      emit(&f, AGC_OP_RETURN, 3, 0, 0);
      f.program.structs = structs;
      f.program.struct_count = 1;
      f.program.variants = variants;
      f.program.variant_count = 2;
      code = compile(&f);
      memset(R, 0, sizeof R);
      R[1] = x;
      R[2] = y;
      R[3] = any;
      bool beyond = op == AGC_OP_STRUCT && c == 1;
      expect_exit(code(&vm, R, f.constants, 0), beyond ? AGC_JIT_EXIT_INTERPRET : AGC_JIT_EXIT_RETURN, beyond ? 0 : 1);
      if (beyond) {
        assert(same_bits(R[3], any));
      } else if (op == AGC_OP_STRUCT) {
        const agc_struct *st = agc_as_struct(&vm, R[3]);
        assert(st->type == 0 && st->n == 2 && same_bits(st->fields[0], x) && same_bits(st->fields[1], y));
      } else if (c == 0) {
        assert(agc_as_enum(&vm, R[3]) == variants[0].shared);
      } else {
        const agc_enum *e = agc_as_enum(&vm, R[3]);
        assert(e->variant == 1 && e->n == 2 && same_bits(e->payload[0], x) && same_bits(e->payload[1], y));
      }
    }
  }
}

/* STRUCT_WITH copies the struct at R1 with the update's field set from R2 in compiled code. The copy charges its size
   and applies it, as the interpreter's case does: 4 fields (64 bytes) take one unit of the turn, and a turn that the
   charge ends leaves with YIELD after the result is written. A receiver that is not a struct of the update's type with
   its declared field count leaves with WRONG_TAG or FOREIGN_UPDATE, and an update past the program's table (hand-made
   code) leaves for the interpreter, R3 and the turn cost untouched. */
static AGC_JIT_CALLER void struct_updates(void) {
  agc_struct_def structs[2] = {{.count = 4}, {.count = 2}};
  uint32_t fields[1] = {2};
  agc_update_def updates[1] = {{.type = 0, .count = 1, .fields = fields}};
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_STRUCT_WITH, 3, 1, 0);
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  f.program.structs = structs;
  f.program.struct_count = 2;
  f.program.updates = updates;
  f.program.update_count = 1;
  agc_jit_code code = compile(&f);
  const agc_program *saved = vm.rt->program;
  vm.rt->program = &f.program;
  agc_struct *old = agc_new_struct(0, 4);
  for (int64_t k = 0; k < 4; k++) old->fields[k] = agc_int(k);
  agc_value any = agc_nil(), R[8] = {agc_nil(), agc_struct_value(old), agc_int(9), any};
  vm.task->turn_cost = 0;
  vm.turn_left = vm.batch = vm.next_stop = vm.stop_set = 1000;
  for (int pass = 0; pass < 2; pass++) {
    expect_exit(code(&vm, R, f.constants, 0), pass ? AGC_JIT_EXIT_YIELD : AGC_JIT_EXIT_RETURN, pass ? 0 : 1);
    const agc_struct *st = agc_as_struct(&vm, R[3]);
    assert(st != old && st->type == 0 && st->n == 4 && same_bits(st->fields[1], agc_int(1)));
    assert(same_bits(st->fields[2], agc_int(9)) && same_bits(old->fields[2], agc_int(2)));
    assert(vm.task->turn_cost == 0 && vm.yield == (pass == 1));
    if (!pass) assert(vm.turn_left == 999);
    vm.turn_left = 1;
    R[3] = any;
  }
  vm.yield = false;
  agc_value wrong[3] = {agc_int(5), agc_struct_value(agc_new_struct(1, 2)), agc_struct_value(agc_new_struct(0, 2))};
  for (size_t k = 0; k < 3; k++) {
    R[1] = wrong[k];
    expect_exit(code(&vm, R, f.constants, 0), k ? AGC_STATUS_FOREIGN_UPDATE : AGC_STATUS_WRONG_TAG, 0);
    assert(same_bits(R[3], any) && vm.task->turn_cost == 0);
  }
  f.program.update_count = 0;
  R[1] = agc_struct_value(old);
  expect_exit(compile(&f)(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
  assert(same_bits(R[3], any));
  vm.rt->program = saved;
  vm.next_stop = 1000;
}

/* Several schedulers ask for the code of one function at once (`make vm-tsan` runs this): one claims it and compiles
   it, and the others get NULL (they interpret it meanwhile) or the one copy that was published; no second copy takes
   code memory. The barrier lets them start together, so the losing side of the claim runs. */
#define RACERS 4
static agc_jit *race_jit;
static agc_jit_code race_code[RACERS];
static uv_barrier_t race_start;
static bool race_apart; /* each scheduler asks for a function of its own */

static void race_one(void *arg) {
  assert(agc_gc_thread_enter());
  uv_barrier_wait(&race_start);
  uint32_t k = (uint32_t)(uintptr_t)arg;
  race_code[k] = agc_jit_code_of(race_jit, race_apart ? k + 1 : 0, 0);
  agc_gc_thread_leave();
}

static void race(void) {
  uv_thread_t threads[RACERS];
  assert(uv_barrier_init(&race_start, RACERS) == 0);
  for (uintptr_t k = 0; k < RACERS; k++) assert(uv_thread_create(&threads[k], race_one, (void *)k) == 0);
  for (size_t k = 0; k < RACERS; k++) assert(uv_thread_join(&threads[k]) == 0);
  uv_barrier_destroy(&race_start);
}

static void compile_race(void) {
  static const agc_trace quiet = {0};
  one_function f;
  sum_loop(&f);
  program_of(&f);
  race_jit = start_jit(&f.program, AGC_JIT_ALWAYS, &quiet);
  race();
  agc_jit_code code = agc_jit_code_of(race_jit, 0, 0);
  assert(code);
  for (size_t k = 0; k < RACERS; k++) assert(!race_code[k] || race_code[k] == code);
  assert(atomic_load(&race_jit->used) == agc_jit_mem_page());
}

/* The first compiles of a program at once, each of another function: every scheduler finds that the program may read
   leftovers, as the search does not finish. AsmJit compiles one large function at a time: a scheduler that comes
   meanwhile gets no code, and a later entry compiles it. */
static void compile_race_apart(void) {
  static const agc_trace quiet = {0};
  enum { LARGE = 1200 };
  for (uint32_t moves = 2; moves <= LARGE; moves += LARGE - 2) {
    agc_function fns[1 + RACERS] = {too_wide_to_search()};
    for (uint32_t k = 1; k <= RACERS; k++) {
      fns[k] = (agc_function){.name = agc_make_string("moves", 5, 5), .registers = 2, .params = 1, .count = moves + 1};
      fns[k].code = agc_alloc_atomic((moves + 1) * sizeof(agc_instr));
      fns[k].spans = agc_alloc((moves + 1) * sizeof(uint32_t));
      for (uint32_t pc = 0; pc < moves; pc++) fns[k].code[pc] = (agc_instr){AGC_OP_MOVE, 1, 0, 0};
      fns[k].code[moves] = (agc_instr){AGC_OP_RETURN, 1, 0, 0};
    }
    agc_program program = {.functions = fns, .function_count = 1 + RACERS};
    race_jit = start_jit(&program, AGC_JIT_ALWAYS, &quiet);
    race_apart = true;
    race();
    race_apart = false;
    for (uint32_t k = 1; k <= RACERS; k++) assert(race_code[k - 1] || (with_asmjit && moves == LARGE));
    for (uint32_t k = 1; k <= RACERS; k++) assert(agc_jit_code_of(race_jit, k, 0));
    assert(!with_asmjit || atomic_load(&race_jit->asmjit_program) & AGC_ASMJIT_LEFTOVERS);
  }
}

/* A function whose code crosses AGC_JIT_CODE_CAP inside the 32-bit offset of a jump fails, and nothing is written
   past the buffer: not the offset's patch, not the exit stubs, not the entry table (an overflow fails under
   SANITIZE=1). MOVE is 32 bytes and the jump 5, so the moves leave the jump's opcode at CAP - 3. */
static void cap_inside_an_offset(void) {
  agc_emitter e;
  agc_emit_begin(&e, 2);
  agc_emit_label(&e, 0);
  agc_emit_step(&e, 1, 0);
  agc_emit_label(&e, 1);
  size_t opcode_at = AGC_JIT_CODE_CAP - 3;
  while ((opcode_at - e.len) % 5) agc_emit_move(&e, 1, 2);
  while (opcode_at - e.len >= (size_t)5 * 32)
    for (int k = 0; k < 5; k++) agc_emit_move(&e, 1, 2);
  while (e.len < opcode_at) agc_emit_exit(&e, AGC_JIT_EXIT_INTERPRET, 1);
  assert(e.len == opcode_at && !e.failed && e.cap == AGC_JIT_CODE_CAP);
  agc_emit_jump(&e, 0);
  assert(e.failed && e.len <= e.cap);
  agc_emit_exit(&e, AGC_JIT_EXIT_INTERPRET, 1);
  assert(agc_emit_end(&e) == 0 && e.len <= e.cap);
}

/* The values that Test.record saw, in order. */
static agc_value recorded[8];
static size_t record_count;

static agc_value record(agc_vm *v, agc_value *args, uint32_t span) {
  (void)v;
  (void)span;
  if (record_count < sizeof recorded / sizeof recorded[0]) recorded[record_count++] = args[0];
  return args[0];
}

/* Three passes of an inner loop that calls nothing, in FN: with one, AsmJit's code keeps the steps in a machine register
   (`counted`), also across the block calls outside the loop. */
static void emit_plain_loop(agc_function *fn) {
  agc_test_emit(fn, MAX_CODE, AGC_OP_CONST, 10, 1, 1);
  agc_test_emit(fn, MAX_CODE, AGC_OP_CONST, 11, 4, 1);
  agc_test_emit(fn, MAX_CODE, AGC_OP_CONST, 12, 5, 1);
  uint32_t start = fn->count;
  agc_test_emit(fn, MAX_CODE, AGC_OP_STEP, 1, 0, 1);
  agc_test_emit(fn, MAX_CODE, AGC_OP_ADD_I, 10, 10 | (11u << 16), 1);
  agc_test_emit(fn, MAX_CODE, AGC_OP_LT_I, 13, 10 | (12u << 16), 1);
  agc_test_emit(fn, MAX_CODE, AGC_OP_JUMP_IF_TRUE, 13, start, 1);
}

/* LOOP_IN: 1 for a plain loop before the block calls of main, 2 for one in each block, 3 for both. */
static void block_program_of(block_program *b, int loop_in) {
  static const agc_builtin record_row = {"Test.record", 1, record, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false};
  memset(b, 0, sizeof *b);
  b->builtins[0] = agc_find_builtin((const uint8_t *)"List.reduce", 11, 3);
  b->builtins[1] = agc_find_builtin((const uint8_t *)"List.map", 8, 2);
  b->builtins[2] = &record_row;
  assert(b->builtins[0] && b->builtins[1]);
  agc_test_program(&b->program, &b->source, b->span_table, 16, b->constants, b->builtins, 3, b->fns, 3,
                   &b->code[0][0], &b->spans[0][0], MAX_CODE, 0);
  agc_value items[BLOCK_ITEMS];
  for (int64_t k = 0; k < BLOCK_ITEMS; k++) items[k] = agc_int(k + 1);
  agc_fn *add = agc_new_fn(1, 0), *shift = agc_new_fn(2, 1);
  shift->captured[0] = agc_int(100);
  b->constants[0] = agc_list_value(agc_list_from_array(items, BLOCK_ITEMS));
  b->constants[1] = agc_int(0);
  b->constants[2] = agc_fn_value(add);
  b->constants[3] = agc_fn_value(shift);
  b->constants[4] = agc_int(1);
  b->constants[5] = agc_int(3);
  b->program.constant_count = 6;
  b->fns[1].params = 2;
  b->fns[2].captures = 1;
  agc_function *main_fn = &b->fns[0];
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_STEP, 1, 0, 1);
  if (loop_in & 1) emit_plain_loop(main_fn);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 1, 0, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 2, 1, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 3, 2, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CALL_BUILTIN, 1, 0, 2);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CALL_BUILTIN, 1, 2, 3);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 4, 0, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 5, 3, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CALL_BUILTIN, 4, 1, 4);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CALL_BUILTIN, 4, 2, 5);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_RETURN, 4, 0, 1);
  for (uint32_t f = 1; f < 3; f++) {
    agc_test_emit(&b->fns[f], MAX_CODE, AGC_OP_STEP, 1, 0, 6);
    if (loop_in & 2) emit_plain_loop(&b->fns[f]);
    agc_test_emit(&b->fns[f], MAX_CODE, AGC_OP_ADD_I, 0, 0 | (1u << 16), 6); /* R0 = R0 + R1 */
    agc_test_emit(&b->fns[f], MAX_CODE, AGC_OP_RETURN, 0, 0, 6);
  }
}

/* The JIT of the last run with one. */
static agc_jit *run_jit;

/* A start in the middle: the builtin Test.enter pushes a frame of function 1 at PC with REGS, and ends the turn, so that
   the run comes back to that frame as after any turn. */
static start_point start;
static agc_value enter(agc_vm *v, agc_value *args, uint32_t span) {
  (void)args;
  agc_task *t = v->task;
  uint32_t base = t->frames[t->frame_count - 1].base + 1, params = v->rt->program->functions[1].params;
  agc_task_call(v, t, agc_fn_value(agc_new_fn(1, 0)), base, start.regs, params, base, span);
  t->frames[t->frame_count - 1].pc = start.pc;
  memcpy(t->regs + base, start.regs, sizeof start.regs);
  v->yield = true;
  return agc_nil();
}

/* The JIT that run_program goes on with, when it is set: its code is for the same program. */
static agc_jit *ready_jit;

/* One run of P with at most MAX_STEPS steps, with no JIT or with `always` (its trace on, so it counts
   the transitions and turns in COUNTS[0] and [1]): the outcome, and the steps left in *LEFT. */
static agc_outcome run_program(const agc_program *p, bool jit, int64_t max_steps, int64_t *left, uint64_t counts[2]) {
  static FILE *quiet;
  if (!quiet) quiet = tmpfile(); /* not /dev/null: Windows has none */
  assert(quiet);
  record_count = 0;
  agc_vm run;
  agc_vm_init(&run, p, stdout, quiet, max_steps);
  agc_jit *j = NULL;
  if (jit) {
    static agc_trace counting = {.mask = AGC_TRACE_JIT, .fd = -1};
    j = ready_jit ? ready_jit : start_jit(p, AGC_JIT_ALWAYS, &counting);
    assert(j);
    run.rt->jit = run_jit = j;
  }
  agc_outcome outcome = agc_vm_run(&run);
  *left = atomic_load(&run.rt->steps_left);
  counts[0] = j ? atomic_load(&j->transitions) : 0;
  counts[1] = j ? atomic_load(&j->turns) : 0;
  return outcome;
}

/* A compiled block that returns to its block call while items are left starts over in place
   (agc_jit_block_return): the frame keeps its slot and gets the next arguments and its captures, the step and turn
   cost of each call are charged as the interpreter charges them, and the turns that end inside the call end where
   the interpreter's do. Only the last item of each call, and main's RETURN, take the RETURN exit. Step limits that
   stop inside the calls stop both tiers at the same step. */
static AGC_JIT_CALLER void block_calls_with(int loop_in) {
  static block_program b;
  block_program_of(&b, loop_in);
  int64_t left_off, left_jit;
  uint64_t counts[2];
  agc_outcome off = run_program(&b.program, false, 1000000, &left_off, counts);
  assert(off.kind == AGC_DONE && record_count == 2);
  agc_value sum = recorded[0], list = recorded[1];
  assert(same_bits(sum, agc_int(BLOCK_ITEMS * (BLOCK_ITEMS + 1) / 2)));
  agc_outcome on = run_program(&b.program, true, 1000000, &left_jit, counts);
  assert(on.kind == AGC_DONE && record_count == 2 && left_jit == left_off);
  assert(same_bits(recorded[0], sum) && agc_equal(&vm, recorded[1], list, 0));
  const agc_list *shifted = agc_as_list(&vm, recorded[1]);
  assert(agc_list_len(shifted) == BLOCK_ITEMS && same_bits(agc_list_get(shifted, 0), agc_int(101)) &&
         same_bits(agc_list_get(shifted, BLOCK_ITEMS - 1), agc_int(BLOCK_ITEMS + 100)));
  /* Each call of a block takes a step and a turn cost: 2000 calls end turns of 2000 steps inside them. */
  assert(counts[0] == TRACE_COUNT(3) && (counts[1] >= 3 || !AGC_TRACE_BUILD));
  /* The calls take about 1000000 - left_off steps; the limits stop inside the reduce and the map. */
  int64_t used = 1000000 - left_off;
  for (int64_t limit = used / 7; limit < used; limit += used / 7) {
    agc_outcome a = run_program(&b.program, false, limit, &left_off, counts);
    agc_outcome c = run_program(&b.program, true, limit, &left_jit, counts);
    assert(a.kind == AGC_FAILED && c.kind == a.kind && strcmp(a.code, "RUNTIME-STEP-LIMIT") == 0);
    assert(strcmp(c.code, a.code) == 0 && c.span == a.span && left_jit == left_off);
  }
}
static void block_calls_in_place(void) {
  for (int loop_in = 0; loop_in < 4; loop_in++) block_calls_with(loop_in);
}

#if defined(__aarch64__)
/* How many times the code of function 0 of PROGRAM synchronizes the fetch, when no seal does it for all cores. */
static uint32_t isbs(const agc_program *program) {
  static const agc_trace quiet = {0};
  agc_jit *jit = start_jit(program, AGC_JIT_ALWAYS, &quiet);
  agc_jit_use_sync(jit, not_registered, count_sync);
  const uint8_t *at = (const uint8_t *)(uintptr_t)agc_jit_code_of(jit, 0, 0);
  uint32_t count = 0;
  assert(at);
  for (size_t k = 0; k < atomic_load(&jit->used); k += 4) {
    uint32_t word;
    memcpy(&word, at + k, 4);
    count += word == 0xD5033FDFu;
  }
  return count;
}
/* AsmJit's code synchronizes the fetch before each call of generated code: that of a CALL, a CALL_VALUE or a block, and
   for each of them the call of what a TAILED answer gives. */
static void every_call_synchronizes(void) {
  static agc_instr call[] = {{AGC_OP_CALL, 2, 0, 0}, {AGC_OP_RETURN, 2, 0, 0}};
  static agc_instr call_value[] = {{AGC_OP_CALL_VALUE, 2, 1, 0}, {AGC_OP_RETURN, 2, 0, 0}};
  static uint32_t spans[2];
  static block_program blocks;
  if (!with_asmjit) return;
  agc_function f = {.name = agc_make_string("f", 1, 1), .registers = 4, .code = call, .spans = spans, .count = 2};
  agc_program program = {.functions = &f, .function_count = 1};
  assert(isbs(&program) == 2);
  f.code = call_value;
  assert(isbs(&program) == 2);
  block_program_of(&blocks, 0); /* main calls List.reduce and List.map */
  assert(isbs(&blocks.program) == 4);
}
#endif

static void wide_emit(agc_function *fn, agc_opcode op, uint32_t a, uint32_t b, uint32_t c) {
  agc_test_emit(fn, WIDE_CODE, op, a, b | c << 16, 1);
}
static void wide_program_of(wide_program *w) {
  static const agc_builtin record_row = {"Test.record", 1, record, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false};
  static const agc_builtin enter_row = {"Test.enter", 0, enter, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false};
  memset(w, 0, sizeof *w);
  w->builtins[0] = &record_row;
  w->builtins[1] = &enter_row;
  w->builtins[2] = agc_find_builtin((const uint8_t *)"Float.to_float32", 16, 1);
  assert(w->builtins[2]);
  agc_test_program(&w->program, &w->source, w->span_table, 64, w->constants, w->builtins, 3, w->fns, 4, &w->code[0][0],
                   &w->spans[0][0], WIDE_CODE, 0);
  for (int k = 0; k < 4; k++) w->fns[k].registers = WIDE_REGISTERS;
  static const char *const field[] = {"x"};
  w->structs[0] = (agc_struct_def){.name = agc_make_string("S", 1, 1), .count = 1, .fields = agc_test_field_names(field, 1)};
  w->updates[0] = (agc_update_def){.type = 0, .count = 1, .fields = w->fields};
  w->program.structs = w->structs;
  w->program.updates = w->updates;
  w->program.struct_count = w->program.update_count = 1;
  agc_function *start_at = &w->fns[3];
  start_at->params = 0;
  start_at->registers = 2 * WIDE_REGISTERS;
  wide_emit(start_at, AGC_OP_STEP, 1, 0, 0);
  wide_emit(start_at, AGC_OP_CONST, 1, 0, 0);
  wide_emit(start_at, AGC_OP_CALL_BUILTIN, 2 * WIDE_REGISTERS - 1, 1, 0);
  wide_emit(start_at, AGC_OP_CALL_BUILTIN, 1, 0, 0);
  wide_emit(start_at, AGC_OP_RETURN, 1, 0, 0);
}

/* The same number, or objects of one type: each run makes its own. */
static bool alike(agc_value a, agc_value b) {
  return same_bits(a, b) || (a.tag == b.tag && a.tag != AGC_T_INT && a.tag != AGC_T_FLOAT && a.tag != AGC_T_BOOL);
}

/* P ends the same way in both tiers, with the same steps left of LIMIT and the same values given to Test.record, and
   every function that ran has code. */
static agc_outcome same_within(const agc_program *p, int64_t limit) {
  int64_t left_off, left_jit;
  uint64_t counts[2];
  agc_outcome off = run_program(p, false, limit, &left_off, counts);
  agc_value seen[8];
  size_t n = record_count;
  memcpy(seen, recorded, sizeof seen);
  agc_outcome on = run_program(p, true, limit, &left_jit, counts);
  assert(on.kind == off.kind && left_jit == left_off && record_count == n);
  if (off.kind == AGC_FAILED) assert(strcmp(on.code, off.code) == 0 && on.span == off.span);
  for (size_t k = 0; k < n && k < 8; k++) assert(alike(recorded[k], seen[k]));
  for (uint32_t k = 0; k < p->function_count; k++) assert(!atomic_load(&run_jit->skip[k]));
  return off;
}
static agc_outcome same_in_both(const agc_program *p) { return same_within(p, 100000); }

/* AsmJit's code takes a parameter for an Int when a later instruction needs one. A copy of it in a register without a
   slot (more than 64 registers, and no instruction on numbers names R3) must not carry that guess past an entry: F of
   a String fails at its ADD_I, and F of an Int gives twice the Int. */
static void copies_of_a_guess(void) {
  static wide_program w;
  for (int text = 0; text < 2; text++) {
    wide_program_of(&w);
    w.constants[0] = text ? agc_string_value(agc_make_string("text", 4, 4)) : agc_int(21);
    w.constants[1] = agc_bool(false);
    w.program.constant_count = 2;
    agc_function *main_fn = &w.fns[0], *f = &w.fns[1], *g = &w.fns[2];
    wide_emit(main_fn, AGC_OP_STEP, 1, 0, 0);
    wide_emit(main_fn, AGC_OP_CONST, 1, 0, 0);
    wide_emit(main_fn, AGC_OP_CONST, 2, 1, 0);
    wide_emit(main_fn, AGC_OP_CALL, 1, 1, 0);
    wide_emit(main_fn, AGC_OP_CALL_BUILTIN, 1, 0, 0);
    wide_emit(main_fn, AGC_OP_RETURN, 1, 0, 0);
    f->params = 2;
    wide_emit(f, AGC_OP_STEP, 1, 0, 0);
    wide_emit(f, AGC_OP_MOVE, 3, 0, 0);
    wide_emit(f, AGC_OP_JUMP_IF_TRUE, 1, 7, 0);
    wide_emit(f, AGC_OP_CALL, 64, 2, 0);
    wide_emit(f, AGC_OP_MOVE, 2, 3, 0);
    wide_emit(f, AGC_OP_ADD_I, 2, 2, 2);
    wide_emit(f, AGC_OP_RETURN, 2, 0, 0);
    wide_emit(f, AGC_OP_ADD_I, 2, 0, 0);
    wide_emit(f, AGC_OP_RETURN, 2, 0, 0);
    g->params = 0;
    wide_emit(g, AGC_OP_STEP, 1, 0, 0);
    wide_emit(g, AGC_OP_CONST, 0, 1, 0);
    wide_emit(g, AGC_OP_RETURN, 0, 0, 0);
    agc_outcome out = same_in_both(&w.program);
    assert(out.kind == (text ? AGC_FAILED : AGC_DONE) && (text || same_bits(recorded[0], agc_int(42))));
  }
}

/* main calls F with constant 0 and gives Test.record the result. */
static void wide_main(wide_program *w) {
  wide_emit(&w->fns[0], AGC_OP_STEP, 1, 0, 0);
  wide_emit(&w->fns[0], AGC_OP_CONST, 1, 0, 0);
  wide_emit(&w->fns[0], AGC_OP_CALL, 1, 1, 0);
  wide_emit(&w->fns[0], AGC_OP_CALL_BUILTIN, 1, 0, 0);
  wide_emit(&w->fns[0], AGC_OP_RETURN, 1, 0, 0);
  wide_emit(&w->fns[2], AGC_OP_RETURN, 0, 0, 0);
}

/* R2 is a String or an Int where two paths meet, and is moved onto itself before the ADD_I that needs an Int. */
static void move_onto_itself(void) {
  static wide_program w;
  for (int whole = 0; whole < 2; whole++) {
    wide_program_of(&w);
    w.constants[0] = agc_bool(whole);
    w.constants[1] = agc_string_value(agc_make_string("text", 4, 4));
    w.constants[2] = agc_int(21);
    w.program.constant_count = 3;
    wide_main(&w);
    agc_function *f = &w.fns[1];
    wide_emit(f, AGC_OP_STEP, 1, 0, 0);
    wide_emit(f, AGC_OP_JUMP_IF_TRUE, 0, 4, 0);
    wide_emit(f, AGC_OP_CONST, 2, 1, 0);
    wide_emit(f, AGC_OP_JUMP, 0, 5, 0);
    wide_emit(f, AGC_OP_CONST, 2, 2, 0);
    wide_emit(f, AGC_OP_MOVE, 2, 2, 0);
    wide_emit(f, AGC_OP_ADD_I, 2, 2, 2);
    wide_emit(f, AGC_OP_RETURN, 2, 0, 0);
    agc_outcome out = same_in_both(&w.program);
    assert(out.kind == (whole ? AGC_DONE : AGC_FAILED) && (!whole || same_bits(recorded[0], agc_int(42))));
  }
}

/* A Float stays in its machine register across a STRUCT_WITH of a lower register, and is then compared with a field,
   whose tag is not known. */
static void float_across_an_update(void) {
  static wide_program w;
  wide_program_of(&w);
  w.constants[0] = agc_float(1.5);
  w.constants[1] = agc_float(3.0);
  w.program.constant_count = 2;
  w.program.builtin_count = 2; /* without Float32s */
  wide_main(&w);
  agc_function *f = &w.fns[1];
  wide_emit(f, AGC_OP_STEP, 1, 0, 0);
  wide_emit(f, AGC_OP_STRUCT, 2, 0, 0);
  wide_emit(f, AGC_OP_CONST, 3, 1, 0);
  wide_emit(f, AGC_OP_ADD_F, 5, 0, 0);
  wide_emit(f, AGC_OP_STRUCT_WITH, 2, 2, 0);
  wide_emit(f, AGC_OP_FIELD, 3, 2, 0);
  wide_emit(f, AGC_OP_EQ, 4, 5, 3);
  wide_emit(f, AGC_OP_RETURN, 4, 0, 0);
  assert(same_in_both(&w.program).kind == AGC_DONE && same_bits(recorded[0], agc_bool(true)));
}

/* Random small functions, whose registers often coincide, against the interpreter: result, error, its place and the
   steps left. Half of them have more registers than AsmJit's code tracks. */
static uint32_t random_state;
static uint32_t below(uint32_t n) {
  random_state ^= random_state << 13;
  random_state ^= random_state >> 17;
  random_state ^= random_state << 5;
  return random_state % n;
}
/* Two functions of three are calm: constants and instructions are mostly those of small Ints, so that they get far
   before a tag is wrong. */
static bool calm;
static uint32_t any_constant(uint32_t constants) { return below(calm ? 30 : 3) ? below(4) : below(constants); }
static void random_function(agc_function *f, uint32_t constants, bool wide) {
  static const agc_opcode ops[] = {
    AGC_OP_MOVE,  AGC_OP_MOVE,  AGC_OP_MOVE,  AGC_OP_MOVE,  AGC_OP_ADD_I, AGC_OP_ADD_I,    AGC_OP_SUB_I,
    AGC_OP_MUL_I, AGC_OP_DIV_I, AGC_OP_MOD_I, AGC_OP_NEG_I, AGC_OP_LT_I,  AGC_OP_LE_I,     AGC_OP_ADD_F,
    AGC_OP_ADD_F, AGC_OP_MUL_F, AGC_OP_DIV_F, AGC_OP_NEG_F, AGC_OP_LT_F,  AGC_OP_EQ,       AGC_OP_EQ,
    AGC_OP_NE,    AGC_OP_NOT,   AGC_OP_SAME,  AGC_OP_TO_TEXT, AGC_OP_LIST_LEN, AGC_OP_LIST_GET, AGC_OP_LIST_GET};
  static const uint32_t low[] = {0, 1, 2, 3, 4, 5}, high[] = {0, 1, 2, 70, 71, 72};
  const uint32_t *names = wide ? high : low;
  uint32_t length = f->count + 14 + below(24), steps[WIDE_CODE], step_count = 1;
  steps[0] = 0;
  wide_emit(f, AGC_OP_STEP, 1, 0, 0);
  for (uint32_t k = 3; wide && k < 67; k++) wide_emit(f, AGC_OP_CONST, k, 0, 0);
  for (uint32_t k = 3; wide && k < 67; k++) wide_emit(f, AGC_OP_ADD_I, k, k, k);
  length += f->count;
  for (uint32_t k = f->params; k < 6; k++)
    if (below(8)) wide_emit(f, AGC_OP_CONST, names[k], any_constant(constants), 0);
  while (f->count < length) {
    uint32_t pc = f->count, a = names[below(6)], b = names[below(6)], c = names[below(6)], kind = below(20);
    if (kind == 11 && calm && below(4)) kind = 12;
    if (kind < 3) {
      steps[step_count++] = pc;
      wide_emit(f, AGC_OP_STEP, 1, 0, 0);
    } else if (kind < 6) {
      wide_emit(f, AGC_OP_CONST, a, any_constant(constants), 0);
    } else if (kind < 10) {
      if (kind > 6 && below(4)) {
        wide_emit(f, below(2) ? AGC_OP_LT_I : AGC_OP_EQ, a, b, c);
        if (++pc >= length) break;
      }
      uint32_t to = below(3) ? pc + 1 + below(length - pc) : steps[below(step_count)];
      wide_emit(f, kind == 6 ? AGC_OP_JUMP : kind < 9 ? AGC_OP_JUMP_IF_TRUE : AGC_OP_JUMP_IF_FALSE, a, to, 0);
    } else if (kind == 10) {
      wide_emit(f, AGC_OP_CALL, a, 2, 0);
    } else if (kind == 11) {
      static const agc_opcode objects[] = {AGC_OP_STRUCT, AGC_OP_STRUCT_WITH, AGC_OP_FIELD,        AGC_OP_LIST,
                                           AGC_OP_TRY,    AGC_OP_IS_OK,       AGC_OP_RESULT_VALUE, AGC_OP_CALL_VALUE,
                                           AGC_OP_TAIL_CALL};
      agc_opcode op = objects[below(9)];
      if (op == AGC_OP_CALL_VALUE) {
        wide_emit(f, AGC_OP_CONST, a, constants - 1, 0); /* the function 2 */
        b = 1;
        if (++pc >= length) break;
      } else if (op == AGC_OP_TAIL_CALL) {
        b = 2;
      }
      wide_emit(f, op, a, b, op == AGC_OP_LIST ? below(3) : 0);
    } else {
      uint32_t op = below(calm ? 20 : 3) ? below(11) : below(sizeof ops / sizeof ops[0]);
      wide_emit(f, ops[op], a, b, c);
    }
  }
  wide_emit(f, AGC_OP_RETURN, names[below(6)], 0, 0);
  for (uint32_t pc = 0; pc < f->count; pc++) f->spans[pc] = pc < 63 ? pc : 63;
}
static uint32_t random_program(wide_program *w, uint32_t seed) {
  random_state = seed * 2654435761u;
  for (int k = 0; k < 8; k++) below(2);
  wide_program_of(w);
  agc_value items[3] = {agc_int(4), agc_int(5), agc_int(6)}, mixed[2] = {agc_float(0.5), agc_nil()};
  const agc_value values[] = {agc_int(3), agc_int(1), agc_int(-1), agc_int(8), agc_int(0), agc_int(INT64_MIN), agc_float(2.5),
                              agc_float(-0.0), agc_bool(true), agc_bool(false), agc_nil(),
                              agc_string_value(agc_make_string("text", 4, 4)),
                              agc_list_value(agc_list_from_array(items, 3)),
                              agc_list_value(agc_list_from_array(mixed, 2)), agc_result_value(true, agc_int(7)),
                              agc_result_value(false, agc_nil()), agc_fn_value(agc_new_fn(2, 0))};
  uint32_t constants = sizeof values / sizeof values[0];
  memcpy(w->constants, values, sizeof values);
  w->program.constant_count = constants;
  w->program.builtin_count = 2 + below(2); /* without and with Float32s */
  agc_function *main_fn = &w->fns[0], *f = &w->fns[1];
  f->params = (uint16_t)below(4);
  calm = below(3);
  wide_emit(main_fn, AGC_OP_STEP, 1, 0, 0);
  for (uint32_t call = 0; call < 2; call++) {
    for (uint32_t k = 0; k < f->params; k++) wide_emit(main_fn, AGC_OP_CONST, 1 + k, any_constant(constants), 0);
    wide_emit(main_fn, AGC_OP_CALL, 1, 1, 0);
    wide_emit(main_fn, AGC_OP_CALL_BUILTIN, 1, 0, 0);
  }
  wide_emit(main_fn, AGC_OP_RETURN, 1, 0, 0);
  random_function(f, constants, below(2));
  wide_emit(&w->fns[2], AGC_OP_MOVE, 1, 0, 0);
  wide_emit(&w->fns[2], AGC_OP_RETURN, 1, 0, 0);
  return constants;
}
static void random_functions(void) {
  static wide_program w;
  uint32_t done = 0;
  for (uint32_t round = 1; round <= 2500; round++) {
    random_program(&w, round);
    done += same_within(&w.program, 3 + below(120)).kind == AGC_DONE;
  }
  assert(done > 150);
}

/* Whether function 1 of the last run is AsmJit's code of the second try for arm64: its jumps with a condition go over a
   `b` to a place that they do not reach. */
static bool written_far(void) {
  const uint8_t *code = (const uint8_t *)(uintptr_t)atomic_load(&run_jit->code[1]);
  uint32_t jumps = 0;
  if (!code || atomic_load(&run_jit->used) < 3 << 19) return false; /* 1.5 MiB, for a margin */
  if (X64) return true;
  for (size_t at = 0; at < 1 << 20; at += 4) {
    uint32_t words[2];
    memcpy(words, code + at, sizeof words);
    jumps += (words[0] & 0xFFFFFFF0u) == 0x54000040u && words[1] >> 26 == 5; /* b.cond +8; b */
  }
  return jumps > 1000;
}

/* Random functions behind so much code that their jumps to their exits pass the reach of a jump with a condition on
   arm64 (1 MiB), where AsmJit's code is then written with longer ones. The jump at 7 goes over that code, loops of
   additions of live Ints, each with an exit. The function also runs without that code, with short jumps: both end the
   same way with the same values, except at the step limit, as the long one takes a few steps more. */
static void random_functions_far_away(void) {
  enum { ENTRY = 8, LOOPS = 30, LOOP = 600, AWAY = ENTRY + LOOPS * LOOP };
  static agc_instr code[AWAY + WIDE_CODE];
  static uint32_t spans[AWAY + WIDE_CODE];
  static wide_program w;
  uint32_t same = 0;
  if (!with_asmjit || X64) return;
  for (uint32_t round = 1; round <= 24; round++) {
    random_program(&w, round + 2000000);
    agc_outcome alone = same_in_both(&w.program);
    agc_value seen[8];
    size_t n = record_count;
    memcpy(seen, recorded, sizeof seen);
    assert(atomic_load(&run_jit->used) < 1 << 20);
    agc_function *f = &w.fns[1];
    code[0] = (agc_instr){AGC_OP_STEP, 1, 0, 0};
    for (uint32_t k = 1; k < ENTRY - 1; k++) code[k] = (agc_instr){AGC_OP_CONST, (uint16_t)(9 + k), 0, 0};
    code[ENTRY - 2] = (agc_instr){AGC_OP_CONST, 9, 8, 0}; /* true */
    code[ENTRY - 1] = (agc_instr){AGC_OP_JUMP_IF_TRUE, 9, AWAY, 0};
    for (uint32_t k = ENTRY; k < AWAY; k++) {
      uint32_t at = (k - ENTRY) % LOOP;
      uint16_t r = (uint16_t)(10 + at % 5);
      code[k] = at == 0          ? (agc_instr){AGC_OP_STEP, 1, 0, 0}
                : at < LOOP - 1 ? (agc_instr){AGC_OP_ADD_I, r, r, r}
                                 : (agc_instr){AGC_OP_JUMP_IF_TRUE, 9, (uint16_t)(k - at), 0};
    }
    for (uint32_t k = 0; k < f->count; k++) {
      agc_instr t = f->code[k];
      if (t.op == AGC_OP_JUMP || t.op == AGC_OP_JUMP_IF_TRUE || t.op == AGC_OP_JUMP_IF_FALSE) t.b += AWAY;
      code[AWAY + k] = t;
      spans[AWAY + k] = f->spans[k];
    }
    f->code = code;
    f->spans = spans;
    f->count += AWAY;
    agc_outcome behind = same_in_both(&w.program);
    assert(written_far());
    if (alone.kind == AGC_FAILED && strcmp(alone.code, "RUNTIME-STEP-LIMIT") == 0) continue;
    assert(behind.kind == alone.kind && record_count == n);
    if (alone.kind == AGC_FAILED) assert(strcmp(behind.code, alone.code) == 0 && behind.span == alone.span);
    for (size_t k = 0; k < n && k < 8; k++) assert(alike(recorded[k], seen[k]));
    same++;
  }
  assert(same > 12);
}

/* The jumps of the second try still reach their places with more live numbers than there are machine registers. AsmJit
   takes the code from `late` on first, and its jump back fixes which numbers the first target has in registers. The
   code after the builtin, which only its entry stub reaches, comes later: with other numbers in registers, it falls
   into that target from an addition, which ends with a jump over a `b`. */
static void many_numbers_far_away(void) {
  enum { NUMBERS = 40, HALF = NUMBERS / 2, NO = 50, TARGETS = 300, BETWEEN = 10, SPACE = TARGETS * (BETWEEN + 5) + 200 };
  static agc_instr code[SPACE];
  static uint32_t spans[SPACE];
  static wide_program w;
  /* Not a leaf, so the code leaves for it. */
  static const agc_builtin row = {"Test.record", 1, record, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false};
  if (!with_asmjit || X64) return;
  wide_program_of(&w);
  w.builtins[1] = &row;
  w.constants[0] = agc_int(1);
  w.constants[1] = agc_bool(false);
  w.constants[2] = agc_int(0);
  w.program.constant_count = 3;
  wide_main(&w);
  agc_function *f = &w.fns[1];
  f->code = code;
  f->spans = spans;
  f->params = 0;
  uint32_t n = 0, adds = 0, first = 0;
  code[n++] = (agc_instr){AGC_OP_STEP, 1, 0, 0};
  for (uint32_t k = 0; k < NUMBERS; k++) { /* the first half are 2, the others 0 */
    uint16_t r = (uint16_t)k;
    code[n++] = (agc_instr){AGC_OP_CONST, r, r < HALF ? 0 : 2, 0};
    code[n++] = (agc_instr){AGC_OP_ADD_I, r, r, r};
  }
  code[n++] = (agc_instr){AGC_OP_CONST, NO, 1, 0};
  code[n++] = (agc_instr){AGC_OP_CONST, NO + 1, 0, 0};
  uint32_t late = n++;
  code[n++] = (agc_instr){AGC_OP_CALL_BUILTIN, NO + 1, 1, 0};
  for (uint32_t part = 0; part < 2; part++) {
    if (part) {
      code[late] = (agc_instr){AGC_OP_JUMP_IF_TRUE, NO, (uint16_t)n, 0};
      code[n++] = (agc_instr){AGC_OP_CALL_BUILTIN, NO + 1, 0, 0}; /* a call, after which few are in registers */
    } else {
      first = n + BETWEEN;
    }
    for (uint32_t t = 0; t < TARGETS; t++) {
      for (uint32_t k = 0; k < (part ? 3 : BETWEEN); k++, adds++) {
        uint16_t half = adds % 2 ? HALF : 0, to = (uint16_t)(half + adds * 7 % (HALF - 1) + 1);
        code[n++] = (agc_instr){AGC_OP_ADD_I, to, to, (uint16_t)(half + (half ? adds * 11 % HALF : 0))};
      }
      code[n++] = part ? (agc_instr){AGC_OP_JUMP_IF_TRUE, NO, (uint16_t)(first + t * (BETWEEN + 1)), 0}
                       : (agc_instr){AGC_OP_STEP, 1, 0, 0};
    }
  }
  for (uint32_t k = 1; k < NUMBERS; k++) code[n++] = (agc_instr){AGC_OP_ADD_I, 0, 0, (uint16_t)k};
  code[n++] = (agc_instr){AGC_OP_RETURN, 0, 0, 0};
  assert(n <= SPACE);
  f->count = n;
  assert(same_in_both(&w.program).kind == AGC_DONE && record_count == 3);
  assert(same_bits(recorded[2], agc_int(2 * HALF + adds)) && written_far());
}

/* The code of a random function started at each instruction, with any value in any register, goes on as the interpreter
   started there: an entry takes nothing for granted that only the code before it showed. Not for walk.c, whose code
   counts on the instructions of the same block, which no real run comes past without running them. */
static void random_entries(void) {
  if (!with_asmjit) return;
  static const agc_trace counting = {.mask = AGC_TRACE_JIT, .fd = -1};
  static wide_program w;
  uint32_t starts = 0, past = 0, done = 0;
  for (uint32_t round = 1; round <= 150; round++) {
    uint32_t constants = random_program(&w, round + 1000000);
    w.program.entry = 3;
    ready_jit = start_jit(&w.program, AGC_JIT_ALWAYS, &counting);
    for (start.pc = 0; start.pc < w.fns[1].count; start.pc++) {
      /* Three of four starts have Ints but for a few registers, which more stubs take. */
      bool ints = below(4);
      for (uint32_t k = 0; k < WIDE_REGISTERS; k++)
        start.regs[k] = w.constants[ints ? below(6) : any_constant(constants)];
      for (uint32_t k = ints ? below(3) : 0; k; k--) start.regs[below(8)] = w.constants[any_constant(constants)];
      if (!ints) start.regs[below(6)] = agc_struct_value(agc_new_struct(0, 1));
      starts++;
      /* A stub that answers `missed` counts an exit at the instruction itself. */
      _Atomic uint64_t *exits = &ready_jit->exits[w.fns[1].code[start.pc].op];
      uint64_t before = atomic_load(exits);
      done += same_within(&w.program, 3 + below(60)).kind == AGC_DONE;
      assert(atomic_load(&ready_jit->code[1]));
      past += atomic_load(exits) == before;
    }
    ready_jit = NULL;
  }
  assert(starts > 5000 && past > 400 && done > 300); /* most instructions have no entry */
}

/* A function whose lives take more passes than find_lives gives them (forty blocks that jump one back each), which had
   guessed a Bool for R0 where a later path needs an Int. The interpreter runs the path that the compiled code gave up,
   with an Int in R5, and comes back after the call at 131, where the paths of compiled code all have a struct in R5. */
static void entry_of_a_path_given_up(void) {
  static wide_program w;
  enum { BLOCKS = 40, JOIN = 131 };
  wide_program_of(&w);
  const agc_value values[] = {agc_int(7), agc_bool(false), agc_bool(true), agc_nil(), agc_int(0x4141414141414140)};
  memcpy(w.constants, values, sizeof values);
  w.program.constant_count = 5;
  agc_function *main_fn = &w.fns[0], *f = &w.fns[1], *g = &w.fns[2];
  wide_emit(main_fn, AGC_OP_STEP, 1, 0, 0);
  for (uint32_t k = 0; k < 3; k++) wide_emit(main_fn, AGC_OP_CONST, 1 + k, k ? 1 : 0, 0);
  wide_emit(main_fn, AGC_OP_CALL, 1, 1, 0);
  wide_emit(main_fn, AGC_OP_CALL_BUILTIN, 1, 0, 0);
  wide_emit(main_fn, AGC_OP_RETURN, 1, 0, 0);
  g->params = 0;
  wide_emit(g, AGC_OP_CONST, 0, 3, 0);
  wide_emit(g, AGC_OP_RETURN, 0, 0, 0);
  f->params = 3;
  f->registers = 8;
  wide_emit(f, AGC_OP_STEP, 1, 0, 0);
  wide_emit(f, AGC_OP_JUMP_IF_TRUE, 1, 4, 0);
  wide_emit(f, AGC_OP_JUMP_IF_TRUE, 2, JOIN + 3, 0);
  wide_emit(f, AGC_OP_JUMP, 0, JOIN - 2, 0);
  wide_emit(f, AGC_OP_CONST, 0, 2, 0);
  for (uint32_t k = 1; k <= BLOCKS; k++) wide_emit(f, AGC_OP_JUMP_IF_TRUE, 2, k == 1 ? 48 : 53 + 2 * (k - 2), 0);
  wide_emit(f, AGC_OP_CONST, 0, 3, 0);
  wide_emit(f, AGC_OP_STRUCT, 5, 1, 0);
  wide_emit(f, AGC_OP_JUMP, 0, JOIN, 0);
  wide_emit(f, AGC_OP_STEP, 1, 0, 0);
  wide_emit(f, AGC_OP_ADD_I, 4, 0, 0);
  wide_emit(f, AGC_OP_CONST, 0, 3, 0);
  wide_emit(f, AGC_OP_CONST, 5, 4, 0);
  wide_emit(f, AGC_OP_JUMP, 0, JOIN, 0);
  for (uint32_t k = 2; k <= BLOCKS; k++) {
    wide_emit(f, AGC_OP_STEP, 1, 0, 0);
    wide_emit(f, AGC_OP_JUMP, 0, k == 2 ? 48 : 53 + 2 * (k - 3), 0);
  }
  assert(f->count == JOIN);
  wide_emit(f, AGC_OP_CALL, 6, 2, 0);
  wide_emit(f, AGC_OP_FIELD, 4, 5, 0);
  wide_emit(f, AGC_OP_RETURN, 4, 0, 0);
  wide_emit(f, AGC_OP_NOT, 4, 0, 0);
  wide_emit(f, AGC_OP_RETURN, 4, 0, 0);
  if (with_asmjit) traced(&w.program, 1, " passes=lives");
  assert(same_in_both(&w.program).kind == AGC_FAILED);
}

/* Float32s that a builtin makes, in registers without a slot: 64 others have more work on numbers. The sums are
   Float32s after an entry too. */
static void float32_in_wide_functions(void) {
  static wide_program w;
  wide_program_of(&w);
  w.constants[0] = agc_float(0.1);
  w.constants[1] = agc_int(0);
  w.program.constant_count = 2;
  agc_function *f = &w.fns[0];
  wide_emit(f, AGC_OP_STEP, 1, 0, 0);
  wide_emit(f, AGC_OP_CONST, 0, 0, 0);
  wide_emit(f, AGC_OP_CALL_BUILTIN, 0, 2, 0);
  for (uint32_t k = 1; k <= 64; k++) wide_emit(f, AGC_OP_CONST, k, 1, 0);
  for (uint32_t k = 1; k <= 64; k++) wide_emit(f, AGC_OP_ADD_I, k, k, k);
  for (uint32_t k = 1; k <= 64; k++) wide_emit(f, AGC_OP_ADD_I, k, k, k);
  wide_emit(f, AGC_OP_ADD_F, 70, 0, 0);
  wide_emit(f, AGC_OP_STEP, 1, 0, 0);
  wide_emit(f, AGC_OP_ADD_F, 71, 70, 70);
  wide_emit(f, AGC_OP_MOVE, 72, 71, 0);
  wide_emit(f, AGC_OP_CALL_BUILTIN, 72, 0, 0);
  wide_emit(f, AGC_OP_RETURN, 71, 0, 0);
  wide_emit(&w.fns[1], AGC_OP_RETURN, 0, 0, 0);
  wide_emit(&w.fns[2], AGC_OP_RETURN, 0, 0, 0);
  assert(same_in_both(&w.program).kind == AGC_DONE);
  assert(record_count == 1 && agc_is(recorded[0], AGC_T_FLOAT32));
}

/* main of a program whose one row is NAME (LEN bytes, arity 2): it calls the block (function 1, one parameter, a
   function value without captures) with WARM first, so under `always` the block has code at the block call, then
   makes the call with ARG and the block, and returns its result. The caller writes the block's code. */
static void warm_block_program(block_program *b, const char *name, uint32_t len, agc_value arg, agc_value warm) {
  memset(b, 0, sizeof *b);
  b->builtins[0] = agc_find_builtin((const uint8_t *)name, len, 2);
  assert(b->builtins[0]);
  agc_test_program(&b->program, &b->source, b->span_table, 16, b->constants, b->builtins, 1, b->fns, 2, &b->code[0][0],
                   &b->spans[0][0], MAX_CODE, 0);
  b->constants[0] = arg;
  b->constants[1] = agc_fn_value(agc_new_fn(1, 0));
  b->constants[2] = warm;
  b->program.constant_count = 3;
  b->fns[1].params = 1;
  agc_function *main_fn = &b->fns[0];
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_STEP, 1, 0, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 1, 2, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CALL, 1, 1, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 1, 0, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CONST, 2, 1, 1);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_CALL_BUILTIN, 1, 0, 2);
  agc_test_emit(main_fn, MAX_CODE, AGC_OP_RETURN, 1, 0, 1);
}

/* A block call of row NAME (LEN bytes, arity 2) over ITEMS whose block returns its item fails at the call's span in
   both tiers, with the same code and steps left. Under `always` main's code starts the call and calls the block
   natively (warm_block_program); the step that fails takes the RESUME exit
   (agc_jit_block_next), and run_compiled fails as the interpreter's RETURN does, with the block's frame popped and the
   native frame on top. The transitions are main's CALL of the block, the block's RETURN of that call, and the RESUME
   exit; in the builds of AGC_LEAF_CHECK a failure inside the helper would abort (vm->in_code). */
static AGC_JIT_CALLER void block_step_fails(const char *name, uint32_t len, agc_value items) {
  static block_program b;
  warm_block_program(&b, name, len, items, agc_int(5));
  agc_test_emit(&b.fns[1], MAX_CODE, AGC_OP_STEP, 1, 0, 3);
  agc_test_emit(&b.fns[1], MAX_CODE, AGC_OP_RETURN, 0, 0, 3);
  int64_t left_off, left_jit;
  uint64_t counts[2];
  agc_outcome off = run_program(&b.program, false, 1000000, &left_off, counts);
  agc_outcome on = run_program(&b.program, true, 1000000, &left_jit, counts);
  assert(off.kind == AGC_FAILED && on.kind == AGC_FAILED && strcmp(on.code, off.code) == 0);
  assert(on.span == off.span && left_jit == left_off && counts[0] == TRACE_COUNT(3));
}

/* A filter whose block returns an Int, and a sort_by whose keys are an Int and a String (bytecode the front end never
   writes): the first fails on the value that is not a Bool, the second at the sort after its last item. */
static void block_steps_that_fail(void) {
  agc_value ints[3] = {agc_int(1), agc_int(2), agc_int(3)};
  block_step_fails("List.filter", 11, agc_list_value(agc_list_from_array(ints, 3)));
  agc_value mixed[2] = {agc_int(1), agc_string_value(agc_make_string("a", 1, 1))};
  block_step_fails("List.sort_by", 12, agc_list_value(agc_list_from_array(mixed, 2)));
}

/* 50.times with a block that has no STEP (bytecode the front end never writes: its blocks start with one), so a step
   limit can stop the call at the step of a call after the first, right after a native RETURN: the RESUME exit then
   takes that step in run_compiled, which fails as the interpreter's RETURN does (in the builds of AGC_LEAF_CHECK a
   failure inside agc_jit_block_next would abort, vm->in_code). Every limit inside the call stops both tiers at the same
   span with the same steps left. */
static AGC_JIT_CALLER void counting_steps_at_the_limit(void) {
  static block_program b;
  warm_block_program(&b, "Int.times", 9, agc_int(50), agc_int(0));
  agc_test_emit(&b.fns[1], MAX_CODE, AGC_OP_RETURN, 0, 0, 3);
  int64_t left_off, left_jit;
  uint64_t counts[2];
  agc_outcome done = run_program(&b.program, true, 1000000, &left_jit, counts);
  assert(done.kind == AGC_DONE);
  for (int64_t limit = 1; limit < 60; limit++) {
    agc_outcome off = run_program(&b.program, false, limit, &left_off, counts);
    agc_outcome on = run_program(&b.program, true, limit, &left_jit, counts);
    assert(on.kind == off.kind && left_jit == left_off);
    if (off.kind == AGC_FAILED) assert(strcmp(on.code, off.code) == 0 && on.span == off.span);
  }
}

static bool is_nan(agc_value v) { return agc_is(v, AGC_T_FLOAT) && isnan(agc_as_float(&vm, v)); }

/* Every Float opcode on every pair of hard inputs, in the interpreter's turn loop and in compiled code: the same bits,
   a NaN's sign and payload included, or the same failure. Only ADD_F and MUL_F of two NaNs may give either one, since
   a C compiler may exchange the operands of + and *. The first opcode knows its tags from the CONSTs; the others check
   them, after a call. */
static AGC_JIT_CALLER void float_bits(void) {
  static const uint64_t inputs[] = {
    0,                  0x8000000000000000, 0x3FF0000000000000, 0xBFF8000000000000, /* 0.0, -0.0, 1.0, -1.5 */
    1,                  0x800FFFFFFFFFFFFF, 0x0010000000000000, 0x7FEFFFFFFFFFFFFF, /* subnormals, the limits */
    0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000, 0xFFF8000000000123, /* infinities, quiet NaNs */
    0x7FF0000000000456, 0x3FB999999999999A,                                         /* a signaling NaN, 0.1 */
  };
  static const agc_opcode ops[] = {AGC_OP_ADD_F, AGC_OP_SUB_F, AGC_OP_MUL_F, AGC_OP_NEG_F, AGC_OP_LT_F, AGC_OP_LE_F,
                                   AGC_OP_DIV_F};
  static const agc_builtin row = {"Test.record", 1, record, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false};
  static const agc_trace silent = {0};
  enum { OPS = sizeof ops / sizeof ops[0], INPUTS = sizeof inputs / sizeof inputs[0] };
  FILE *quiet = tmpfile();
  assert(quiet);
  one_function f;
  agc_span span_table[4];
  agc_test_source source;
  const agc_builtin *rows[1] = {&row};
  memset(&f, 0, sizeof f);
  agc_test_program(&f.program, &source, span_table, 4, f.constants, rows, 1, &f.fn, 1, f.code, f.spans, MAX_CODE, 0);
  f.program.constant_count = 2;
  agc_test_emit(&f.fn, MAX_CODE, AGC_OP_STEP, 1, 0, 1);
  agc_test_emit(&f.fn, MAX_CODE, AGC_OP_CONST, 1, 0, 1);
  agc_test_emit(&f.fn, MAX_CODE, AGC_OP_CONST, 2, 1, 1);
  for (uint32_t k = 0; k < OPS; k++) {
    emit(&f, ops[k], 3, 1, ops[k] == AGC_OP_NEG_F ? 0 : 2);
    emit(&f, AGC_OP_CALL_BUILTIN, 3, 0, 0);
  }
  emit(&f, AGC_OP_RETURN, 3, 0, 0);
  for (size_t pair = 0; pair < (size_t)INPUTS * INPUTS; pair++) {
    f.constants[0] = agc_word_value(AGC_T_FLOAT, inputs[pair / INPUTS]);
    f.constants[1] = agc_word_value(AGC_T_FLOAT, inputs[pair % INPUTS]);
    bool zero = inputs[pair % INPUTS] << 1 == 0;
    agc_value interpreted[OPS];
    for (int compiled = 0; compiled < 2; compiled++) {
      agc_vm run;
      agc_vm_init(&run, &f.program, stdout, quiet, 1000);
      if (compiled) {
        run.rt->jit = start_jit(&f.program, AGC_JIT_ALWAYS, &silent);
        assert(run.rt->jit && agc_jit_code_of(run.rt->jit, 0, 0));
      }
      record_count = 0;
      agc_outcome outcome = agc_vm_run(&run);
      assert(record_count == OPS - (zero ? 1 : 0) && outcome.kind == (zero ? AGC_FAILED : AGC_DONE));
      assert(!zero || strcmp(outcome.code, "RUNTIME-DIVISION-BY-ZERO") == 0);
      if (!compiled) memcpy(interpreted, recorded, sizeof interpreted);
      for (size_t k = 0; k < record_count; k++) {
        if (same_bits(recorded[k], interpreted[k])) continue;
        if ((ops[k] == AGC_OP_ADD_F || ops[k] == AGC_OP_MUL_F) && is_nan(f.constants[0]) && is_nan(f.constants[1]) &&
            is_nan(recorded[k]) && is_nan(interpreted[k]))
          continue;
        fprintf(stderr, "jit-test: %s of %016" PRIx64 " and %016" PRIx64 ": got %016" PRIx64 ", want %016" PRIx64 "\n",
                agc_opcode_name(ops[k]), inputs[pair / INPUTS], inputs[pair % INPUTS], agc_value_word(recorded[k]),
                agc_value_word(interpreted[k]));
        assert(0);
      }
    }
  }
  fclose(quiet);
}

/* One run of the code_program of TEXT with no JIT or with `always` (its trace on, so it counts the leaves that
   run_compiled called in *LEAVES): the outcome. Test.record is no leaf here, so only String.code can be counted. */
static agc_outcome run_code(code_program *c, const char *text, bool jit, uint64_t *leaves) {
  static const agc_builtin record_row = {"Test.record", 1, record, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false};
  static FILE *quiet;
  if (!quiet) quiet = tmpfile(); /* not /dev/null: Windows has none */
  assert(quiet);
  memset(c, 0, sizeof *c);
  c->builtins[0] = agc_find_builtin((const uint8_t *)"String.code", 11, 1);
  c->builtins[1] = &record_row;
  assert(c->builtins[0]);
  agc_test_program(&c->program, &c->source, c->span_table, 8, c->constants, c->builtins, 2, c->fns, 1, &c->code[0][0],
                   &c->spans[0][0], MAX_CODE, 0);
  size_t bytes = strlen(text), chars = 0;
  for (size_t k = 0; k < bytes; k++) chars += ((uint8_t)text[k] & 0xC0) != 0x80;
  c->constants[0] = agc_string_value(agc_make_string(text, bytes, chars));
  c->program.constant_count = 1;
  agc_test_emit(&c->fns[0], MAX_CODE, AGC_OP_STEP, 1, 0, 1);
  agc_test_emit(&c->fns[0], MAX_CODE, AGC_OP_CONST, 1, 0, 2);
  agc_test_emit(&c->fns[0], MAX_CODE, AGC_OP_CALL_BUILTIN, 1, 0, 3);
  agc_test_emit(&c->fns[0], MAX_CODE, AGC_OP_CALL_BUILTIN, 1, 1, 4);
  agc_test_emit(&c->fns[0], MAX_CODE, AGC_OP_RETURN, 1, 0, 5);
  record_count = 0;
  agc_vm run;
  agc_vm_init(&run, &c->program, stdout, quiet, 1000);
  agc_jit *j = NULL;
  if (jit) {
    static agc_trace counting = {.mask = AGC_TRACE_JIT, .fd = -1};
    j = start_jit(&c->program, AGC_JIT_ALWAYS, &counting);
    assert(j);
    run.rt->jit = j;
  }
  agc_outcome outcome = agc_vm_run(&run);
  *leaves = j ? atomic_load(&j->leaves) : 0;
  return outcome;
}

/* String.code is a plain leaf with a one-character check: on a one-character String (two bytes here) compiled code
   calls it at native depth 0 with no exit, and on an empty or longer String, or another tag, it takes the INTERPRET
   exit at the call, its window left alone. A whole run then fails in run_compiled's call of the leaf with the code and
   span that the interpreter fails with. */
static AGC_JIT_CALLER void string_code_calls(void) {
  const agc_builtin *row = agc_find_builtin((const uint8_t *)"String.code", 11, 1);
  assert(row && agc_jit_plain_of(row) && agc_jit_plain_of(row)->one_char);
  agc_value got;
  expect_exit(plain_call(row, agc_string_value(agc_make_string("\xC3\xA9", 2, 1)), &got), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(got, agc_int(0xE9)));
  const agc_value others[] = {agc_string_value(agc_make_string("ab", 2, 2)),
                              agc_string_value(agc_make_string("", 0, 0)), agc_int(7)};
  for (size_t k = 0; k < sizeof others / sizeof others[0]; k++) {
    expect_exit(plain_call(row, others[k], &got), AGC_JIT_EXIT_INTERPRET, 0);
    assert(same_bits(got, others[k]));
  }
  static code_program c;
  static const char *const texts[] = {"\xC3\xA9", "ab", ""};
  for (size_t k = 0; k < sizeof texts / sizeof texts[0]; k++) {
    uint64_t leaves_off, leaves_on;
    agc_outcome off = run_code(&c, texts[k], false, &leaves_off);
    size_t recorded_off = record_count;
    agc_outcome on = run_code(&c, texts[k], true, &leaves_on);
    assert(on.kind == off.kind && record_count == recorded_off);
    if (k == 0) {
      assert(off.kind == AGC_DONE && record_count == 1 && same_bits(recorded[0], agc_int(0xE9)) && leaves_on == 0);
    } else {
      assert(off.kind == AGC_FAILED && strcmp(off.code, "RUNTIME-INVALID-CHARACTER") == 0 && off.span == 4);
      assert(strcmp(on.code, off.code) == 0 && on.span == off.span && leaves_on == TRACE_COUNT(1));
    }
  }
}

/* Every opcode compiles with `always`: one without code of its own, such as CALL_BUILTIN or RETURN, leaves for the
   interpreter at its pc. */
static AGC_JIT_CALLER void every_opcode_compiles(void) {
  static const agc_trace quiet = {0};
  for (uint32_t op = 0; op < AGC_OP_COUNT; op++) {
    one_function f;
    memset(&f, 0, sizeof f);
    emit(&f, (agc_opcode)op, 1, 1, 0);
    emit(&f, AGC_OP_RETURN, 0, 0, 0);
    program_of(&f);
    agc_jit *jit = start_jit(&f.program, AGC_JIT_ALWAYS, &quiet);
    if (!jit || !agc_jit_code_of(jit, 0, 0)) {
      fprintf(stderr, "jit-test: %s does not compile\n", agc_opcode_name(op));
      assert(0);
    }
  }
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_CALL_BUILTIN, 0, 0, 0);
  emit(&f, AGC_OP_RETURN, 0, 0, 0);
  agc_value R[8] = {agc_nil()};
  expect_exit(compile(&f)(&vm, R, f.constants, 0), AGC_JIT_EXIT_INTERPRET, 0);
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_RETURN, 0, 0, 0);
  expect_exit(compile(&f)(&vm, R, f.constants, 0), AGC_JIT_EXIT_RETURN, 0);
}

/* The first row of the builtin tables named NAME, or NULL. */
static const agc_builtin *table_row(const char *name) {
  for (size_t t = 0; t < agc_builtin_table_count; t++)
    for (size_t i = 0; i < *agc_builtin_tables[t].count; i++)
      if (strcmp(agc_builtin_tables[t].entries[i].name, name) == 0) return &agc_builtin_tables[t].entries[i];
  return NULL;
}

/* While no code is published, sampled turns that count no entry widen the sample to one turn in AGC_JIT_SAMPLE_MAX.
   An entry counted after that sets it back to one in AGC_JIT_SAMPLE at the next sampled turn, the function still
   compiles, and then every turn runs the jit copy. One scheduler's draws are the same in each run. */
static void sample_resets(void) {
  static const agc_trace quiet = {0};
  one_function f;
  sum_loop(&f);
  program_of(&f);
  agc_jit *jit = start_jit(&f.program, AGC_JIT_ON, &quiet);
  assert(jit);
  uint32_t frames = vm.task->frame_count;
  vm.task->frame_count = 0;
  for (uint32_t turn = 0; turn < 100000; turn++) (void)agc_jit_turn(jit, &vm);
  assert(1u << atomic_load(&jit->sample_bits) == AGC_JIT_SAMPLE_MAX);
  assert(!agc_jit_code_of(jit, 0, 0));
  uint32_t turns = 0;
  while (!agc_jit_turn(jit, &vm)) turns++;
  assert(1u << atomic_load(&jit->sample_bits) == AGC_JIT_SAMPLE && turns < 100000);
  agc_jit_code code = NULL;
  for (uint32_t entry = 1; entry < AGC_JIT_THRESHOLD && !code; entry++) code = agc_jit_code_of(jit, 0, 0);
  assert(code);
  for (uint32_t turn = 0; turn < 1000; turn++) assert(agc_jit_turn(jit, &vm));
  vm.task->frame_count = frames;
}

/* A JIT that waits runs the plain copy and compiles nothing until its turns are over; then the runtime has the one of
   `on`, with the settings of the first. The code of its functions goes with agc_jit_end. */
static void waits_and_ends(void) {
  static const agc_trace quiet = {0};
  one_function f;
  sum_loop(&f);
  program_of(&f);
  agc_jit *before = vm.rt->jit, *waiting = agc_jit_waiting(&f.program, 3, &quiet);
  assert(waiting);
  waiting->max_depth = 77;
  waiting->budget = 5000;
  waiting->asmjit = true;
  waiting->perf_map = 1000;
  vm.rt->jit = waiting;
  for (int turn = 0; turn < 2; turn++) assert(!agc_jit_turn(vm.rt->jit, &vm) && vm.rt->jit == waiting);
  agc_jit_report(waiting);
  agc_jit_end(waiting);
  assert(!agc_jit_turn(vm.rt->jit, &vm));
  agc_jit *jit = vm.rt->jit;
  assert(jit != waiting && jit->mode == AGC_JIT_ON && jit->max_depth == 77);
  assert(jit->budget == 5000 && jit->asmjit && jit->perf_map == 1000);
  jit->asmjit = with_asmjit;
  jit->perf_map = -1;
  agc_jit_code code = NULL;
  for (uint32_t entry = 0; entry <= AGC_JIT_THRESHOLD && !code; entry++) code = agc_jit_code_of(jit, 0, 0);
  assert(code && mapped_as((const void *)(uintptr_t)code, "r-xp"));
  agc_jit_end(jit);
#ifdef __linux__
  assert(!mapped_as((const void *)(uintptr_t)code, "r-xp"));
#endif
  vm.rt->jit = before;
}

/* `on` keeps out a function without a loop, and one whose loop goes back to the interpreter (a builtin that is neither
   a leaf nor direct nor a block call) more than once in AGC_JIT_SPACING instructions, one that may park counting
   AGC_JIT_PARK_WEIGHT times; a leaf or direct builtin does not count, as compiled code calls it, nor a block call,
   which compiled code starts. A function without a loop that calls a leaf builtin or starts a block call may still get
   code for native calls, or as a function value of AGC_JIT_BLOCK_SIZE instructions or more. A program where no function
   is compiled has no JIT at all. */
static void ineligible(void) {
  static const agc_trace quiet = {0};
  one_function f;
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_ADD_I, 0, 1, 2);
  emit(&f, AGC_OP_RETURN, 0, 0, 0);
  program_of(&f);
  assert(!start_jit(&f.program, AGC_JIT_ON, &quiet));
  assert(start_jit(&f.program, AGC_JIT_ALWAYS, &quiet));
  f.code[1] = (agc_instr){AGC_OP_JUMP, 0, 0, 0};
  assert(start_jit(&f.program, AGC_JIT_ON, &quiet));
  /* A function value without a loop gets code for the native frames the interpreter runs from AGC_JIT_BLOCK_SIZE
     instructions on. */
  memset(&f, 0, sizeof f);
  emit(&f, AGC_OP_CLOSURE, 0, 0, 0);
  while (f.fn.count < AGC_JIT_BLOCK_SIZE - 2) emit(&f, AGC_OP_MOVE, 1, 2, 0);
  emit(&f, AGC_OP_RETURN, 0, 0, 0);
  program_of(&f);
  assert(!start_jit(&f.program, AGC_JIT_ON, &quiet));
  f.code[f.fn.count - 1] = (agc_instr){AGC_OP_MOVE, 1, 2, 0};
  emit(&f, AGC_OP_RETURN, 0, 0, 0);
  program_of(&f);
  assert(start_jit(&f.program, AGC_JIT_ON, &quiet));
  agc_builtin leaf = {.leaf = true}, other = {.leaf = false}, direct = {.direct = true};
  agc_builtin block = {.native = AGC_NATIVE_FILTER};
  const agc_builtin *builtins[4] = {&leaf, &other, &direct, &block};
  for (uint32_t which = 0; which < 4; which++) {
    memset(&f, 0, sizeof f);
    emit(&f, AGC_OP_STEP, 1, 0, 0);
    emit(&f, AGC_OP_CALL_BUILTIN, 0, (uint16_t)which, 0);
    while (f.fn.count < AGC_JIT_SPACING - 2) emit(&f, AGC_OP_MOVE, 1, 2, 0);
    emit(&f, AGC_OP_JUMP, 0, 0, 0);
    program_of(&f);
    f.program.builtins = builtins;
    assert(!start_jit(&f.program, AGC_JIT_ON, &quiet) == (which == 1));
    f.code[f.fn.count - 1] = (agc_instr){AGC_OP_MOVE, 1, 2, 0};
    emit(&f, AGC_OP_JUMP, 0, 0, 0);
    assert(start_jit(&f.program, AGC_JIT_ON, &quiet));
  }
  /* A builtin that may park (Channel.recv) counts AGC_JIT_PARK_WEIGHT trips out: a loop that calls it once stays out
     below AGC_JIT_PARK_WEIGHT * AGC_JIT_SPACING instructions. A `shared` row that never parks (Channel.close)
     counts one, as any other call that leaves. */
  const agc_builtin *shared_rows[2] = {table_row("Channel.recv"), table_row("Channel.close")};
  assert(shared_rows[0] && shared_rows[1] && shared_rows[1]->shared && !shared_rows[1]->parks);
  enum { PARKS = AGC_JIT_PARK_WEIGHT * AGC_JIT_SPACING };
  agc_instr parking[PARKS];
  for (uint32_t which = 0; which < 2; which++) {
    uint32_t qualifies = which == 0 ? PARKS : AGC_JIT_SPACING;
    for (uint32_t size = qualifies - 1; size <= qualifies; size++) {
      parking[0] = (agc_instr){AGC_OP_STEP, 1, 0, 0};
      parking[1] = (agc_instr){AGC_OP_CALL_BUILTIN, 0, (uint16_t)which, 0};
      for (uint32_t pc = 2; pc + 1 < size; pc++) parking[pc] = (agc_instr){AGC_OP_MOVE, 1, 2, 0};
      parking[size - 1] = (agc_instr){AGC_OP_JUMP, 0, 0, 0};
      agc_function parks[1] = {{.registers = 3, .code = parking, .count = size}};
      agc_program parks_program = {.functions = parks, .function_count = 1, .builtins = shared_rows};
      bool parks_callable[1], parks_looped[1], parks_calling[1];
      agc_jit_settle(&parks_program, parks_callable, parks_looped, parks_calling);
      assert(parks_looped[0] && parks_callable[0] == (size == qualifies));
    }
  }
  /* A TAIL_CALL counts as a call, by its callee: a loop that tail-calls a function that may get code does not leave,
     and one whose callee leaves (a builtin that is neither leaf, direct nor a block call) does. */
  agc_builtin other_row = {.leaf = false};
  const agc_builtin *other_rows[1] = {&other_row};
  agc_instr loop[3] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 0, 1, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  agc_instr callee[2] = {{AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  for (uint32_t leaving = 0; leaving < 2; leaving++) {
    agc_function fns[2] = {{.registers = 2, .code = loop, .count = 3},
                           {.registers = 2, .code = callee + !leaving, .count = 1 + leaving}};
    agc_program program = {.functions = fns, .function_count = 2, .builtins = other_rows};
    bool callable[2], looped[2], calling[2];
    agc_jit_settle(&program, callable, looped, calling);
    assert(looped[0] && !looped[1] && calling[0] && !calling[1]);
    assert(callable[0] == !leaving && callable[1] == !leaving);
  }
  /* A function without a loop that calls a leaf builtin or starts a block call may get code for native calls, as
     compiled code makes both calls itself; the block call makes it a function that calls (compiled at its first
     exit). */
  agc_builtin leaf_row = {.leaf = true}, block_row = {.native = AGC_NATIVE_FILTER};
  const agc_builtin *callee_rows[2] = {&leaf_row, &block_row};
  agc_instr calls_loop[3] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL, 0, 1, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  for (uint16_t which = 0; which < 2; which++) {
    agc_instr body[2] = {{AGC_OP_CALL_BUILTIN, 0, which, 0}, {AGC_OP_RETURN, 0, 0, 0}};
    agc_function fns[2] = {{.registers = 2, .code = calls_loop, .count = 3},
                           {.registers = 2, .code = body, .count = 2}};
    agc_program program = {.functions = fns, .function_count = 2, .builtins = callee_rows};
    bool callable[2], looped[2], calling[2];
    agc_jit_settle(&program, callable, looped, calling);
    assert(callable[0] && callable[1] && !looped[1] && calling[1] == (which == 1));
  }
  /* A function whose only loop is a TAIL_CALL of itself has a loop, so `on` compiles it at its entries; a TAIL_CALL of
     another function is no loop. */
  agc_instr self_tail[3] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  agc_instr other_tail[3] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  agc_function tails[2] = {{.registers = 2, .code = self_tail, .count = 3},
                           {.registers = 2, .code = other_tail, .count = 3}};
  agc_program tail_program = {.functions = tails, .function_count = 2};
  bool tail_callable[2], tail_looped[2], tail_calling[2];
  agc_jit_settle(&tail_program, tail_callable, tail_looped, tail_calling);
  assert(tail_looped[0] && !tail_looped[1] && tail_callable[0] && tail_callable[1]);
  tail_program.function_count = 1;
  assert(start_jit(&tail_program, AGC_JIT_ON, &quiet));
  /* A CALL_VALUE does not leave and counts as calling: its callee, known only when it runs, is called natively once it
     has code. */
  agc_instr values[3] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL_VALUE, 0, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  agc_function looping[1] = {{.registers = 2, .code = values, .count = 3}};
  agc_program program = {.functions = looping, .function_count = 1};
  bool callable[1], looped[1], calling[1];
  agc_jit_settle(&program, callable, looped, calling);
  assert(callable[0] && looped[0] && calling[0]);
}

/* True when P and Q are in one mapping, Linux only. */
static bool one_mapping(const void *p, const void *q) {
#ifdef __linux__
  unsigned long lo, hi;
  char perms[8];
  return mapping_of(p, &lo, &hi, perms) && (uintptr_t)q >= lo && (uintptr_t)q < hi;
#else
  (void)p;
  (void)q;
  return true;
#endif
}

/* A JIT with `always` for the four functions of P, made here. */
static agc_jit *four_new(four_functions *p) {
  static const agc_trace quiet = {0};
  memset(p, 0, sizeof *p);
  for (uint32_t k = 0; k < FOUR; k++) {
    p->constants[k] = agc_int(k);
    p->code[k][0] = (agc_instr){AGC_OP_CONST, 1, (uint16_t)k, 0};
    p->code[k][1] = (agc_instr){AGC_OP_RETURN, 1, 0, 0};
    p->fns[k] = (agc_function){.name = agc_make_string("f", 1, 1), .registers = 2, .code = p->code[k],
                               .spans = p->spans, .count = 2};
  }
  p->program = (agc_program){.functions = p->fns, .function_count = FOUR, .constants = p->constants,
                             .constant_count = FOUR};
  agc_jit *jit = start_jit(&p->program, AGC_JIT_ALWAYS, &quiet);
  assert(jit && !atomic_load(&jit->arena) && jit->cap == AGC_JIT_CODE_CAP);
  return jit;
}

/* Runs CODE, function K of a four_functions, which returns K. */
static AGC_JIT_CALLER void four_run(four_functions *p, agc_jit_code code, uint32_t k) {
  agc_value R[2] = {agc_nil(), agc_nil()};
  expect_exit(code(&vm, R, p->constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[1], agc_int(k)));
}

/* Each function `always` compiles is sealed at once, in the next whole pages of the first chunk of code memory,
   read-execute in one mapping, with no access past them, and the cap counts the bytes taken. A function that fits
   the last page under the cap gets it; the next one does not fit and stays interpreted. */
static void arena(void) {
  four_functions p;
  agc_jit *jit = four_new(&p);
  size_t page = agc_jit_mem_page();
  uint8_t *first = (uint8_t *)(uintptr_t)agc_jit_code_of(jit, 0, 0);
  uint8_t *second = (uint8_t *)(uintptr_t)agc_jit_code_of(jit, 1, 0);
  uint8_t *base = atomic_load(&jit->arena);
  assert(jit->chunk >= 2 * page && jit->chunk < AGC_JIT_CODE_CAP && jit->chunk_used == 2 * page);
  assert(first == base && second == base + page && atomic_load(&jit->used) == 2 * page);
  assert(mapped_as(first, "r-xp") && one_mapping(first, second) && mapped_as(base + 2 * page, "---p"));
  four_run(&p, (agc_jit_code)(uintptr_t)second, 1);
  atomic_store(&jit->used, AGC_JIT_CODE_CAP - page);
  agc_jit_code last = agc_jit_code_of(jit, 2, 0);
  assert((uint8_t *)(uintptr_t)last == base + 2 * page && atomic_load(&jit->used) == AGC_JIT_CODE_CAP);
  four_run(&p, last, 2);
  assert(!agc_jit_code_of(jit, 3, 0) && !agc_jit_may_run(jit, 3) && atomic_load(&jit->used) == AGC_JIT_CODE_CAP);
}

/* A smaller cap (what is left once the memory failed) bounds the code: two one-page functions fill two pages, and
   the third does not fit, which spends the budget: it and the fourth, never walked, stay interpreted. */
static void small_cap(void) {
  four_functions p;
  agc_jit *jit = four_new(&p);
  size_t page = agc_jit_mem_page();
  jit->cap = 2 * page;
  agc_jit_code first = agc_jit_code_of(jit, 0, 0), second = agc_jit_code_of(jit, 1, 0);
  assert(first && second && jit->cap == 2 * page && atomic_load(&jit->used) == 2 * page);
  four_run(&p, second, 1);
  assert(!agc_jit_code_of(jit, 2, 0) && !agc_jit_may_run(jit, 2) && atomic_load(&jit->used) == 2 * page);
  uint64_t work = atomic_load(&jit->work);
  assert(atomic_load(&jit->spent) && atomic_load(&jit->claimed[3]) && !agc_jit_may_run(jit, 3));
  assert(!agc_jit_code_of(jit, 3, 0) && atomic_load(&jit->work) == work);
}

/* A seal that fails, as mprotect to read-execute fails under the hardened runtime of macOS without MAP_JIT. */
static bool refuse_seal(void *pages, size_t size) {
  (void)pages;
  (void)size;
  return false;
}

/* A failed seal publishes nothing: the function stays interpreted, the cap drops to what was taken, so nothing is
   compiled any more, and the code sealed before still runs. */
static AGC_JIT_CALLER void seal_fails(void) {
  four_functions p;
  agc_jit *jit = four_new(&p);
  agc_jit_code first = agc_jit_code_of(jit, 0, 0);
  assert(first && jit->seal == agc_jit_mem_seal);
  size_t used = atomic_load(&jit->used);
  jit->seal = refuse_seal;
  assert(!agc_jit_code_of(jit, 1, 0) && !agc_jit_may_run(jit, 1) && !atomic_load(&jit->code[1]));
  assert(atomic_load(&jit->used) > used && jit->cap == atomic_load(&jit->used));
  assert(!agc_jit_code_of(jit, 2, 0) && !agc_jit_may_run(jit, 2) && !atomic_load(&jit->code[2]));
  four_run(&p, first, 0);
}

/* The work budget: each compile takes its instructions plus AGC_JIT_COMPILE_BASE before the walk. Two functions fit
   it exactly; the third does not, so it and the fourth stay interpreted without a walk or a byte of code memory, and
   the code made before still runs. */
static AGC_JIT_CALLER void work_budget(void) {
  four_functions p;
  agc_jit *jit = four_new(&p);
  assert(jit->budget == AGC_JIT_BUDGET && atomic_load(&jit->work) == 0 && !atomic_load(&jit->spent));
  uint64_t one = p.fns[0].count + AGC_JIT_COMPILE_BASE;
  jit->budget = 2 * one;
  agc_jit_code first = agc_jit_code_of(jit, 0, 0), second = agc_jit_code_of(jit, 1, 0);
  assert(first && second && atomic_load(&jit->work) == 2 * one && !atomic_load(&jit->spent));
  size_t used = atomic_load(&jit->used);
  assert(!agc_jit_code_of(jit, 2, 0) && !agc_jit_may_run(jit, 2) && atomic_load(&jit->spent));
  assert(atomic_load(&jit->claimed[3]) && !agc_jit_may_run(jit, 3) && !agc_jit_code_of(jit, 3, 0));
  assert(atomic_load(&jit->work) == 2 * one && atomic_load(&jit->used) == used);
  assert(agc_jit_code_of(jit, 0, 0) == first && agc_jit_may_run(jit, 1));
  four_run(&p, first, 0);
}

/* With `on`, functions without a loop compiled for native calls wait in the batch from their
   AGC_JIT_CALLEE_THRESHOLD-th CALL exit, and the next seal (here at that many more exits of one of them) publishes
   them together: they share one page of code memory, 16 bytes apart at most past the first one's end. Function 0 has
   a loop, so the run has a JIT; functions 1 and 2 return their index. */
static AGC_JIT_CALLER void batch(void) {
  static const agc_trace quiet = {0};
  static agc_instr loop[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  static agc_instr one[] = {{AGC_OP_CONST, 1, 1, 0}, {AGC_OP_RETURN, 1, 0, 0}};
  static agc_instr two[] = {{AGC_OP_CONST, 1, 2, 0}, {AGC_OP_RETURN, 1, 0, 0}};
  static uint32_t spans[2] = {0};
  agc_value constants[3] = {agc_int(0), agc_int(1), agc_int(2)};
  agc_function fns[3] = {
    {.name = agc_make_string("loop", 4, 4), .registers = 2, .code = loop, .spans = spans, .count = 2},
    {.name = agc_make_string("one", 3, 3), .registers = 2, .code = one, .spans = spans, .count = 2},
    {.name = agc_make_string("two", 3, 3), .registers = 2, .code = two, .spans = spans, .count = 2},
  };
  agc_program program = {.functions = fns, .function_count = 3, .constants = constants, .constant_count = 3};
  agc_jit *jit = start_jit(&program, AGC_JIT_ON, &quiet);
  assert(jit && agc_jit_native_only(jit, 1) && agc_jit_native_only(jit, 2));
  for (uint32_t call = 1; call <= AGC_JIT_CALLEE_THRESHOLD; call++)
    assert(!agc_jit_callee_code(jit, 1, false) && !agc_jit_callee_code(jit, 2, false));
  for (uint32_t call = AGC_JIT_CALLEE_THRESHOLD + 1; call < 2 * AGC_JIT_CALLEE_THRESHOLD; call++)
    assert(!agc_jit_callee_code(jit, 1, false));
  assert(atomic_load(&jit->claimed[1]) && atomic_load(&jit->claimed[2]) && !atomic_load(&jit->code[2]));
  assert(!agc_jit_may_run(jit, 1) && atomic_load(&jit->used) == 0);
  size_t page = agc_jit_mem_page();
  uint8_t *first = (uint8_t *)(uintptr_t)agc_jit_callee_code(jit, 1, false);
  uint8_t *second = (uint8_t *)(uintptr_t)atomic_load(&jit->code[2]);
  assert(first == atomic_load(&jit->arena) && second > first && second < first + page);
  assert((size_t)(second - first) % 16 == 0 && atomic_load(&jit->used) == page);
  assert(mapped_as(first, "r-xp") && agc_jit_may_run(jit, 1) && agc_jit_may_run(jit, 2));
  agc_value R[2] = {agc_nil(), agc_nil()};
  expect_exit(((agc_jit_code)(uintptr_t)first)(&vm, R, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[1], agc_int(1)));
  expect_exit(((agc_jit_code)(uintptr_t)second)(&vm, R, constants, 0), AGC_JIT_EXIT_RETURN, 1);
  assert(same_bits(R[1], agc_int(2)));
}

/* A large callee that comes while AsmJit compiles another large function gets its code soon after that, and does not
   take the lock of the JIT at each call meanwhile, nor claim the function. */
static void large_callee_waits(void) {
  static const agc_trace quiet = {0};
  enum { MOVES = 1200 };
  static agc_instr loop[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}}, moves[MOVES + 1];
  static uint32_t spans[MOVES + 1];
  for (uint32_t pc = 0; pc < MOVES; pc++) moves[pc] = (agc_instr){AGC_OP_MOVE, 1, 0, 0};
  moves[MOVES] = (agc_instr){AGC_OP_RETURN, 1, 0, 0};
  agc_function fns[2] = {
    {.name = agc_make_string("loop", 4, 4), .registers = 2, .code = loop, .spans = spans, .count = 2},
    {.name = agc_make_string("moves", 5, 5), .registers = 2, .params = 1, .code = moves, .spans = spans, .count = MOVES + 1},
  };
  agc_program program = {.functions = fns, .function_count = 2};
  agc_jit *jit = start_jit(&program, AGC_JIT_ON, &quiet);
  assert(jit && agc_jit_native_only(jit, 1));
  atomic_store(&jit->asmjit_large, true);
  for (uint32_t call = 0; with_asmjit && call < 4 * AGC_JIT_CALLEE_THRESHOLD; call++) {
    assert(!agc_jit_callee_code(jit, 1, false));
    assert(!atomic_load(&jit->claimed[1]) && atomic_load(&jit->used) == 0);
  }
  atomic_store(&jit->asmjit_large, false);
  uint32_t calls = 1, most = with_asmjit ? 2 : 2 * AGC_JIT_CALLEE_THRESHOLD;
  while (!agc_jit_callee_code(jit, 1, false) && calls <= most) calls++;
  assert(calls <= most);
}

/* A compile that takes AsmJit much more than its instructions say is charged for it, so that a program of many such
   functions spends the budget of the run (joins_have_a_limit has the shape). */
static void heavy_compiles_are_charged(const agc_program *p) {
  static const agc_trace quiet = {0};
  agc_jit *jit = start_jit(p, AGC_JIT_ALWAYS, &quiet);
  assert(agc_jit_code_of(jit, 0, 0) && atomic_load(&jit->work) > p->functions[0].count + 10000);
}

/* A loop in the last function calls each of CALLEES functions once; the even ones call a builtin that is not a leaf,
   so they leave compiled code and stay out with `on`, and the caller's loop leaves too often then. Returns the work
   of settling it, and its instructions in *TOTAL. */
static size_t settle_work(uint32_t callees, size_t *total) {
  agc_instr *leaving = agc_alloc_atomic(2 * sizeof *leaving), *quiet = agc_alloc_atomic(sizeof *quiet);
  leaving[0] = (agc_instr){AGC_OP_CALL_BUILTIN, 0, 0, 0};
  leaving[1] = quiet[0] = (agc_instr){AGC_OP_RETURN, 0, 0, 0};
  agc_instr *loop = agc_alloc_atomic((callees + 2) * sizeof *loop);
  loop[0] = (agc_instr){AGC_OP_STEP, 1, 0, 0};
  for (uint32_t k = 0; k < callees; k++) loop[k + 1] = (agc_instr){AGC_OP_CALL, 0, (uint16_t)k, (uint16_t)(k >> 16)};
  loop[callees + 1] = (agc_instr){AGC_OP_JUMP, 0, 0, 0};
  agc_function *fns = agc_alloc((callees + 1) * sizeof *fns);
  *total = 0;
  for (uint32_t k = 0; k <= callees; k++) {
    fns[k] = (agc_function){.registers = 2};
    fns[k].code = k == callees ? loop : k % 2 ? quiet : leaving;
    fns[k].count = k == callees ? callees + 2 : k % 2 ? 1 : 2;
    *total += fns[k].count;
  }
  agc_builtin other = {.leaf = false};
  const agc_builtin *builtins[1] = {&other};
  agc_program program = {.functions = fns, .function_count = callees + 1, .builtins = builtins};
  bool *callable = agc_alloc_atomic(callees + 1), *looped = agc_alloc_atomic(callees + 1);
  bool *calling = agc_alloc_atomic(callees + 1);
  size_t work = agc_jit_settle(&program, callable, looped, calling);
  for (uint32_t k = 0; k < callees; k++) assert(callable[k] == (k % 2 == 1) && !looped[k] && !calling[k]);
  assert(!callable[callees] && looped[callees] && calling[callees]);
  return work;
}

/* Settling reads each instruction a few times and counts each call site once, so its work stays within a small
   multiple of the program's size, and twice the callees take about twice the work (a caller walked again at each
   callee that drops out made it grow with the square). */
static void settle_is_linear(void) {
  size_t total, double_total;
  size_t work = settle_work(20000, &total), double_work = settle_work(40000, &double_total);
  if (work > 5 * total || double_work > 5 * double_total || 2 * double_work > 5 * work)
    fprintf(stderr, "jit-test: settling did %zu and %zu units of work for %zu and %zu instructions\n", work,
            double_work, total, double_total);
  assert(work <= 5 * total && double_work <= 5 * double_total && 2 * double_work <= 5 * work);
}

/* How much the analyses of AsmJit's side (asmjit_lower.c) look at for the N blocks of a function, whose size goes to
   *TOTAL. CHAIN: each block jumps to the one before it, so what is known at one end reaches the other one block at a
   time, in both directions; else N jumps to instruction 0. The code gives the interpreter's result. */
static AGC_JIT_CALLER uint64_t analysis_work(uint32_t blocks, bool chain, size_t *total) {
  static const agc_trace quiet = {0};
  uint32_t count = 0;
  agc_instr *code = agc_alloc_atomic((2 * (size_t)blocks + 4) * sizeof *code);
  uint32_t *spans = agc_alloc((2 * (size_t)blocks + 4) * sizeof *spans);
  code[count++] = (agc_instr){AGC_OP_ADD_I, 1, 0, 0};
  if (chain) {
    uint32_t last = 2 * blocks;
    code[count++] = (agc_instr){AGC_OP_JUMP, 0, (uint16_t)last, (uint16_t)(last >> 16)};
    code[count++] = (agc_instr){AGC_OP_ADD_I, 1, 1, 0};
    code[count++] = (agc_instr){AGC_OP_RETURN, 1, 0, 0};
    for (uint32_t k = 2; k <= blocks; k++) {
      uint32_t to = 2 * (k - 1);
      code[count++] = (agc_instr){AGC_OP_STEP, 1, 0, 0};
      code[count++] = (agc_instr){AGC_OP_JUMP, 0, (uint16_t)to, (uint16_t)(to >> 16)};
    }
  } else {
    code[count++] = (agc_instr){AGC_OP_LT_I, 2, 1, 0};
    for (uint32_t k = 0; k < blocks; k++) code[count++] = (agc_instr){AGC_OP_JUMP_IF_TRUE, 2, 0, 0};
    code[count++] = (agc_instr){AGC_OP_RETURN, 1, 0, 0};
  }
  agc_function f = {.name = agc_make_string("f", 1, 1), .registers = 3, .params = 1, .code = code, .spans = spans,
                    .count = count};
  agc_program program = {.functions = &f, .function_count = 1};
  agc_jit *jit = start_jit(&program, AGC_JIT_ALWAYS, &quiet);
  agc_jit_code compiled = agc_jit_code_of(jit, 0, 0);
  assert(compiled);
  agc_value R[3] = {agc_int(7), agc_int(0), agc_nil()};
  vm.next_stop = INT64_MAX;
  agc_jit_exit out = compiled(&vm, R, NULL, 0);
  assert(out.status == AGC_JIT_EXIT_RETURN && same_bits(R[1], agc_int(chain ? 21 : 14)));
  *total = count;
  return atomic_load(&jit->asmjit_work);
}

static void analyses_are_linear(void) {
  for (int chain = 0; with_asmjit && chain < 2; chain++) {
    size_t total, double_total;
    uint64_t work = analysis_work(2000, chain, &total), double_work = analysis_work(4000, chain, &double_total);
    assert(work <= 200 * total && double_work <= 200 * double_total && 2 * double_work <= 5 * work);
  }
}

/* With 64 numbers in machine registers every exit writes all of them. A function of a thousand such instructions gets
   code; one of 25,000 would take over a gigabyte to compile, and stays interpreted (MOST_NODES of asmjit_emit.cc). */
static void functions_too_large_to_compile(void) {
  for (uint32_t n = 1000; with_asmjit && n <= 25000; n += 24000) {
    uint32_t count = 0;
    agc_instr *code = agc_alloc_atomic((n + 200) * sizeof *code);
    uint32_t *spans = agc_alloc((n + 200) * sizeof *spans);
    agc_value one[1] = {agc_int(1)};
    for (uint16_t r = 0; r < 64; r++) code[count++] = (agc_instr){AGC_OP_CONST, r, 0, 0};
    for (uint32_t k = 0; k < n; k++)
      code[count++] = (agc_instr){AGC_OP_ADD_I, (uint16_t)(k % 64), (uint16_t)(k % 64), (uint16_t)((k * 7 + 1) % 64)};
    for (uint16_t r = 1; r < 64; r++) code[count++] = (agc_instr){AGC_OP_ADD_I, 0, 0, r};
    code[count++] = (agc_instr){AGC_OP_RETURN, 0, 0, 0};
    agc_function f = {.name = agc_make_string("f", 1, 1), .registers = 64, .code = code, .spans = spans, .count = count};
    agc_program program = {.functions = &f, .function_count = 1, .constants = one, .constant_count = 1};
    assert(traced(&program, 0, n == 1000 ? " compile function=f " : " refused function=f reason=nodes") == (n == 1000));
  }
}

/* Code whose joins have their dominators far up, one step at a time, which takes AsmJit time with the square of N: it is
   refused by a count and not by time (MOST_JOINS of asmjit_emit.cc). R0 and R1 are Ints and R2 is a Bool. */
static void put(agc_function *f, agc_opcode op, uint32_t a, uint32_t bx) {
  assert(f->count < MOST_JOINS_CODE);
  f->code[f->count++] = (agc_instr){op, (uint16_t)a, (uint16_t)bx, (uint16_t)(bx >> 16)};
}
static void put_adds(agc_function *f, uint32_t n) {
  for (uint32_t k = 0; k < n; k++) f->code[f->count++] = (agc_instr){AGC_OP_ADD_I, 1, 1, 0};
}
static void code_of_joins(agc_function *f, int shape, uint32_t n) {
  put(f, AGC_OP_STEP, 1, 0);
  if (shape == JOIN_BRANCHES) { /* N branches to N blocks that follow each other */
    for (uint32_t k = 1; k <= n; k++) put(f, AGC_OP_JUMP_IF_TRUE, 2, n + 1 + k);
    put(f, AGC_OP_RETURN, 0, 0);
    for (uint32_t k = 0; k < n; k++) put(f, AGC_OP_STEP, 1, 0);
  } else if (shape == JOIN_EXITS) { /* the exits of N ADD_I on each side of an entry */
    put_adds(f, n);
    put(f, AGC_OP_STEP, 1, 0);
    put_adds(f, n);
  } else if (shape == JOIN_ONE_LABEL) { /* branches to the end on each side of an entry */
    for (uint32_t k = 0; k < 2 * n; k++) {
      if (k == n) put(f, AGC_OP_STEP, 1, 0);
      put(f, AGC_OP_JUMP_IF_TRUE, 2, 2 * n + 2);
    }
  } else { /* the exits of N ADD_I beside a path that is as tall, of dead moves, perhaps with an entry between them */
    uint32_t entry = shape == JOIN_TALL_ENTRY, beside = 2 * n + 1000, other = 1 + beside + 2 + entry;
    put(f, AGC_OP_JUMP_IF_TRUE, 2, other);
    for (uint32_t k = 0; k < beside; k++) put(f, AGC_OP_MOVE, 3, 0);
    put(f, AGC_OP_JUMP, 0, other + n);
    if (entry) put(f, AGC_OP_STEP, 1, 0);
    put_adds(f, n);
  }
  put(f, AGC_OP_RETURN, 1, 0);
}
static void joins_have_a_limit(void) {
  static agc_instr code[MOST_JOINS_CODE];
  static uint32_t spans[MOST_JOINS_CODE];
  for (int shape = 0; with_asmjit && shape < JOIN_SHAPES; shape++) {
    for (uint32_t n = 7000; n <= 28000; n *= 4) {
      agc_function f = {.name = agc_make_string("f", 1, 1), .registers = 4, .params = 3, .code = code, .spans = spans};
      code_of_joins(&f, shape, n);
      agc_program program = {.functions = &f, .function_count = 1};
      bool small = n == 7000;
      assert(traced(&program, 0, small ? " compile function=f " : " refused function=f reason=joins") == small);
      if (small && shape == JOIN_EXITS) heavy_compiles_are_charged(&program);
    }
  }
}

static void tests_of_both_generators(void) {
  arena();
  small_cap();
  seal_fails();
  work_budget();
  batch();
  large_callee_waits();
  settle_is_linear();
  analyses_are_linear();
  functions_too_large_to_compile();
  joins_have_a_limit();
  compile_race();
  compile_race_apart();
  call_return_exits();
  native_calls();
  sync_choice();
  native_leaf_calls();
  plain_leaf_calls();
  string_code_calls();
  native_tail_calls();
  wide_tail_calls();
  leftovers_of_calls();
  unreached_code();
  call_values();
  direct_calls();
  loops_and_steps();
  known_tags();
  entries_inside_a_block();
  int_rules();
  constants_at_the_limits();
  float_rules();
  float_jumps();
  float_blocks();
  float_bits();
  helpers();
  reads();
  joined_reads();
  variant_jumps();
  string_cost();
  string_build_cost();
  maps_and_lists();
  closures();
  globals_structs_enums();
  struct_updates();
  ineligible();
  sample_resets();
  waits_and_ends();
  block_calls_in_place();
#if defined(__aarch64__)
  every_call_synchronizes();
#endif
  copies_of_a_guess();
  move_onto_itself();
  float_across_an_update();
  random_functions();
  random_functions_far_away();
  many_numbers_far_away();
  random_entries();
  entry_of_a_path_given_up();
  float32_in_wide_functions();
  block_steps_that_fail();
  counting_steps_at_the_limit();
  every_opcode_compiles();
}
#endif

#ifndef _WIN32
/* The bytes of the file at PATH (at most 63), as a string. */
static void file_text(const char *path, char *text) {
  FILE *f = fopen(path, "rb");
  assert(f);
  size_t n = fread(text, 1, 63, f);
  text[n] = 0;
  fclose(f);
}

/* The perf map refuses what another user can plant at its guessable name: a FIFO (the open must not wait for a
   reader) and a hard link to one of the user's own files (which must stay as it was). A map that an earlier process
   with the same PID left is emptied by the first open of the process only. */
static void perf_map_open(void) {
  char map[48], target[64], text[64];
  snprintf(map, sizeof map, "/tmp/perf-%ld.map", (long)getpid());
  snprintf(target, sizeof target, "/tmp/agc-perf-target-%ld", (long)getpid());
  unlink(map);
  assert(mkfifo(map, 0600) == 0);
  assert(agc_jit_mem_perf_open(true) == -1);
  assert(unlink(map) == 0);

  FILE *f = fopen(target, "wb");
  assert(f && fputs("keep\n", f) >= 0 && fclose(f) == 0);
  assert(link(target, map) == 0);
  assert(agc_jit_mem_perf_open(true) == -1);
  assert(unlink(map) == 0);
  file_text(target, text);
  assert(strcmp(text, "keep\n") == 0);
  assert(unlink(target) == 0);

  f = fopen(map, "wb");
  assert(f && fputs("stale\n", f) >= 0 && fclose(f) == 0);
  int fd = agc_jit_mem_perf_open(true);
  assert(fd >= 0);
  agc_jit_mem_perf_write(fd, "a\n", 2);
  assert(close(fd) == 0);
  fd = agc_jit_mem_perf_open(false);
  assert(fd >= 0);
  agc_jit_mem_perf_write(fd, "b\n", 2);
  assert(close(fd) == 0);
  file_text(map, text);
  assert(strcmp(text, "a\nb\n") == 0);
  assert(unlink(map) == 0);
}
#endif

int main(void) {
  /* As agc_launch_init does, while the process has one thread: on Linux arm64 the tests below then compile with
     membarrier and without the isb of a native call. */
  agc_jit_mem_sync_register();
  agc_init();
  agc_gc_allow_threads();
  agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
#if CODE_MEMORY_TEST
  code_memory();
#endif
#ifndef _WIN32
  perf_map_open();
#endif
#if AGC_JIT_HOST
  tests_of_both_generators();
  if (X64) cap_inside_an_offset();
  if (X64) bytes();
  if (AGC_JIT_ASMJIT) {
    with_asmjit = true;
    agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
    tests_of_both_generators();
  }
#else
  /* No emitter on this host: the JIT is never made. */
  agc_program empty = {0};
  assert(!agc_jit_new(&empty, AGC_JIT_ALWAYS, &vm.rt->trace));
#endif
  return 0;
}
