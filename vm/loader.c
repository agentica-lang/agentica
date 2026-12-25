/*
 * The loader: full validation of an untrusted .agcb file before any of its
 * code runs, section by section (constants, struct and enum tables, Types,
 * struct updates, Globals, code). Core layer. Design:
 * docs/vm/08-loader-and-cli.md §8.
 */
#include "core.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#ifndef AGC_VERSION
#error "AGC_VERSION must be defined"
#endif

/* Total bytes that the root may add to the source names. The loader's own budget covers the names as stored; a long
 * root repeated over thousands of sources is not in it, so it gets its own cap. */
#define SOURCE_ROOT_BUDGET ((size_t)1 << 26)

typedef struct {
  const uint8_t *data;
  size_t len, pos;
  uint64_t budget;
  uint32_t format;
  bool any_version;
  const agc_trace *trace;
  uint64_t start;
  char *error;
  size_t error_size;
  /* A session load (agc_load_session): the program the file adds to. NULL otherwise. */
  const agc_program *base;
  agc_catch_buf fail;
} reader;

static uint64_t elapsed_us(uint64_t start) {
  uint64_t now = agc_trace_now();
  return now > start ? (now - start) / 1000u : 0;
}

static void trace_reject(const reader *r) {
  AGC_TRACE(r->trace, AGC_TRACE_LOADER, "reject reason=%.*s pos=%zu us=%" PRIu64,
            agc_trace_len(strnlen(r->error, r->error_size)), r->error, r->pos, elapsed_us(r->start));
}

static _Noreturn void reject(reader *r, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vsnprintf(r->error, r->error_size, format, args);
  va_end(args);
  trace_reject(r);
  AGC_THROW(r->fail);
}

static size_t left(const reader *r) { return r->len - r->pos; }

static inline const uint8_t *take(reader *r, size_t n) {
  if (n > left(r)) reject(r, "truncated file");
  const uint8_t *p = r->data + r->pos;
  r->pos += n;
  return p;
}

/* A little-endian field at p. The caller has taken the bytes, so there is no bounds check here; the loops that read
 * a whole table of fixed-size entries take each entry (or the whole table) once and decode it with these. */
static inline uint16_t get_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static inline uint32_t get_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void *load_alloc(reader *r, size_t size, bool atomic) {
  if (size == 0) return NULL;
  if (size > r->budget) reject(r, "file needs too much memory");
  r->budget -= size;
  return atomic ? agc_alloc_atomic(size) : agc_alloc(size);
}

/* A table of `count` entries of `size` bytes whose first `held` are the base's (a session load), copied. Only the new
   entries count against the budget: the base's were counted when it loaded. */
static void *grown(reader *r, const void *base, uint32_t held, uint32_t count, size_t size, bool atomic) {
  size_t added = agc_size_mul(count - held, size);
  if (added > r->budget) reject(r, "file needs too much memory");
  r->budget -= added;
  size_t total = agc_size_mul(count, size);
  if (total == 0) return NULL;
  void *table = atomic ? agc_alloc_atomic(total) : agc_alloc(total);
  if (base && held) memcpy(table, base, (size_t)held * size);
  return table;
}

/* The base's count of a table in a session load, whose entries come before the file's; 0 otherwise. */
#define HELD(r, field) ((r)->base ? (r)->base->field : 0)

static uint8_t read_u8(reader *r) { return *take(r, 1); }

static inline uint32_t read_u32(reader *r) { return get_u32(take(r, 4)); }

static uint64_t read_u64(reader *r) {
  uint64_t lo = read_u32(r);
  uint64_t hi = read_u32(r);
  return lo | (hi << 32);
}

static uint32_t read_count(reader *r, size_t min_entry, const char *what) {
  uint32_t count = read_u32(r);
  if ((uint64_t)count * min_entry > left(r)) reject(r, "%s count exceeds the file", what);
  return count;
}

/* The count of a table whose first `held` entries are the base's: the file has only the ones after them. */
static uint32_t table_count(reader *r, uint32_t held, size_t min_entry, const char *what) {
  uint32_t added = read_count(r, min_entry, what);
  if (added > UINT32_MAX - held) reject(r, "too many entries of %s", what);
  return held + added;
}

static agc_string *read_string(reader *r) {
  uint32_t len = read_u32(r);
  const uint8_t *bytes = take(r, len);
  size_t chars;
  if (!agc_utf8_chars(bytes, len, &chars)) reject(r, "invalid UTF-8 text");
  agc_string *s = load_alloc(r, agc_size_add(sizeof(agc_string), len), true);
  // cchecker: ignore CC-GCC-ANALYZER-NULL-DEREFERENCE: the size is at least sizeof(agc_string), never 0
  s->bytes = len;
  s->chars = chars;
  if (len) memcpy(s->data, bytes, len);
  return s;
}

/* A Bytes constant: a u32 length and that many bytes, any content. The bytes must be in the file (take) and the copy
   fits the load budget; no bytes is the shared empty Bytes, as every Bytes builtin gives. */
static const agc_bytes *read_bytes(reader *r) {
  uint32_t len = read_u32(r);
  const uint8_t *bytes = take(r, len);
  if (len == 0) return agc_empty_bytes();
  agc_bytes *b = load_alloc(r, agc_size_add(sizeof(agc_bytes), len), true);
  // cchecker: ignore CC-GCC-ANALYZER-NULL-DEREFERENCE: the size is at least sizeof(agc_bytes), never 0
  b->len = len;
  memcpy(b->data, bytes, len);
  return b;
}

static bool same_text(const agc_string *s, const char *text) {
  size_t n = strlen(text);
  return s->bytes == n && memcmp(s->data, text, n) == 0;
}

/* The number of '\n' bytes in s, eight at a time: the exact zero-byte test sets 0x80 in the bytes of w ^ 0x0A0A.. that
 * are zero, which are the newlines of w, and the multiplication adds those eight flags in its top byte. */
static size_t count_newlines(const uint8_t *s, size_t len) {
  const uint64_t low = UINT64_C(0x7F7F7F7F7F7F7F7F), ones = UINT64_C(0x0101010101010101);
  size_t count = 0, i = 0;
  for (; len - i >= 8; i += 8) {
    uint64_t w;
    memcpy(&w, s + i, sizeof w);
    w ^= ones * '\n';
    uint64_t zero_bytes = ~(((w & low) + low) | w | low);
    count += (size_t)(((zero_bytes >> 7) * ones) >> 56);
  }
  for (; i < len; i++) count += s[i] == '\n';
  return count;
}

/* Where each line starts and how many characters it has, for the checks of the spans and for the diagnostics. The text
 * is valid UTF-8 (read_string), so the characters of a line are its bytes less its continuation bytes; when the text
 * is all ASCII (chars equals bytes), they are its bytes. */
static void index_lines(reader *r, agc_source *source) {
  const uint8_t *text = (const uint8_t *)source->text->data;
  const uint8_t *end = text + source->text->bytes;
  bool ascii = source->text->chars == source->text->bytes;
  size_t lines = 1 + count_newlines(text, source->text->bytes);
  source->lines = (uint32_t)lines;
  source->line_start = load_alloc(r, agc_size_mul(lines, sizeof(uint32_t)), true);
  source->line_chars = load_alloc(r, agc_size_mul(lines, sizeof(uint32_t)), true);
  size_t line = 0;
  const uint8_t *start = text;
  source->line_start[0] = 0;
  for (const uint8_t *at; (at = memchr(start, '\n', (size_t)(end - start))); start = at + 1) {
    source->line_chars[line] = (uint32_t)(ascii ? (size_t)(at - start) : agc_utf8_count(start, (size_t)(at - start)));
    line++;
    source->line_start[line] = (uint32_t)(at + 1 - text);
  }
  source->line_chars[line] = (uint32_t)(ascii ? (size_t)(end - start) : agc_utf8_count(start, (size_t)(end - start)));
}

static void check_position(reader *r, const agc_source *source, uint32_t line, uint32_t column) {
  if (line < 1 || line > source->lines) reject(r, "span line out of range");
  if (column < 1 || (uint64_t)column > (uint64_t)source->line_chars[line - 1] + 1)
    reject(r, "span column out of range");
}

static void check_register(reader *r, uint32_t reg, const agc_function *f) {
  if (reg >= f->registers) reject(r, "register out of range");
}

static void check_window(reader *r, uint32_t start, uint32_t size, const agc_function *f) {
  check_register(r, start, f);
  if ((uint64_t)start + size > f->registers) reject(r, "register range out of range");
}

static void check_spans(reader *r, const agc_program *p, uint32_t first, uint32_t count) {
  if ((uint64_t)first + count > p->span_count) reject(r, "span index out of range");
}

/* An init function of an earlier entry, which nothing may call again. */
static bool sets_globals(const agc_function *f) {
  for (uint32_t pc = 0; pc < f->count; pc++)
    if (f->code[pc].op == AGC_OP_GLOBAL_SET) return true;
  return false;
}

static bool calls_anything(const agc_function *f) {
  for (uint32_t pc = 0; pc < f->count; pc++)
    if (f->code[pc].op == AGC_OP_CALL || f->code[pc].op == AGC_OP_TAIL_CALL || f->code[pc].op == AGC_OP_CALL_BUILTIN ||
        f->code[pc].op == AGC_OP_CALL_VALUE)
      return true;
  return false;
}

/* A file with Globals slots lets only the entry function write them (check_function), and the writes are
   safe because the entry runs once, first, on the main task. A call, tail call or closure of the entry would
   run it again, possibly after main started and other tasks read the slots, so it is rejected. With no slots
   the entry is plain main, which a program may call. */
static void check_not_entry(reader *r, const agc_program *p, uint32_t target) {
  if (p->global_count && target == p->entry) reject(r, "call or closure of the entry function of a file with globals");
  if (target < HELD(r, function_count) && sets_globals(&r->base->functions[target]))
    reject(r, "call or closure of the init function of an earlier entry");
}

static void check_function(reader *r, const agc_program *p, const agc_function *f) {
  bool sets_global = false, jumps_back = false;
  uint16_t last = f->code[f->count - 1].op;
  if (last != AGC_OP_RETURN && last != AGC_OP_JUMP) reject(r, "function does not end with RETURN or JUMP");
  if (f->code[0].op != AGC_OP_STEP && (f->count > 2 || calls_anything(f)))
    reject(r, "function does not start with STEP");
  for (uint32_t pc = 0; pc < f->count; pc++) {
    agc_instr in = f->code[pc];
    uint32_t bx = (uint32_t)in.b | ((uint32_t)in.c << 16);
    uint32_t span = f->spans[pc];
    check_spans(r, p, span, 1);
    switch (in.op) {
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
        check_register(r, in.a, f);
        check_register(r, in.b, f);
        break;
      case AGC_OP_FIELD:
        check_register(r, in.a, f);
        check_register(r, in.b, f);
        if (in.c >= p->max_fields) reject(r, "field index out of range");
        break;
      case AGC_OP_PAYLOAD:
        check_register(r, in.a, f);
        check_register(r, in.b, f);
        if (in.c >= p->max_arity) reject(r, "payload index out of range");
        break;
      case AGC_OP_IS_VARIANT:
        check_register(r, in.a, f);
        check_register(r, in.b, f);
        if (in.c >= p->variant_count) reject(r, "variant index out of range");
        break;
      case AGC_OP_JUMP_VARIANT:
        /* The table is the c JUMPs after it, which the loop checks as JUMPs; the default path follows them. Tables
           hold only JUMPs, so they never overlap and the scan stays linear in the function. */
        check_register(r, in.a, f);
        if (in.c == 0) reject(r, "variant jump table is empty");
        if ((uint32_t)in.b + in.c > p->variant_count) reject(r, "variant jump table out of range");
        if ((uint64_t)pc + 1 + in.c >= f->count) reject(r, "variant jump table runs past the function");
        for (uint32_t k = 1; k <= in.c; k++)
          if (f->code[pc + k].op != AGC_OP_JUMP) reject(r, "variant jump table entry is not a JUMP");
        break;
      case AGC_OP_STRUCT:
        check_register(r, in.a, f);
        if (in.c >= p->struct_count) reject(r, "struct index out of range");
        check_window(r, in.b, p->structs[in.c].count, f);
        break;
      case AGC_OP_ENUM:
        check_register(r, in.a, f);
        if (in.c >= p->variant_count) reject(r, "variant index out of range");
        check_window(r, in.b, p->variants[in.c].arity, f);
        break;
      case AGC_OP_STRUCT_WITH:
        check_register(r, in.a, f);
        if (in.c >= p->update_count) reject(r, "struct update index out of range");
        check_window(r, in.b, 1 + p->updates[in.c].count, f);
        break;
      case AGC_OP_CONST:
        check_register(r, in.a, f);
        if (bx >= p->constant_count) reject(r, "constant index out of range");
        break;
      case AGC_OP_GLOBAL:
      case AGC_OP_GLOBAL_SET:
        check_register(r, in.a, f);
        if (bx >= p->global_count) reject(r, "global index out of range");
        if (in.op == AGC_OP_GLOBAL_SET) {
          if (f != &p->functions[p->entry]) reject(r, "GLOBAL_SET outside the entry function");
          if (r->base && bx < r->base->global_count) reject(r, "GLOBAL_SET of a slot of an earlier entry");
          sets_global = true;
        }
        break;
      case AGC_OP_STEP:
        if (in.a < 1) reject(r, "STEP count is zero");
        check_spans(r, p, span, in.a);
        break;
      case AGC_OP_ADD_I:
      case AGC_OP_SUB_I:
      case AGC_OP_MUL_I:
      case AGC_OP_DIV_I:
      case AGC_OP_MOD_I:
      case AGC_OP_LT_I:
      case AGC_OP_LE_I:
      case AGC_OP_EQ:
      case AGC_OP_NE:
      case AGC_OP_ADD_F:
      case AGC_OP_SUB_F:
      case AGC_OP_MUL_F:
      case AGC_OP_DIV_F:
      case AGC_OP_LT_F:
      case AGC_OP_LE_F:
      case AGC_OP_ADD_U:
      case AGC_OP_SUB_U:
      case AGC_OP_MUL_U:
      case AGC_OP_DIV_U:
      case AGC_OP_MOD_U:
      case AGC_OP_LT_U:
      case AGC_OP_LE_U:
      case AGC_OP_CONCAT:
      case AGC_OP_LIST_GET:
      case AGC_OP_MAP_GET:
      case AGC_OP_SAME:
        check_register(r, in.a, f);
        check_register(r, in.b, f);
        check_register(r, in.c, f);
        break;
      case AGC_OP_LIST:
        check_register(r, in.a, f);
        check_window(r, in.b, in.c, f);
        break;
      case AGC_OP_MAP:
        check_register(r, in.a, f);
        if (in.c > AGC_MAX_MAP_CHUNK) reject(r, "map literal chunk too large");
        check_window(r, in.b, 2 * (uint32_t)in.c, f);
        break;
      case AGC_OP_JUMP_IF_FALSE:
      case AGC_OP_JUMP_IF_TRUE:
        check_register(r, in.a, f);
        /* fall through */
      case AGC_OP_JUMP:
        if (bx >= f->count) reject(r, "jump target out of range");
        if (bx <= pc && f->code[bx].op != AGC_OP_STEP) reject(r, "backward jump does not target a STEP");
        if (bx <= pc) jumps_back = true;
        break;
      case AGC_OP_CALL:
      case AGC_OP_TAIL_CALL:
        if (bx >= p->function_count) reject(r, "function index out of range");
        check_not_entry(r, p, bx);
        if (p->functions[bx].captures) reject(r, "direct call to a function with captures");
        check_window(r, in.a, p->functions[bx].params, f);
        /* A call of a prelude function carries the span of each argument after its own (like CALL_BUILTIN), so
           the error of a prelude function can be reported at an argument (report_span in interp.c). */
        if (in.op == AGC_OP_CALL && p->functions[bx].prelude) check_spans(r, p, span, p->functions[bx].params + 1);
        break;
      case AGC_OP_CALL_BUILTIN:
        if (bx >= p->builtin_count) reject(r, "builtin index out of range");
        /* __fail_arg and the other prelude-only builtins fail at a place the prelude rule picks, so only the
           compiler prelude may call them. */
        if (agc_builtin_prelude_only(p->builtins[bx]) && !f->prelude) reject(r, "prelude-only builtin outside the prelude");
        check_window(r, in.a, p->builtins[bx]->arity, f);
        check_spans(r, p, span, p->builtins[bx]->arity + 1);
        break;
      case AGC_OP_CALL_VALUE:
        check_window(r, in.a, (uint32_t)in.b + 1, f);
        break;
      case AGC_OP_CLOSURE:
        if (bx >= p->function_count) reject(r, "function index out of range");
        check_not_entry(r, p, bx);
        check_window(r, in.a, p->functions[bx].captures, f);
        break;
      case AGC_OP_RANGE:
        check_register(r, in.a, f);
        check_window(r, in.b, 2, f);
        if (in.c > 1) reject(r, "bad range kind");
        break;
      case AGC_OP_RANGE_BOUNDS:
        check_window(r, in.a, 3, f);
        check_register(r, in.b, f);
        break;
      case AGC_OP_RETURN:
      case AGC_OP_NO_MATCH:
        check_register(r, in.a, f);
        break;
      default:
        reject(r, "unknown opcode %u", (unsigned)in.op);
    }
  }
  /* The writes must happen once each, before main: a loop around a GLOBAL_SET would write a slot again. */
  if (sets_global && jumps_back) reject(r, "GLOBAL_SET in a function with a backward jump");
}

/* Turns each STEP whose next instruction is a common one into the fused form for that opcode (AGC_FUSED_STEP_*),
   which saves the interpreter one dispatch. It runs after every function is checked, so the checks see only file
   opcodes. A STEP never ends a function (the last instruction is RETURN or JUMP) and never branches, so the next
   instruction is the one that runs after it; that instruction stays in place, so a jump to it, or a resume after the
   STEP yielded, runs it alone, as before. */
static void fuse_steps(agc_function *f) {
  for (uint32_t pc = 0; pc + 1 < f->count; pc++) {
    if (f->code[pc].op != AGC_OP_STEP) continue;
    switch (f->code[pc + 1].op) {
      case AGC_FUSED_CONST_ARITH_I: f->code[pc].op = AGC_FUSED_STEP_CONST_ARITH_I; break;
      case AGC_FUSED_CONST_DIV_I: f->code[pc].op = AGC_FUSED_STEP_CONST_DIV_I; break;
      case AGC_FUSED_CONST_MOD_I: f->code[pc].op = AGC_FUSED_STEP_CONST_MOD_I; break;
      case AGC_FUSED_CONST_LT_I: f->code[pc].op = AGC_FUSED_STEP_CONST_LT_I; break;
      case AGC_FUSED_CONST_LE_I: f->code[pc].op = AGC_FUSED_STEP_CONST_LE_I; break;
      case AGC_FUSED_CONST_EQ: f->code[pc].op = AGC_FUSED_STEP_CONST_EQ; break;
      case AGC_FUSED_CONST_NE: f->code[pc].op = AGC_FUSED_STEP_CONST_NE; break;
      case AGC_FUSED_FIELD_FIELD: f->code[pc].op = AGC_FUSED_STEP_FIELD_FIELD; break;
      case AGC_OP_MOVE: f->code[pc].op = AGC_FUSED_STEP_MOVE; break;
      case AGC_OP_CONST: f->code[pc].op = AGC_FUSED_STEP_CONST; break;
      case AGC_OP_FIELD: f->code[pc].op = AGC_FUSED_STEP_FIELD; break;
      case AGC_OP_LIST_GET: f->code[pc].op = AGC_FUSED_STEP_LIST_GET; break;
      case AGC_OP_IS_VARIANT: f->code[pc].op = AGC_FUSED_STEP_IS_VARIANT; break;
      case AGC_OP_GLOBAL: f->code[pc].op = AGC_FUSED_STEP_GLOBAL; break;
      case AGC_OP_ADD_I:
      case AGC_OP_SUB_I:
      case AGC_OP_MUL_I: f->code[pc].op = AGC_FUSED_STEP_ARITH_I; break;
      case AGC_OP_LT_I: f->code[pc].op = AGC_FUSED_STEP_LT_I; break;
      case AGC_OP_RETURN: f->code[pc].op = AGC_FUSED_STEP_RETURN; break;
      default: break;
    }
  }
}

/* Turns each CONST whose next instruction is an Int operator or a compare into the fused form for that opcode
   (AGC_FUSED_CONST_*), which saves one dispatch on `i + 1`, `n % 2 == 0` or `i < 10`. The fused form still writes the
   constant's register, since the loader does not know whether a later instruction reads it, and the operator runs
   exactly as it does alone (same checks, errors and span). Like fuse_steps, it runs after the checks, a CONST never
   ends a function, and the next instruction stays in place, so a jump to it runs it alone. It runs before fuse_steps,
   which then chains a STEP before a fused CONST. */
static void fuse_consts(agc_function *f) {
  for (uint32_t pc = 0; pc + 1 < f->count; pc++) {
    if (f->code[pc].op != AGC_OP_CONST) continue;
    switch (f->code[pc + 1].op) {
      case AGC_OP_ADD_I:
      case AGC_OP_SUB_I:
      case AGC_OP_MUL_I: f->code[pc].op = AGC_FUSED_CONST_ARITH_I; break;
      case AGC_OP_DIV_I: f->code[pc].op = AGC_FUSED_CONST_DIV_I; break;
      case AGC_OP_MOD_I: f->code[pc].op = AGC_FUSED_CONST_MOD_I; break;
      case AGC_OP_LT_I: f->code[pc].op = AGC_FUSED_CONST_LT_I; break;
      case AGC_OP_LE_I: f->code[pc].op = AGC_FUSED_CONST_LE_I; break;
      case AGC_OP_EQ: f->code[pc].op = AGC_FUSED_CONST_EQ; break;
      case AGC_OP_NE: f->code[pc].op = AGC_FUSED_CONST_NE; break;
      default: break;
    }
  }
}

/* Turns the first FIELD of `field d a i; field d d j` into AGC_FUSED_FIELD_FIELD, which does not write the struct in
   the middle, since the second read overwrites it. A chain of three is a pair and a FIELD, one of four two pairs. Like
   fuse_consts, it runs before fuse_steps, and the second FIELD stays in place. */
static void fuse_fields(agc_function *f) {
  for (uint32_t pc = 0; pc + 1 < f->count; pc++) {
    if (f->code[pc].op != AGC_OP_FIELD || !agc_reads_on(f->code[pc], f->code[pc + 1])) continue;
    f->code[pc++].op = AGC_FUSED_FIELD_FIELD;
  }
}

static void skip_string(reader *r) { take(r, read_u32(r)); }

static uint64_t count_variants(reader *r, uint32_t enums) {
  size_t start = r->pos;
  uint64_t total = 0;
  for (uint32_t i = 0; i < enums; i++) {
    skip_string(r);
    uint32_t count = read_count(r, 8, "variant");
    for (uint32_t k = 0; k < count; k++) {
      skip_string(r);
      read_u32(r);
    }
    total += count;
  }
  r->pos = start;
  return total;
}

static int compare_names(const void *a, const void *b) {
  // cchecker: ignore CC-GCC-ANALYZER-NULL-DEREFERENCE: qsort and the duplicate check pass entries of names, never NULL
  const agc_string *x = *(agc_string *const *)a;
  const agc_string *y = *(agc_string *const *)b;
  size_t n = x->bytes < y->bytes ? x->bytes : y->bytes;
  int c = n ? memcmp(x->data, y->data, n) : 0;
  if (c) return c;
  return x->bytes < y->bytes ? -1 : x->bytes > y->bytes;
}

/* No two decodable structs, or two decodable enums, may share a JSON name: JSON.decode may find a type by it. Sorts
   names. A session load may repeat one, as a type declared again keeps its old entry: the program then names its
   targets by type index only (json_names_repeat). */
static void reject_duplicate_names(reader *r, agc_program *p, agc_string **names, uint32_t count) {
  // cchecker: ignore CC-GCC-ANALYZER-NULL-ARGUMENT: names is NULL only for a count of 0, which sorts nothing
  if (count) qsort(names, count, sizeof(agc_string *), compare_names);
  for (uint32_t i = 1; i < count; i++) {
    if (compare_names(&names[i - 1], &names[i]) != 0) continue;
    if (!r->base) reject(r, "duplicate JSON type name");
    p->json_names_repeat = true;
  }
}

/* One type index for each of the count fields of a struct, each in the type table. */
static uint32_t *read_field_types(reader *r, const agc_program *p, uint32_t count) {
  if ((uint64_t)count * 4 > left(r)) reject(r, "field type count exceeds the file");
  uint32_t *types = load_alloc(r, agc_size_mul(count, sizeof(uint32_t)), true);
  for (uint32_t k = 0; k < count; k++) {
    // cchecker: ignore CC-GCC-ANALYZER-NULL-DEREFERENCE: a count of 0 gets NULL and no loop
    types[k] = read_u32(r);
    if (types[k] >= p->type_count) reject(r, "type index out of range");
  }
  return types;
}

/* How deep the element types of type i nest, from those of the types before it. */
static uint16_t type_depth(const agc_type *t, const uint16_t *depth) {
  bool nests = !agc_type_scalar(t->kind) && t->kind != AGC_TYPE_STRUCT && t->kind != AGC_TYPE_ENUM &&
               t->kind != AGC_TYPE_INSTANCE;
  return nests ? (uint16_t)(depth[t->arg] + 1) : 0;
}

static void load_types(reader *r, agc_program *p) {
  uint32_t held = HELD(r, type_count);
  p->type_count = table_count(r, held, 1, "type");
  if (p->type_count > AGC_MAX_TYPES) reject(r, "too many types");
  p->types = grown(r, held ? r->base->types : NULL, held, p->type_count, sizeof(agc_type), true);
  uint16_t *depth = load_alloc(r, agc_size_mul(p->type_count, sizeof(uint16_t)), true);
  for (uint32_t i = 0; i < held; i++) depth[i] = type_depth(&p->types[i], depth);
  for (uint32_t i = held; i < p->type_count; i++) {
    depth[i] = 0;
    agc_type *t = &p->types[i];
    t->kind = read_u8(r);
    t->arg = 0;
    if (t->kind > AGC_TYPE_INT_MAP) reject(r, "unknown type kind %u", (unsigned)t->kind);
    if (agc_type_scalar(t->kind)) continue;
    t->arg = read_u32(r);
    if (t->kind == AGC_TYPE_STRUCT && t->arg >= p->struct_count) reject(r, "struct index out of range");
    /* the enum and instance indexes are checked with their sections */
    if (t->kind == AGC_TYPE_STRUCT || t->kind == AGC_TYPE_ENUM || t->kind == AGC_TYPE_INSTANCE) continue;
    if (t->arg >= i) reject(r, "element type is not an earlier type");
    if (depth[t->arg] >= AGC_MAX_TYPE_DEPTH) reject(r, "type nesting too deep");
    depth[i] = (uint16_t)(depth[t->arg] + 1);
  }
  uint32_t count = read_count(r, 8, "decodable struct");
  agc_string **names = load_alloc(r, agc_size_mul(count, sizeof(agc_string *)), false);
  for (uint32_t i = 0, last = 0; i < count; i++) {
    uint32_t index = read_u32(r);
    if (index >= p->struct_count) reject(r, "struct index out of range");
    if (index < HELD(r, struct_count)) reject(r, "a decodable record of a struct of the session");
    if (i && index <= last) reject(r, "decodable structs out of order");
    last = index;
    agc_struct_def *d = &p->structs[index];
    d->json_name = read_string(r);
    // cchecker: ignore CC-GCC-ANALYZER-NULL-DEREFERENCE: names is NULL only for a count of 0, which runs no pass
    names[i] = d->json_name;
    d->json_root = memchr(d->json_name->data, '[', d->json_name->bytes) != NULL;
    if (d->json_root && d->count != 1) reject(r, "a List or Map JSON target needs one field");
    d->field_types = read_field_types(r, p, d->count);
  }
  reject_duplicate_names(r, p, names, count);
  for (uint32_t i = held; i < p->type_count; i++)
    if (p->types[i].kind == AGC_TYPE_STRUCT && !p->structs[p->types[i].arg].json_name)
      reject(r, "type names a struct without field types");
}

/* The builtin JSON.Field enum, by its display name (a dotted name, so no user enum has it): exactly Absent, Null and
   Value(T) in that order, at most once. A type of kind JSON.Field needs it, since typed JSON builds its variants. Only
   the dotted name counts: an enum named JsonField (a user's, or the builtin of a front end before 0.31) is a plain
   enum. */
static void find_json_field(reader *r, agc_program *p) {
  static const char *const names[] = {"Absent", "Null", "Value"};
  p->json_field = r->base ? r->base->json_field : UINT32_MAX;
  for (uint32_t i = HELD(r, enum_count); i < p->enum_count; i++) {
    const agc_enum_def *d = &p->enums[i];
    if (!same_text(d->name, "JSON.Field")) continue;
    if (p->json_field != UINT32_MAX) reject(r, "duplicate JSON.Field enum");
    if (d->count != 3) reject(r, "bad JSON.Field enum");
    for (uint32_t k = 0; k < 3; k++) {
      const agc_variant_def *v = &p->variants[d->first + k];
      if (!same_text(v->name, names[k]) || v->arity != (k == AGC_JSON_FIELD_VALUE)) reject(r, "bad JSON.Field enum");
    }
    p->json_field = d->first;
  }
  for (uint32_t i = HELD(r, type_count); i < p->type_count; i++)
    if (p->types[i].kind == AGC_TYPE_JSON_FIELD && p->json_field == UINT32_MAX)
      reject(r, "JSON.Field type without the JSON.Field enum");
}

/* The builtin JSON.Node enum that JSON.node builds: its eight variants in order, at most once. */
static void find_json_node(reader *r, agc_program *p) {
  static const char *const names[] = {"Null", "Bool", "Int", "BigInt", "Float", "String", "Array", "Object"};
  p->json_node = r->base ? r->base->json_node : UINT32_MAX;
  for (uint32_t i = HELD(r, enum_count); i < p->enum_count; i++) {
    const agc_enum_def *d = &p->enums[i];
    if (!same_text(d->name, "JSON.Node")) continue;
    if (p->json_node != UINT32_MAX) reject(r, "duplicate JSON.Node enum");
    if (d->count != AGC_JSON_NODE_COUNT) reject(r, "bad JSON.Node enum");
    for (uint32_t k = 0; k < AGC_JSON_NODE_COUNT; k++) {
      const agc_variant_def *v = &p->variants[d->first + k];
      if (!same_text(v->name, names[k]) || v->arity != (k != AGC_JSON_NODE_NULL)) reject(r, "bad JSON.Node enum");
    }
    p->json_node = d->first;
  }
}

/* The builtin Optional enum: named Optional, with None (no payload) and Some (one) in that order, at most once. No
   declaration may take the name now, but a .agcb file from before could declare its own enum Optional, so one of
   another shape is an ordinary enum, not an error. A type of kind Optional needs the enum, since typed JSON builds
   its variants. */
static void find_optional(reader *r, agc_program *p) {
  p->optional = r->base ? r->base->optional : UINT32_MAX;
  for (uint32_t i = HELD(r, enum_count); i < p->enum_count; i++) {
    const agc_enum_def *d = &p->enums[i];
    if (!same_text(d->name, "Optional") || d->count != 2) continue;
    const agc_variant_def *none = &p->variants[d->first];
    const agc_variant_def *some = &p->variants[d->first + 1];
    if (!same_text(none->name, "None") || none->arity != 0 || !same_text(some->name, "Some") || some->arity != 1)
      continue;
    if (p->optional != UINT32_MAX) reject(r, "duplicate Optional enum");
    p->optional = d->first;
  }
  for (uint32_t i = HELD(r, type_count); i < p->type_count; i++)
    if (p->types[i].kind == AGC_TYPE_OPTIONAL && p->optional == UINT32_MAX)
      reject(r, "Optional type without the Optional enum");
}

static void load_tables(reader *r, agc_program *p) {
  const agc_program *b = r->base;
  uint32_t held = HELD(r, struct_count);
  p->struct_count = table_count(r, held, 8, "struct");
  p->structs = grown(r, b ? b->structs : NULL, held, p->struct_count, sizeof(agc_struct_def), false);
  p->max_fields = HELD(r, max_fields);
  p->max_arity = HELD(r, max_arity);
  for (uint32_t i = held; i < p->struct_count; i++) {
    agc_struct_def *d = &p->structs[i];
    d->name = read_string(r);
    d->count = read_count(r, 4, "field");
    if (d->count > 65535) reject(r, "too many fields");
    d->fields = load_alloc(r, agc_size_mul(d->count, sizeof(agc_string *)), false);
    for (uint32_t k = 0; k < d->count; k++) d->fields[k] = read_string(r);
    if (d->count > p->max_fields) p->max_fields = d->count;
    d->json_name = NULL;
    d->field_types = NULL;
    d->json_root = false;
  }

  load_types(r, p);

  uint32_t held_enums = HELD(r, enum_count), held_variants = HELD(r, variant_count);
  p->enum_count = table_count(r, held_enums, 8, "enum");
  p->enums = grown(r, b ? b->enums : NULL, held_enums, p->enum_count, sizeof(agc_enum_def), false);
  uint64_t total = held_variants + count_variants(r, p->enum_count - held_enums);
  if (total > UINT32_MAX) reject(r, "too many variants");
  p->variant_count = (uint32_t)total;
  p->variants = grown(r, b ? b->variants : NULL, held_variants, p->variant_count, sizeof(agc_variant_def), false);
  for (uint32_t i = held_enums, next = held_variants; i < p->enum_count; i++) {
    agc_enum_def *d = &p->enums[i];
    d->name = read_string(r);
    d->json_name = NULL;
    d->payload_types = NULL;
    d->first = next;
    d->count = read_count(r, 8, "variant");
    d->nullary = d->count > 0;
    for (uint32_t k = 0; k < d->count; k++, next++) {
      agc_variant_def *v = &p->variants[next];
      v->name = read_string(r);
      v->owner = i;
      v->arity = read_u32(r);
      if (v->arity > 65535) reject(r, "variant arity too large");
      if (v->arity > p->max_arity) p->max_arity = v->arity;
      if (v->arity) d->nullary = false;
      if (v->arity == 0) {
        v->shared = load_alloc(r, sizeof(agc_enum), false);
        v->shared->variant = next;
        v->shared->n = 0;
      }
    }
  }
  for (uint32_t i = HELD(r, type_count); i < p->type_count; i++)
    if (p->types[i].kind == AGC_TYPE_ENUM && p->types[i].arg >= p->enum_count) reject(r, "enum index out of range");
  find_json_field(r, p);
  find_json_node(r, p);
  find_optional(r, p);
  agc_time_structs(p, p->time_structs);
}

/* The optional section after the entry (docs/vm/18-bytecode-format.md 18.3.4): the enums that JSON.decode may build,
   each with its index (increasing), its linked name and one type index for each payload item of its variants, in
   order. A file without it has no type of kind enum. It is empty only when the Instances section follows. */
static void load_json_enums(reader *r, agc_program *p) {
  uint32_t count = read_count(r, 8, "decodable enum");
  /* the writer leaves the section out instead, unless the instances follow */
  if (count == 0 && left(r) < 4) reject(r, "empty decodable enums section");
  agc_string **names = load_alloc(r, agc_size_mul(count, sizeof(agc_string *)), false);
  for (uint32_t i = 0, last = 0; i < count; i++) {
    uint32_t index = read_u32(r);
    if (index >= p->enum_count) reject(r, "enum index out of range");
    if (index < HELD(r, enum_count)) reject(r, "a decodable record of an enum of the session");
    if (i && index <= last) reject(r, "decodable enums out of order");
    last = index;
    agc_enum_def *d = &p->enums[index];
    d->json_name = read_string(r);
    names[i] = d->json_name;
    uint64_t items = 0;
    for (uint32_t k = 0; k < d->count; k++) items += p->variants[d->first + k].arity;
    if (items * 4 > left(r)) reject(r, "payload type count exceeds the file");
    d->payload_types = load_alloc(r, agc_size_mul((size_t)items, sizeof(uint32_t)), true);
    for (uint64_t k = 0; k < items; k++) {
      d->payload_types[k] = read_u32(r);
      if (d->payload_types[k] >= p->type_count) reject(r, "type index out of range");
    }
  }
  reject_duplicate_names(r, p, names, count);
}

/* The optional last section of the file (18.3.4): the instances of generic structs that JSON.decode may build, each with
   its struct index, its linked name with the type arguments, which no decodable struct or enum shares, and one type index for
   each field of the struct. A file without it has no type of kind instance. */
/* No two of the decodable structs, the decodable enums and the instances share a JSON name. */
static void check_json_names(reader *r, agc_program *p) {
  uint32_t named = p->instance_count;
  for (uint32_t i = 0; i < p->struct_count; i++)
    if (p->structs[i].json_name) named++;
  for (uint32_t i = 0; i < p->enum_count; i++)
    if (p->enums[i].json_name) named++;
  agc_string **names = load_alloc(r, agc_size_mul(named, sizeof(agc_string *)), false);
  named = 0;
  for (uint32_t i = 0; i < p->struct_count; i++)
    if (p->structs[i].json_name) names[named++] = p->structs[i].json_name;
  for (uint32_t i = 0; i < p->enum_count; i++)
    if (p->enums[i].json_name) names[named++] = p->enums[i].json_name;
  for (uint32_t i = 0; i < p->instance_count; i++) names[named++] = p->instances[i].json_name;
  reject_duplicate_names(r, p, names, named);
}

static void load_instances(reader *r, agc_program *p) {
  uint32_t held = HELD(r, instance_count);
  uint32_t count = table_count(r, held, 8, "struct instance");
  /* the writer leaves the section out instead, unless the field defaults follow */
  if (count == held && left(r) < 4) reject(r, "empty struct instances section");
  p->instances = grown(r, p->instances, held, count, sizeof(agc_instance_def), false);
  p->instance_count = count;
  for (uint32_t i = held; i < count; i++) {
    agc_instance_def *d = &p->instances[i];
    d->struct_index = read_u32(r);
    if (d->struct_index >= p->struct_count) reject(r, "struct index out of range");
    d->json_name = read_string(r);
    d->field_types = read_field_types(r, p, p->structs[d->struct_index].count);
  }
  /* a session load looks for repeats once, at its end (note_repeated_names) */
  if (!r->base) check_json_names(r, p);
}

/* True when the default fits the field type at index t: a constant of its scalar kind (an Int in range for a narrow
   integer), an empty List or Map, or a variant without a payload of its enum. */
static bool default_fits(const agc_program *p, uint32_t t, const agc_field_default *d) {
  const agc_type *type = &p->types[t];
  switch (d->kind) {
    case AGC_DEFAULT_CONSTANT: {
      agc_value c = p->constants[d->number];
      int64_t least, greatest;
      if (agc_type_narrow(type->kind, &least, &greatest))
        return agc_is(c, AGC_T_INT) && c.as.i >= least && c.as.i <= greatest;
      return (type->kind == AGC_TYPE_INT && agc_is(c, AGC_T_INT)) ||
             (type->kind == AGC_TYPE_UINT64 && agc_is(c, AGC_T_UINT64)) ||
             (type->kind == AGC_TYPE_FLOAT && agc_is(c, AGC_T_FLOAT)) ||
             (type->kind == AGC_TYPE_FLOAT32 && agc_is(c, AGC_T_FLOAT32)) ||
             (type->kind == AGC_TYPE_BOOL && agc_is(c, AGC_T_BOOL)) ||
             (type->kind == AGC_TYPE_STRING && agc_is(c, AGC_T_STRING));
    }
    case AGC_DEFAULT_LIST: return type->kind == AGC_TYPE_LIST;
    case AGC_DEFAULT_MAP: return type->kind == AGC_TYPE_MAP || type->kind == AGC_TYPE_INT_MAP;
    default: return type->kind == AGC_TYPE_ENUM && p->variants[d->number].owner == type->arg;
  }
}

/* The optional section after the instances (18.3.4): the defaults that JSON.decode gives a missing key. Each record is a
   struct, a field, a kind and a number, in increasing (struct, field) order. A struct must be one that JSON.decode may
   build, alone or as an instance, and the default must fit the field type in each of them. */
static void load_field_defaults(reader *r, agc_program *p) {
  uint32_t count = read_count(r, 16, "field default");
  if (count == 0) reject(r, "empty field defaults section");
  /* The file's instances chained by struct (UINT32_MAX ends a chain), so each default reads only its struct's; the
     session's instances are of the session's structs, which take no default. Scratch: its bytes go back at the end. */
  uint32_t held = HELD(r, struct_count), held_instances = HELD(r, instance_count);
  size_t first_size = agc_size_mul(p->struct_count - held, sizeof(uint32_t));
  size_t next_size = agc_size_mul(p->instance_count - held_instances, sizeof(uint32_t));
  uint32_t *first = load_alloc(r, first_size, true);
  uint32_t *next = load_alloc(r, next_size, true);
  for (uint32_t i = held; i < p->struct_count; i++) first[i - held] = UINT32_MAX;
  for (uint32_t k = p->instance_count; k-- > held_instances;) {
    uint32_t s = p->instances[k].struct_index;
    if (s < held) continue;
    next[k - held_instances] = first[s - held];
    first[s - held] = k;
  }
  if (!p->field_defaults)
    p->field_defaults = load_alloc(r, agc_size_mul(p->struct_count, sizeof(agc_field_default *)), false);
  uint64_t last = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t s = read_u32(r), field = read_u32(r);
    agc_field_default d;
    d.kind = read_u32(r);
    d.number = read_u32(r);
    if (s >= p->struct_count) reject(r, "struct index out of range");
    if (s < held) reject(r, "a field default of a struct of the session");
    if (field >= p->structs[s].count) reject(r, "field out of range");
    uint64_t at = ((uint64_t)s << 32) | field;
    if (i && at <= last) reject(r, "field defaults out of order");
    last = at;
    if (d.kind == AGC_DEFAULT_CONSTANT && d.number >= p->constant_count) reject(r, "constant index out of range");
    if (d.kind == AGC_DEFAULT_LIST || d.kind == AGC_DEFAULT_MAP) {
      if (d.number != 0) reject(r, "bad field default");
    } else if (d.kind == AGC_DEFAULT_VARIANT) {
      if (d.number >= p->variant_count || p->variants[d.number].arity) reject(r, "bad field default variant");
    } else if (d.kind != AGC_DEFAULT_CONSTANT) {
      reject(r, "bad field default kind");
    }
    bool built = false;
    if (p->structs[s].field_types) {
      built = true;
      if (!default_fits(p, p->structs[s].field_types[field], &d)) reject(r, "field default does not fit its type");
    }
    for (uint32_t k = first[s - held]; k != UINT32_MAX; k = next[k - held_instances]) {
      built = true;
      if (!default_fits(p, p->instances[k].field_types[field], &d)) reject(r, "field default does not fit its type");
    }
    if (!built) reject(r, "field default of a struct JSON.decode cannot build");
    if (!p->field_defaults[s]) {
      size_t size = agc_size_mul(p->structs[s].count, sizeof(agc_field_default));
      p->field_defaults[s] = load_alloc(r, size, true);
      memset(p->field_defaults[s], 0, size);
    }
    p->field_defaults[s][field] = d;
  }
  r->budget += first_size + next_size;
}

static void load_updates(reader *r, agc_program *p) {
  uint32_t held = HELD(r, update_count);
  p->update_count = table_count(r, held, 8, "struct update");
  p->updates = grown(r, held ? r->base->updates : NULL, held, p->update_count, sizeof(agc_update_def), false);
  for (uint32_t i = held; i < p->update_count; i++) {
    agc_update_def *u = &p->updates[i];
    u->type = read_u32(r);
    if (u->type >= p->struct_count) reject(r, "struct index out of range");
    u->count = read_count(r, 4, "updated field");
    /* Strictly increasing and below the field count: the interpreter writes
       fields[k] of a copy of that many fields without a bounds check. */
    if (u->count == 0 || u->count > p->structs[u->type].count) reject(r, "bad updated field count");
    u->fields = load_alloc(r, agc_size_mul(u->count, sizeof(uint32_t)), true);
    for (uint32_t k = 0; k < u->count; k++) {
      u->fields[k] = read_u32(r);
      if (u->fields[k] >= p->structs[u->type].count) reject(r, "updated field out of range");
      if (k && u->fields[k] <= u->fields[k - 1]) reject(r, "updated fields out of order");
    }
  }
}

/* Only a slot count: the initializers are ordinary functions that the entry calls. The count has no minimum
   bytes per entry, so read_count cannot bound it by the file size; the cap and the load budget do. The array
   is zeroed memory (AGC_T_VOID), hence "unset", and is scanned by the collector through the program. */
static void load_globals(reader *r, agc_program *p) {
  p->global_count = read_u32(r);
  if (p->global_count > AGC_MAX_GLOBALS) reject(r, "too many globals");
  if (p->global_count < HELD(r, global_count)) reject(r, "fewer Globals slots than the session has");
  p->globals = load_alloc(r, agc_size_mul(p->global_count, sizeof(agc_value)), false);
}

/* The first function that calls the native import: the span of a refusal at load (agc_ffi_refusal). Only the
   functions from `first` on are looked at: the base of a session load found its own. */
static void note_native_function(agc_program *p, uint32_t first) {
  if (p->native_function != UINT32_MAX) return;
  for (uint32_t i = first; i < p->function_count; i++) {
    const agc_function *f = &p->functions[i];
    for (uint32_t pc = 0; pc < f->count; pc++) {
      agc_instr in = f->code[pc];
      if (in.op == AGC_OP_CALL_BUILTIN && ((uint32_t)in.b | ((uint32_t)in.c << 16)) == p->native_import) {
        p->native_function = i;
        return;
      }
    }
  }
}

static bool named_under(const agc_string *name, const char *prefix) {
  size_t size = strlen(prefix);
  return name->bytes >= size && memcmp(name->data, prefix, size) == 0;
}

/* A source that is not the program's own code (agc_source.library), by the name the front end stored: std/, the
   prelude and fetched packages (`pkg/NAME@VERSION/...`). A package that the project reads in place, a workspace member
   (`pkg/NAME@workspace/`) or a path dependency (`pkg/NAME@path/`), is the project's code. The name alone tells them
   apart, so a fetched package pinned to a tag named `path` or `workspace` counts as the project's too. */
static bool library_source(const agc_string *name) {
  if (named_under(name, "std/") || named_under(name, "<prelude>/")) return true;
  if (!named_under(name, "pkg/")) return false;
  const char *label = name->data + 4;
  const char *end = memchr(label, '/', name->bytes - 4);
  size_t size = end ? (size_t)(end - label) : name->bytes - 4;
  static const char *const in_place[] = {"@workspace", "@path"};
  for (size_t k = 0; k < sizeof in_place / sizeof in_place[0]; k++) {
    size_t tail = strlen(in_place[k]);
    if (size > tail && memcmp(label + size - tail, in_place[k], tail) == 0) return false;
  }
  return true;
}

/* agc_source.stored: the name as stored, without the "./" with which the front end marks a user file in a std/ folder
   (dot_slash), as a stack trace prints it. */
static agc_string *stored_name(reader *r, agc_string *name) {
  if (!named_under(name, "./")) return name;
  size_t bytes = name->bytes - 2;
  agc_string *s = load_alloc(r, agc_size_add(sizeof(agc_string), bytes), true);
  // cchecker: ignore CC-GCC-ANALYZER-NULL-DEREFERENCE: the size is at least sizeof(agc_string), never 0
  s->bytes = bytes;
  s->chars = name->chars - 2;
  if (bytes) memcpy(s->data, name->data + 2, bytes);
  return s;
}

static bool same_string(const agc_string *a, const agc_string *b) {
  if (!a || !b) return a == b;
  return a->bytes == b->bytes && (a->bytes == 0 || memcmp(a->data, b->data, a->bytes) == 0);
}

/* How many of the decodable structs, the decodable enums and the instances have the JSON name `name`. */
static uint32_t named_count(const agc_program *p, const agc_string *name) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < p->struct_count; i++) n += same_string(p->structs[i].json_name, name);
  for (uint32_t i = 0; i < p->enum_count; i++) n += same_string(p->enums[i].json_name, name);
  for (uint32_t i = 0; i < p->instance_count; i++) n += same_string(p->instances[i].json_name, name);
  return n;
}

/* A session load: whether a JSON name that the file adds repeats another (json_names_repeat). Each new name is looked
   for among all of them, which costs less than sorting them all when an entry adds one or two. */
static void note_repeated_names(const reader *r, agc_program *p) {
  for (uint32_t i = HELD(r, struct_count); i < p->struct_count && !p->json_names_repeat; i++)
    if (p->structs[i].json_name && named_count(p, p->structs[i].json_name) > 1) p->json_names_repeat = true;
  for (uint32_t i = HELD(r, enum_count); i < p->enum_count && !p->json_names_repeat; i++)
    if (p->enums[i].json_name && named_count(p, p->enums[i].json_name) > 1) p->json_names_repeat = true;
  for (uint32_t i = HELD(r, instance_count); i < p->instance_count && !p->json_names_repeat; i++)
    if (named_count(p, p->instances[i].json_name) > 1) p->json_names_repeat = true;
}

/* A source text that grew: the base's, then the bytes added. Both are UTF-8, so the whole is. */
static agc_string *joined(reader *r, const agc_string *base, const agc_string *added) {
  size_t bytes = agc_size_add(base->bytes, added->bytes);
  if (bytes > AGC_MAX_FILE_BYTES) reject(r, "a source of the session is larger than 256 MiB");
  agc_string *s = load_alloc(r, agc_size_add(sizeof(agc_string), bytes), true);
  s->bytes = bytes;
  s->chars = base->chars + added->chars;
  if (base->bytes) memcpy(s->data, base->data, base->bytes);
  memcpy(s->data + base->bytes, added->data, added->bytes);
  return s;
}

static void load(reader *r, agc_program *p) {
  if (memcmp(take(r, 4), AGC_MAGIC, 4) != 0) reject(r, "bad magic");
  r->format = read_u32(r);
  if (r->format != AGC_FORMAT_VERSION) reject(r, "unsupported format version");
  /* The version is read in both cases, so the text is validated and the file is parsed the same way. */
  if (!same_text(read_string(r), AGC_VERSION) && !r->any_version) reject(r, "built for another Agentica version");

  const agc_program *b = r->base;
  /* A session file names every source, the base's first: the text of one of those is what the base's text grew by. */
  uint32_t held = HELD(r, source_count);
  p->source_count = read_count(r, 8, "source");
  if (p->source_count < held) reject(r, "fewer sources than the session has");
  p->sources = grown(r, b ? b->sources : NULL, held, p->source_count, sizeof(agc_source), false);
  for (uint32_t i = 0; i < p->source_count; i++) {
    agc_string *name = read_string(r);
    agc_string *text = read_string(r);
    agc_source *source = &p->sources[i];
    if (i < held) {
      if (!same_string(name, source->name)) reject(r, "source %u is not the session's", i);
      if (text->bytes == 0) continue;
      /* the base's text and its line index were counted when it loaded */
      r->budget += source->text->bytes + (uint64_t)source->lines * 2 * sizeof(uint32_t);
      source->text = joined(r, source->text, text);
    } else {
      source->name = name;
      source->stored = stored_name(r, name);
      source->library = library_source(name);
      source->text = text;
    }
    index_lines(r, source);
  }

  held = HELD(r, span_count);
  p->span_count = table_count(r, held, 20, "span");
  if (p->span_count == 0) reject(r, "missing program span");
  p->spans = grown(r, b ? b->spans : NULL, held, p->span_count, sizeof(agc_span), true);
  for (uint32_t i = held; i < p->span_count; i++) {
    const uint8_t *e = take(r, 20);
    agc_span s;
    s.source = get_u32(e);
    s.start_line = get_u32(e + 4);
    s.start_column = get_u32(e + 8);
    s.end_line = get_u32(e + 12);
    s.end_column = get_u32(e + 16);
    if (s.source >= p->source_count) reject(r, "span source out of range");
    const agc_source *source = &p->sources[s.source];
    check_position(r, source, s.start_line, s.start_column);
    check_position(r, source, s.end_line, s.end_column);
    if (s.start_line > s.end_line || (s.start_line == s.end_line && s.start_column > s.end_column))
      reject(r, "span starts after it ends");
    p->spans[i] = s;
  }

  held = HELD(r, constant_count);
  p->constant_count = table_count(r, held, 1, "constant");
  p->constants = grown(r, b ? b->constants : NULL, held, p->constant_count, sizeof(agc_value), false);
  for (uint32_t i = held; i < p->constant_count; i++) {
    uint8_t kind = read_u8(r);
    switch (kind) {
      case 0: p->constants[i] = agc_void(); break;
      case 1: p->constants[i] = agc_nil(); break;
      case 2: p->constants[i] = agc_bool(false); break;
      case 3: p->constants[i] = agc_bool(true); break;
      case 4: p->constants[i] = agc_int((int64_t)read_u64(r)); break;
      case 5: {
        uint64_t bits = read_u64(r);
        double f;
        memcpy(&f, &bits, sizeof f);
        p->constants[i] = agc_float(f);
        break;
      }
      case 6: p->constants[i] = agc_string_value(read_string(r)); break;
      case 7: p->constants[i] = agc_bytes_value(read_bytes(r)); break;
      case 8: p->constants[i] = agc_uint64(read_u64(r)); break;
      case 9: {
        /* A Float32 literal, as its decimal text: rounded here once, so it is never rounded through a double. */
        uint32_t len = read_u32(r);
        const char *text = (const char *)take(r, len);
        double f;
        if (!agc_read_float32(text, len, &f)) reject(r, "Float32 constant is not a decimal");
        if (isinf(f)) reject(r, "Float32 constant is past the largest Float32");
        p->constants[i] = agc_float32(f);
        break;
      }
      default: reject(r, "unsupported constant kind %u", (unsigned)kind);
    }
  }

  load_tables(r, p);
  load_updates(r, p);
  load_globals(r, p);

  p->native_import = b ? b->native_import : UINT32_MAX;
  p->native_function = b ? b->native_function : UINT32_MAX;
  p->native_main = b && b->native_main;
  held = HELD(r, builtin_count);
  p->builtin_count = table_count(r, held, 8, "builtin");
  p->builtins = grown(r, b ? b->builtins : NULL, held, p->builtin_count, sizeof(agc_builtin *), false);
  for (uint32_t i = held; i < p->builtin_count; i++) {
    agc_string *name = read_string(r);
    uint32_t arity = read_u32(r);
    p->builtins[i] = agc_find_builtin((const uint8_t *)name->data, name->bytes, arity);
    if (!p->builtins[i]) reject(r, "unknown builtin: %.*s/%u", agc_trace_len(name->bytes), name->data, (unsigned)arity);
    if (p->native_import == UINT32_MAX && strncmp(p->builtins[i]->name, AGC_NATIVE_PREFIX, AGC_NATIVE_PREFIX_LEN) == 0)
      p->native_import = i;
    if (strcmp(p->builtins[i]->name, AGC_NATIVE_CALL_MAIN) == 0) p->native_main = true;
  }

  /* The functions of the base were checked and fused when it loaded: only the new ones are. */
  uint32_t first = HELD(r, function_count);
  p->function_count = table_count(r, first, 36, "function");
  if (p->function_count == 0) reject(r, "no functions");
  p->functions = grown(r, b ? b->functions : NULL, first, p->function_count, sizeof(agc_function), false);
  for (uint32_t i = first; i < p->function_count; i++) {
    agc_function *f = &p->functions[i];
    f->name = read_string(r);
    f->params = read_u32(r);
    f->captures = read_u32(r);
    f->registers = read_u32(r);
    f->span = read_u32(r);
    uint32_t flag = read_u32(r);
    if (flag > 1) reject(r, "bad prelude flag");
    f->prelude = flag == 1;
    if (f->registers == 0 || f->registers > 65535 || (uint64_t)f->params + f->captures > f->registers)
      reject(r, "bad register count");
    if (f->span >= p->span_count) reject(r, "span index out of range");
    f->count = read_count(r, 12, "instruction");
    if (f->count == 0) reject(r, "empty function");
    f->code = load_alloc(r, agc_size_mul(f->count, sizeof(agc_instr)), true);
    /* read_count has shown that 12 bytes per instruction are in the file, so these two bounds checks cannot fail. */
    const uint8_t *words = take(r, (size_t)f->count * 8);
    for (uint32_t k = 0; k < f->count; k++, words += 8) {
      f->code[k].op = get_u16(words);
      f->code[k].a = get_u16(words + 2);
      f->code[k].b = get_u16(words + 4);
      f->code[k].c = get_u16(words + 6);
    }
    f->spans = load_alloc(r, agc_size_mul(f->count, sizeof(uint32_t)), true);
    const uint8_t *indexes = take(r, (size_t)f->count * 4);
    for (uint32_t k = 0; k < f->count; k++) f->spans[k] = get_u32(indexes + (size_t)k * 4);
  }

  p->entry = read_u32(r);
  if (p->entry >= p->function_count) reject(r, "entry out of range");
  if (p->functions[p->entry].params != 0) reject(r, "entry takes parameters");
  if (p->functions[p->entry].captures != 0) reject(r, "entry has captures");
  /* A count needs 4 bytes: fewer left are stray bytes, not a section. */
  p->instance_count = HELD(r, instance_count);
  p->instances = b ? b->instances : NULL;
  p->field_defaults = b && b->field_defaults ? grown(r, b->field_defaults, b->struct_count, p->struct_count,
                                                     sizeof(agc_field_default *), false)
                                             : NULL;
  p->json_names_repeat = b && b->json_names_repeat;
  if (left(r) >= 4) load_json_enums(r, p);
  if (left(r) >= 4) load_instances(r, p);
  if (left(r) >= 4) load_field_defaults(r, p);
  if (left(r) != 0) reject(r, "trailing bytes");
  if (b) note_repeated_names(r, p);
  for (uint32_t i = HELD(r, type_count); i < p->type_count; i++) {
    if (p->types[i].kind == AGC_TYPE_ENUM && !p->enums[p->types[i].arg].json_name)
      reject(r, "type names an enum without payload types");
    if (p->types[i].kind == AGC_TYPE_INSTANCE && p->types[i].arg >= p->instance_count)
      reject(r, "instance index out of range");
  }

  /* Only a new init function sets the new slots: one of the session's would run main again, or nothing would. */
  if (p->global_count > HELD(r, global_count) && p->entry < first)
    reject(r, "new Globals slots without a new init function");
  for (uint32_t i = first; i < p->function_count; i++) check_function(r, p, &p->functions[i]);
  for (uint32_t i = first; i < p->function_count; i++) {
    fuse_consts(&p->functions[i]);
    fuse_fields(&p->functions[i]);
    fuse_steps(&p->functions[i]);
  }
  if (p->native_import != UINT32_MAX) note_native_function(p, first);
}

static void trace_tables(const agc_trace *tr, const agc_program *p) {
  AGC_TRACE(tr, AGC_TRACE_LOADER,
            "tables sources=%" PRIu32 " spans=%" PRIu32 " constants=%" PRIu32 " builtins=%" PRIu32
            " functions=%" PRIu32 " structs=%" PRIu32 " types=%" PRIu32 " enums=%" PRIu32 " variants=%" PRIu32
            " updates=%" PRIu32 " globals=%" PRIu32,
            p->source_count, p->span_count, p->constant_count, p->builtin_count, p->function_count, p->struct_count,
            p->type_count, p->enum_count, p->variant_count, p->update_count, p->global_count);
}

static bool load_guarded(reader *r, agc_program *p) {
  if (AGC_CATCH(r->fail)) return false;
  load(r, p);
  return true;
}

static bool load_program(const uint8_t *data, size_t len, agc_program **program, char *error, size_t error_size,
                         const agc_trace *trace, bool any_version, const agc_program *base) {
  static const agc_trace off = {.fd = 2};
  const agc_trace *tr = trace ? trace : &off;
  reader r;
  r.data = data;
  r.len = len;
  r.pos = 0;
  r.format = 0;
  r.any_version = any_version;
  r.trace = tr;
  r.start = AGC_TRACE_ON(tr, AGC_TRACE_LOADER) ? agc_trace_now() : 0;
  r.error = error;
  r.error_size = error_size;
  r.budget = (uint64_t)len * 4 + ((uint64_t)1 << 20);
  r.base = base;
  agc_program *p = agc_alloc(sizeof(agc_program));
  AGC_TRACE(tr, AGC_TRACE_LOADER, "file bytes=%zu", len);
  if (len > AGC_MAX_FILE_BYTES) {
    snprintf(error, error_size, "file is larger than 256 MiB");
    trace_reject(&r);
    return false;
  }
  agc_gc_pause();
  bool loaded = load_guarded(&r, p);
  agc_gc_resume();
  if (!loaded) return false;
  /* The slots of the base keep their values: the new init function sets only the ones it adds. */
  if (base)
    for (uint32_t i = 0; i < base->global_count; i++) p->globals[i] = base->globals[i];
  AGC_TRACE(tr, AGC_TRACE_LOADER, "format version=%" PRIu32, r.format);
  trace_tables(tr, p);
  AGC_TRACE(tr, AGC_TRACE_LOADER, "done us=%" PRIu64, elapsed_us(r.start));
  *program = p;
  return true;
}

bool agc_load_traced(const uint8_t *data, size_t len, agc_program **program, char *error, size_t error_size,
                     const agc_trace *trace) {
  return load_program(data, len, program, error, error_size, trace, false, NULL);
}

bool agc_load_front_end(const uint8_t *data, size_t len, agc_program **program, char *error, size_t error_size,
                        const agc_trace *trace) {
  return load_program(data, len, program, error, error_size, trace, true, NULL);
}

bool agc_load_session(const uint8_t *data, size_t len, const agc_program *base, agc_program **program, char *error,
                      size_t error_size, const agc_trace *trace) {
  return load_program(data, len, program, error, error_size, trace, false, base);
}

bool agc_load(const uint8_t *data, size_t len, agc_program **program, char *error, size_t error_size) {
  return agc_load_traced(data, len, program, error, error_size, NULL);
}

/* A relative name that is not under std/ (those are the embedded standard modules, which have no folder) and not the
 * name of a prelude file, which has no folder or text either. */
static bool takes_root(const agc_string *name) {
  if (name->bytes > 0 && name->data[0] == '/') return false;
  if (name->bytes >= 10 && memcmp(name->data, "<prelude>/", 10) == 0) return false;
  return !(name->bytes >= 4 && memcmp(name->data, "std/", 4) == 0);
}

/* The front end writes a user file that sits in a std/ folder as "./std/NAME.agc", so it is told apart from a
 * standard module. The "./" is dropped from the printed name. */
static size_t dot_slash(const agc_string *name) { return name->bytes >= 2 && name->data[0] == '.' && name->data[1] == '/' ? 2 : 0; }

bool agc_program_set_source_root(agc_program *program, const char *root, size_t root_chars) {
  size_t root_bytes = strlen(root);
  if (root_bytes == 0) return true;
  size_t slash = root[root_bytes - 1] != '/' ? 1 : 0;
  size_t joined_count = 0;
  for (uint32_t i = 0; i < program->source_count; i++)
    if (takes_root(program->sources[i].name)) joined_count++;
  if (agc_size_mul(joined_count, agc_size_add(root_bytes, slash)) > SOURCE_ROOT_BUDGET) return false;
  for (uint32_t i = 0; i < program->source_count; i++) {
    const agc_string *name = program->sources[i].name;
    if (!takes_root(name)) continue;
    size_t skip = dot_slash(name);
    size_t bytes = name->bytes - skip;
    /* chars is kept exact although nothing reads it after the join: agc_string says it counts the characters. */
    agc_string *joined = agc_new_string(agc_size_add(agc_size_add(root_bytes, slash), bytes),
                                        agc_size_add(agc_size_add(root_chars, slash), name->chars - skip));
    memcpy(joined->data, root, root_bytes);
    if (slash) joined->data[root_bytes] = '/';
    memcpy(joined->data + root_bytes + slash, name->data + skip, bytes);
    program->sources[i].name = joined;
  }
  return true;
}
