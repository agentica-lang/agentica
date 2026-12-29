/*
 * The JIT's default code generator (docs/vm/05-values-execution-builtins.md §6.4): the walk over a function's bytecode
 * that drives the host's emitter (emit_x64.c, emit_a64.c), and what the two emitters share. It keeps nothing between
 * two functions: jit.c decides which function gets code and when, and owns the code memory. Core layer.
 */
#include "jit.h"

#include <string.h>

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
/* The opcode helper of an instruction that is one helper call (agc_emit_helper), or the slow path of a Float
   instruction (agc_emit_float), with *TWO_OPERANDS for the shape with R[c], and *CHARGED when a charge then leaves to be
   applied, as the interpreter applies it after the instruction. */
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

static void know(agc_emitter *e, uint32_t r, uint8_t tag) {
  if (r < e->tag_count) e->tags[r] = tag;
}

static void forget(agc_emitter *e) {
  e->next_held = AGC_JIT_NO_REGISTER;
  if (e->tag_count) memset(e->tags, AGC_JIT_TAG_UNKNOWN, e->tag_count);
}

/* The known tags (agc_emitter.tags) after instruction IN, whose code was just written with the tags before it: what
   that code checked or wrote inline, which the interpreter checks and writes the same way when it runs the
   instruction after an exit. A tag holds from the instruction that made it to the end of its block: agc_jit_walk
   forgets every tag at a jump target, and every tag goes here at an instruction without a case below (a call, a
   CALL_BUILTIN other than an inline row (agc_jit_inline), an instruction that is one helper call, one without
   code), since any of them may write registers; LIST_GET and a slow EQ or NE keep only what the instruction itself checked or
   wrote. The tags stay across a Float instruction, whose helper writes R[a] only, across a STEP, its slow exit
   included, and across an inline instruction whose failed check leaves for the interpreter to run that one instruction:
   none writes a register the code does not. The operands come before R[a], which may be one of them.
   forget also drops the payload the emitter holds in a machine register (agc_emitter.next_held). */
static void track_tags(agc_emitter *e, const agc_program *p, agc_opcode op, agc_instr in, bool inline_int) {
  uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
  uint8_t moved = in.b < e->tag_count ? e->tags[in.b] : AGC_JIT_TAG_UNKNOWN;
  bool ints = agc_emit_ints(e, in);
  if (inline_int) {
    know(e, in.a, AGC_T_INT);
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
    case AGC_OP_NEG_F: know(e, in.a, moved == AGC_T_FLOAT ? AGC_T_FLOAT : AGC_JIT_TAG_UNKNOWN); break;
    case AGC_OP_ADD_F:
    case AGC_OP_SUB_F:
    case AGC_OP_MUL_F:
    case AGC_OP_DIV_F:
    case AGC_OP_LT_F:
    case AGC_OP_LE_F: {
      /* The helper takes two Float32s too, but fails on a Float with anything else. */
      bool floats = agc_emit_known(e, in.b, AGC_T_FLOAT) || agc_emit_known(e, in.c, AGC_T_FLOAT);
      if (floats) {
        know(e, in.b, AGC_T_FLOAT);
        know(e, in.c, AGC_T_FLOAT);
      }
      know(e, in.a, op == AGC_OP_LT_F || op == AGC_OP_LE_F ? AGC_T_BOOL : floats ? AGC_T_FLOAT : AGC_JIT_TAG_UNKNOWN);
      break;
    }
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

/* Its cases are the set of has_code (jit.c), CALL, CALL_VALUE and RETURN; other instructions leave for the
   interpreter. */
size_t agc_jit_walk(const agc_jit *jit, const agc_function *f, const uint8_t **code) {
  agc_emitter emitter, *e = &emitter;
  const agc_program *p = jit->program;
  uint32_t self = (uint32_t)(f - p->functions);
  uint64_t counter = AGC_TRACE_ON(jit->trace, AGC_TRACE_JIT) ? (uint64_t)(uintptr_t)jit : 0;
  agc_emit_begin(e, f->count);
  e->call_isb = !jit->sync_cores;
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
  for (uint32_t pc = 0; pc < f->count && !e->failed; pc++) {
    agc_instr in = f->code[pc];
    agc_opcode op = (agc_opcode)agc_plain_op(in.op);
    uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
    bool inline_int = false;
    if (target[pc]) forget(e);
    agc_emit_label(e, pc);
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
      case AGC_OP_LE_F: {
        bool two, charged;
        agc_emit_float(e, op, opcode_helper(op, &two, &charged), in, pc);
        break;
      }
      AGC_JIT_UINT64_OPS
      case AGC_OP_SAME:
      case AGC_OP_CONCAT:
      case AGC_OP_TO_TEXT: {
        bool two, charged;
        uint64_t helper = opcode_helper(op, &two, &charged);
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
  size_t size = agc_emit_end(e);
  *code = e->code;
  return size;
}
#else
/* No emitter for this architecture: every function stays interpreted. */
size_t agc_jit_walk(const agc_jit *jit, const agc_function *f, const uint8_t **code) {
  (void)jit;
  (void)f;
  (void)code;
  return 0;
}
#endif
