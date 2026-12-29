/*
 * AsmJit's side of the JIT (docs/vm/05-values-execution-builtins.md §6.4), in C: a function's bytecode turned into the
 * instructions of asmjit_emit.h, for asmjit_emit.cc to write, with what the generator needs to keep numbers in machine
 * registers. Three analyses, each a fixed point over the bytecode: the live registers and the type that later
 * instructions need of each one (backward), and the tags known on every path (forward). A number that is known lives in
 * a machine register and goes to the frame only at an exit or where C reads it; every other value stays in the frame.
 * Core layer.
 */
#include "asmjit_emit.h"
#include "jit.h"

#include <string.h>

#if AGC_JIT_ASMJIT

#define SAME_TAG(name, tag) \
  _Static_assert((int)ASM_T_##name == (int)AGC_T_##tag, "asmjit_emit.h names the tags of value.h")
SAME_TAG(VOID, VOID);
SAME_TAG(NIL, NIL);
SAME_TAG(BOOL, BOOL);
SAME_TAG(INT, INT);
SAME_TAG(FLOAT, FLOAT);
SAME_TAG(STRING, STRING);
SAME_TAG(LIST, LIST);
SAME_TAG(STRUCT, STRUCT);
SAME_TAG(ENUM, ENUM);
SAME_TAG(RESULT, RESULT);
SAME_TAG(BYTES, BYTES);
SAME_TAG(FLOAT32, FLOAT32);

/* The most cells of the table of tags (jump targets times registers); past it no tag is known at a jump target. */
#define MAX_STATES ((size_t)1 << 20)
#define UNSEEN 0xFE

/* What is needed of a register's value later, before anything writes it again: that it is an Int, a Bool or a Float,
   or that it is something else (`other`). */
typedef struct {
  uint64_t ints, bools, floats, other;
} needs;

typedef struct {
  const agc_program *p;
  const agc_function *f;
  agc_asm_instr *code;
  agc_asm_facts *facts;
  needs *needs;
  uint8_t *tags, *states, *slots;
  uint32_t *targets; /* of each JUMP_VARIANT at pc, from targets[pc] on: `code` is not scanned for pointers */
  uint32_t *row; /* of a jump target: its row in `states` */
  uint32_t count, registers;
  agc_asm_function *out;
} lowering;

/* The walk of section 5. */
typedef struct {
  uint64_t *set; /* the registers that hold a leftover */
  uint32_t registers;
  bool read;
} leftovers;

static uint32_t bx_of(agc_instr in) { return (uint32_t)in.b | ((uint32_t)in.c << 16); }

static uint64_t address(const void *p) { return (uint64_t)(uintptr_t)p; }

static uint64_t bit(const lowering *w, uint32_t r) {
  uint32_t slot = r < w->registers ? w->slots[r] : AGC_ASM_TRACKED;
  return slot < AGC_ASM_TRACKED ? (uint64_t)1 << slot : 0;
}

/* The tracked registers from FIRST on, N of them. */
static uint64_t window(const lowering *w, uint32_t first, uint32_t n) {
  uint64_t set = 0;
  for (uint32_t k = 0; k < w->out->tracked; k++)
    if (w->out->registers[k] >= first && w->out->registers[k] - first < n) set |= (uint64_t)1 << k;
  return set;
}

/* 1. The instructions. */

static bool lower_helper(agc_asm_instr *t, agc_opcode op) {
  agc_status (*one)(agc_vm *, agc_value *, const agc_value *) = NULL;
  agc_status (*two)(agc_vm *, agc_value *, const agc_value *, const agc_value *) = NULL;
  uint8_t result = ASM_T_UNKNOWN;
  switch (op) {
    case AGC_OP_TO_TEXT: one = agc_op_to_text; result = AGC_T_STRING; break;
    case AGC_OP_ADD_U: two = agc_op_add_u; result = AGC_T_UINT64; break;
    case AGC_OP_SUB_U: two = agc_op_sub_u; result = AGC_T_UINT64; break;
    case AGC_OP_MUL_U: two = agc_op_mul_u; result = AGC_T_UINT64; break;
    case AGC_OP_DIV_U: two = agc_op_div_u; result = AGC_T_UINT64; break;
    case AGC_OP_MOD_U: two = agc_op_mod_u; result = AGC_T_UINT64; break;
    case AGC_OP_LT_U: two = agc_op_lt_u; result = AGC_T_BOOL; break;
    case AGC_OP_LE_U: two = agc_op_le_u; result = AGC_T_BOOL; break;
    case AGC_OP_SAME: two = agc_op_same; result = AGC_T_BOOL; break;
    case AGC_OP_CONCAT: two = agc_op_concat; result = AGC_T_STRING; break;
    case AGC_OP_MAP_GET: two = agc_op_map_get; break;
    default: return false;
  }
  bool charged = op == AGC_OP_TO_TEXT || op == AGC_OP_SAME || op == AGC_OP_CONCAT || op == AGC_OP_MAP_GET;
  t->op = ASM_HELPER;
  t->flags = (uint8_t)((two ? ASM_TWO : 0) | (charged ? ASM_CHARGED : 0));
  t->p = one ? (uint64_t)(uintptr_t)one : (uint64_t)(uintptr_t)two;
  t->result = result;
  return true;
}

static void make(agc_asm_instr *t, uint8_t result, uint32_t flags, uint32_t at, uint32_t n) {
  t->op = ASM_MAKE;
  t->result = result;
  t->flags = (uint8_t)flags;
  t->at = at;
  t->n = n;
}

static void lower_builtin(const lowering *w, agc_asm_instr *t, agc_instr in, uint32_t pc) {
  const agc_program *p = w->p;
  uint32_t bx = bx_of(in);
  /* The loader checks bx; the C tests' hand-made code may have no builtin table. */
  const agc_builtin *b = bx < p->builtin_count ? p->builtins[bx] : NULL;
  const agc_jit_plain *plain = b ? agc_jit_plain_of(b) : NULL;
  if (!b) return;
  t->at = in.a;
  t->n = b->arity;
  t->p = address(b);
  t->q = ((uint64_t)w->f->spans[pc] << 32) | (pc + 1);
  if (plain) {
    t->op = ASM_PLAIN;
    t->tb = plain->tags[0];
    t->tc = plain->tags[1];
    t->flags = plain->one_char ? ASM_ONE_CHAR : 0;
    if (plain->inline_kind == AGC_JIT_CALL_PLAIN) return;
    t->op = plain->inline_kind == AGC_JIT_BYTES_AT ? ASM_BYTES_AT : ASM_LENGTH;
    t->n = 0;
    t->b = in.a;
    t->c = (uint16_t)(in.a + 1);
    t->x = plain->inline_kind == AGC_JIT_LIST_SIZE ? AGC_T_LIST : AGC_T_BYTES;
    t->result = AGC_T_INT;
  } else if (b->leaf && b->arity == 1 && b->name && strcmp(b->name, "Float.from_int") == 0) {
    t->op = ASM_TO_FLOAT;
    t->n = 0;
    t->b = in.a;
    t->result = AGC_T_FLOAT;
  } else if (b->direct || b->leaf) {
    t->op = b->leaf ? ASM_LEAF : ASM_BUILTIN;
  } else if (b->native && b->native != AGC_NATIVE_STEPPER) {
    t->op = ASM_BLOCK;
  }
}

/* The targets of the JUMP_VARIANT at PC, or false when its table is not all JUMPs inside the function: the loader
   checks it, the C tests' hand-made code may not. */
static bool lower_variants(const lowering *w, agc_asm_instr *t, agc_instr in, uint32_t pc) {
  if (!in.c || (uint64_t)pc + 1 + in.c >= w->count) return false;
  uint32_t *targets = w->targets + pc;
  for (uint32_t k = 0; k < in.c; k++) {
    agc_instr jump = w->f->code[pc + 1 + k];
    targets[k] = bx_of(jump);
    if (jump.op != AGC_OP_JUMP || targets[k] >= w->count) return false;
  }
  t->op = ASM_JUMP_VARIANT;
  t->p = address(targets);
  t->x = pc + 1 + in.c;
  return true;
}

static void lower_one(const lowering *w, const agc_jit *jit, uint32_t pc) {
  static const uint8_t numbers[] = {
    [AGC_OP_ADD_I] = ASM_ADD,  [AGC_OP_SUB_I] = ASM_SUB,  [AGC_OP_MUL_I] = ASM_MUL,  [AGC_OP_DIV_I] = ASM_DIV,
    [AGC_OP_MOD_I] = ASM_MOD,  [AGC_OP_NEG_I] = ASM_NEG,  [AGC_OP_LT_I] = ASM_LT,    [AGC_OP_LE_I] = ASM_LE,
    [AGC_OP_ADD_F] = ASM_FADD, [AGC_OP_SUB_F] = ASM_FSUB, [AGC_OP_MUL_F] = ASM_FMUL, [AGC_OP_DIV_F] = ASM_FDIV,
    [AGC_OP_NEG_F] = ASM_FNEG, [AGC_OP_LT_F] = ASM_FLT,   [AGC_OP_LE_F] = ASM_FLE};
  const agc_program *p = w->p;
  agc_instr in = w->f->code[pc];
  agc_opcode op = (agc_opcode)agc_plain_op(in.op);
  uint32_t bx = bx_of(in);
  agc_asm_instr *t = &w->code[pc];
  *t = (agc_asm_instr){.op = ASM_LEAVE, .status = AGC_JIT_EXIT_INTERPRET, .tb = ASM_T_UNKNOWN, .tc = ASM_T_UNKNOWN,
                        .result = ASM_T_UNKNOWN, .a = in.a, .b = in.b, .c = in.c};
  if (op < sizeof numbers && numbers[op]) {
    t->op = numbers[op];
    bool compare = op == AGC_OP_LT_I || op == AGC_OP_LE_I || op == AGC_OP_LT_F || op == AGC_OP_LE_F;
    t->result = compare ? AGC_T_BOOL : op < AGC_OP_ADD_F ? AGC_T_INT : AGC_T_FLOAT;
    return;
  }
  if (lower_helper(t, op)) return;
  /* An index past its table is hand-made code of the C tests, which the loader rejects: it leaves. */
  switch (op) {
    case AGC_OP_MOVE: t->op = ASM_MOVE; break;
    case AGC_OP_CONST:
      if (bx >= p->constant_count) break;
      t->op = ASM_CONST;
      t->p = address(&p->constants[bx]);
      t->q = agc_value_word(p->constants[bx]);
      t->result = (uint8_t)p->constants[bx].tag;
      break;
    case AGC_OP_GLOBAL:
      if (bx >= p->global_count) break;
      t->op = ASM_GLOBAL;
      t->p = address(&p->globals[bx]);
      break;
    case AGC_OP_STEP:
      t->op = ASM_STEP;
      t->x = in.a;
      break;
    case AGC_OP_EQ: t->op = ASM_EQ, t->result = AGC_T_BOOL; break;
    case AGC_OP_NE: t->op = ASM_NE, t->result = AGC_T_BOOL; break;
    case AGC_OP_NOT: t->op = ASM_NOT, t->result = AGC_T_BOOL; break;
    case AGC_OP_IS_VARIANT: t->op = ASM_IS_VARIANT, t->result = AGC_T_BOOL; break;
    case AGC_OP_IS_OK: t->op = ASM_IS_OK, t->result = AGC_T_BOOL; break;
    case AGC_OP_LIST_LEN:
      t->op = ASM_LENGTH;
      t->result = AGC_T_INT;
      t->x = AGC_T_LIST;
      t->status = AGC_STATUS_WRONG_TAG;
      break;
    case AGC_OP_LIST_GET: t->op = ASM_LIST_GET; break;
    case AGC_OP_PAYLOAD: t->op = ASM_PAYLOAD; break;
    case AGC_OP_RESULT_VALUE: t->op = ASM_RESULT_VALUE; break;
    case AGC_OP_TRY:
    case AGC_OP_TRY_STEP: t->op = ASM_TRY; break;
    case AGC_OP_FIELD: t->op = ASM_FIELD; break;
    case AGC_OP_LIST:
      make(t, AGC_T_LIST, ASM_WITH_VM | ASM_WITH_B, in.b, in.c);
      t->p = (uint64_t)(uintptr_t)agc_op_list;
      t->x = in.c;
      break;
    case AGC_OP_MAP:
      make(t, AGC_T_MAP, ASM_WITH_VM | ASM_WITH_B | ASM_STATUS, in.b, 2 * (uint32_t)in.c);
      t->p = (uint64_t)(uintptr_t)agc_jit_map;
      t->x = in.c;
      break;
    case AGC_OP_STRUCT:
      if (in.c >= p->struct_count) break;
      make(t, AGC_T_STRUCT, ASM_WITH_B | ASM_WITH_Q, in.b, p->structs[in.c].count);
      t->p = (uint64_t)(uintptr_t)agc_op_struct;
      t->x = in.c;
      t->q = p->structs[in.c].count;
      break;
    case AGC_OP_CLOSURE:
      if (bx >= p->function_count) break;
      make(t, AGC_T_FN, ASM_WITH_Q, in.a, p->functions[bx].captures);
      t->p = (uint64_t)(uintptr_t)agc_op_closure;
      t->x = bx;
      t->q = p->functions[bx].captures;
      break;
    case AGC_OP_CALL:
    case AGC_OP_TAIL_CALL:
      if (op == AGC_OP_CALL) t->status = AGC_JIT_EXIT_CALL;
      if (bx >= p->function_count) break;
      t->op = op == AGC_OP_CALL ? ASM_CALL : &p->functions[bx] == w->f ? ASM_TAIL_SELF : ASM_TAIL_CALL;
      t->x = bx;
      t->p = address(&jit->code[bx]);
      t->q = p->functions[bx].registers;
      t->at = in.a;
      t->n = p->functions[bx].params;
      break;
    case AGC_OP_CALL_VALUE:
      t->op = ASM_CALL_VALUE;
      t->x = in.b;
      t->at = in.a;
      t->n = (uint32_t)in.b + 1;
      break;
    case AGC_OP_CALL_BUILTIN: lower_builtin(w, t, in, pc); break;
    case AGC_OP_JUMP:
    case AGC_OP_JUMP_IF_FALSE:
    case AGC_OP_JUMP_IF_TRUE:
      if (bx >= w->count) break;
      t->op = op == AGC_OP_JUMP ? ASM_JUMP : ASM_BRANCH;
      t->flags = op == AGC_OP_JUMP_IF_TRUE ? ASM_WHEN : 0;
      t->x = bx;
      break;
    case AGC_OP_JUMP_VARIANT: lower_variants(w, t, in, pc); break;
    case AGC_OP_RETURN: t->op = ASM_RETURN; break;
    case AGC_OP_STRUCT_WITH:
      if (in.c >= p->update_count) break;
      make(t, AGC_T_STRUCT, ASM_WITH_VM | ASM_WITH_B | ASM_WITH_Q | ASM_STATUS, in.b, 1 + p->updates[in.c].count);
      t->p = (uint64_t)(uintptr_t)agc_jit_struct_with;
      t->q = address(&p->updates[in.c]);
      break;
    case AGC_OP_ENUM:
      if (in.c >= p->variant_count) break;
      make(t, AGC_T_ENUM, ASM_WITH_B | ASM_WITH_Q | ASM_Q_FIRST, in.b, p->variants[in.c].arity);
      t->p = (uint64_t)(uintptr_t)agc_op_enum;
      t->q = address(&p->variants[in.c]);
      t->x = in.c;
      break;
    default: break;
  }
}

static bool falls_through(const agc_asm_instr *t) {
  return t->op != ASM_JUMP && t->op != ASM_JUMP_VARIANT && t->op != ASM_RETURN && t->op != ASM_TAIL_CALL &&
         t->op != ASM_TAIL_SELF;
}

/* The places that T jumps to: jump_to(T, 0 .. jumps(T) - 1). */
static uint32_t jumps(const agc_asm_instr *t) {
  return t->op == ASM_JUMP || t->op == ASM_BRANCH ? 1 : t->op == ASM_JUMP_VARIANT ? (uint32_t)t->c + 1 : 0;
}
static uint32_t jump_to(const agc_asm_instr *t, uint32_t k) {
  return k ? ((const uint32_t *)(uintptr_t)t->p)[k - 1] : t->x;
}

/* A chain of reads of the register that the read before it wrote is one instruction: only the last value is written. */
static void join_fields(lowering *w) {
  for (uint32_t pc = 0; pc < w->count; pc++) {
    if (w->code[pc].op != ASM_FIELD) continue;
    uint32_t last = pc;
    while (last + 1 < w->count && !w->code[last + 1].target && agc_reads_on(w->f->code[pc], w->f->code[last + 1]))
      w->code[++last].op = ASM_SKIP;
    w->code[pc].x = last - pc;
    pc = last;
  }
}

/* 2. What each instruction reads and writes. */

static bool writes(const agc_asm_instr *t) {
  return t->op >= ASM_MOVE && t->op <= ASM_CALL_VALUE;
}

/* True for an instruction that runs other code of the program or a builtin, or charges the turn: next_stop is right in
   memory there, and the registers from R[a] on may change. */
static bool calls(const agc_asm_instr *t) {
  return (t->op >= ASM_BUILTIN && t->op <= ASM_TAIL_SELF) || t->op == ASM_LEAVE || t->op == ASM_RETURN ||
         (t->op == ASM_MAKE && t->flags & ASM_STATUS);
}

static bool reads_b(const agc_asm_instr *t) {
  return t->op == ASM_MOVE || (t->op >= ASM_ADD && t->op <= ASM_HELPER);
}
static bool reads_c(const agc_asm_instr *t) {
  if (t->op == ASM_HELPER) return t->flags & ASM_TWO;
  return (t->op >= ASM_ADD && t->op <= ASM_FLE && t->op != ASM_NEG && t->op != ASM_FNEG) || t->op == ASM_BYTES_AT ||
         t->op == ASM_LIST_GET;
}
static bool reads_a(const agc_asm_instr *t) {
  return t->op == ASM_BRANCH || t->op == ASM_RETURN || t->op == ASM_JUMP_VARIANT;
}

/* The tag that T needs of R[b] (of R[a] for a BRANCH) or, with C, of R[c]; UNKNOWN when any will do. */
static uint8_t needed(const lowering *w, const agc_asm_instr *t, bool c) {
  if (t->op >= ASM_ADD && t->op <= ASM_LE) return AGC_T_INT;
  if (t->op >= ASM_FADD && t->op <= ASM_FLE) return w->out->floats ? AGC_T_FLOAT : ASM_T_UNKNOWN;
  if (c) return t->op == ASM_BYTES_AT || t->op == ASM_LIST_GET ? AGC_T_INT : ASM_T_UNKNOWN;
  switch (t->op) {
    case ASM_TO_FLOAT: return AGC_T_INT;
    case ASM_BRANCH:
    case ASM_NOT: return AGC_T_BOOL;
    case ASM_LENGTH: return (uint8_t)t->x;
    case ASM_BYTES_AT: return AGC_T_BYTES;
    case ASM_LIST_GET: return AGC_T_LIST;
    case ASM_FIELD: return AGC_T_STRUCT;
    case ASM_PAYLOAD:
    case ASM_JUMP_VARIANT:
    case ASM_IS_VARIANT: return AGC_T_ENUM;
    case ASM_IS_OK:
    case ASM_RESULT_VALUE:
    case ASM_TRY: return AGC_T_RESULT;
    default: return ASM_T_UNKNOWN;
  }
}

/* 3. Lives and needs, backward. */

static void need(needs *n, uint64_t r, uint8_t tag) {
  if (tag == AGC_T_INT) n->ints |= r;
  else if (tag == AGC_T_BOOL) n->bools |= r;
  else if (tag == AGC_T_FLOAT) n->floats |= r;
  else if (tag != ASM_T_UNKNOWN) n->other |= r;
}

static uint8_t need_of(const needs *n, uint64_t r) {
  bool i = n->ints & r, b = n->bools & r, f = n->floats & r;
  if (n->other & r || i + b + f != 1) return ASM_T_UNKNOWN;
  return i ? AGC_T_INT : b ? AGC_T_BOOL : AGC_T_FLOAT;
}

/* EQ and NE with a constant that is no number (`x == nil`): the other operand may be no number either. */
static void compared(const lowering *w, needs *n, uint32_t pc, uint32_t r, uint32_t other) {
  for (uint32_t k = pc; k-- > 0 && pc - k <= 3;) {
    const agc_asm_instr *t = &w->code[k];
    if (!writes(t) || t->a != other) continue;
    if (t->op == ASM_CONST && t->result != AGC_T_INT && t->result != AGC_T_BOOL && t->result != AGC_T_FLOAT)
      n->other |= bit(w, r);
    return;
  }
}

static void before(const lowering *w, uint32_t pc, uint64_t *live, needs *n) {
  const agc_asm_instr *t = &w->code[pc];
  if (t->op == ASM_SKIP) return;
  uint64_t a = bit(w, t->a), b = bit(w, t->b), c = bit(w, t->c);
  if (writes(t)) {
    needs of = *n;
    *live &= ~a;
    n->ints &= ~a;
    n->bools &= ~a;
    n->floats &= ~a;
    n->other &= ~a;
    if (t->op == ASM_MOVE) {
      if (of.ints & a) n->ints |= b;
      if (of.bools & a) n->bools |= b;
      if (of.floats & a) n->floats |= b;
      if (of.other & a) n->other |= b;
    }
  }
  if (t->op == ASM_LEAVE) *live = ~(uint64_t)0;
  if (reads_a(t)) {
    *live |= a;
    need(n, a, needed(w, t, false));
  }
  if (reads_b(t)) {
    *live |= b;
    need(n, b, needed(w, t, false));
  }
  if (reads_c(t)) {
    *live |= c;
    need(n, c, needed(w, t, true));
  }
  if (t->op == ASM_EQ || t->op == ASM_NE) {
    compared(w, n, pc, t->b, t->c);
    compared(w, n, pc, t->c, t->b);
  }
  if (t->n) *live |= window(w, t->at, t->n);
  if (t->op == ASM_TAIL_SELF) *live |= w->facts[0].live & ~window(w, 0, t->n);
}

static void find_lives(lowering *w) {
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t pc = w->count; pc-- > 0;) {
      const agc_asm_instr *t = &w->code[pc];
      uint64_t live = falls_through(t) ? w->facts[pc + 1].live : 0;
      needs n = falls_through(t) ? w->needs[pc + 1] : (needs){0};
      for (uint32_t k = 0; k < jumps(t); k++) {
        uint32_t to = jump_to(t, k);
        const needs *more = &w->needs[to];
        live |= w->facts[to].live;
        n = (needs){n.ints | more->ints, n.bools | more->bools, n.floats | more->floats, n.other | more->other};
      }
      before(w, pc, &live, &n);
      changed |= live != w->facts[pc].live || memcmp(&n, &w->needs[pc], sizeof n) != 0;
      w->facts[pc].live = live;
      w->needs[pc] = n;
    }
  }
}

/* 4. Known tags, forward. */

static void know(lowering *w, uint32_t r, uint8_t tag) {
  if (r < w->registers) w->tags[r] = tag;
}
static uint8_t known(const lowering *w, uint32_t r) { return r < w->registers ? w->tags[r] : ASM_T_UNKNOWN; }

static bool is_number(uint8_t tag) { return tag == AGC_T_INT || tag == AGC_T_BOOL || tag == AGC_T_FLOAT; }

/* Whether the code of T may check the tag of its own result (`guard`). */
static bool may_guard(const agc_asm_instr *t) {
  switch (t->op) {
    case ASM_MOVE:
    case ASM_GLOBAL:
    case ASM_LIST_GET:
    case ASM_FIELD:
    case ASM_PAYLOAD:
    case ASM_RESULT_VALUE:
    case ASM_TRY:
    case ASM_HELPER:
    case ASM_PLAIN:
    case ASM_BUILTIN:
    case ASM_LEAF:
    case ASM_BLOCK:
    case ASM_CALL:
    case ASM_CALL_VALUE: return true;
    default: return false;
  }
}

/* An operand has another tag on every path: the instruction fails, in the interpreter when that has more to say. */
static void always_fails(agc_asm_instr *t) {
  bool on_ints = t->op >= ASM_ADD && t->op <= ASM_LE;
  *t = (agc_asm_instr){.op = ASM_LEAVE, .status = on_ints ? AGC_STATUS_WRONG_TAG : AGC_JIT_EXIT_INTERPRET,
                       .target = t->target, .entry = t->entry};
}

/* The tags after instruction PC, from those before it; notes in T what the generator reads. An operand whose tag was
   checked has it from then on, as the interpreter fails on any other. */
static void track(lowering *w, uint32_t pc, bool last) {
  agc_asm_instr *t = &w->code[pc];
  if (t->op == ASM_SKIP) return;
  uint8_t tb = known(w, reads_a(t) ? t->a : t->b), tc = known(w, t->c);
  if (t->op != ASM_PLAIN) {
    t->tb = tb;
    t->tc = tc;
  }
  uint8_t first = needed(w, t, false), second = needed(w, t, true);
  if ((first != ASM_T_UNKNOWN && tb != ASM_T_UNKNOWN && tb != first) ||
      (second != ASM_T_UNKNOWN && reads_c(t) && tc != ASM_T_UNKNOWN && tc != second)) {
    if (last) always_fails(t);
    first = second = ASM_T_UNKNOWN;
  }
  if (first != ASM_T_UNKNOWN) know(w, reads_a(t) ? t->a : t->b, first);
  if (second != ASM_T_UNKNOWN && reads_c(t)) know(w, t->c, second);
  if (calls(t))
    for (uint32_t r = t->a; r < w->registers; r++) w->tags[r] = ASM_T_UNKNOWN;
  if (!writes(t)) return;
  uint8_t result = t->guard ? ASM_T_UNKNOWN : t->result;
  if (t->op == ASM_MOVE) result = tb;
  if (t->op >= ASM_FADD && t->op <= ASM_FNEG && !w->out->floats)
    result = tb == AGC_T_FLOAT && (t->op == ASM_FNEG || tc == AGC_T_FLOAT) ? AGC_T_FLOAT : ASM_T_UNKNOWN;
  t->guard = false;
  if (result == ASM_T_UNKNOWN && may_guard(t) && pc + 1 < w->count) {
    result = need_of(&w->needs[pc + 1 + (t->op == ASM_FIELD ? t->x : 0)], bit(w, t->a));
    t->guard = result != ASM_T_UNKNOWN;
  }
  t->result = result;
  know(w, t->a, result);
}

/* The tags at the jump target TO, met with those of one more path to it. */
static bool meet(lowering *w, uint32_t to) {
  bool changed = false;
  if (!w->states) return false;
  uint8_t *state = w->states + (size_t)w->row[to] * w->registers;
  for (uint32_t r = 0; r < w->registers; r++) {
    uint8_t tag = state[r] == UNSEEN || state[r] == w->tags[r] ? w->tags[r] : ASM_T_UNKNOWN;
    changed |= tag != state[r];
    state[r] = tag;
  }
  return changed;
}

/* Whether an exit at T comes back to the instruction after it. */
static bool comes_back(const agc_asm_instr *t) {
  if (t->op == ASM_STEP) return true;
  if (t->op == ASM_HELPER) return t->flags & ASM_CHARGED;
  if (t->op == ASM_EQ || t->op == ASM_NE) return t->tb != t->tc || !is_number(t->tb);
  return calls(t);
}

/* One walk along the code with the tags of each path; answers whether the tags of a jump target changed. In the LAST
   walk it notes what the generator reads: the numbers known at each label, and the entries. */
static bool pass_tags(lowering *w, bool last) {
  bool changed = false, live = true;
  memset(w->tags, ASM_T_UNKNOWN, w->registers);
  for (uint32_t r = 0; r < w->registers && r < w->f->params + w->f->captures; r++)
    w->tags[r] = need_of(&w->needs[0], bit(w, r));
  for (uint32_t pc = 0; pc < w->count; pc++) {
    agc_asm_instr *t = &w->code[pc];
    if (t->target) {
      if (live) changed |= meet(w, pc);
      if (w->states) {
        memcpy(w->tags, w->states + (size_t)w->row[pc] * w->registers, w->registers);
        live = !w->registers || w->tags[0] != UNSEEN;
      } else {
        memset(w->tags, ASM_T_UNKNOWN, w->registers);
        live = true;
      }
    }
    if (last && !live) *t = (agc_asm_instr){.op = ASM_SKIP};
    if (!live) continue;
    if (last && (!pc || t->target || t->entry))
      for (uint32_t k = 0; k < w->out->tracked; k++) {
        uint8_t tag = w->tags[w->out->registers[k]];
        uint64_t r = (uint64_t)1 << k;
        if (tag == AGC_T_INT) w->facts[pc].ints |= r;
        else if (tag == AGC_T_BOOL) w->facts[pc].bools |= r;
        else if (tag == AGC_T_FLOAT) w->facts[pc].floats |= r;
      }
    if (last && t->op == ASM_PLAIN) {
      if (known(w, t->a) == t->tb) t->tb = ASM_T_VOID;
      if (known(w, t->a + 1u) == t->tc) t->tc = ASM_T_VOID;
    }
    track(w, pc, last);
    if (last && pc + 1 < w->count && w->code[pc + 1].op != ASM_SKIP && comes_back(t))
      w->code[pc + 1].entry = true;
    for (uint32_t k = 0; k < jumps(t); k++) changed |= meet(w, jump_to(t, k));
    live = falls_through(t);
  }
  return changed;
}

static void find_tags(lowering *w) {
  size_t targets = 0;
  w->row = agc_alloc_atomic(agc_size_mul(w->count, sizeof *w->row));
  for (uint32_t pc = 0; pc < w->count; pc++)
    if (w->code[pc].target) w->row[pc] = (uint32_t)targets++;
  size_t cells = agc_size_mul(targets, w->registers);
  if (cells <= MAX_STATES) {
    w->states = agc_alloc_atomic(cells + 1);
    memset(w->states, UNSEEN, cells + 1);
    while (pass_tags(w, false)) {
    }
  }
  pass_tags(w, true);
}

/* 5. Leftovers. A call leaves in the caller's registers above its window what the callee had in them, and a frame
   starts with what an earlier one left in its registers. The front end never reads one, but hand-made bytecode may, and
   gets what the interpreter's frame holds (#807). */

static void sees(leftovers *l, uint32_t first, uint32_t n) {
  for (uint32_t r = first; r < l->registers && r - first < n; r++) l->read |= l->set[r / 64] >> (r % 64) & 1;
}
static void sets(leftovers *l, uint32_t first, uint32_t n) {
  for (uint32_t r = first; r < l->registers && r - first < n; r++) l->set[r / 64] &= ~((uint64_t)1 << (r % 64));
}
static void leaves_from(leftovers *l, uint32_t first) {
  for (uint32_t r = first; r < l->registers; r++) l->set[r / 64] |= (uint64_t)1 << (r % 64);
}

/* What the instruction IN reads and writes, as the loader checks its operands. */
static void run_over(leftovers *l, const agc_program *p, agc_instr in) {
  uint32_t bx = bx_of(in);
  const agc_builtin *b = NULL;
  switch (agc_plain_op(in.op)) {
    case AGC_OP_STEP:
    case AGC_OP_JUMP: return;
    case AGC_OP_CONST:
    case AGC_OP_GLOBAL: break;
    case AGC_OP_GLOBAL_SET:
    case AGC_OP_JUMP_IF_FALSE:
    case AGC_OP_JUMP_IF_TRUE:
    case AGC_OP_JUMP_VARIANT:
    case AGC_OP_RETURN:
    case AGC_OP_NO_MATCH: sees(l, in.a, 1); return;
    case AGC_OP_MOVE:
    case AGC_OP_NEG_I:
    case AGC_OP_NEG_F:
    case AGC_OP_NOT:
    case AGC_OP_TO_TEXT:
    case AGC_OP_INSPECT:
    case AGC_OP_LIST_LEN:
    case AGC_OP_TRY:
    case AGC_OP_TRY_STEP:
    case AGC_OP_IS_OK:
    case AGC_OP_RESULT_VALUE:
    case AGC_OP_FIELD:
    case AGC_OP_PAYLOAD:
    case AGC_OP_IS_VARIANT: sees(l, in.b, 1); break;
    case AGC_OP_LIST: sees(l, in.b, in.c); break;
    case AGC_OP_MAP: sees(l, in.b, 2 * (uint32_t)in.c); break;
    case AGC_OP_STRUCT: sees(l, in.b, in.c < p->struct_count ? p->structs[in.c].count : 0); break;
    case AGC_OP_ENUM: sees(l, in.b, in.c < p->variant_count ? p->variants[in.c].arity : 0); break;
    case AGC_OP_STRUCT_WITH: sees(l, in.b, in.c < p->update_count ? 1 + p->updates[in.c].count : 0); break;
    case AGC_OP_CLOSURE: sees(l, in.a, bx < p->function_count ? p->functions[bx].captures : 0); break;
    case AGC_OP_RANGE: sees(l, in.b, 2); break;
    case AGC_OP_RANGE_BOUNDS:
      sees(l, in.b, 1);
      sets(l, in.a, 3);
      return;
    case AGC_OP_CALL_VALUE:
      sees(l, in.a, (uint32_t)in.b + 1);
      leaves_from(l, in.a);
      break;
    case AGC_OP_CALL:
    case AGC_OP_TAIL_CALL:
      sees(l, in.a, bx < p->function_count ? p->functions[bx].params : 0);
      leaves_from(l, in.a);
      break;
    case AGC_OP_CALL_BUILTIN:
      b = bx < p->builtin_count ? p->builtins[bx] : NULL;
      if (!b) break;
      sees(l, in.a, b->arity);
      if (b->native) leaves_from(l, in.a);
      break;
    default:
      sees(l, in.b, 1);
      sees(l, in.c, 1);
      break;
  }
  sets(l, in.a, 1);
}

/* Whether some path through F reads a leftover: a forward walk with the leftovers of every path to each jump target,
   again while a backward jump brings more. */
static bool reads_leftover(const agc_program *p, const agc_function *f) {
  size_t words = f->registers / 64 + 1, rows = 1;
  uint32_t *row = agc_alloc_atomic(agc_size_mul(f->count, sizeof *row));
  memset(row, 0, f->count * sizeof *row);
  for (uint32_t pc = 0; pc < f->count; pc++) {
    agc_instr in = f->code[pc];
    if (in.op >= AGC_OP_JUMP && in.op <= AGC_OP_JUMP_IF_TRUE && bx_of(in) < f->count && !row[bx_of(in)])
      row[bx_of(in)] = (uint32_t)rows++;
  }
  if (agc_size_mul(rows, words) > MAX_STATES / 8) return true;
  uint64_t *at = agc_alloc_atomic(rows * words * sizeof *at); /* row 0: the walk's own */
  bool *reached = agc_alloc_atomic(rows);
  memset(at, 0, rows * words * sizeof *at);
  memset(reached, 0, rows);
  leftovers l = {.set = at, .registers = f->registers};
  for (bool again = true; again && !l.read;) {
    uint32_t table = 0;
    bool live = true;
    again = false;
    memset(at, 0, words * sizeof *at);
    leaves_from(&l, f->params + f->captures);
    for (uint32_t pc = 0; pc < f->count; pc++) {
      agc_instr in = f->code[pc];
      if (row[pc]) {
        uint64_t *here = at + row[pc] * words;
        for (size_t k = 0; k < words; k++) at[k] = here[k] |= live ? at[k] : 0;
        reached[row[pc]] |= live;
        live = reached[row[pc]];
      }
      if (!live) continue;
      run_over(&l, p, in);
      if (in.op >= AGC_OP_JUMP && in.op <= AGC_OP_JUMP_IF_TRUE && bx_of(in) < f->count) {
        uint32_t to = row[bx_of(in)];
        for (size_t k = 0; k < words; k++) {
          again |= bx_of(in) <= pc && (at[k] & ~at[to * words + k]);
          at[to * words + k] |= at[k];
        }
        again |= bx_of(in) <= pc && !reached[to];
        reached[to] = true;
      }
      /* The JUMPs of a variant table each run with the same registers, and so does what follows the table. */
      if (in.op == AGC_OP_JUMP_VARIANT) table = pc + in.c;
      live = (in.op != AGC_OP_JUMP || pc <= table) && in.op != AGC_OP_RETURN && in.op != AGC_OP_TAIL_CALL &&
             in.op != AGC_OP_NO_MATCH;
    }
  }
  return l.read;
}

bool agc_asmjit_reads_leftovers(const agc_program *p) {
  for (uint32_t k = 0; k < p->function_count; k++)
    if (p->functions[k].count && reads_leftover(p, &p->functions[k])) return true;
  return false;
}

/* 6. Code that nothing reaches, such as what follows a `while true`, becomes ASM_SKIP without a label. It must:
   AsmJit's register allocator crashes on a block that no path reaches and that jumps to one that is reached. So
   asmjit_emit.cc writes a jump, or falls through, on both sides of every BRANCH, and this pass, over the same edges, is
   the one place that decides what is left out. A path starts at instruction 0 and at each entry. */
static void drop_unreached(lowering *w) {
  uint32_t *todo = agc_alloc_atomic(agc_size_mul(w->count, sizeof *todo)), left = 0;
  bool *reached = agc_alloc_atomic(w->count);
  for (uint32_t pc = 0; pc < w->count; pc++) {
    reached[pc] = !pc || w->code[pc].entry;
    if (reached[pc]) todo[left++] = pc;
  }
  while (left) {
    uint32_t pc = todo[--left];
    const agc_asm_instr *t = &w->code[pc];
    uint32_t next = pc + 1;
    if (falls_through(t) && t->op != ASM_LEAVE && next < w->count && !reached[next]) {
      reached[next] = true;
      todo[left++] = next;
    }
    for (uint32_t k = 0; k < jumps(t); k++) {
      uint32_t to = jump_to(t, k);
      if (!reached[to]) todo[left++] = to;
      reached[to] = true;
    }
  }
  for (uint32_t pc = 0; pc < w->count; pc++)
    if (!reached[pc]) w->code[pc] = (agc_asm_instr){.op = ASM_SKIP};
}

/* 7. Loops and the tracked registers. */

/* LOOPS[pc]: 1 inside a loop, 2 inside one of the innermost. */
static void find_loops(lowering *w, uint8_t *loops) {
  uint32_t latest = 0;
  bool any = false, plain = true;
  memset(loops, 0, w->count);
  for (uint32_t pc = 0; pc < w->count; pc++) {
    const agc_asm_instr *t = &w->code[pc];
    if (t->op != ASM_JUMP && t->op != ASM_BRANCH) continue;
    if (t->x > pc) continue;
    bool inner = !any || t->x > latest;
    for (uint32_t k = t->x; k <= pc; k++) {
      loops[k] = inner ? 2 : loops[k] ? loops[k] : 1;
      if (inner) plain &= !calls(&w->code[k]);
    }
    latest = pc;
    any = true;
  }
  w->out->counted = any && plain;
}

/* The registers that instructions on numbers use most get a slot; an inner loop counts 16 times. */
static void choose_tracked(lowering *w, const uint8_t *loops) {
  agc_asm_function *out = w->out;
  w->slots = agc_alloc_atomic(w->registers + 1);
  memset(w->slots, AGC_ASM_TRACKED, w->registers + 1);
  out->slots = w->slots;
  if (w->registers <= AGC_ASM_TRACKED) {
    for (uint32_t r = 0; r < w->registers; r++) out->registers[r] = (uint16_t)r, w->slots[r] = (uint8_t)r;
    out->tracked = w->registers;
    return;
  }
  uint32_t *weights = agc_alloc_atomic(agc_size_mul(w->registers, sizeof *weights));
  memset(weights, 0, w->registers * sizeof *weights);
  for (uint32_t pc = 0; pc < w->count; pc++) {
    const agc_asm_instr *t = &w->code[pc];
    if (t->op < ASM_ADD || t->op > ASM_IS_OK) continue;
    uint32_t weight = loops[pc] ? 16 : 1;
    if (t->a < w->registers) weights[t->a] += weight;
    if (t->b < w->registers) weights[t->b] += weight;
    if (reads_c(t) && t->c < w->registers) weights[t->c] += weight;
  }
  for (uint32_t k = 0; k < AGC_ASM_TRACKED; k++) {
    uint32_t best = 0;
    for (uint32_t r = 1; r < w->registers; r++)
      if (weights[r] > weights[best]) best = r;
    if (!weights[best]) break;
    weights[best] = 0;
    w->slots[best] = 0;
  }
  for (uint32_t r = 0; r < w->registers; r++)
    if (w->slots[r] != AGC_ASM_TRACKED) {
      w->slots[r] = (uint8_t)out->tracked;
      out->registers[out->tracked++] = (uint16_t)r;
    }
}

/* Whether P may make a Float32, which the Float operators take too: from a builtin, a constant or a JSON type. */
static bool has_float32(const agc_program *p) {
  for (uint32_t k = 0; k < p->builtin_count; k++)
    if (p->builtins[k]->name && strstr(p->builtins[k]->name, "Float32")) return true;
  for (uint32_t k = 0; k < p->constant_count; k++)
    if (agc_is(p->constants[k], AGC_T_FLOAT32)) return true;
  for (uint32_t k = 0; k < p->type_count; k++)
    if (p->types[k].kind == AGC_TYPE_FLOAT32) return true;
  return false;
}

static agc_asm_layout layout(void) {
#define VM(name) (int32_t)offsetof(agc_vm, name)
#define TASK(name) (int32_t)offsetof(agc_task, name)
#define FRAME(name) (int32_t)offsetof(agc_frame, name)
#define CALLED(name) (uint64_t)(uintptr_t)name
  return (agc_asm_layout){
    .next_stop = VM(next_stop), .task = VM(task), .yield = VM(yield),
    .frame_count = TASK(frame_count), .frame_capacity = TASK(frame_capacity), .depth = TASK(depth),
    .reg_capacity = TASK(reg_capacity), .regs = TASK(regs), .frames = TASK(frames), .turn_cost = TASK(turn_cost),
    .function = FRAME(function), .pc = FRAME(pc), .base = FRAME(base), .ret = FRAME(ret), .tail = FRAME(tail),
    .native = FRAME(native),
    .struct_n = offsetof(agc_struct, n), .struct_fields = offsetof(agc_struct, fields),
    .enum_n = offsetof(agc_enum, n), .enum_variant = offsetof(agc_enum, variant),
    .enum_payload = offsetof(agc_enum, payload), .result_ok = offsetof(agc_result, ok),
    .result_value = offsetof(agc_result, value), .string_chars = offsetof(agc_string, chars),
    .list_len = AGC_JIT_LIST_LEN, .list_kind = AGC_JIT_LIST_KIND, .list_tail = AGC_JIT_LIST_TAIL,
    .bytes_data = offsetof(agc_bytes, data), .list_mask = AGC_JIT_LIST_MASK,
    .overflow = AGC_STATUS_OVERFLOW, .division_by_zero = AGC_STATUS_DIVISION_BY_ZERO, .wrong_tag = AGC_STATUS_WRONG_TAG,
    .eq = CALLED(agc_op_eq), .ne = CALLED(agc_op_ne), .list_get = CALLED(agc_op_list_get),
    .call_builtin = CALLED(agc_jit_call_builtin), .call_leaf = CALLED(agc_jit_call_leaf),
    .call_plain = CALLED(agc_jit_call_plain), .call_value = CALLED(agc_jit_call_value),
    .block_start = CALLED(agc_jit_block_start), .block_next = CALLED(agc_jit_block_next),
    .block_return = CALLED(agc_jit_block_return), .count_tail = CALLED(agc_jit_count_tail),
    .float_ops = {CALLED(agc_op_add_f), CALLED(agc_op_sub_f), CALLED(agc_op_mul_f), CALLED(agc_op_div_f),
                  CALLED(agc_op_neg_f), CALLED(agc_op_lt_f), CALLED(agc_op_le_f)}};
#undef VM
#undef TASK
#undef FRAME
#undef CALLED
}

/* Room for SIZE bytes of finished code, a buffer without pointers, or NULL when no function may take so many. */
static uint8_t *place(void *to, size_t size) {
  if (size > AGC_JIT_CODE_CAP) return NULL;
  uint8_t **code = to;
  return *code = agc_alloc_atomic(size);
}

/* agc_asmjit_reads_leftovers of the run's program, worked out at the first compile. Two schedulers may both do it: they
   find the same. */
static bool reads_leftovers(agc_jit *jit) {
  enum { NOT_KNOWN, NONE, SOME };
  uint8_t found = atomic_load_explicit(&jit->leftovers, memory_order_relaxed);
  if (found == NOT_KNOWN) {
    found = agc_asmjit_reads_leftovers(jit->program) ? SOME : NONE;
    atomic_store_explicit(&jit->leftovers, found, memory_order_relaxed);
  }
  return found == SOME;
}

size_t agc_asmjit_compile(agc_jit *jit, const agc_function *f, const uint8_t **code) {
  agc_asm_function out = {.count = f->count, .max_depth = jit->max_depth};
  lowering w = {.p = jit->program, .f = f, .count = f->count, .registers = f->registers, .out = &out};
  if (!f->count) return 0;
  w.code = agc_alloc_atomic(agc_size_mul(f->count, sizeof *w.code));
  w.facts = agc_alloc_atomic(agc_size_mul((size_t)f->count + 1, sizeof *w.facts));
  w.needs = agc_alloc_atomic(agc_size_mul((size_t)f->count + 1, sizeof *w.needs));
  w.tags = agc_alloc_atomic((size_t)f->registers + 1);
  memset(w.facts, 0, ((size_t)f->count + 1) * sizeof *w.facts);
  memset(w.needs, 0, ((size_t)f->count + 1) * sizeof *w.needs);
  w.targets = agc_alloc_atomic(agc_size_mul(f->count, sizeof *w.targets));
  uint8_t *loops = agc_alloc_atomic(f->count);
  out.floats = !has_float32(w.p);
  out.exact = reads_leftovers(jit);
  out.counter = AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT) ? address(jit) : 0;
  for (uint32_t pc = 0; pc < f->count; pc++) lower_one(&w, jit, pc);
  for (uint32_t pc = 0; pc < f->count; pc++)
    for (uint32_t k = 0; k < jumps(&w.code[pc]); k++) {
      uint32_t at = jump_to(&w.code[pc], k);
      w.code[at].target = true;
      w.code[at].entry |= at <= pc;
    }
  join_fields(&w);
  find_loops(&w, loops);
  choose_tracked(&w, loops);
  find_lives(&w);
  if (out.exact)
    for (uint32_t pc = 0; pc <= f->count; pc++) w.facts[pc].live = ~(uint64_t)0;
  find_tags(&w);
  drop_unreached(&w);
  out.code = w.code;
  out.facts = w.facts;
  agc_asm_layout offsets = layout();
  uint8_t *bytes = NULL;
  size_t size = agc_asm_emit(&out, &offsets, place, &bytes);
  *code = bytes;
  return size;
}
#else
/* A build without AsmJit, which refuses AGENTICA_JIT_GENERATOR=asmjit: nothing calls these. */
bool agc_asmjit_reads_leftovers(const agc_program *p) {
  (void)p;
  return false;
}
size_t agc_asmjit_compile(agc_jit *jit, const agc_function *f, const uint8_t **code) {
  (void)jit;
  (void)f;
  (void)code;
  return 0;
}
#endif
