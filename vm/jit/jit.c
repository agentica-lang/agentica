/*
 * The JIT tier (docs/vm/05-values-execution-builtins.md §6.4): which functions to compile and when, the walk over a
 * function's bytecode that drives the host's emitter, and the code cache and compile budget of a run. Every function
 * can be compiled: an instruction without code of its own leaves for the interpreter, which runs it and comes back.
 * With `on`, only a function with a loop that seldom leaves is compiled, and the small functions it calls. Core layer.
 */
#include "jit.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A part of a function that `on` measures: an innermost loop (one that holds no other loop's end) of SIZE
   instructions, or the whole of a function without a loop, with SIZE 0. OUT counts its instructions that leave
   compiled code; once OUT * AGC_JIT_SPACING passes SIZE, its function OWNER stays out. */
typedef struct {
  uint32_t owner, size, out;
} region;

/* A CALL of function CALLEE inside region REGION. */
typedef struct {
  uint32_t callee, region;
} call_site;

/* What settle reads of an instruction, by its opcode: agc_jit_settle looks each one up in a table made by op_kind
   once, instead of testing the opcode at each instruction of the program. The first two neither leave compiled code
   nor call, so settle reads no more of them after its first walk. */
enum {
  KIND_CODE,   /* code of its own (has_code), not a jump */
  KIND_RETURN, /* runs once per call */
  /* A CALL_VALUE does not leave: its callee is known only when it runs, and it is called natively once it has code (a
     block or a small function, which `on` compiles at its CALL_VALUE exits), so it is counted as a call of a function
     that may get code. */
  KIND_VALUE,
  KIND_LEAVES, /* no code of its own: a trip out of compiled code */
  KIND_JUMP,   /* JUMP, JUMP_IF_FALSE, JUMP_IF_TRUE: code of its own, the end of a loop when it goes back */
  /* A CALL or TAIL_CALL: of a function of the program when its index is below the function count (compiled code makes
     the call natively when the callee has code, else run_compiled makes the frame transition and goes on in the
     callee's code once it has some, so settle counts the call by its callee), else a trip out. */
  KIND_CALL,
  KIND_TAIL,
  KIND_BUILTIN /* CALL_BUILTIN: see builtin_trips */
};

/* The code that waits for a seal (seal_batch), under the JIT's lock: BYTES[0 .. LEN) holds the code of FUNCTIONS[k]
   at OFFSETS[k], SIZES[k] bytes long, for k below COUNT. */
struct agc_jit_batch {
  uint8_t *bytes;
  size_t len, cap;
  uint32_t *functions, *offsets, *sizes;
  size_t count, slots;
};

/* The hottest leaf rows of the self-compile, and the prefix and suffix tests of a line scan, which cannot fail once
   their checks pass: each argument has its tag here (AGC_T_VOID: any tag) and, for String.code, its String has one
   character. Their only agc_fail is agc_as_*'s wrong tag or String.code's other count, and running out of memory exits
   the process. Compiled code checks and calls them with no catch (agc_jit_call_plain). String.starts_with? and
   ends_with? are direct rows, not leaves (their compare grows with the prefix), but they charge nothing, never park
   or yield, so agc_jit_call_builtin's tail has nothing to do for them. List.size, Bytes.length and Bytes.at are never
   called from compiled code, which reads the length or the byte itself (agc_jit_inline): Bytes.at, which halts on an
   index outside the bytes, leaves for the interpreter there. vm/tests/jit_test.c checks that each one is a leaf row
   or a direct row that charges nothing. */
typedef struct {
  const char *name;
  uint32_t arity;
  agc_jit_plain checks;
} plain_leaf;

_Static_assert(offsetof(agc_bytes, len) == AGC_JIT_LIST_LEN && sizeof(((agc_bytes *)0)->len) == 8,
              "compiled code reads the length of a Bytes where it reads a list's (agc_emit_length)");

static const plain_leaf plain_leaves[] = {
    {"List.size", 1, {{AGC_T_LIST, AGC_T_VOID}, false, AGC_JIT_LIST_SIZE}},
    {"Bytes.length", 1, {{AGC_T_BYTES, AGC_T_VOID}, false, AGC_JIT_BYTES_LENGTH}},
    {"Bytes.at", 2, {{AGC_T_BYTES, AGC_T_INT}, false, AGC_JIT_BYTES_AT}},
    {"List.append", 2, {{AGC_T_LIST, AGC_T_VOID}, false, AGC_JIT_CALL_PLAIN}},
    {"ok", 1, {{AGC_T_VOID, AGC_T_VOID}, false, AGC_JIT_CALL_PLAIN}},
    {"Result.ok?", 1, {{AGC_T_RESULT, AGC_T_VOID}, false, AGC_JIT_CALL_PLAIN}},
    {"String.length", 1, {{AGC_T_STRING, AGC_T_VOID}, false, AGC_JIT_CALL_PLAIN}},
    {"String.code", 1, {{AGC_T_STRING, AGC_T_VOID}, true, AGC_JIT_CALL_PLAIN}},
    {"String.starts_with?", 2, {{AGC_T_STRING, AGC_T_STRING}, false, AGC_JIT_CALL_PLAIN}},
    {"String.ends_with?", 2, {{AGC_T_STRING, AGC_T_STRING}, false, AGC_JIT_CALL_PLAIN}},
};

/* The case labels of the UInt64 opcodes, which are one helper call each. */
#define UINT64_OPS \
  case AGC_OP_ADD_U: \
  case AGC_OP_SUB_U: \
  case AGC_OP_MUL_U: \
  case AGC_OP_DIV_U: \
  case AGC_OP_MOD_U: \
  case AGC_OP_LT_U: \
  case AGC_OP_LE_U:

/* True when OP (a fused one: its STEP, CONST or FIELD) always has code of its own. CALL, CALL_VALUE, TAIL_CALL and RETURN
   have code that may exit (op_kind). */
static bool has_code(uint32_t op) {
  switch (agc_plain_op(op)) {
    case AGC_OP_MOVE:
    case AGC_OP_CONST:
    case AGC_OP_GLOBAL:
    case AGC_OP_STEP:
    case AGC_OP_ADD_I:
    case AGC_OP_SUB_I:
    case AGC_OP_MUL_I:
    case AGC_OP_DIV_I:
    case AGC_OP_MOD_I:
    case AGC_OP_NEG_I:
    case AGC_OP_LT_I:
    case AGC_OP_LE_I:
    case AGC_OP_EQ:
    case AGC_OP_NE:
    case AGC_OP_ADD_F:
    case AGC_OP_SUB_F:
    case AGC_OP_MUL_F:
    case AGC_OP_DIV_F:
    case AGC_OP_NEG_F:
    case AGC_OP_LT_F:
    case AGC_OP_LE_F:
    UINT64_OPS
    case AGC_OP_SAME:
    case AGC_OP_CONCAT:
    case AGC_OP_TO_TEXT:
    case AGC_OP_LIST_LEN:
    case AGC_OP_LIST_GET:
    case AGC_OP_LIST:
    case AGC_OP_MAP:
    case AGC_OP_MAP_GET:
    case AGC_OP_NOT:
    case AGC_OP_FIELD:
    case AGC_OP_IS_VARIANT:
    case AGC_OP_JUMP_VARIANT:
    case AGC_OP_PAYLOAD:
    case AGC_OP_IS_OK:
    case AGC_OP_RESULT_VALUE:
    case AGC_OP_CLOSURE:
    case AGC_OP_STRUCT:
    case AGC_OP_STRUCT_WITH:
    case AGC_OP_ENUM:
    case AGC_OP_TRY:
    case AGC_OP_TRY_STEP:
    case AGC_OP_JUMP:
    case AGC_OP_JUMP_IF_FALSE:
    case AGC_OP_JUMP_IF_TRUE: return true;
    default: return false;
  }
}

/* The kind of OP for settle, from has_code and agc_plain_op. */
static uint8_t op_kind(uint32_t op) {
  uint32_t plain = agc_plain_op(op);
  if (plain == AGC_OP_JUMP || plain == AGC_OP_JUMP_IF_FALSE || plain == AGC_OP_JUMP_IF_TRUE) return KIND_JUMP;
  /* NO_MATCH leaves for the interpreter, which fails there, but only when the checker was wrong: it does not count as a
     trip out, or every function with a case would lose its code. */
  if (has_code(op) || op == AGC_OP_NO_MATCH) return KIND_CODE;
  switch (op) {
    case AGC_OP_RETURN: return KIND_RETURN;
    case AGC_OP_CALL_VALUE: return KIND_VALUE;
    case AGC_OP_CALL: return KIND_CALL;
    case AGC_OP_TAIL_CALL: return KIND_TAIL;
    case AGC_OP_CALL_BUILTIN: return KIND_BUILTIN;
    default: return KIND_LEAVES;
  }
}

/* The kind of IN, from KINDS (op_kind of each opcode below AGC_FUSED_END); any other opcode has no code. */
static uint32_t kind_of(const uint8_t *kinds, agc_instr in) {
  return in.op < AGC_FUSED_END ? kinds[in.op] : KIND_LEAVES;
}

/* True when IN at PC of function SELF of P, of kind KIND_JUMP or KIND_TAIL, jumps back to *START or before it: the
   end of a loop. A TAIL_CALL of SELF is one too, back to instruction 0, when its code is a jump there
   (agc_emit_tail_call: at most AGC_JIT_TAIL_PARAMS arguments). */
static bool backward(const agc_program *p, agc_instr in, uint32_t kind, uint32_t pc, uint32_t self, uint32_t *start) {
  *start = (uint32_t)in.b | ((uint32_t)in.c << 16);
  if (kind == KIND_TAIL) {
    bool again = *start == self && p->functions[self].params <= AGC_JIT_TAIL_PARAMS;
    *start = 0;
    return again;
  }
  return *start <= pc;
}

/* The trips out of compiled code that the `on` heuristic counts for a CALL_BUILTIN of row BX of P: none, one, or
   AGC_JIT_PARK_WEIGHT for a builtin that leaves and may park (`parks`). Task.pass leaves and counts none: a long loop
   calls it once in many of its turns, and the switch costs far more than the trip, so it keeps no loop out. Compiled
   code calls a direct builtin itself, which leaves only when the call ends the turn or fails, and so is a leaf below a
   native call (at native depth 0 it leaves, but unwinds nothing); it starts a block call (a row with a native kind,
   such as `filter`) itself too (agc_jit_block_start) and calls the block natively. ROWS[BX] keeps the answer of each
   row, which is the same at each of its call sites: bit 0 once known, bit 1 when it leaves, bit 2 when it may park. */
static uint32_t builtin_trips(const agc_program *p, uint8_t *rows, uint32_t bx) {
  uint8_t row = rows[bx];
  if (!row) {
    const agc_builtin *b = p->builtins[bx];
    bool passes = b->name && strcmp(b->name, "Task.pass") == 0; /* the rows of vm/tests have no name */
    bool leaves = !(b->direct || b->leaf || b->native || passes);
    row = (uint8_t)(1u | (unsigned)leaves << 1 | (unsigned)(leaves && b->parks) << 2);
    rows[bx] = row;
  }
  if (!(row & 2u)) return 0;
  return row & 4u ? AGC_JIT_PARK_WEIGHT : 1;
}

/* ITEMS, an atomic GC block of *CAP items of SIZE bytes whose first COUNT are set, with room for NEED items: when it
   has too little, a new block of twice the size or more with the same first COUNT items. */
static void *grow(void *items, size_t *cap, size_t count, size_t need, size_t size) {
  if (need <= *cap) return items;
  *cap = 2 * *cap > need ? 2 * *cap : need;
  void *bigger = agc_alloc_atomic(agc_size_mul(*cap, size));
  if (count) memcpy(bigger, items, count * size);
  return bigger;
}

/* Why `on` keeps a function out:
   - A function without a loop runs each instruction at most once per entry, and an entry from the interpreter, the
     exit and the RETURN there cost more than the few instructions it saves; it gets code only to be called natively
     from compiled code, and only when none of its own instructions leaves ("none" otherwise; a call of Task.pass does
     not count as one, see builtin_trips). A call of a callee without code does not keep it out: when it runs, it costs
     a CALL exit and then a RETURN exit back to the caller, two trips where the function without code took one, but a
     call on a rare path (a disabled Logger.debug) costs nothing on the common one; a probe that took such a call
     300,000 times kept its time. The call still leaves for the loops that call the function, as the callee's exit
     unwinds them.
   - A function with an innermost loop that goes back to the turn loop more than once in AGC_JIT_SPACING instructions
     stays out ("exits"): each round trip costs about as much as interpreting that many instructions, so such a loop
     ran slower compiled. A builtin that may park counts AGC_JIT_PARK_WEIGHT round trips (builtin_trips).
   A CALL leaves when its callee may leave, which depends on the callee's own calls, so the decision is a fixed point:
   every function starts callable, and a function that starts to leave counts one more leaving instruction in each
   region that calls it. Innermost loops never overlap, so each instruction is in at most one region, and each call
   site is counted once, when its callee starts to leave: the work follows the program's size, whatever the order of
   the functions or the size of a caller. */
size_t agc_jit_settle(const agc_program *p, bool *callable, bool *looped, bool *calling) {
  uint8_t kinds[AGC_FUSED_END];
  for (uint32_t op = 0; op < AGC_FUSED_END; op++) kinds[op] = op_kind(op);
  size_t n = p->function_count, longest = 0, work = 0;
  for (uint32_t k = 0; k < n; k++)
    if (p->functions[k].count > longest) longest = p->functions[k].count;
  /* Atomic GC memory is not zeroed. MARKS holds the pcs of a function that settle reads after its first walk; LAST[j]
     is the pc of the loop end of the function's region j. REGIONS, SITES and ROWS grow as needed. */
  uint32_t *marks = agc_alloc_atomic(agc_size_mul(longest + 1, sizeof *marks));
  uint32_t *last = agc_alloc_atomic(agc_size_mul(longest + 1, sizeof *last));
  size_t region_cap = n + 1, site_cap = n + 1, row_cap = 0, region_count = 0, site_count = 0;
  region *regions = agc_alloc_atomic(agc_size_mul(region_cap, sizeof *regions));
  call_site *sites = agc_alloc_atomic(agc_size_mul(site_cap, sizeof *sites));
  uint8_t *rows = NULL;
  for (uint32_t k = 0; k < n; k++) {
    const agc_function *f = &p->functions[k];
    callable[k] = true;
    calling[k] = false;
    /* The one walk over every instruction marks the ones the rest reads: a jump back, a call of any kind, and an
       instruction without code. Most instructions have code, so the rest reads few. */
    size_t m = 0;
    for (uint32_t pc = 0; pc < f->count; pc++) {
      agc_instr in = f->code[pc];
      uint32_t kind = kind_of(kinds, in), bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
      marks[m] = pc;
      m += (kind > KIND_RETURN) & ((kind != KIND_JUMP) | (bx <= pc));
    }
    work += f->count + m;
    regions = grow(regions, &region_cap, region_count, region_count + m + 1, sizeof *regions);
    sites = grow(sites, &site_cap, site_count, site_count + m + 1, sizeof *sites);
    /* The innermost loops, in order: a loop end is one when the loop end before it (LATEST) is not inside its loop.
       They never overlap, and a function without a loop is one region. */
    size_t first_region = region_count;
    uint32_t latest = UINT32_MAX;
    for (size_t j = 0; j < m; j++) {
      uint32_t pc = marks[j], start, kind = kind_of(kinds, f->code[pc]);
      if ((kind != KIND_JUMP && kind != KIND_TAIL) || !backward(p, f->code[pc], kind, pc, k, &start)) continue;
      if (latest == UINT32_MAX || latest < start) {
        last[region_count - first_region] = pc;
        regions[region_count++] = (region){k, pc - start + 1, 0};
      }
      latest = pc;
    }
    looped[k] = latest != UINT32_MAX;
    if (!looped[k]) regions[region_count++] = (region){k, 0, 0};
    /* The call sites and the trips out of each region; R is the first region that does not end before PC. */
    size_t r = first_region;
    for (size_t j = 0; j < m; j++) {
      uint32_t pc = marks[j];
      agc_instr in = f->code[pc];
      uint32_t kind = kind_of(kinds, in), bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
      if (kind == KIND_JUMP) continue;
      bool call = (kind == KIND_CALL || kind == KIND_TAIL) && bx < n;
      calling[k] |= call || kind == KIND_VALUE;
      if (kind == KIND_VALUE) continue;
      if (looped[k]) {
        while (r < region_count && last[r - first_region] < pc) r++;
        if (r == region_count || last[r - first_region] - regions[r].size + 1 > pc) continue;
      }
      if (call)
        sites[site_count++] = (call_site){bx, (uint32_t)r};
      else if (kind != KIND_BUILTIN)
        regions[r].out++;
      else {
        if (bx >= row_cap) {
          size_t known = row_cap;
          rows = grow(rows, &row_cap, known, (size_t)bx + 1, 1);
          memset(rows + known, 0, row_cap - known);
        }
        regions[r].out += builtin_trips(p, rows, bx);
        /* A block call calls its block, a function value, as CALL_VALUE does (only a function without a loop reads
           it, and each of its instructions comes here). */
        calling[k] |= p->builtins[bx]->native != AGC_NATIVE_NONE;
      }
    }
  }
  /* by_callee[first[g] .. first[g + 1]) are the regions of the call sites of g. */
  uint32_t *first = agc_alloc_atomic(agc_size_mul(n + 1, sizeof *first));
  memset(first, 0, (n + 1) * sizeof *first);
  for (size_t s = 0; s < site_count; s++) first[sites[s].callee + 1]++;
  for (size_t k = 0; k < n; k++) first[k + 1] += first[k];
  uint32_t *fill = agc_alloc_atomic(agc_size_mul(n + 1, sizeof *fill));
  memcpy(fill, first, (n + 1) * sizeof *fill);
  uint32_t *by_callee = agc_alloc_atomic(agc_size_mul(site_count + 1, sizeof *by_callee));
  for (size_t s = 0; s < site_count; s++) by_callee[fill[sites[s].callee]++] = sites[s].region;
  /* A function LEAVES when it dropped, or when it has no loop and calls a function that leaves: its call leaves then,
     as the callee's exit unwinds it, but it stays callable (Why, above). The stack holds each function that leaves,
     once, until its call sites are counted. */
  bool *leaves = agc_alloc_atomic(agc_size_mul(n ? n : 1, sizeof *leaves));
  memset(leaves, 0, n * sizeof *leaves);
  uint32_t *stack = agc_alloc_atomic(agc_size_mul(n + 1, sizeof *stack));
  size_t top = 0;
  for (size_t r = 0; r < region_count; r++) {
    uint32_t k = regions[r].owner;
    if (callable[k] && (uint64_t)regions[r].out * AGC_JIT_SPACING > regions[r].size) {
      callable[k] = false;
      leaves[k] = true;
      stack[top++] = k;
    }
  }
  while (top) {
    uint32_t g = stack[--top];
    for (uint32_t e = first[g]; e < first[g + 1]; e++) {
      region *r = &regions[by_callee[e]];
      uint32_t k = r->owner;
      if (looped[k] && callable[k] && (uint64_t)++r->out * AGC_JIT_SPACING > r->size) callable[k] = false;
      if (!leaves[k] && (!callable[k] || !looped[k])) {
        leaves[k] = true;
        stack[top++] = k;
      }
    }
    work += first[g + 1] - first[g];
  }
  return work + site_count;
}

const agc_jit_plain *agc_jit_plain_of(const agc_builtin *b) {
  if (!b->leaf && !(b->direct && b->cost == AGC_COST_NONE)) return NULL;
  for (size_t k = 0; k < sizeof plain_leaves / sizeof plain_leaves[0]; k++)
    if (b->arity == plain_leaves[k].arity && strcmp(b->name, plain_leaves[k].name) == 0)
      return &plain_leaves[k].checks;
  return NULL;
}

void agc_emit_start(agc_emitter *e, uint32_t count) {
  memset(e, 0, sizeof *e);
  e->count = count;
  e->call_isb = true;
  e->labels = agc_alloc_atomic(agc_size_mul(count ? count : 1, sizeof *e->labels));
  e->held_at = agc_alloc_atomic(agc_size_mul(count ? count : 1, sizeof *e->held_at));
  for (uint32_t pc = 0; pc < count; pc++) e->held_at[pc] = AGC_JIT_NO_REGISTER;
  e->held = e->next_held = AGC_JIT_NO_REGISTER;
}

void agc_emit_patch(agc_emitter *e, size_t at, agc_jit_patch_kind kind, uint64_t value) {
  if (e->failed) return;
  if (e->patch_count == e->patch_cap) {
    size_t cap = e->patch_cap ? agc_size_mul(e->patch_cap, 2) : 64;
    agc_jit_patch *patches = agc_alloc_atomic(agc_size_mul(cap, sizeof *patches));
    if (e->patch_count) memcpy(patches, e->patches, e->patch_count * sizeof *patches);
    e->patches = patches;
    e->patch_cap = cap;
  }
  e->patches[e->patch_count++] = (agc_jit_patch){(uint32_t)at, kind, value};
}

bool agc_emit_patches(agc_emitter *e, size_t epilogue, agc_emit_stub stub, agc_emit_link link) {
  /* Patches of one exit word come one after another, so a stub serves its run and a new run lays out a new one. */
  size_t run = 0;
  agc_jit_patch last = {0, AGC_JIT_PATCH_LABEL, 0};
  for (size_t k = 0; k < e->patch_count; k++) {
    agc_jit_patch p = e->patches[k];
    size_t to;
    if (p.kind == AGC_JIT_PATCH_LABEL) {
      /* A guard that the walk never reaches: it clears the hold at every jump target, and instruction 0 has none. */
      if (p.value >= e->count || e->held_at[p.value] != AGC_JIT_NO_REGISTER) return false;
      to = e->labels[p.value];
    } else if (p.kind == AGC_JIT_PATCH_EPILOGUE) {
      to = epilogue;
    } else if (p.kind == last.kind && p.value == last.value) {
      to = run;
    } else {
      to = run = e->len;
      last = p;
      stub(e, p, epilogue);
    }
    link(e, p.at, to);
  }
  return true;
}

#if AGC_JIT_HOST
/* The opcode helper of an instruction that is one helper call (agc_emit_helper), with *TWO_OPERANDS for the shape
   with R[c], and *CHARGED when a charge then leaves to be applied, as the interpreter applies it after the
   instruction. */
static uint64_t opcode_helper(agc_opcode op, bool *two_operands, bool *charged) {
  *two_operands = !(op == AGC_OP_NEG_F || op == AGC_OP_TO_TEXT);
  *charged = op == AGC_OP_TO_TEXT || op == AGC_OP_SAME || op == AGC_OP_CONCAT;
  agc_status (*one)(agc_vm *, agc_value *, const agc_value *) = NULL;
  agc_status (*two)(agc_vm *, agc_value *, const agc_value *, const agc_value *) = NULL;
  switch (op) {
    case AGC_OP_NEG_F: one = agc_op_neg_f; break;
    case AGC_OP_TO_TEXT: one = agc_op_to_text; break;
    case AGC_OP_ADD_F: two = agc_op_add_f; break;
    case AGC_OP_SUB_F: two = agc_op_sub_f; break;
    case AGC_OP_MUL_F: two = agc_op_mul_f; break;
    case AGC_OP_DIV_F: two = agc_op_div_f; break;
    case AGC_OP_LT_F: two = agc_op_lt_f; break;
    case AGC_OP_LE_F: two = agc_op_le_f; break;
    case AGC_OP_ADD_U: two = agc_op_add_u; break;
    case AGC_OP_SUB_U: two = agc_op_sub_u; break;
    case AGC_OP_MUL_U: two = agc_op_mul_u; break;
    case AGC_OP_DIV_U: two = agc_op_div_u; break;
    case AGC_OP_MOD_U: two = agc_op_mod_u; break;
    case AGC_OP_LT_U: two = agc_op_lt_u; break;
    case AGC_OP_LE_U: two = agc_op_le_u; break;
    case AGC_OP_SAME: two = agc_op_same; break;
    default: two = agc_op_concat; break;
  }
  return one ? (uint64_t)(uintptr_t)one : (uint64_t)(uintptr_t)two;
}

/* Spike, step 1: the Float operators inline (agc_emit_float, x86-64 only). */
static bool inline_float(const agc_emitter *e, agc_opcode op) {
#if defined(__x86_64__)
  return e->step >= 1 && op >= AGC_OP_ADD_F && op <= AGC_OP_LE_F && op != AGC_OP_NEG_F;
#else
  return false;
#endif
}

static void know(agc_emitter *e, uint32_t r, uint8_t tag) {
  if (r < e->tag_count) e->tags[r] = tag;
}

static void forget(agc_emitter *e) {
  e->next_held = AGC_JIT_NO_REGISTER;
  if (e->tag_count) memset(e->tags, AGC_JIT_TAG_UNKNOWN, e->tag_count);
}

/* Spike, step 2: the instructions that write R[a] alone, whose other tags stay, and a call, which leaves the registers
   below its window. The next instruction finds no payload in the scratch register. */
static bool keep_tags(agc_emitter *e, const agc_program *p, agc_opcode op, agc_instr in) {
  uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
  switch (op) {
    case AGC_OP_EQ:
    case AGC_OP_NE:
      if (agc_emit_ints(e, in)) return false;
      know(e, in.a, AGC_T_BOOL);
      break;
    case AGC_OP_LIST_GET:
      know(e, in.b, AGC_T_LIST);
      know(e, in.c, AGC_T_INT);
      know(e, in.a, AGC_JIT_TAG_UNKNOWN);
      break;
    case AGC_OP_NEG_F: know(e, in.a, agc_emit_known(e, in.b, AGC_T_FLOAT) ? AGC_T_FLOAT : AGC_JIT_TAG_UNKNOWN); break;
    case AGC_OP_CONCAT: case AGC_OP_TO_TEXT: case AGC_OP_SAME: case AGC_OP_MAP_GET: case AGC_OP_MAP:
    case AGC_OP_LIST: case AGC_OP_STRUCT: case AGC_OP_STRUCT_WITH: case AGC_OP_ENUM: case AGC_OP_CLOSURE:
      know(e, in.a, AGC_JIT_TAG_UNKNOWN);
      break;
    case AGC_OP_CALL:
    case AGC_OP_CALL_VALUE:
    case AGC_OP_CALL_BUILTIN:
      for (uint32_t r = in.a; r < e->tag_count; r++) e->tags[r] = AGC_JIT_TAG_UNKNOWN;
      if (op == AGC_OP_CALL_BUILTIN && bx < p->builtin_count && p->builtins[bx]->name &&
          strcmp(p->builtins[bx]->name, "Float.from_int") == 0)
        know(e, in.a, AGC_T_FLOAT);
      break;
    default: return false;
  }
  e->next_held = AGC_JIT_NO_REGISTER;
  return true;
}

/* The known tags (agc_emitter.tags) after instruction IN, whose code was just written with the tags before it: what
   that code checked or wrote inline, which the interpreter checks and writes the same way when it runs the
   instruction after an exit. A tag holds from the instruction that made it to the end of its block: emit_function
   forgets every tag at a jump target, and every tag goes here at an instruction without a case below (a call, a
   CALL_BUILTIN other than an inline row (agc_jit_inline), an instruction that is one helper call, one without
   code), since any of them may write registers; LIST_GET and a slow EQ or NE keep only what the instruction itself checked or
   wrote. The tags stay across a STEP, its slow exit included, and across an inline instruction whose failed check
   leaves for the interpreter to run that one instruction: neither writes a register the code does not. The operands
   come before R[a], which may be one of them.
   forget also drops the payload the emitter holds in a machine register (agc_emitter.next_held). */
static void track_tags(agc_emitter *e, const agc_program *p, agc_opcode op, agc_instr in, bool inline_int) {
  uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
  uint8_t moved = in.b < e->tag_count ? e->tags[in.b] : AGC_JIT_TAG_UNKNOWN;
  bool ints = agc_emit_ints(e, in);
  if (inline_int) {
    know(e, in.a, AGC_T_INT);
    return;
  }
  if (e->step >= 2 && keep_tags(e, p, op, in)) return;
  if (inline_float(e, op)) {
    /* The slow path is for a Float32 too, whose result is one: only two known Floats make a known Float. */
    bool floats = agc_emit_known(e, in.b, AGC_T_FLOAT) && agc_emit_known(e, in.c, AGC_T_FLOAT);
    know(e, in.a, op == AGC_OP_LT_F || op == AGC_OP_LE_F ? AGC_T_BOOL : floats ? AGC_T_FLOAT : AGC_JIT_TAG_UNKNOWN);
    return;
  }
  switch (op) {
    case AGC_OP_STEP:
    case AGC_OP_JUMP: break;
    case AGC_OP_MOVE: know(e, in.a, moved); break;
    case AGC_OP_CONST:
      know(e, in.a, bx < p->constant_count ? (uint8_t)p->constants[bx].tag : AGC_JIT_TAG_UNKNOWN);
      break;
    case AGC_OP_GLOBAL: know(e, in.a, AGC_JIT_TAG_UNKNOWN); break;
    case AGC_OP_NEG_I:
      know(e, in.b, AGC_T_INT);
      know(e, in.a, AGC_T_INT);
      break;
    case AGC_OP_ADD_I:
    case AGC_OP_SUB_I:
    case AGC_OP_MUL_I:
    case AGC_OP_DIV_I:
    case AGC_OP_MOD_I:
    case AGC_OP_LT_I:
    case AGC_OP_LE_I:
      know(e, in.b, AGC_T_INT);
      know(e, in.c, AGC_T_INT);
      know(e, in.a, op == AGC_OP_LT_I || op == AGC_OP_LE_I ? AGC_T_BOOL : AGC_T_INT);
      break;
    case AGC_OP_EQ:
    case AGC_OP_NE:
      if (!ints) forget(e);
      know(e, in.a, AGC_T_BOOL);
      break;
    case AGC_OP_NOT:
      know(e, in.b, AGC_T_BOOL);
      know(e, in.a, AGC_T_BOOL);
      break;
    case AGC_OP_JUMP_IF_FALSE:
    case AGC_OP_JUMP_IF_TRUE: know(e, in.a, AGC_T_BOOL); break;
    case AGC_OP_LIST_LEN:
      know(e, in.b, AGC_T_LIST);
      know(e, in.a, AGC_T_INT);
      break;
    case AGC_OP_LIST_GET:
      forget(e);
      know(e, in.b, AGC_T_LIST);
      know(e, in.c, AGC_T_INT);
      know(e, in.a, AGC_JIT_TAG_UNKNOWN);
      break;
    case AGC_OP_FIELD:
      know(e, in.b, AGC_T_STRUCT);
      know(e, in.a, AGC_JIT_TAG_UNKNOWN);
      break;
    case AGC_OP_PAYLOAD:
      know(e, in.b, AGC_T_ENUM);
      know(e, in.a, AGC_JIT_TAG_UNKNOWN);
      break;
    case AGC_OP_IS_VARIANT:
      know(e, in.b, AGC_T_ENUM);
      know(e, in.a, AGC_T_BOOL);
      break;
    case AGC_OP_JUMP_VARIANT: know(e, in.a, AGC_T_ENUM); break;
    case AGC_OP_IS_OK:
      know(e, in.b, AGC_T_RESULT);
      know(e, in.a, AGC_T_BOOL);
      break;
    case AGC_OP_RESULT_VALUE:
    case AGC_OP_TRY:
    case AGC_OP_TRY_STEP:
      know(e, in.b, AGC_T_RESULT);
      know(e, in.a, AGC_JIT_TAG_UNKNOWN);
      break;
    default: forget(e); break;
  }
}

/* Spike, step 2: the tags known at each jump target on every path from instruction 0, where a frame may hold anything.
   The code writes every tag that is not in the frame yet, as the interpreter does, so what holds on the paths holds in
   the frame, also at an entry after an exit. STATES[SLOT[pc]] are the tags at target PC; NULL when they are too many. */
#define TAG_UNSEEN 0xFE

static bool meet(uint8_t *state, const uint8_t *tags, uint32_t n) {
  bool changed = false;
  for (uint32_t r = 0; r < n; r++) {
    uint8_t tag = state[r] == TAG_UNSEEN || state[r] == tags[r] ? tags[r] : AGC_JIT_TAG_UNKNOWN;
    changed |= tag != state[r];
    state[r] = tag;
  }
  return changed;
}

static uint8_t *flow_tags(agc_emitter *e, const agc_program *p, const agc_function *f, const bool *target,
                          uint32_t *slot) {
  size_t n = f->registers, targets = 0;
  for (uint32_t pc = 0; pc < f->count; pc++)
    if (target[pc]) slot[pc] = (uint32_t)targets++;
  if (!targets || !n || agc_size_mul(targets, n) > (1u << 20)) return NULL;
  uint8_t *states = agc_alloc_atomic(targets * n);
  memset(states, TAG_UNSEEN, targets * n);
  if (target[0]) memset(states, AGC_JIT_TAG_UNKNOWN, n);
#define AT(pc) (states + slot[pc] * n)
  for (bool changed = true; changed;) {
    changed = false;
    bool live = true;
    forget(e);
    for (uint32_t pc = 0; pc < f->count; pc++) {
      agc_instr in = f->code[pc];
      agc_opcode op = (agc_opcode)agc_plain_op(in.op);
      uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
      if (target[pc]) {
        if (live) changed |= meet(AT(pc), e->tags, f->registers);
        live = AT(pc)[0] != TAG_UNSEEN;
        memcpy(e->tags, AT(pc), n);
      }
      if (!live) continue;
      const agc_jit_plain *plain = op == AGC_OP_CALL_BUILTIN && bx < p->builtin_count ? agc_jit_plain_of(p->builtins[bx]) : NULL;
      track_tags(e, p, op, in, plain && plain->inline_kind != AGC_JIT_CALL_PLAIN);
      if ((op == AGC_OP_JUMP || op == AGC_OP_JUMP_IF_FALSE || op == AGC_OP_JUMP_IF_TRUE) && bx < f->count)
        changed |= meet(AT(bx), e->tags, f->registers);
      for (uint32_t k = 1; op == AGC_OP_JUMP_VARIANT && k <= (uint32_t)in.c + 1 && pc + k < f->count; k++) {
        agc_instr jump = f->code[pc + k];
        uint32_t to = k > in.c ? pc + k : (uint32_t)jump.b | ((uint32_t)jump.c << 16);
        if (to < f->count && target[to]) changed |= meet(AT(to), e->tags, f->registers);
      }
      live = op != AGC_OP_JUMP && op != AGC_OP_RETURN && op != AGC_OP_TAIL_CALL && op != AGC_OP_NO_MATCH &&
             op != AGC_OP_JUMP_VARIANT;
    }
  }
#undef AT
  for (size_t k = 0; k < targets * n; k++)
    if (states[k] == TAG_UNSEEN) states[k] = AGC_JIT_TAG_UNKNOWN;
  forget(e);
  return states;
}

/* Spike, step 3: whether the code of IN calls no C and no other code on its usual path. */
static bool calls_nothing(const agc_emitter *e, const agc_program *p, agc_opcode op, agc_instr in) {
  uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
  const agc_jit_plain *plain = op == AGC_OP_CALL_BUILTIN && bx < p->builtin_count ? agc_jit_plain_of(p->builtins[bx]) : NULL;
  if (plain) return plain->inline_kind != AGC_JIT_CALL_PLAIN;
  return op <= AGC_OP_JUMP_IF_TRUE || inline_float(e, op) || op == AGC_OP_RETURN || op == AGC_OP_LIST_LEN ||
         op == AGC_OP_LIST_GET || op == AGC_OP_FIELD || op == AGC_OP_IS_VARIANT || op == AGC_OP_PAYLOAD || op == AGC_OP_GLOBAL;
}

static void take_best(uint32_t *weights, uint32_t n, const uint8_t *pool, size_t size, uint8_t *copies) {
  memset(copies, 0xFF, n);
  for (size_t k = 0; k < size; k++) {
    uint32_t best = 0;
    for (uint32_t r = 1; r < n; r++)
      if (weights[r] > weights[best]) best = r;
    if (!weights[best]) return;
    copies[best] = pool[k];
    weights[best] = 0;
  }
}

/* The registers used most by Int and by Float instructions get a copy in a machine register for the whole function,
   when it has a loop and none of its innermost loops calls. A use in an innermost loop counts 16 times. */
static void copy_registers(agc_emitter *e, const agc_program *p, const agc_function *f) {
#if defined(__x86_64__) && !defined(_WIN32)
  static const uint8_t general[] = {6, 7, 8, 9, 10}, xmm[] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
  uint32_t n = f->registers, latest = 0;
  bool loops = false;
  if (!n || n > UINT16_MAX / 2) return;
  uint32_t *ints = agc_alloc_atomic(n * sizeof *ints), *floats = agc_alloc_atomic(n * sizeof *floats);
  bool *inner = agc_alloc_atomic(f->count);
  memset(ints, 0, n * sizeof *ints);
  memset(floats, 0, n * sizeof *floats);
  memset(inner, 0, f->count);
  for (uint32_t pc = 0; pc < f->count; pc++) {
    agc_instr in = f->code[pc];
    uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
    if (in.op < AGC_OP_JUMP || in.op > AGC_OP_JUMP_IF_TRUE || bx > pc) continue;
    for (uint32_t k = bx; (!loops || bx > latest) && k <= pc; k++) {
      inner[k] = true;
      if (!calls_nothing(e, p, (agc_opcode)agc_plain_op(f->code[k].op), f->code[k])) return;
    }
    latest = pc;
    loops = true;
  }
  if (!loops) return;
  for (uint32_t pc = 0; pc < f->count; pc++) {
    agc_instr in = f->code[pc];
    agc_opcode op = (agc_opcode)agc_plain_op(in.op);
    uint32_t weight = inner[pc] ? 16 : 1;
    if ((op >= AGC_OP_ADD_I && op <= AGC_OP_MOD_I) || (op >= AGC_OP_LT_I && op <= AGC_OP_NE)) {
      ints[in.b] += weight;
      ints[in.c] += weight;
      if (op <= AGC_OP_MOD_I) ints[in.a] += weight;
    } else if (inline_float(e, op)) {
      floats[in.b] += weight;
      floats[in.c] += weight;
      if (op <= AGC_OP_DIV_F) floats[in.a] += weight;
    }
  }
  for (uint32_t r = 0; r < n; r++) *(ints[r] > floats[r] ? &floats[r] : &ints[r]) = 0;
  uint8_t *copies = agc_alloc_atomic(2 * (size_t)n);
  take_best(ints, n, general, sizeof general, copies);
  take_best(floats, n, xmm, sizeof xmm, copies + n);
  agc_emit_copies(e, copies, copies + n);
#else
  (void)e, (void)p, (void)f;
#endif
}

/* The size of F's code, or 0 when an operand or the code did not fit. Its cases are the set of has_code, CALL,
   CALL_VALUE and RETURN; other instructions leave for the interpreter. */
static size_t emit_function(agc_emitter *e, const agc_jit *jit, const agc_function *f) {
  const agc_program *p = jit->program;
  uint32_t self = (uint32_t)(f - p->functions);
  uint64_t counter = AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT) ? (uint64_t)(uintptr_t)jit : 0;
  agc_emit_begin(e, f->count);
  e->call_isb = !jit->sync_cores;
  const char *step = getenv("AGENTICA_JIT_STEP");
  e->step = step ? atoi(step) : 0;
  e->tag_count = f->registers;
  e->tags = agc_alloc_atomic(f->registers ? f->registers : 1);
  forget(e);
  bool *target = agc_alloc_atomic(f->count ? f->count : 1), *joined = agc_alloc_atomic(f->count ? f->count : 1);
  memset(target, 0, f->count);
  memset(joined, 0, f->count);
  for (uint32_t pc = 0; pc < f->count; pc++) {
    agc_instr in = f->code[pc];
    uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
    if ((in.op == AGC_OP_JUMP || in.op == AGC_OP_JUMP_IF_FALSE || in.op == AGC_OP_JUMP_IF_TRUE) && bx < f->count)
      target[bx] = true;
    if (in.op == AGC_OP_JUMP_VARIANT && (uint64_t)pc + 1 + in.c < f->count) target[pc + 1 + in.c] = true;
  }
  uint32_t *slot = agc_alloc_atomic(agc_size_mul(f->count ? f->count : 1, sizeof *slot));
  if (e->step >= 3) copy_registers(e, p, f);
  const uint8_t *states = e->step >= 2 ? flow_tags(e, p, f, target, slot) : NULL;
  for (uint32_t pc = 0; pc < f->count && !e->failed; pc++) {
    agc_instr in = f->code[pc];
    agc_opcode op = (agc_opcode)agc_plain_op(in.op);
    uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
    bool inline_int = false;
    if (target[pc]) forget(e);
    if (target[pc] && states) memcpy(e->tags, states + (size_t)slot[pc] * f->registers, f->registers);
    agc_emit_label(e, pc);
    e->fresh = false;
    switch (op) {
      case AGC_OP_MOVE: agc_emit_move(e, in.a, in.b); break;
      case AGC_OP_CONST: agc_emit_const(e, in.a, bx); break;
      case AGC_OP_GLOBAL:
        /* The loader checks bx, and the indexes of STRUCT and ENUM below; the C tests' hand-made code may not. */
        if (bx < p->global_count)
          agc_emit_global(e, in.a, (uint64_t)(uintptr_t)&p->globals[bx], pc);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      case AGC_OP_STEP: agc_emit_step(e, in.a, pc); break;
      case AGC_OP_ADD_I:
      case AGC_OP_SUB_I:
      case AGC_OP_MUL_I:
      case AGC_OP_DIV_I:
      case AGC_OP_MOD_I:
      case AGC_OP_NEG_I:
      case AGC_OP_LT_I:
      case AGC_OP_LE_I: agc_emit_int(e, op, in, pc); break;
      case AGC_OP_EQ:
      case AGC_OP_NE: agc_emit_equal(e, op, in, pc); break;
      case AGC_OP_ADD_F:
      case AGC_OP_SUB_F:
      case AGC_OP_MUL_F:
      case AGC_OP_DIV_F:
      case AGC_OP_NEG_F:
      case AGC_OP_LT_F:
      case AGC_OP_LE_F:
      UINT64_OPS
      case AGC_OP_SAME:
      case AGC_OP_CONCAT:
      case AGC_OP_TO_TEXT: {
        bool two, charged;
        uint64_t helper = opcode_helper(op, &two, &charged);
        if (inline_float(e, op)) {
          agc_emit_float(e, helper, op, in, pc);
          break;
        }
        agc_emit_helper(e, helper, two, charged, in, pc);
        break;
      }
      case AGC_OP_LIST_LEN: agc_emit_length(e, in.a, in.b, AGC_T_LIST, AGC_STATUS_WRONG_TAG, pc); break;
      case AGC_OP_LIST_GET: agc_emit_list_get(e, in, pc); break;
      case AGC_OP_LIST: agc_emit_list(e, in); break;
      case AGC_OP_CLOSURE:
        /* As for CALL, the loader checks bx. */
        if (bx < p->function_count)
          agc_emit_closure(e, in, p->functions[bx].captures);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      case AGC_OP_MAP_GET: agc_emit_map_get(e, in, pc); break;
      case AGC_OP_MAP: agc_emit_map(e, in, pc); break;
      case AGC_OP_STRUCT:
        if (in.c < p->struct_count)
          agc_emit_new(e, in, (uint64_t)(uintptr_t)agc_op_struct, in.c, p->structs[in.c].count);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      case AGC_OP_STRUCT_WITH:
        if (in.c < p->update_count)
          agc_emit_struct_with(e, in, pc, (uint64_t)(uintptr_t)&p->updates[in.c]);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      case AGC_OP_ENUM:
        if (in.c < p->variant_count)
          agc_emit_new(e, in, (uint64_t)(uintptr_t)agc_op_enum, (uint64_t)(uintptr_t)&p->variants[in.c], in.c);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      case AGC_OP_FIELD: {
        /* Each next read of the register that the one before it wrote is joined: only the last value is written. */
        uint32_t last = pc;
        agc_emit_struct(e, in.b, pc);
        while (last + 1 < f->count && !target[last + 1] && agc_reads_on(in, f->code[last + 1])) {
          agc_emit_inner_struct(e, f->code[last].c, pc);
          joined[++last] = true;
        }
        agc_emit_field(e, in.a, f->code[last].c, pc);
        pc = last;
        break;
      }
      case AGC_OP_NOT:
      case AGC_OP_IS_VARIANT:
      case AGC_OP_PAYLOAD:
      case AGC_OP_IS_OK:
      case AGC_OP_RESULT_VALUE:
      case AGC_OP_TRY:
      case AGC_OP_TRY_STEP: agc_emit_read(e, op, in, pc); break;
      case AGC_OP_JUMP_VARIANT: {
        /* The loader checks the table; the C tests' hand-made code may not. */
        bool table = in.c > 0 && (uint64_t)pc + 1 + in.c < f->count;
        uint32_t *targets = table ? agc_alloc_atomic(in.c * sizeof(uint32_t)) : NULL;
        for (uint32_t k = 0; table && k < in.c; k++) {
          agc_instr jump = f->code[pc + 1 + k];
          targets[k] = (uint32_t)jump.b | ((uint32_t)jump.c << 16);
          table = jump.op == AGC_OP_JUMP && targets[k] < f->count;
        }
        if (table)
          agc_emit_jump_variant(e, in, targets, pc);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      }
      case AGC_OP_JUMP: agc_emit_jump(e, bx); break;
      case AGC_OP_JUMP_IF_FALSE:
      case AGC_OP_JUMP_IF_TRUE: agc_emit_branch(e, in.a, op == AGC_OP_JUMP_IF_TRUE, bx, pc); break;
      case AGC_OP_CALL:
        /* The loader checks bx; the C tests' hand-made code may not. */
        if (bx < p->function_count)
          agc_emit_call(e, in, pc, (uint64_t)(uintptr_t)&jit->code[bx], p->functions[bx].registers, jit->max_depth);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_CALL, pc);
        break;
      case AGC_OP_TAIL_CALL:
        /* As for CALL, the loader checks bx. */
        if (bx < p->function_count)
          agc_emit_tail_call(e, in, pc, bx == self, (uint64_t)(uintptr_t)&jit->code[bx], p->functions[bx].params,
                             p->functions[bx].registers, counter);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      case AGC_OP_CALL_VALUE: agc_emit_call_value(e, in, pc); break;
      case AGC_OP_RETURN: agc_emit_return(e, in.a, pc); break;
      case AGC_OP_CALL_BUILTIN: {
        /* As for CALL, the C tests' hand-made code may have no builtin table. */
        const agc_builtin *b = bx < p->builtin_count ? p->builtins[bx] : NULL;
        const agc_jit_plain *plain = b ? agc_jit_plain_of(b) : NULL;
        inline_int = plain && plain->inline_kind != AGC_JIT_CALL_PLAIN;
        if (inline_int && plain->inline_kind == AGC_JIT_BYTES_AT)
          agc_emit_bytes_at(e, in.a, pc);
        else if (inline_int)
          agc_emit_length(e, in.a, in.a, plain->inline_kind == AGC_JIT_LIST_SIZE ? AGC_T_LIST : AGC_T_BYTES,
                          AGC_JIT_EXIT_INTERPRET, pc);
        else if (plain)
          agc_emit_plain_leaf(e, in, pc, (uint64_t)(uintptr_t)b, f->spans[pc], plain);
        else if (b && (b->direct || b->leaf))
          agc_emit_builtin(e, in, pc, (uint64_t)(uintptr_t)b, f->spans[pc], b->leaf);
        else if (b && b->native && b->native != AGC_NATIVE_STEPPER)
          agc_emit_block_call(e, in, pc, (uint64_t)(uintptr_t)b, f->spans[pc]);
        else
          agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
        break;
      }
      default: agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc); break;
    }
    if (e->ints && !e->fresh && op != AGC_OP_STEP && (op < AGC_OP_JUMP || op > AGC_OP_JUMP_IF_TRUE) &&
        in.a < f->registers)
      agc_emit_reload(e, in.a, false);
    track_tags(e, p, op, in, inline_int);
  }
  /* The interpreter may enter at a joined read after it ran the one before it alone; the entry leaves again and the
     interpreter runs the read. */
  forget(e);
  for (uint32_t pc = 0; pc < f->count; pc++) {
    if (!joined[pc]) continue;
    agc_emit_label(e, pc);
    agc_emit_exit(e, AGC_JIT_EXIT_INTERPRET, pc);
  }
  return agc_emit_end(e);
}
#else
/* No emitter for this architecture: every function stays interpreted. */
static size_t emit_function(agc_emitter *e, const agc_jit *jit, const agc_function *f) {
  (void)e;
  (void)jit;
  (void)f;
  return 0;
}
#endif

static agc_jit_code skip(agc_jit *jit, uint32_t function) {
  atomic_store_explicit(&jit->skip[function], true, memory_order_relaxed);
  atomic_store_explicit(&jit->native_only[function], false, memory_order_relaxed);
  return NULL;
}

agc_jit_left_out agc_jit_leave_out(agc_jit *jit, uint32_t function) {
  agc_jit_left_out was = {atomic_load_explicit(&jit->skip[function], memory_order_relaxed),
                          atomic_load_explicit(&jit->native_only[function], memory_order_relaxed)};
  atomic_store_explicit(&jit->claimed[function], true, memory_order_relaxed);
  atomic_store_explicit(&jit->native_only[function], false, memory_order_relaxed);
  atomic_store_explicit(&jit->skip[function], false, memory_order_relaxed);
  atomic_store_explicit(&jit->live, true, memory_order_relaxed);
  return was;
}

/* The claim is given back last: who compiles the function then writes the other two after this. */
void agc_jit_let_in(agc_jit *jit, uint32_t function, agc_jit_left_out was) {
  if (atomic_load_explicit(&jit->spent, memory_order_relaxed)) {
    skip(jit, function);
    return;
  }
  atomic_store_explicit(&jit->native_only[function], was.native_only, memory_order_relaxed);
  atomic_store_explicit(&jit->skip[function], was.skip, memory_order_relaxed);
  atomic_store_explicit(&jit->claimed[function], false, memory_order_release);
}

/* Code memory is sealed by whole pages, and a sealed page is read-execute for good (another scheduler may be running
   its code), so no later function can be written into it. To share pages, the code of a function without a loop that
   `on` compiles for native calls waits in the batch, a buffer of ordinary memory, and is sealed with the functions
   after it: at `hot_calls` (AGC_JIT_CALLEE_THRESHOLD) more CALL exits of a function in it, when the interpreter enters
   a function that just compiled (which must run now), or when the batch holds AGC_JIT_BATCH bytes. So functions that
   get hot about together, such as the callees of one long loop body, share a seal, even when several schedulers run
   them. Each seal takes the next pages of the run's code memory, each function at a multiple of 16 bytes. The batch,
   the chunks, `cap` and `used` change under the lock. */
#define CODE_ALIGN ((size_t)16)
#define AGC_JIT_BATCH ((size_t)16 * 1024)
/* The first chunk of code memory; each next one is twice as big, so the address space follows the code (an address
   space limit counts reserved pages too). */
#define AGC_JIT_FIRST_CHUNK ((size_t)1024 * 1024)

static size_t aligned(size_t n) { return (n + CODE_ALIGN - 1) / CODE_ALIGN * CODE_ALIGN; }
static size_t whole_pages(const agc_jit *jit, size_t n) { return (n + jit->page - 1) / jit->page * jit->page; }

/* PAGES bytes of code memory, opened writable: the next pages of the current chunk, or of a new chunk reserved when
   they do not fit it (twice as big as the last one, or only PAGES when that is refused). NULL when the memory
   fails; then `cap` drops to `used`, so nothing is compiled any more (lock held). */
static uint8_t *take(agc_jit *jit, size_t pages) {
  uint8_t *arena = atomic_load_explicit(&jit->arena, memory_order_relaxed);
  if (!arena || pages > jit->chunk - jit->chunk_used) {
    size_t want = jit->chunk ? agc_size_mul(jit->chunk, 2) : AGC_JIT_FIRST_CHUNK;
    if (want > AGC_JIT_CODE_CAP) want = AGC_JIT_CODE_CAP;
    if (want < pages) want = pages;
    arena = agc_jit_mem_reserve(want);
    if (!arena && want > pages) arena = agc_jit_mem_reserve(want = pages);
    if (!arena) {
      AGC_TRACE(jit->trace, AGC_TRACE_JIT, "memory pages=%zu", pages);
      jit->cap = atomic_load_explicit(&jit->used, memory_order_relaxed);
      return NULL;
    }
    atomic_store_explicit(&jit->arena, arena, memory_order_relaxed);
    jit->chunk = want;
    jit->chunk_used = 0;
  }
  uint8_t *memory = arena + jit->chunk_used;
  jit->chunk_used += pages;
  atomic_store_explicit(&jit->used, atomic_load_explicit(&jit->used, memory_order_relaxed) + pages,
                        memory_order_relaxed);
  if (agc_jit_mem_open(memory, pages)) return memory;
  AGC_TRACE(jit->trace, AGC_TRACE_JIT, "memory pages=%zu", pages);
  jit->cap = atomic_load_explicit(&jit->used, memory_order_relaxed);
  return NULL;
}

/* True when SIZE more bytes after the batch fit the code memory left (lock held). */
static bool fits(agc_jit *jit, size_t size) {
  size_t used = atomic_load_explicit(&jit->used, memory_order_relaxed);
  return size <= jit->cap && whole_pages(jit, aligned(jit->batch->len) + size) <= jit->cap - used;
}

/* Appends the SIZE bytes of CODE, the code of FUNCTION, to the batch (lock held). */
static void batch_add(struct agc_jit_batch *b, uint32_t function, const uint8_t *code, size_t size) {
  size_t at = aligned(b->len);
  if (at + size > b->cap) {
    size_t cap = b->cap ? b->cap : AGC_JIT_BATCH;
    while (cap < at + size) cap = agc_size_mul(cap, 2);
    uint8_t *bytes = agc_alloc_atomic(cap);
    if (b->len) memcpy(bytes, b->bytes, b->len);
    b->bytes = bytes;
    b->cap = cap;
  }
  if (b->count == b->slots) {
    size_t slots = b->slots ? agc_size_mul(b->slots, 2) : 64;
    uint32_t *lists[3] = {b->functions, b->offsets, b->sizes};
    for (int k = 0; k < 3; k++) {
      uint32_t *list = agc_alloc_atomic(agc_size_mul(slots, sizeof *list));
      if (b->count) memcpy(list, lists[k], b->count * sizeof *list);
      lists[k] = list;
    }
    b->functions = lists[0];
    b->offsets = lists[1];
    b->sizes = lists[2];
    b->slots = slots;
  }
  /* int3 between two functions: never run. */
  memset(b->bytes + b->len, AGC_EMIT_PAD, at - b->len);
  memcpy(b->bytes + at, code, size);
  b->len = at + size;
  b->functions[b->count] = function;
  b->offsets[b->count] = (uint32_t)at;
  b->sizes[b->count++] = (uint32_t)size;
}

/* The perf map line of F's code at CODE, SIZE bytes: `START SIZE agentica:NAME`, both numbers in hex. The name comes
   from the bytecode, so it is cut to fit and a control byte becomes `?`: a newline would start a line of its own. */
static void perf_map_line(const agc_jit *jit, const agc_function *f, agc_jit_code code, size_t size) {
  char line[192];
  int head = snprintf(line, sizeof line, "%" PRIxPTR " %zx agentica:", (uintptr_t)code, size);
  if (head < 0 || (size_t)head >= sizeof line) return;
  size_t len = (size_t)head, room = sizeof line - 1 - len, n = f->name->bytes < room ? f->name->bytes : room;
  for (size_t k = 0; k < n; k++) {
    unsigned char c = (unsigned char)f->name->data[k];
    line[len++] = c < 0x20 || c == 0x7f ? '?' : (char)c;
  }
  line[len++] = '\n';
  agc_jit_mem_perf_write(jit->perf_map, line, len);
}

/* FUNCTION's code at CODE, SIZE bytes, published, or FUNCTION kept interpreted when CODE is NULL. */
static void publish(agc_jit *jit, uint32_t function, agc_jit_code code, size_t size) {
  const agc_function *f = &jit->program->functions[function];
  if (!code) {
    skip(jit, function);
    return;
  }
  atomic_store_explicit(&jit->code[function], code, memory_order_release);
  /* From the next turn on, every turn runs the jit copy of the turn loop (agc_jit_turn). */
  atomic_store_explicit(&jit->live, true, memory_order_release);
  /* From now on the reload tests a function compiled for native calls, and run_compiled enters it only to resume a
     frame, or at its first instruction when a native frame sits below (a block call). */
  if (agc_jit_native_only(jit, function)) atomic_store_explicit(&jit->skip[function], false, memory_order_relaxed);
  if (jit->perf_map >= 0) perf_map_line(jit, f, code, size);
  AGC_TRACE(jit->trace, AGC_TRACE_JIT, "compile function=%.*s instructions=%" PRIu32 " bytes=%zu",
            agc_trace_len(f->name->bytes), f->name->data, f->count, size);
}

/* Seals the batch, and after it the SIZE bytes of CODE, the code of FUNCTION, when CODE is not NULL, in the next pages
   of the run's code memory, and publishes them all. The pages are opened writable, filled and sealed read-execute,
   and the code is published only after the seal. When the memory fails, they stay interpreted and nothing is
   compiled any more (lock held, and fits said yes for each function). */
static void seal_batch(agc_jit *jit, uint32_t function, const uint8_t *code, size_t size) {
  struct agc_jit_batch *b = jit->batch;
  size_t at = aligned(b->len), len = code ? at + size : b->len;
  if (!len) return;
  size_t pages = whole_pages(jit, len);
  uint8_t *memory = take(jit, pages);
  bool sealed = memory != NULL;
  if (sealed) {
    if (b->len) memcpy(memory, b->bytes, b->len);
    if (code) {
      memset(memory + b->len, AGC_EMIT_PAD, at - b->len);
      memcpy(memory + at, code, size);
    }
    sealed = jit->seal(memory, pages);
    /* Cross-modifying code on arm64: the seal cleaned the data cache and invalidated the instruction cache to the
       point of unification for every core (dc cvau, ic ivau, dsb ish), but another core may still hold instructions
       it fetched before, and only a context synchronization event on that core drops them. membarrier's SYNC_CORE
       returns once every running thread of the process has taken the IPI, whose exception return is one, and a
       thread that is not running takes one when it returns to user space. So each thread passes one after the cache
       maintenance and before the release stores of publish below; a thread that then loads a code slot with acquire
       (ldar in a native call) fetches after its own event and sees the new code without an isb of its own. When it
       fails, nothing is published, as when the seal fails. */
    if (sealed && jit->sync_cores) sealed = jit->sync_cores();
    if (!sealed) {
      AGC_TRACE(jit->trace, AGC_TRACE_JIT, "memory pages=%zu", pages);
      jit->cap = atomic_load_explicit(&jit->used, memory_order_relaxed);
    }
  }
  for (size_t k = 0; k < b->count; k++)
    publish(jit, b->functions[k], sealed ? (agc_jit_code)(uintptr_t)(memory + b->offsets[k]) : NULL, b->sizes[k]);
  if (code) publish(jit, function, sealed ? (agc_jit_code)(uintptr_t)(memory + at) : NULL, size);
  b->len = b->count = 0;
}

/* True when FUNCTION claims it now: only that scheduler compiles it, or keeps it out for good. */
static bool claim(agc_jit *jit, uint32_t function) {
  bool unclaimed = false;
  return atomic_compare_exchange_strong_explicit(&jit->claimed[function], &unclaimed, true, memory_order_acq_rel,
                                                 memory_order_acquire);
}

/* Takes COST units of the compile budget, or nothing and false when they do not fit what is left. A compare-and-swap,
   so schedulers that compile at once never take more than the budget together. */
static bool charge(agc_jit *jit, uint64_t cost) {
  uint64_t work = atomic_load_explicit(&jit->work, memory_order_relaxed);
  do {
    if (work > jit->budget || cost > jit->budget - work) return false;
  } while (!atomic_compare_exchange_weak_explicit(&jit->work, &work, work + cost, memory_order_relaxed,
                                                  memory_order_relaxed));
  return true;
}

/* Stops compiling for the rest of the run, once, as FUNCTION (claimed by the caller, which keeps it out) did not fit
   the budget's WHAT, "work" or "bytes": every function that no scheduler claimed is claimed here and stays
   interpreted, so the reload no longer asks for it and nothing walks it. A function claimed before (compiled, in the
   batch, or being compiled on another scheduler) goes on as it was. The trace's `functions` are those that could
   still have been compiled. */
static void spend(agc_jit *jit, uint32_t function, const char *what) {
  if (atomic_exchange_explicit(&jit->spent, true, memory_order_relaxed)) return;
  uint32_t left = 1;
  for (uint32_t k = 0; k < jit->program->function_count; k++) {
    if (!claim(jit, k)) continue;
    if (agc_jit_may_run(jit, k) || agc_jit_native_only(jit, k)) left++;
    skip(jit, k);
  }
  const agc_function *f = &jit->program->functions[function];
  AGC_TRACE(jit->trace, AGC_TRACE_JIT,
            "budget spent=%s function=%.*s work=%" PRIu64 " bytes=%zu functions=%" PRIu32, what,
            agc_trace_len(f->name->bytes), f->name->data, atomic_load_explicit(&jit->work, memory_order_relaxed),
            atomic_load_explicit(&jit->used, memory_order_relaxed), left);
}

/* Compiles FUNCTION: its code runs from now on when NOW is set, else it joins the batch. Returns its code, or NULL
   while it waits in the batch, when it stays interpreted, or when another scheduler compiles it. The budget is taken
   before the walk, so a compile past it costs nothing. */
static agc_jit_code compile(agc_jit *jit, uint32_t function, bool now) {
  if (!claim(jit, function)) return atomic_load_explicit(&jit->code[function], memory_order_acquire);
  const agc_function *f = &jit->program->functions[function];
  uint64_t cost = (uint64_t)f->count + AGC_JIT_COMPILE_BASE;
  /* A function that could never fit stays interpreted alone: spending the budget on it would stop the small ones. */
  if (cost > jit->budget) {
    AGC_TRACE(jit->trace, AGC_TRACE_JIT, "skip function=%.*s budget", agc_trace_len(f->name->bytes), f->name->data);
    return skip(jit, function);
  }
  if (!charge(jit, cost)) {
    spend(jit, function, "work");
    return skip(jit, function);
  }
  agc_emitter e;
#ifdef AGC_ASMJIT
  uint64_t began = agc_trace_now();
#endif
  size_t size = emit_function(&e, jit, f);
#ifdef AGC_ASMJIT
  uint64_t ended = agc_trace_now();
  const char *repeat = getenv("AGENTICA_ASMJIT_REPEAT");
  int times = repeat ? atoi(repeat) : 0;
  agc_emitter again;
  for (int n = 0; n < times; n++) emit_function(&again, jit, f);
  if (times)
    AGC_TRACE(jit->trace, AGC_TRACE_JIT, "time function=%.*s ns=%" PRIu64 " warm_ns=%" PRIu64,
              agc_trace_len(f->name->bytes), f->name->data, ended - began, (agc_trace_now() - ended) / (uint64_t)times);
#endif
  if (!size) {
    AGC_TRACE(jit->trace, AGC_TRACE_JIT, "skip function=%.*s size", agc_trace_len(f->name->bytes), f->name->data);
    return skip(jit, function);
  }
  struct agc_jit_batch *b = jit->batch;
  agc_lock_take(jit->lock);
  bool full = !fits(jit, size);
  if (full) {
    skip(jit, function);
  } else if (now) {
    seal_batch(jit, function, e.code, size);
  } else {
    batch_add(b, function, e.code, size);
    if (b->len >= AGC_JIT_BATCH) seal_batch(jit, 0, NULL, 0);
  }
  agc_lock_drop(jit->lock);
  if (full) spend(jit, function, "bytes");
  return atomic_load_explicit(&jit->code[function], memory_order_acquire);
}

agc_jit_code agc_jit_code_of(agc_jit *jit, uint32_t function, uint32_t pc) {
  agc_jit_code code = atomic_load_explicit(&jit->code[function], memory_order_acquire);
  if (code || atomic_load_explicit(&jit->skip[function], memory_order_relaxed)) return code;
  if (jit->mode == AGC_JIT_ON) {
    /* The sample of agc_jit_turn reads it; a load first, so most entries write no shared line. */
    if (!atomic_load_explicit(&jit->counted, memory_order_relaxed))
      atomic_store_explicit(&jit->counted, true, memory_order_relaxed);
    /* An entry that lands at or before the previous one (a call lands at 0) is a pass: a new call, or a loop that went
       round. The returns and the turns inside one pass of a long loop body land further on each time, so a function
       whose loop runs only a few times stays interpreted however many entries it gets. */
    uint32_t last = atomic_load_explicit(&jit->last[function], memory_order_relaxed);
    atomic_store_explicit(&jit->last[function], pc, memory_order_relaxed);
    uint32_t passes = atomic_load_explicit(&jit->passes[function], memory_order_relaxed);
    if (pc <= last && passes < jit->hot_passes)
      passes = atomic_fetch_add_explicit(&jit->passes[function], 1, memory_order_relaxed) + 1;
    /* The counts stop at their thresholds, so they never wrap. */
    uint32_t entries = atomic_load_explicit(&jit->entries[function], memory_order_relaxed);
    if (entries < jit->hot_entries)
      entries = atomic_fetch_add_explicit(&jit->entries[function], 1, memory_order_relaxed) + 1;
    if (entries < jit->hot_entries || passes < jit->hot_passes) return NULL;
  }
  return compile(jit, function, true);
}

agc_jit_code agc_jit_frame_code(agc_jit *jit, const agc_task *t) {
  const agc_frame *frame = &t->frames[t->frame_count - 1];
  if (!frame->pc && agc_jit_native_only(jit, frame->function) && (frame == t->frames || !frame[-1].native)) return NULL;
  return agc_jit_code_of(jit, frame->function, frame->pc);
}

agc_jit_code agc_jit_callee_code(agc_jit *jit, uint32_t function, bool block) {
  agc_jit_code code = atomic_load_explicit(&jit->code[function], memory_order_acquire);
  /* A function the interpreter enters gets its code (and its entries counted) at the reload. */
  if (code || !agc_jit_native_only(jit, function)) return code;
  /* One that calls may run any number of instructions (it may recurse), and a block runs once for each item of its
     call, so its first exit compiles it, at once. */
  if (block || jit->calling[function]) return compile(jit, function, true);
  uint32_t calls = atomic_fetch_add_explicit(&jit->entries[function], 1, memory_order_relaxed) + 1;
  if (calls < jit->hot_calls) return NULL;
  if (calls == jit->hot_calls) return compile(jit, function, false);
  if (calls < 2 * jit->hot_calls) return NULL;
  /* Still in the batch (or still compiling on another scheduler): seal what is there. */
  agc_lock_take(jit->lock);
  seal_batch(jit, 0, NULL, 0);
  agc_lock_drop(jit->lock);
  return atomic_load_explicit(&jit->code[function], memory_order_acquire);
}

/* The log2 of AGC_JIT_SAMPLE and of AGC_JIT_SAMPLE_MAX. */
#define AGC_JIT_SAMPLE_BITS 4u
#define AGC_JIT_SAMPLE_MAX_BITS 8u
#define AGC_JIT_SAMPLE_MISSES 8u
_Static_assert(AGC_JIT_SAMPLE == 1u << AGC_JIT_SAMPLE_BITS && AGC_JIT_SAMPLE_MAX == 1u << AGC_JIT_SAMPLE_MAX_BITS,
               "the sample bits match the intervals");

void agc_jit_use_sync(agc_jit *jit, bool (*registered)(void), bool (*sync_cores)(void)) {
  jit->sync_cores = registered() ? sync_cores : NULL;
}

static agc_jit *new_jit(const agc_program *program, agc_jit_mode mode, const agc_trace *trace, _Atomic bool *skip,
                        _Atomic bool *native_only, const bool *calling) {
  size_t n = program->function_count;
  agc_jit *jit = agc_alloc(sizeof *jit);
  jit->program = program;
  jit->mode = mode;
  jit->trace = trace;
  jit->max_depth = AGC_DEFAULT_DEPTH;
  jit->skip = skip;
  jit->native_only = native_only;
  jit->calling = calling;
  jit->code = agc_alloc_atomic(agc_size_mul(n, sizeof *jit->code));
  jit->entries = agc_alloc_atomic(agc_size_mul(n, sizeof *jit->entries));
  jit->claimed = agc_alloc_atomic(agc_size_mul(n, sizeof *jit->claimed));
  jit->last = agc_alloc_atomic(agc_size_mul(n, sizeof *jit->last));
  jit->passes = agc_alloc_atomic(agc_size_mul(n, sizeof *jit->passes));
  jit->batch = agc_alloc(sizeof *jit->batch);
  memset(jit->batch, 0, sizeof *jit->batch);
  /* A mutex from the start: schedulers compile at once from their first turn. */
  jit->lock = agc_lock_new("jit");
  agc_lock_share(jit->lock);
  jit->page = agc_jit_mem_page();
  jit->cap = AGC_JIT_CODE_CAP;
  jit->seal = agc_jit_mem_seal;
  jit->perf_map = -1;
  agc_jit_use_sync(jit, agc_jit_mem_sync_registered, agc_jit_mem_sync_cores);
  jit->chunk = jit->chunk_used = 0;
  jit->hot_entries = AGC_JIT_THRESHOLD;
  jit->hot_passes = AGC_JIT_PASSES;
  jit->hot_calls = AGC_JIT_CALLEE_THRESHOLD;
  jit->exits = agc_alloc_atomic(sizeof *jit->exits * AGC_OP_COUNT);
  for (uint32_t k = 0; k < n; k++) {
    atomic_init(&jit->code[k], NULL);
    atomic_init(&jit->entries[k], 0);
    atomic_init(&jit->claimed[k], false);
    atomic_init(&jit->last[k], UINT32_MAX);
    atomic_init(&jit->passes[k], 0);
  }
  for (uint32_t op = 0; op < AGC_OP_COUNT; op++) atomic_init(&jit->exits[op], 0);
  atomic_init(&jit->leaves, 0);
  atomic_init(&jit->blocks, 0);
  atomic_init(&jit->transitions, 0);
  atomic_init(&jit->tails, 0);
  atomic_init(&jit->tails_compiled, 0);
  atomic_init(&jit->turns, 0);
  atomic_init(&jit->live, false);
  atomic_init(&jit->spent, false);
  atomic_init(&jit->work, 0);
  jit->budget = AGC_JIT_BUDGET;
  atomic_init(&jit->sample_bits, AGC_JIT_SAMPLE_BITS);
  atomic_init(&jit->sample_misses, 0);
  atomic_init(&jit->counted, false);
  atomic_init(&jit->arena, NULL);
  atomic_init(&jit->used, 0);
  return jit;
}

agc_jit *agc_jit_new(const agc_program *program, agc_jit_mode mode, const agc_trace *trace) {
  if (mode == AGC_JIT_OFF || !AGC_JIT_HOST) return NULL;
  /* Each function is decided once, here: a function kept out is never counted or walked again, and a run where every
     function is kept out has no JIT (nothing is allocated), so it runs the plain copy of the turn loop, the code of
     --jit off, as most turns of a run with a JIT do while no code is published (agc_jit_turn). */
  size_t n = program->function_count;
  _Atomic bool *skip = agc_alloc_atomic(agc_size_mul(n ? n : 1, sizeof *skip));
  _Atomic bool *native_only = agc_alloc_atomic(agc_size_mul(n ? n : 1, sizeof *native_only));
  bool *callable = agc_alloc_atomic(agc_size_mul(n ? n : 1, sizeof *callable));
  bool *looped = agc_alloc_atomic(agc_size_mul(n ? n : 1, sizeof *looped));
  bool *calling = agc_alloc_atomic(agc_size_mul(n ? n : 1, sizeof *calling));
  bool *valued = agc_alloc_atomic(agc_size_mul(n ? n : 1, sizeof *valued));
  memset(valued, 0, (n ? n : 1) * sizeof *valued);
  if (mode == AGC_JIT_ON) {
    agc_jit_settle(program, callable, looped, calling);
    for (uint32_t k = 0; k < n; k++)
      for (uint32_t pc = 0; pc < program->functions[k].count; pc++) {
        agc_instr in = program->functions[k].code[pc];
        uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
        if (agc_plain_op(in.op) == AGC_OP_CLOSURE && bx < n && program->functions[bx].count >= AGC_JIT_BLOCK_SIZE)
          valued[bx] = true;
      }
  }
  bool any = false;
  for (uint32_t k = 0; k < n; k++) {
    const agc_function *f = &program->functions[k];
    bool on = mode == AGC_JIT_ON;
    const char *why = !on || callable[k] ? NULL : looped[k] ? "exits" : "none";
    /* With `on`, a function without a loop that may get code is entered only by native calls, and, when it is made a
       function value of AGC_JIT_BLOCK_SIZE instructions or more, at its first instruction as the block of a native
       frame (run_compiled), such as a Lazy terminal's that the interpreter runs. */
    bool native = !why && on && !looped[k], entered = !why && (!native || valued[k]);
    atomic_init(&skip[k], !entered);
    atomic_init(&native_only[k], native);
    if (entered)
      any = true;
    else if (why)
      AGC_TRACE(trace, AGC_TRACE_JIT, "skip function=%.*s loop=%s", agc_trace_len(f->name->bytes), f->name->data, why);
  }
  if (!any) return NULL;
  return new_jit(program, mode, trace, skip, native_only, calling);
}

agc_jit *agc_jit_idle(const agc_program *program, const agc_trace *trace) {
  size_t n = program->function_count;
  _Atomic bool *skip = agc_alloc_atomic(agc_size_mul(n, sizeof *skip));
  _Atomic bool *native_only = agc_alloc_atomic(agc_size_mul(n, sizeof *native_only));
  bool *calling = agc_alloc_atomic(agc_size_mul(n, sizeof *calling));
  for (size_t k = 0; k < n; k++) {
    atomic_init(&skip[k], true);
    atomic_init(&native_only[k], false);
    calling[k] = false;
  }
  agc_jit *jit = new_jit(program, AGC_JIT_ALWAYS, trace, skip, native_only, calling);
  atomic_init(&jit->spent, true);
  return jit;
}

/* True for a turn drawn at random, one in 2^BITS on average: a xorshift16 with the shifts 7, 9, 8, whose period is all
   65535 non-zero states, seeded with an odd number made of the scheduler's index. A counter would sample every 16th
   turn, and two tasks that take turns could then put every sample on the one that idles. */
static bool sampled(agc_vm *vm, uint32_t bits) {
  uint16_t x = vm->jit_sample ? vm->jit_sample : (uint16_t)(vm->index * 2 + 1);
  x ^= (uint16_t)(x << 7);
  x ^= (uint16_t)(x >> 9);
  x ^= (uint16_t)(x << 8);
  vm->jit_sample = x;
  return (x & ((1u << bits) - 1)) == 0;
}

/* The draw of a turn while no code is published. A sampled turn reads whether an entry was counted since the last
   one (on any scheduler): if so the interval goes back to AGC_JIT_SAMPLE; after AGC_JIT_SAMPLE_MISSES sampled turns
   in a row with none, it doubles, up to AGC_JIT_SAMPLE_MAX. Not at the first miss: in a ping-pong whose work runs in
   one task's turns only, about half the samples land on the other task's turns. Only sampled turns write, and only
   a field whose value changes, so the shared line stays cold. Two schedulers that sample at once may undo each
   other's store: a reset can be lost, and the interval go back to what the other read (up to AGC_JIT_SAMPLE_MAX).
   That is harmless: the next counted entry resets it again at the next sampled turn. */
static bool sample(agc_jit *jit, agc_vm *vm) {
  uint32_t bits = atomic_load_explicit(&jit->sample_bits, memory_order_relaxed);
  if (!sampled(vm, bits)) return false;
  uint32_t was = atomic_load_explicit(&jit->sample_misses, memory_order_relaxed);
  uint32_t next = AGC_JIT_SAMPLE_BITS, misses = 0;
  bool counted = atomic_load_explicit(&jit->counted, memory_order_relaxed) &&
                 atomic_exchange_explicit(&jit->counted, false, memory_order_relaxed);
  if (!counted) {
    next = bits;
    misses = was + 1;
    if (misses == AGC_JIT_SAMPLE_MISSES) {
      misses = 0;
      if (next < AGC_JIT_SAMPLE_MAX_BITS) next++;
    }
  }
  if (misses != was) atomic_store_explicit(&jit->sample_misses, misses, memory_order_relaxed);
  if (next != bits) atomic_store_explicit(&jit->sample_bits, next, memory_order_relaxed);
  return true;
}

bool agc_jit_turn(agc_jit *jit, agc_vm *vm) {
  const agc_task *t = vm->task;
  /* The flag only picks the loop, and the jit copy loads each code pointer with acquire, so the acquire here (a plain
     load on x86-64) only keeps "live" meaning "some code is visible" on every scheduler. A run with kernels sets it
     from the start (agc_jit_leave_out): the plain copy enters none. */
  bool jit_copy = atomic_load_explicit(&jit->live, memory_order_acquire);
  uint32_t n = t->frame_count, low = n > AGC_JIT_TOP_FRAMES ? n - AGC_JIT_TOP_FRAMES : 0;
  /* The sample: a per-scheduler draw; only a sampled turn writes the shared interval. */
  if (!jit_copy) jit_copy = sample(jit, vm);
  /* A deeper stack runs the jit copy, as every run did before: its frames below the top ones may be in a loop that
     gets hot, and walking all of them each turn would cost more than the plain loop saves. */
  if (!jit_copy) jit_copy = low > 0;
  for (uint32_t k = n; !jit_copy && k > low; k--) {
    const agc_frame *frame = &t->frames[k - 1];
    jit_copy = !frame->native && agc_jit_may_run(jit, frame->function);
  }
  if (jit_copy && AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT))
    atomic_fetch_add_explicit(&jit->turns, 1, memory_order_relaxed);
  return jit_copy;
}

void agc_jit_count_exit(agc_jit *jit, uint32_t function, uint32_t pc) {
  uint32_t op = agc_plain_op(jit->program->functions[function].code[pc].op);
  if (op < AGC_OP_COUNT) atomic_fetch_add_explicit(&jit->exits[op], 1, memory_order_relaxed);
}

void agc_jit_count_leaf(agc_jit *jit) { atomic_fetch_add_explicit(&jit->leaves, 1, memory_order_relaxed); }

void agc_jit_count_block(agc_jit *jit) { atomic_fetch_add_explicit(&jit->blocks, 1, memory_order_relaxed); }

void agc_jit_count_transition(agc_jit *jit) { atomic_fetch_add_explicit(&jit->transitions, 1, memory_order_relaxed); }

void agc_jit_count_tail(agc_jit *jit, _Atomic(agc_jit_code) *slot) {
  atomic_fetch_add_explicit(&jit->tails, 1, memory_order_relaxed);
  /* A trace hint: another scheduler may publish the callee's code between the code's own check and this load. */
  if (atomic_load_explicit(slot, memory_order_relaxed))
    atomic_fetch_add_explicit(&jit->tails_compiled, 1, memory_order_relaxed);
}

void agc_jit_report(agc_jit *jit) {
  for (uint32_t op = 0; op < AGC_OP_COUNT; op++) {
    uint64_t count = atomic_load_explicit(&jit->exits[op], memory_order_relaxed);
    if (count) AGC_TRACE(jit->trace, AGC_TRACE_JIT, "exit op=%s count=%" PRIu64, agc_opcode_name(op), count);
  }
  uint64_t leaves = atomic_load_explicit(&jit->leaves, memory_order_relaxed);
  if (leaves) AGC_TRACE(jit->trace, AGC_TRACE_JIT, "leaf count=%" PRIu64, leaves);
  uint64_t blocks = atomic_load_explicit(&jit->blocks, memory_order_relaxed);
  if (blocks) AGC_TRACE(jit->trace, AGC_TRACE_JIT, "block count=%" PRIu64, blocks);
  uint64_t transitions = atomic_load_explicit(&jit->transitions, memory_order_relaxed);
  if (transitions) AGC_TRACE(jit->trace, AGC_TRACE_JIT, "transition count=%" PRIu64, transitions);
  uint64_t tails = atomic_load_explicit(&jit->tails, memory_order_relaxed);
  if (tails)
    AGC_TRACE(jit->trace, AGC_TRACE_JIT, "transition op=tail-call count=%" PRIu64 " compiled=%" PRIu64, tails,
              atomic_load_explicit(&jit->tails_compiled, memory_order_relaxed));
  uint64_t turns = atomic_load_explicit(&jit->turns, memory_order_relaxed);
  if (turns) AGC_TRACE(jit->trace, AGC_TRACE_JIT, "turn count=%" PRIu64, turns);
}

#if AGC_LEAF_CHECK
/* Names the direct or leaf builtin and what it did that its call from compiled code must not (a row marked by
   mistake). */
static _Noreturn __attribute__((noinline, cold)) void direct_broken(const agc_builtin *b, const char *what) {
  char detail[160];
  (void)snprintf(detail, sizeof detail, "builtin %s/%" PRIu32 " is marked %s but %s", b->name, b->arity,
                 b->leaf ? "leaf" : "direct", what);
  agc_internal_abort(detail);
}
#endif

/* B's call into *RESULT with its failure or exit caught: false when agc_fail or agc_exit jumped back here. Apart, so
   no local of the caller lives across the jump. */
static __attribute__((noinline)) bool caught(agc_vm *vm, const agc_builtin *b, agc_value *args, uint32_t span,
                                             agc_value *result) {
  agc_catch_buf here;
  vm->jit_catch = &here;
  if (AGC_CATCH(here)) return false;
  *result = b->fn(vm, args, span);
  vm->jit_catch = NULL;
  return true;
}

/* B's call into *RESULT. With CATCH a failure comes back as false; without, it jumps from the builtin to the turn's
   target, across the compiled code (rt->jit_unwinds), and the call costs no setjmp (#1599). */
static inline bool called(agc_vm *vm, const agc_builtin *b, agc_value *args, uint32_t span, agc_value *result,
                          bool catch) {
  if (catch) return caught(vm, b, args, span, result);
#if AGC_LEAF_CHECK
  bool in_code = vm->in_code;
  vm->in_code = false;
#endif
  *result = b->fn(vm, args, span);
#if AGC_LEAF_CHECK
  vm->in_code = in_code;
#endif
  return true;
}

static inline uint64_t units_of(agc_value v) {
  return agc_is(v, AGC_T_STRING) ? ((const agc_string *)v.as.p)->bytes / AGC_COST_BYTES : agc_value_units(v);
}

uint32_t agc_jit_call_builtin(agc_vm *vm, agc_value *args, const agc_builtin *b, uint64_t where) {
  agc_task *t = vm->task;
  uint32_t span = (uint32_t)(where >> 32);
  t->frames[t->frame_count - 1].pc = (uint32_t)where;
  uint64_t units = 0;
  if (b->cost == AGC_COST_SIZE)
    for (uint32_t k = 0; k < b->arity; k++) units += units_of(args[k]);
#if AGC_LEAF_CHECK
  agc_call_rule rule = agc_call_rule_take(vm);
#endif
  if (!called(vm, b, args, span, args, !vm->rt->jit_unwinds)) return AGC_JIT_EXIT_RAISE;
#if AGC_LEAF_CHECK
  agc_call_rule_check(vm, &rule, b, b->leaf);
#endif
  if (b->cost == AGC_COST_SIZE) units += units_of(args[0]);
  if (units) agc_charge(vm, units);
  if (t->turn_cost) agc_turn_charge(vm);
  return vm->yield ? AGC_JIT_EXIT_YIELD : AGC_STATUS_OK;
}

static uint32_t call_leaf(agc_vm *vm, agc_value *args, const agc_builtin *b, uint64_t where, bool catch) {
  agc_task *t = vm->task;
  t->frames[t->frame_count - 1].pc = (uint32_t)where;
#if AGC_LEAF_CHECK
  /* A broken row would also have left a cost or a stop that compiled code never applies. */
  agc_call_rule rule = agc_call_rule_take(vm);
#endif
  if (!called(vm, b, args, (uint32_t)(where >> 32), args, catch)) return AGC_JIT_EXIT_RAISE;
#if AGC_LEAF_CHECK
  agc_call_rule_check(vm, &rule, b, true);
#endif
  return AGC_STATUS_OK;
}

uint32_t agc_jit_call_leaf(agc_vm *vm, agc_value *args, const agc_builtin *b, uint64_t where) {
  return call_leaf(vm, args, b, where, !vm->rt->jit_unwinds);
}

void agc_jit_call_plain(agc_vm *vm, agc_value *args, const agc_builtin *b, uint64_t where) {
#if AGC_LEAF_CHECK
  /* The checked builds catch it anyway, and stop when a row of plain_leaves failed or broke the leaf rule. */
  if (call_leaf(vm, args, b, where, true) != AGC_STATUS_OK) direct_broken(b, "failed with the tags it needs");
#else
  (void)where;
  args[0] = b->fn(vm, args, 0);
#endif
}

uint32_t agc_jit_struct_with(agc_vm *vm, agc_value *dst, const agc_value *window, const agc_update_def *u) {
  agc_status status = agc_op_struct_with(vm, dst, window, u);
  if (status != AGC_STATUS_OK) return status;
  return agc_turn_charge(vm) ? AGC_JIT_EXIT_YIELD : AGC_STATUS_OK;
}

uint32_t agc_jit_map(agc_vm *vm, agc_value *dst, const agc_value *pairs, uint32_t count) {
  agc_status status = agc_op_map(vm, dst, pairs, count);
  if (status != AGC_STATUS_OK) return status;
  return agc_turn_charge(vm) ? AGC_JIT_EXIT_YIELD : AGC_STATUS_OK;
}

uint32_t agc_jit_call_value_exit(agc_vm *vm, agc_jit *jit, const agc_function *f, agc_jit_exit out, uint32_t base) {
  agc_task *t = vm->task;
  agc_instr in = f->code[out.pc];
  uint32_t at = base + in.a;
  if (AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT)) agc_jit_count_transition(jit);
  agc_task_call(vm, t, t->regs[at], at + 1, NULL, in.b, at, f->spans[out.pc]);
  return t->frames[t->frame_count - 1].function;
}

agc_jit_code agc_jit_call_value(agc_vm *vm, agc_value *window, uint32_t argc, uint32_t pc) {
  const agc_program *p = vm->rt->program;
  agc_task *t = vm->task;
  if (!agc_is(window[0], AGC_T_FN)) return NULL;
  const agc_fn *fn = agc_as_fn(vm, window[0]);
  if (!agc_fn_takes(p, fn, argc)) return NULL;
  const agc_function *callee = &p->functions[fn->function];
  agc_jit_code code = atomic_load_explicit(&vm->rt->jit->code[fn->function], memory_order_acquire);
  /* WINDOW is R + a of the frame on top, inside the register file. */
  size_t base = (size_t)(window - t->regs) + 1;
  if (!code || t->frame_count >= t->frame_capacity || t->depth >= vm->rt->max_depth ||
      base + callee->registers > t->reg_capacity)
    return NULL;
  t->frames[t->frame_count - 1].pc = pc + 1;
  t->frames[t->frame_count++] =
    (agc_frame){.function = fn->function, .pc = 0, .base = (uint32_t)base, .ret = (uint32_t)base - 1};
  t->depth++;
  /* The loader keeps params + captures within the callee's registers, which fit the file (checked above). */
  if (fn->n) memcpy(window + 1 + argc, fn->captured, (size_t)fn->n * sizeof(agc_value));
  return code;
}

bool agc_jit_mode_parse(const char *word, agc_jit_mode *mode) {
  if (strcmp(word, "off") == 0)
    *mode = AGC_JIT_OFF;
  else if (strcmp(word, "on") == 0)
    *mode = AGC_JIT_ON;
  else if (strcmp(word, "always") == 0)
    *mode = AGC_JIT_ALWAYS;
  else
    return false;
  return true;
}
