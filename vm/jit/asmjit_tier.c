/*
 * Spike, the C side of the tier on AsmJit (vm/jit/asmjit_tier.h): which functions it takes, the type of each register
 * at each pc from the arguments of the first call, the lives of the registers and the most steps between two loop
 * heads, and the compile at the first entry. Built only with make AGENTICA_TIER=asmjit.
 */
#include "asmjit_tier.h"

#include "../aot.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define BIT(r) (UINT64_C(1) << (r))

static bool is_to_float(const agc_program *p, uint32_t bx) {
  return strcmp(p->builtins[bx]->name, "Float.from_int") == 0;
}

static bool reads_all(const agc_program *p, const agc_function *f, bool *loops) {
  *loops = false;
  if (f->captures || f->registers > TIER_REGISTERS) return false;
  for (uint32_t pc = 0; pc < f->count; pc++) {
    agc_instr in = f->code[pc];
    uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
    switch (agc_plain_op(in.op)) {
      case AGC_OP_MOVE: case AGC_OP_STEP: case AGC_OP_CONST: case AGC_OP_GLOBAL: case AGC_OP_NOT: case AGC_OP_RETURN:
      case AGC_OP_ADD_I: case AGC_OP_SUB_I: case AGC_OP_MUL_I: case AGC_OP_DIV_I: case AGC_OP_MOD_I: case AGC_OP_NEG_I:
      case AGC_OP_ADD_F: case AGC_OP_SUB_F: case AGC_OP_MUL_F: case AGC_OP_DIV_F: case AGC_OP_NEG_F:
      case AGC_OP_LT_I: case AGC_OP_LE_I: case AGC_OP_LT_F: case AGC_OP_LE_F: case AGC_OP_EQ: case AGC_OP_NE:
        break;
      case AGC_OP_JUMP: case AGC_OP_JUMP_IF_FALSE: case AGC_OP_JUMP_IF_TRUE: *loops |= bx <= pc; break;
      case AGC_OP_CALL_BUILTIN:
        if (is_to_float(p, bx)) break;
        return false;
      default: return false;
    }
  }
  return true;
}

/* The instruction without its types; TYPE is what its operands must be, TIER_UNSET when any will do. */
static tier_instr read_instr(const agc_program *p, agc_instr in, uint8_t *type) {
  uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
  tier_instr t = {.op = TIER_NOP, .d = (uint8_t)in.a, .a = (uint8_t)in.b, .b = (uint8_t)in.c, .to = bx};
  *type = TIER_UNSET;
#define ROW(opcode, tier, operands) case opcode: t.op = tier; *type = operands; break
  switch (agc_plain_op(in.op)) {
    ROW(AGC_OP_MOVE, TIER_MOVE, TIER_UNSET);
    ROW(AGC_OP_ADD_I, TIER_ADD, TIER_INT);
    ROW(AGC_OP_SUB_I, TIER_SUB, TIER_INT);
    ROW(AGC_OP_MUL_I, TIER_MUL, TIER_INT);
    ROW(AGC_OP_DIV_I, TIER_DIV, TIER_INT);
    ROW(AGC_OP_MOD_I, TIER_MOD, TIER_INT);
    ROW(AGC_OP_NEG_I, TIER_NEG, TIER_INT);
    ROW(AGC_OP_LT_I, TIER_LT, TIER_INT);
    ROW(AGC_OP_LE_I, TIER_LE, TIER_INT);
    ROW(AGC_OP_ADD_F, TIER_ADD, TIER_FLOAT);
    ROW(AGC_OP_SUB_F, TIER_SUB, TIER_FLOAT);
    ROW(AGC_OP_MUL_F, TIER_MUL, TIER_FLOAT);
    ROW(AGC_OP_DIV_F, TIER_DIV, TIER_FLOAT);
    ROW(AGC_OP_NEG_F, TIER_NEG, TIER_FLOAT);
    ROW(AGC_OP_LT_F, TIER_LT, TIER_FLOAT);
    ROW(AGC_OP_LE_F, TIER_LE, TIER_FLOAT);
    ROW(AGC_OP_EQ, TIER_EQ, TIER_UNSET);
    ROW(AGC_OP_NE, TIER_NE, TIER_UNSET);
    ROW(AGC_OP_NOT, TIER_NOT, TIER_BOOL);
    ROW(AGC_OP_JUMP, TIER_JUMP, TIER_UNSET);
    ROW(AGC_OP_JUMP_IF_FALSE, TIER_JUMP_FALSE, TIER_BOOL);
    ROW(AGC_OP_JUMP_IF_TRUE, TIER_JUMP_TRUE, TIER_BOOL);
    ROW(AGC_OP_RETURN, TIER_RETURN, TIER_UNSET);
    case AGC_OP_STEP:
      t.op = TIER_STEP;
      t.steps = in.a;
      break;
    case AGC_OP_CALL_BUILTIN:
      t.op = TIER_TO_FLOAT;
      t.a = t.d;
      *type = TIER_INT;
      break;
    case AGC_OP_CONST:
    case AGC_OP_GLOBAL: {
      agc_value v = agc_plain_op(in.op) == AGC_OP_CONST ? p->constants[bx] : p->globals[bx];
      t.op = TIER_CONST;
      t.imm = agc_value_word(v);
      t.type = v.tag <= TIER_FLOAT ? (uint8_t)v.tag : TIER_MIXED;
      break;
    }
    default: break;
  }
#undef ROW
  return t;
}

/* The operands an instruction reads and the register it writes, as sets. */
static uint64_t reads(const tier_instr *t) {
  switch (t->op) {
    case TIER_MOVE: case TIER_NEG: case TIER_NOT: case TIER_TO_FLOAT: return BIT(t->a);
    case TIER_JUMP_FALSE: case TIER_JUMP_TRUE: case TIER_RETURN: return BIT(t->d);
    case TIER_ADD: case TIER_SUB: case TIER_MUL: case TIER_DIV: case TIER_MOD:
    case TIER_LT: case TIER_LE: case TIER_EQ: case TIER_NE: return BIT(t->a) | BIT(t->b);
    default: return 0;
  }
}

static uint64_t writes(const tier_instr *t) {
  return t->op == TIER_NOP || t->op == TIER_STEP || t->op >= TIER_JUMP ? 0 : BIT(t->d);
}

static uint32_t follows(const tier_instr *t, uint32_t pc, uint32_t next[2]) {
  uint32_t n = 0;
  if (t->op != TIER_JUMP && t->op != TIER_RETURN) next[n++] = pc + 1;
  if (t->op == TIER_JUMP || t->op == TIER_JUMP_FALSE || t->op == TIER_JUMP_TRUE) next[n++] = t->to;
  return n;
}

/* Types flow from the arguments of this call to a fixed point; false when an instruction would meet another type than
   its own, or one that is not the same on every path. */
static bool find_types(tier_instr *code, uint8_t *types, const uint8_t *needs, uint32_t count, uint32_t registers) {
  uint8_t out[TIER_REGISTERS];
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t pc = 0; pc < count; pc++) {
      tier_instr *t = &code[pc];
      if (!t->types) continue;
      memcpy(out, t->types, registers);
      uint8_t a = out[t->a];
      if (t->op != TIER_CONST) t->type = needs[pc] != TIER_UNSET ? needs[pc] : t->op == TIER_RETURN ? out[t->d] : a;
      switch (t->op) {
        case TIER_MOVE: case TIER_CONST: case TIER_ADD: case TIER_SUB: case TIER_MUL: case TIER_DIV: case TIER_MOD:
        case TIER_NEG: out[t->d] = t->type; break;
        case TIER_NOT: case TIER_LT: case TIER_LE: case TIER_EQ: case TIER_NE: out[t->d] = TIER_BOOL; break;
        case TIER_TO_FLOAT: out[t->d] = TIER_FLOAT; break;
        default: break;
      }
      uint32_t next[2];
      for (uint32_t k = follows(t, pc, next); k-- > 0;) {
        if (next[k] >= count) return false;
        uint8_t *into = types + (size_t)next[k] * registers;
        if (!code[next[k]].types) {
          code[next[k]].types = memcpy(into, out, registers);
          changed = true;
          continue;
        }
        for (uint32_t r = 0; r < registers; r++)
          if (into[r] != out[r] && into[r] != TIER_MIXED) {
            into[r] = TIER_MIXED;
            changed = true;
          }
      }
    }
  }
  for (uint32_t pc = 0; pc < count; pc++) {
    tier_instr *t = &code[pc];
    if (!t->types) {
      t->op = TIER_DEAD;
      continue;
    }
    if (t->op == TIER_MOVE || t->op == TIER_CONST) continue;
    for (uint64_t set = reads(t); set; set &= set - 1)
      if (t->types[__builtin_ctzll(set)] != t->type || t->type > TIER_FLOAT) return false;
    if ((t->op == TIER_EQ || t->op == TIER_NE) && t->type < TIER_BOOL) return false;
  }
  return true;
}

/* A MOVE or a CONST into a register that nothing reads becomes a NOP. False when a register of mixed type is live. */
static bool find_lives(tier_instr *code, uint32_t count, uint32_t registers) {
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t pc = count; pc-- > 0;) {
      tier_instr *t = &code[pc];
      if (t->op == TIER_DEAD) continue;
      uint32_t next[2];
      uint64_t out = 0;
      for (uint32_t k = follows(t, pc, next); k-- > 0;) out |= code[next[k]].live_in;
      bool drops = (t->op == TIER_MOVE || t->op == TIER_CONST) && !(out & BIT(t->d));
      uint64_t in = drops ? out : (out & ~writes(t)) | reads(t);
      changed |= in != t->live_in;
      t->live_in = in;
      t->live_out = out;
    }
  }
  for (uint32_t pc = 0; pc < count; pc++) {
    tier_instr *t = &code[pc];
    if (t->op == TIER_DEAD) continue;
    if ((t->op == TIER_MOVE || t->op == TIER_CONST) && !(t->live_out & BIT(t->d))) t->op = TIER_NOP;
    for (uint32_t r = 0; r < registers; r++)
      if ((t->live_in & BIT(r)) && t->types[r] > TIER_FLOAT) return false;
  }
  return true;
}

/* From the end to the start, a backward jump marks its loop head before the walk comes to the head. */
static bool find_bounds(tier_instr *code, int32_t *bound, uint32_t count) {
  for (uint32_t pc = count; pc-- > 0;) {
    if (code[pc].op == TIER_DEAD) continue;
    uint32_t next[2];
    int32_t most = 0;
    for (uint32_t k = follows(&code[pc], pc, next); k-- > 0;) {
      code[next[k]].target |= next[k] != pc + 1;
      if (next[k] <= pc) code[next[k]].head = true;
      else if (!code[next[k]].head && bound[next[k]] > most) most = bound[next[k]];
    }
    bound[pc] = most + code[pc].steps;
    if (bound[pc] > TIER_BOUND) return false;
  }
  return true;
}

bool agc_tier_mode(const char *name) {
  const char *mode = getenv("AGENTICA_ASMJIT");
  return mode && strcmp(mode, name) == 0;
}

static agc_aot_status pending(agc_aot_call *call, agc_aot_value *registers) {
  (void)call;
  (void)registers;
  return AGC_AOT_GIVE_UP;
}

static const uint32_t start[1] = {0};

static agc_aot_function *new_kernel(const agc_function *f, uint32_t function) {
  agc_aot_function *k = calloc(1, sizeof *k);
  if (!k) agc_out_of_memory();
  *k = (agc_aot_function){.function = function, .params = f->params, .registers = f->registers,
                          .instructions = f->count, .points = start, .point_count = 1, .enter = pending};
  return k;
}

bool agc_tier_pending(const agc_aot_function *k) { return k->enter == pending; }

static agc_aot_function *compile(const agc_program *p, uint32_t function, const agc_value *R, size_t *size) {
  const agc_function *f = &p->functions[function];
  tier_instr *code = calloc(f->count, sizeof *code);
  uint8_t *types = malloc((size_t)f->count * f->registers + 1), *needs = malloc(f->count);
  int32_t *bound = calloc(f->count, sizeof *bound);
  agc_aot_function *k = NULL;
  void *emitted = NULL;
  if (!code || !types || !needs || !bound) agc_out_of_memory();
  for (uint32_t pc = 0; pc < f->count; pc++) code[pc] = read_instr(p, f->code[pc], &needs[pc]);
  for (uint32_t r = 0; r < f->registers; r++)
    types[r] = r < f->params && R[r].tag <= TIER_FLOAT ? (uint8_t)R[r].tag : TIER_MIXED;
  code[0].types = types;
  if (find_types(code, types, needs, f->count, f->registers) && find_lives(code, f->count, f->registers) &&
      find_bounds(code, bound, f->count)) {
    tier_function t = {code, bound, agc_tier_mode("memory"), agc_tier_mode("idiv"), f->count, f->registers, offsetof(agc_aot_call, left), offsetof(agc_aot_call, kept),
                       offsetof(agc_aot_call, pc), offsetof(agc_aot_call, result)};
    *size = agc_tier_emit(&t, &emitted);
    size_t page = agc_jit_mem_page(), room = (*size + page - 1) / page * page;
    void *place = *size ? agc_jit_mem_reserve(room) : NULL;
    if (*size && place && agc_jit_mem_open(place, room) && agc_tier_copy(emitted, place, *size) &&
        agc_jit_mem_seal(place, room)) {
      k = new_kernel(f, function);
      uint32_t *points = calloc(f->count, sizeof *points), n = 1;
      if (!points) agc_out_of_memory();
      for (uint32_t pc = 1; pc < f->count; pc++)
        if (code[pc].head) points[n++] = pc;
      k->points = points;
      k->point_count = n;
      memcpy(&k->enter, &place, sizeof place);
    }
  }
  free(code);
  free(types);
  free(needs);
  free(bound);
  return k;
}

const agc_aot_function *agc_tier_compile(agc_vm *vm, const agc_aot_function *waiting, const agc_value *R) {
  agc_aot *aot = vm->rt->aot;
  uint32_t function = waiting->function;
  if (!atomic_compare_exchange_strong(&aot->kernels[function], &waiting, NULL)) return NULL;
  uint64_t began = agc_trace_now();
  size_t size = 0;
  const agc_aot_function *k = compile(aot->program, function, R, &size);
  uint64_t ended = agc_trace_now();
  const char *repeat = getenv("AGENTICA_ASMJIT_REPEAT");
  int times = k && repeat ? atoi(repeat) : 0;
  for (int n = 0; n < times; n++) compile(aot->program, function, R, &size);
  uint64_t warm = times ? (agc_trace_now() - ended) / (uint64_t)times : 0;
  const agc_string *name = aot->program->functions[function].name;
  AGC_TRACE(aot->trace, AGC_TRACE_AOT, "asmjit compile function=%.*s instructions=%" PRIu32 " bytes=%zu ns=%" PRIu64
            " warm_ns=%" PRIu64,
            agc_trace_len(name->bytes), name->data, aot->program->functions[function].count, k ? size : 0,
            ended - began, warm);
  if (k)
    atomic_store(&aot->kernels[function], k);
  else
    agc_jit_let_in(vm->rt->jit, function, aot->left_out[function]);
  return k;
}

void agc_tier_use(agc_runtime *rt) {
  const agc_program *p = rt->program;
  agc_aot *aot = agc_alloc(sizeof *aot);
  aot->kernels = agc_alloc_atomic(agc_size_mul(p->function_count, sizeof *aot->kernels));
  aot->program = p;
  aot->trace = &rt->trace;
  aot->tier = true;
  aot->long_turns = agc_tier_mode("long");
  bool any = false, loops;
  for (uint32_t k = 0; k < p->function_count; k++) {
    bool fits = k != p->entry && reads_all(p, &p->functions[k], &loops) && loops;
    atomic_init(&aot->kernels[k], fits ? new_kernel(&p->functions[k], k) : NULL);
    any |= fits;
  }
  if (any) agc_aot_use(rt, aot);
}
