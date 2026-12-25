/*
 * One assert per loader rule: each case is a malformed input that must be
 * rejected. type_tables builds the Types section cases, make_updates the Updates
 * section and STRUCT_WITH, and pair_spec the Globals section and GLOBAL.
 * source_root_tests covers agc_program_set_source_root.
 */
#include "../core.h"
#include "../jit/jit.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) || defined(__APPLE__)
#include <unistd.h>
#endif

#ifndef AGC_NO_GC
#include <gc.h>
#endif

/* The STEP that starts, and the RETURN that ends, most code_case rows. */
#define STEP1 {AGC_OP_STEP, 1, 0, 0}
#define RETURN0 {AGC_OP_RETURN, 0, 0, 0}

/* spans_at and count_at, set by build only, are where the span count and the instruction count of the first function
 * are, for the tests that patch them. */
typedef struct {
  uint8_t *data;
  size_t len, spans_at, count_at;
} buffer;

/* One function of a file with two: the entry is picked by spec.entry. */
typedef struct {
  const char *name;
  uint32_t params, registers;
  const agc_instr *code;
  const uint32_t *spans;
  uint32_t count;
  uint32_t prelude;
} fn_spec;

typedef struct {
  const char *magic;
  uint32_t version;
  const char *agentica;
  const char *name;
  uint32_t spans[3][5];
  uint32_t extra_voids;
  int extra_kind;
  const char *extra_string;
  const char *builtin;
  uint32_t params, registers;
  const agc_instr *code;
  const uint32_t *code_spans;
  uint32_t count;
  uint32_t helper_params;
  uint32_t entry;
  bool trailing;
  uint32_t builtin_arity;
  int64_t extra_int;
  const buffer *tables;
  double extra_float, second_float;
  uint32_t captures, helper_captures;
  const char *second_source;
  const buffer *updates;
  uint32_t globals;
  fn_spec funcs[3];
  uint32_t func_count;
  uint32_t main_prelude, helper_prelude;
  uint32_t more_spans;
  /* A second builtin import (index 1) and an Int constant after the others, when set. */
  const char *builtin2;
  uint32_t builtin2_arity;
  int64_t second_int;
  /* Added to the length a Bytes constant (extra_kind 7) declares, for a length past the end of the file. */
  uint32_t extra_bytes_over;
  /* Bytes written after the entry: the Decodable enums section. */
  const buffer *tail;
} spec;

/* What a code_case adds to the base file: nothing, the tables of make_tables(1), or those and good_updates. */
typedef enum { BASE, TABLES, UPDATES } case_file;

/* The main function of one case, inline so that a table row holds the exact bytes of its file; spans not given are 0.
 * registers 0 keeps the base file's 1. reason is what the refusal must contain, or NULL when the file must load. */
typedef struct {
  const char *name;
  case_file file;
  uint32_t registers, count;
  agc_instr code[5];
  uint32_t spans[5];
  const char *reason;
} code_case;

typedef enum { PLAIN, FUSED, COMPILED } read_mode;

typedef struct {
  agc_outcome outcome;
  uint32_t pc;
  int64_t left;
  char text[16];
} read_run;

static const agc_instr puts_code[] = {
  {AGC_OP_STEP, 2, 0, 0},
  {AGC_OP_CONST, 0, 0, 0},
  {AGC_OP_CALL_BUILTIN, 0, 0, 0},
  {AGC_OP_CONST, 0, 1, 0},
  {AGC_OP_RETURN, 0, 0, 0},
};
static const uint32_t puts_spans[] = {1, 2, 1, 0, 0};
static const agc_instr helper_code[] = {{AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
static const uint32_t two_spans[] = {0, 0};

static void u8(buffer *b, uint8_t v) { b->data[b->len++] = v; }
static void u16(buffer *b, uint16_t v) {
  u8(b, (uint8_t)v);
  u8(b, (uint8_t)(v >> 8));
}
static void u32(buffer *b, uint32_t v) {
  u16(b, (uint16_t)v);
  u16(b, (uint16_t)(v >> 16));
}
static void str(buffer *b, const char *s) {
  u32(b, (uint32_t)strlen(s));
  memcpy(b->data + b->len, s, strlen(s));
  b->len += strlen(s);
}
static void float_bits(buffer *b, double f) {
  uint64_t bits;
  memcpy(&bits, &f, sizeof bits);
  u32(b, (uint32_t)bits);
  u32(b, (uint32_t)(bits >> 32));
}

/* Returns where the instruction count is. */
static size_t function(buffer *b, const char *name, uint32_t params, uint32_t captures, uint32_t registers,
                       const agc_instr *code, const uint32_t *spans, uint32_t count, uint32_t prelude) {
  str(b, name);
  u32(b, params);
  u32(b, captures);
  u32(b, registers);
  u32(b, 0);
  u32(b, prelude);
  size_t count_at = b->len;
  u32(b, count);
  for (uint32_t i = 0; i < count; i++) {
    u16(b, code[i].op);
    u16(b, code[i].a);
    u16(b, code[i].b);
    u16(b, code[i].c);
  }
  for (uint32_t i = 0; i < count; i++) u32(b, spans[i]);
  return count_at;
}

static spec base(void) {
  spec s = {"AGCB", AGC_FORMAT_VERSION, AGC_VERSION, "t.agc",
            {{0, 1, 1, 4, 1}, {0, 2, 3, 2, 10}, {0, 2, 8, 2, 9}},
            0, -1, NULL, "puts", 0, 1, puts_code, puts_spans, 5, 0, 0, false, 0, 0, NULL, 1.5, 0, 0, 0, NULL, NULL, 0, {{0}}, 0, 0, 0, 0, NULL, 0, 0, 0, NULL};
  return s;
}

static buffer build(spec s) {
  buffer b;
  b.data = malloc(4096 + (size_t)s.extra_voids + (s.tables ? s.tables->len : 0) + (s.updates ? s.updates->len : 0) +
                  (s.second_source ? strlen(s.second_source) : 0) + (s.tail ? s.tail->len : 0));
  assert(b.data);
  b.len = 0;
  memcpy(b.data, s.magic, 4);
  b.len = 4;
  u32(&b, s.version);
  str(&b, s.agentica);
  u32(&b, s.second_source ? 2 : 1);
  str(&b, s.name);
  str(&b, "def main() -> Void\n  puts(1)\nend\n");
  if (s.second_source) {
    str(&b, "lib/m.agc");
    str(&b, s.second_source);
  }
  b.spans_at = b.len;
  u32(&b, 3 + s.more_spans);
  for (int i = 0; i < 3; i++)
    for (int k = 0; k < 5; k++) u32(&b, s.spans[i][k]);
  for (uint32_t i = 0; i < s.more_spans; i++)
    for (int k = 0; k < 5; k++) u32(&b, s.spans[0][k]);
  u32(&b, 2 + s.extra_voids + (s.extra_kind >= 0) + (s.second_float != 0) + (s.second_int != 0));
  u8(&b, 4);
  u32(&b, 1);
  u32(&b, 0);
  u8(&b, 0);
  for (uint32_t i = 0; i < s.extra_voids; i++) u8(&b, 0);
  if (s.extra_kind >= 0) u8(&b, (uint8_t)s.extra_kind);
  if (s.extra_kind == 5) float_bits(&b, s.extra_float);
  if (s.extra_kind == 6) str(&b, s.extra_string);
  if (s.extra_kind == 7 || s.extra_kind == 9) {
    u32(&b, (uint32_t)strlen(s.extra_string) + s.extra_bytes_over);
    memcpy(b.data + b.len, s.extra_string, strlen(s.extra_string));
    b.len += strlen(s.extra_string);
  }
  if (s.second_float != 0) {
    u8(&b, 5);
    float_bits(&b, s.second_float);
  }
  if (s.extra_kind == 4 || s.extra_kind == 8) {
    u32(&b, (uint32_t)(uint64_t)s.extra_int);
    u32(&b, (uint32_t)((uint64_t)s.extra_int >> 32));
  }
  if (s.second_int != 0) {
    u8(&b, 4);
    u32(&b, (uint32_t)(uint64_t)s.second_int);
    u32(&b, (uint32_t)((uint64_t)s.second_int >> 32));
  }
  if (s.tables) {
    memcpy(b.data + b.len, s.tables->data, s.tables->len);
    b.len += s.tables->len;
  } else {
    u32(&b, 0);
    u32(&b, 0);
    u32(&b, 0);
    u32(&b, 0);
  }
  if (s.updates) {
    memcpy(b.data + b.len, s.updates->data, s.updates->len);
    b.len += s.updates->len;
  } else {
    u32(&b, 0);
  }
  u32(&b, s.globals);
  u32(&b, s.builtin2 ? 2 : 1);
  str(&b, s.builtin);
  u32(&b, s.builtin_arity ? s.builtin_arity : 1);
  if (s.builtin2) {
    str(&b, s.builtin2);
    u32(&b, s.builtin2_arity);
  }
  if (s.func_count) {
    u32(&b, s.func_count);
    for (uint32_t i = 0; i < s.func_count; i++) {
      const fn_spec *f = &s.funcs[i];
      size_t count_at = function(&b, f->name, f->params, 0, f->registers, f->code, f->spans, f->count, f->prelude);
      if (i == 0) b.count_at = count_at;
    }
  } else {
    u32(&b, s.helper_params ? 2 : 1);
    b.count_at =
        function(&b, "main", s.params, s.captures, s.registers, s.code, s.code_spans, s.count, s.main_prelude);
    if (s.helper_params)
      function(&b, "helper", s.helper_params, s.helper_captures, s.helper_params + s.helper_captures, helper_code,
               two_spans, 2, s.helper_prelude);
  }
  u32(&b, s.entry);
  if (s.tail) {
    memcpy(b.data + b.len, s.tail->data, s.tail->len);
    b.len += s.tail->len;
  }
  if (s.trailing) u8(&b, 0);
  return b;
}

/* The loader holds the collector off while it loads (agc_gc_pause) and must let it go on every path, a rejection
 * included. The GC-stress build ignores the pause, so only this test catches a path that skips agc_gc_resume. */
static void assert_collector_on(void) {
#ifndef AGC_NO_GC
  assert(!GC_is_disabled());
#endif
}

static bool loads(spec s, const char *reason) {
  buffer b = build(s);
  agc_program *p;
  char error[160] = "";
  bool ok = agc_load(b.data, b.len, &p, error, sizeof error);
  assert_collector_on();
  free(b.data);
  if (!ok && !reason) fprintf(stderr, "unexpected rejection: %s\n", error);
  if (reason && !strstr(error, reason)) {
    fprintf(stderr, "expected \"%s\", got \"%s\"\n", reason, error);
    return true;
  }
  return ok;
}

/* The structs of the test tables: P with the field x, and Q with `q_fields` of the fields a and b. */
static void two_structs(buffer *t, uint32_t q_fields) {
  static const char *const q_names[] = {"a", "b"};
  u32(t, 2);
  str(t, "P");
  u32(t, 1);
  str(t, "x");
  str(t, "Q");
  u32(t, q_fields);
  for (uint32_t k = 0; k < q_fields; k++) str(t, q_names[k]);
}

static buffer make_tables(uint32_t arity) {
  buffer t = {0};
  t.data = malloc(4096);
  assert(t.data);
  t.len = 0;
  two_structs(&t, 2);
  u32(&t, 0);
  u32(&t, 0);
  u32(&t, 1);
  str(&t, "E");
  u32(&t, 2);
  str(&t, "A");
  u32(&t, 0);
  str(&t, "B");
  u32(&t, arity);
  return t;
}

static void patch_u32(buffer *b, size_t at, uint32_t v) {
  for (size_t k = 0; k < 4; k++) b->data[at + k] = (uint8_t)(v >> (8 * k));
}

static void rejects(const buffer *b, const char *reason) {
  agc_program *p;
  char error[160] = "";
  assert(!agc_load(b->data, b->len, &p, error, sizeof error));
  if (!strstr(error, reason)) fprintf(stderr, "expected \"%s\", got \"%s\"\n", reason, error);
  assert(strstr(error, reason));
  assert_collector_on();
}

/* The tables are taken once and decoded without a check for each field, so a count that is too big for the rest of the
 * file must stop at read_count. The file has bytes after the tables, which the old field-by-field reads would have
 * walked into: a count of one more than there is reads the next section as a span, and is stopped by the span rules. */
static void table_count_tests(void) {
  buffer b = build(base());
  patch_u32(&b, b.spans_at, 0xFFFFFFFFu);
  rejects(&b, "span count exceeds the file");
  patch_u32(&b, b.spans_at, 4);
  rejects(&b, "span source out of range");
  patch_u32(&b, b.spans_at, 3);
  patch_u32(&b, b.count_at, 0xFFFFFFFFu);
  rejects(&b, "instruction count exceeds the file");
  patch_u32(&b, b.count_at, 6);
  rejects(&b, "instruction count exceeds the file");
  patch_u32(&b, b.count_at, 0);
  rejects(&b, "empty function");
  patch_u32(&b, b.count_at, 5);
  agc_program *p;
  char error[160] = "";
  assert(agc_load(b.data, b.len, &p, error, sizeof error));
  assert_collector_on();
  free(b.data);
}

/* A rejected load, at the first byte, in the middle and past the size limit, and a load that succeeds, all leave the
 * collector on. */
static void collector_tests(void) {
  buffer b = build(base());
  agc_program *p;
  char error[160] = "";
  assert(agc_load(b.data, b.len, &p, error, sizeof error));
  assert_collector_on();
  b.data[0] = 'X';
  assert(!agc_load(b.data, b.len, &p, error, sizeof error));
  assert_collector_on();
  b.data[0] = 'A';
  assert(!agc_load(b.data, b.len / 2, &p, error, sizeof error));
  assert_collector_on();
  assert(!agc_load(b.data, AGC_MAX_FILE_BYTES + 1, &p, error, sizeof error));
  assert_collector_on();
  free(b.data);
}

/* The line index decides which columns a span may name: a line of N characters takes the columns 1 to N + 1. The
 * texts have lines of every length around the eight-byte words that the indexing reads, and multi-byte characters. */
static void expect_columns(const char *text, const uint32_t *chars, uint32_t lines) {
  for (uint32_t line = 1; line <= lines + 1; line++) {
    for (uint32_t column = 1; column <= 22; column++) {
      spec s = base();
      s.second_source = text;
      s.spans[2][0] = 1;
      s.spans[2][1] = s.spans[2][3] = line;
      s.spans[2][2] = s.spans[2][4] = column;
      if (line > lines)
        assert(!loads(s, "line out of range"));
      else if (column <= chars[line - 1] + 1)
        assert(loads(s, NULL));
      else
        assert(!loads(s, "column out of range"));
    }
  }
}

static void line_index_tests(void) {
  char ascii[512];
  uint32_t ascii_chars[24];
  size_t at = 0;
  uint32_t lines = 0;
  for (uint32_t len = 0; len <= 18; len++) {
    memset(ascii + at, 'x', len);
    at += len;
    ascii[at++] = '\n';
    ascii_chars[lines++] = len;
  }
  memcpy(ascii + at, "tail", 5);
  ascii_chars[lines++] = 4;
  expect_columns(ascii, ascii_chars, lines);

  /* a (1), empty (0), e-acute twice (2), a mix of 1 to 4 byte characters (8), an empty last line (0) */
  static const uint32_t mixed_chars[] = {1, 0, 2, 8, 0};
  expect_columns("a\n\n\xC3\xA9\xC3\xA9\nab\xC3\xA9" "cd\xE2\x82\xAC\xF0\x9F\x98\x80z\n", mixed_chars, 5);
  static const uint32_t wide_chars[] = {9, 3};
  expect_columns("\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9\n\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80", wide_chars, 2);
  static const uint32_t none_chars[] = {0};
  expect_columns("", none_chars, 1);
}

static bool loads_tables(uint32_t arity, const char *reason) {
  buffer t = make_tables(arity);
  spec s = base();
  s.tables = &t;
  bool ok = loads(s, reason);
  free(t.data);
  return ok;
}

/* The front end that the binary carries may name another Agentica version (the stages of a bootstrap do); only the
 * format version and the rest of the file are checked. A user program never loads this way. */
static void front_end_tests(void) {
  char error[160] = "";
  agc_program *p;
  spec s = base();
  s.agentica = "0.0.0-other";
  buffer b = build(s);
  assert(!agc_load(b.data, b.len, &p, error, sizeof error));
  assert(agc_load_front_end(b.data, b.len, &p, error, sizeof error, NULL));
  free(b.data);
  s.version = AGC_FORMAT_VERSION + 1;
  b = build(s);
  assert(!agc_load_front_end(b.data, b.len, &p, error, sizeof error, NULL) && strstr(error, "format version"));
  free(b.data);
  s = base();
  s.trailing = true;
  b = build(s);
  assert(!agc_load_front_end(b.data, b.len, &p, error, sizeof error, NULL) && strstr(error, "trailing bytes"));
  free(b.data);
}

static agc_outcome run_spec(spec s, FILE *out) {
  buffer b = build(s);
  agc_program *p;
  char error[160];
  assert(agc_load(b.data, b.len, &p, error, sizeof error));
  free(b.data);
  agc_vm vm;
  agc_vm_init(&vm, p, out, out, INT64_MAX);
  return agc_vm_run(&vm);
}

static void expect_output(FILE *out, const char *expected) {
  char text[64] = {0};
  rewind(out);
  assert(fread(text, 1, sizeof text, out) == strlen(expected) && strcmp(text, expected) == 0);
  fclose(out);
}

static agc_outcome run_with_tables(const agc_instr *code, const uint32_t *spans, uint32_t count, FILE *out) {
  buffer t = make_tables(1);
  spec s = base();
  s.tables = &t;
  s.code = code;
  s.code_spans = spans;
  s.count = count;
  s.registers = 4;
  agc_outcome outcome = run_spec(s, out);
  free(t.data);
  return outcome;
}

/* An Updates section: the count, then the words of every entry (struct index,
   field count, the field indexes), written as given so a case can be wrong. */
static buffer make_updates(uint32_t count, const uint32_t *words, size_t n) {
  buffer u = {0};
  u.data = malloc(4 + 4 * n);
  assert(u.data);
  u.len = 0;
  u32(&u, count);
  for (size_t i = 0; i < n; i++) u32(&u, words[i]);
  return u;
}

/* The two updates the cases use, over the structs of make_tables: Q.b, then Q.a and Q.b. */
static const uint32_t good_updates[] = {1, 1, 1, 1, 2, 0, 1};

/* The base file with the tables of make_tables and the given Updates section; code replaces the base code. */
static spec updates_spec(const buffer *tables, const buffer *updates, const agc_instr *code, const uint32_t *spans,
                         uint32_t count, uint32_t registers) {
  spec s = base();
  s.tables = tables;
  s.updates = updates;
  if (code) {
    s.code = code;
    s.code_spans = spans;
    s.count = count;
    s.registers = registers;
  }
  return s;
}

static bool loads_updates(uint32_t count, const uint32_t *words, size_t n, const char *reason) {
  buffer t = make_tables(1);
  buffer u = make_updates(count, words, n);
  bool ok = loads(updates_spec(&t, &u, NULL, NULL, 0, 0), reason);
  free(t.data);
  free(u.data);
  return ok;
}

static agc_outcome run_with_updates(const agc_instr *code, const uint32_t *spans, uint32_t count, uint32_t registers,
                                    int64_t seven, FILE *out) {
  buffer t = make_tables(1);
  buffer u = make_updates(2, good_updates, sizeof good_updates / sizeof good_updates[0]);
  spec s = updates_spec(&t, &u, code, spans, count, registers);
  s.extra_kind = 4;
  s.extra_int = seven;
  agc_outcome outcome = run_spec(s, out);
  free(t.data);
  free(u.data);
  return outcome;
}

static bool loads_code(const agc_instr *code, const uint32_t *spans, uint32_t count, const char *reason) {
  spec s = base();
  s.code = code;
  s.code_spans = spans;
  s.count = count;
  return loads(s, reason);
}

static buffer type_tables(int which) {
  buffer t;
  t.data = malloc(70000);
  assert(t.data);
  t.len = 0;
  two_structs(&t, which == 25 ? 0 : 2);
  if (which == 7) {
    u32(&t, 65536);
    for (uint32_t k = 0; k < 65536; k++) u8(&t, 0);
  } else if (which == 10 || which == 12) {
    uint32_t lists = which == 10 ? 1025 : 1024;
    u32(&t, lists + 1);
    u8(&t, 0);
    for (uint32_t k = 0; k < lists; k++) {
      u8(&t, 4);
      u32(&t, k);
    }
  } else {
    u32(&t, which == 8 ? 0x10000000 : 3);
    u8(&t, 0);
    u8(&t, which == 1 ? 22 : which >= 32 ? 21 : which >= 27 ? 4 : which >= 19 && which != 26 ? 8 : which >= 13 ? 7 : 4);
    u32(&t, which == 2 || which == 33 ? 1 : 0);
    u8(&t, 6);
    u32(&t, which == 3 ? 2 : 0);
  }
  u32(&t, which == 6 ? 1 : 2);
  if (which != 5 && which != 6) {
    u32(&t, which == 9 ? 5 : 0);
    str(&t, which == 24 ? "List[P]" : "P");
    u32(&t, which == 4 ? 3 : 2);
  }
  u32(&t, 1);
  str(&t, which == 11 ? "P" : which == 23 || which == 25 ? "List[@1::Q]" : "@1::Q");
  if (which != 25) {
    u32(&t, 1);
    u32(&t, 0);
  }
  if (which == 5) {
    u32(&t, 0);
    str(&t, "P");
    u32(&t, 2);
  }
  /* 13: a JSON.Field type (kind 7) and no enum; 14: with the JSON.Field enum; 15 to 18: a JSON.Field enum of the
     wrong shape (Value without its payload, a fourth variant, Null before Absent) or a second one; 26: a JSON.Field
     type and an enum of the right shape named JsonField (a user's, or the builtin of a front end before 0.31), which
     is a plain enum, not the builtin one. 19: an
     Optional type (kind 8) and no enum; 20: with the Optional enum; 21: an enum named Optional of another shape (Some
     without its payload), which is not the builtin one; 22: two Optional enums. 23: a List target name (a `[`) on Q,
     which has two fields; 24: one on P, which has one; 25: one on a Q of no fields. 27: a JSON.Node enum; 28: one
     with Bool before Null; 29: one with Int without its payload; 30: two of them; 31: one without Object; 32: a Map
     from Int (kind 21) of an earlier type; 33: one whose element type is itself. */
  if (which < 14 || which == 19 || which >= 32) {
    u32(&t, 0);
    return t;
  }
  if (which >= 27) {
    static const char *const names[] = {"Null", "Bool", "Int", "BigInt", "Float", "String", "Array", "Object"};
    u32(&t, which == 30 ? 2 : 1);
    for (int copy = 0; copy < (which == 30 ? 2 : 1); copy++) {
      str(&t, "JSON.Node");
      int count = which == 31 ? 7 : 8;
      u32(&t, (uint32_t)count);
      for (int k = 0; k < count; k++) {
        str(&t, which == 28 && k < 2 ? names[1 - k] : names[k]);
        u32(&t, k == 0 || (which == 29 && k == 2) ? 0 : 1);
      }
    }
    return t;
  }
  if (which >= 20 && which != 26) {
    u32(&t, which == 22 ? 2 : 1);
    for (int copy = 0; copy < (which == 22 ? 2 : 1); copy++) {
      str(&t, "Optional");
      u32(&t, 2);
      str(&t, "None");
      u32(&t, 0);
      str(&t, "Some");
      u32(&t, which == 21 ? 0 : 1);
    }
    return t;
  }
  u32(&t, which == 18 ? 2 : 1);
  for (int copy = 0; copy < (which == 18 ? 2 : 1); copy++) {
    str(&t, which == 26 ? "JsonField" : "JSON.Field");
    u32(&t, which == 16 ? 4 : 3);
    str(&t, which == 17 ? "Null" : "Absent");
    u32(&t, 0);
    str(&t, which == 17 ? "Absent" : "Null");
    u32(&t, 0);
    str(&t, "Value");
    u32(&t, which == 15 ? 0 : 1);
    if (which == 16) {
      str(&t, "More");
      u32(&t, 0);
    }
  }
  return t;
}

static bool loads_types(int which, const char *reason) {
  buffer t = type_tables(which);
  spec s = base();
  s.tables = &t;
  bool ok = loads(s, reason);
  free(t.data);
  return ok;
}

/* Globals (module constants). The two functions of the files below
   take 4 registers each and every instruction uses span 0. */
static const uint32_t zero_spans[16] = {0};

/* A file of two functions with the given number of Globals slots and the entry at index `entry`. Constant 2 is
   the String "ab". */
static spec pair_spec(const agc_instr *first, uint32_t first_count, const agc_instr *second, uint32_t second_count,
                      uint32_t globals, uint32_t entry) {
  spec s = base();
  s.extra_kind = 6;
  s.extra_string = "ab";
  s.globals = globals;
  s.entry = entry;
  s.func_count = 2;
  s.funcs[0] = (fn_spec){"first", 0, 4, first, zero_spans, first_count, 0};
  s.funcs[1] = (fn_spec){"second", 0, 4, second, zero_spans, second_count, 0};
  return s;
}

/* The program of a file built from SPEC, which must load. */
static agc_program *loaded(spec s) {
  buffer b = build(s);
  agc_program *p;
  char error[160] = "";
  bool ok = agc_load(b.data, b.len, &p, error, sizeof error);
  free(b.data);
  if (!ok) fprintf(stderr, "unexpected rejection: %s\n", error);
  assert(ok);
  return p;
}

/* The constant 2 that a file with SPEC's extra constant loads to. */
static agc_value loaded_constant(spec s) { return loaded(s)->constants[2]; }

/* Constant kind 7 is a Bytes of any content (here not UTF-8), the shared empty Bytes when it has none; a length
   past the end of the file is refused before anything is allocated for it. */
static void bytes_constant_tests(void) {
  spec s = base();
  s.extra_kind = 7;
  s.extra_string = "\xE2\x82";
  agc_value k = loaded_constant(s);
  assert(k.tag == AGC_T_BYTES);
  const agc_bytes *bytes = k.as.p;
  assert(bytes->len == 2 && memcmp(bytes->data, "\xE2\x82", 2) == 0);
  s.extra_string = "";
  k = loaded_constant(s);
  assert(k.tag == AGC_T_BYTES && k.as.p == agc_empty_bytes());
  s.extra_string = "ab";
  s.extra_bytes_over = UINT32_MAX - 2;
  assert(!loads(s, "truncated file"));
}

/* Constant kind 9 is a Float32 literal as its decimal text, rounded once when the file loads. Text that is not a whole
   decimal, or that rounds past the largest Float32, is refused: hand-made bytecode never makes an infinity or a NaN
   this way. */
static void float32_constant_tests(void) {
  static const struct {
    const char *text;
    double value;
  } read[] = {
    {"1.5", 1.5},
    {"0.1", (double)0.1f},
    {"-0.0", -0.0},
    {"1e-50", 0.0},
    {"1.0000000596046447753906250000000001", 1.0 + 0x1p-23},
    {"340282356779733661637539395458142568447.9", 0x1.fffffep127},
  };
  for (size_t k = 0; k < sizeof read / sizeof read[0]; k++) {
    spec s = base();
    s.extra_kind = 9;
    s.extra_string = read[k].text;
    agc_value c = loaded_constant(s);
    assert(c.tag == AGC_T_FLOAT32 && c.as.f == read[k].value && !signbit(c.as.f) == !signbit(read[k].value));
  }
  static const char *const refused[] = {"", "-", "1.", ".5", "1e", "nan", "inf", "+inf.0", "1.5x", " 1", "+1", "0x1p3"};
  for (size_t k = 0; k < sizeof refused / sizeof refused[0]; k++) {
    spec s = base();
    s.extra_kind = 9;
    s.extra_string = refused[k];
    assert(!loads(s, "Float32 constant is not a decimal"));
  }
  static const char *const past[] = {"1e39", "-1e39", "340282356779733661637539395458142568448", "1e99999999999"};
  for (size_t k = 0; k < sizeof past / sizeof past[0]; k++) {
    spec s = base();
    s.extra_kind = 9;
    s.extra_string = past[k];
    assert(!loads(s, "Float32 constant is past the largest Float32"));
  }
  spec s = base();
  s.extra_kind = 9;
  s.extra_string = "1.5";
  s.extra_bytes_over = UINT32_MAX - 3;
  assert(!loads(s, "truncated file"));
}

/* The Float opcodes of the turn loop on Float32s (K2, a Float32 constant; K3, a Float): two Float32s run on, a zero
   Float32 divisor fails at the operator, and a Float with a Float32 is a wrong tag, never a widening. */
static agc_outcome float32_turn(const agc_instr *code, uint32_t count) {
  static const uint32_t spans[] = {1, 0, 0, 2, 0, 0, 0, 0};
  spec s = base();
  s.extra_kind = 9;
  s.extra_string = "1.5";
  s.second_float = 2.5;
  s.code = code;
  s.code_spans = spans;
  s.count = count;
  s.registers = 3;
  return run_spec(s, stdout);
}

static void float32_turn_tests(void) {
  static const agc_instr runs[] = {STEP1,
                                   {AGC_OP_CONST, 0, 2, 0},
                                   {AGC_OP_ADD_F, 1, 0, 0},
                                   {AGC_OP_NEG_F, 1, 1, 0},
                                   {AGC_OP_LT_F, 2, 1, 0},
                                   {AGC_OP_DIV_F, 2, 0, 1},
                                   {AGC_OP_SAME, 2, 0, 0},
                                   RETURN0};
  assert(float32_turn(runs, 8).kind == AGC_DONE);
  static const agc_instr zero[] = {
    STEP1, {AGC_OP_CONST, 0, 2, 0}, {AGC_OP_SUB_F, 1, 0, 0}, {AGC_OP_DIV_F, 2, 0, 1}, RETURN0};
  agc_outcome divided = float32_turn(zero, 5);
  assert(divided.kind == AGC_FAILED && strcmp(divided.code, "RUNTIME-DIVISION-BY-ZERO") == 0 && divided.span == 2);
  static const agc_instr mixed[] = {
    STEP1, {AGC_OP_CONST, 0, 2, 0}, {AGC_OP_CONST, 1, 3, 0}, {AGC_OP_ADD_F, 2, 0, 1}, RETURN0};
  agc_outcome widened = float32_turn(mixed, 5);
  assert(widened.kind == AGC_FAILED && strcmp(widened.code, "RUNTIME-INTERNAL") == 0);
}

/* TRY_STEP in the block (function 1) of the builtin that main calls: the block makes error(K[2]) and fails through
   TRY_STEP. Only a Lazy terminal may be the frame below it, so any other builtin is RUNTIME-INTERNAL. */
static agc_outcome try_step_in_block(const char *builtin, uint32_t arity, const agc_instr *main_code, uint32_t count,
                                     uint32_t block_params, const char *text, int64_t number) {
  static const agc_instr block[] = {{AGC_OP_STEP, 1, 0, 0},
                                    {AGC_OP_CONST, 0, 2, 0},
                                    {AGC_OP_CALL_BUILTIN, 0, 1, 0},
                                    {AGC_OP_TRY_STEP, 1, 0, 0},
                                    {AGC_OP_RETURN, 1, 0, 0}};
  spec s = base();
  s.extra_kind = 6;
  s.extra_string = text;
  s.second_int = number;
  s.builtin = builtin;
  s.builtin_arity = arity;
  s.builtin2 = "error";
  s.builtin2_arity = 1;
  s.more_spans = arity; /* CALL_BUILTIN uses the spans after its own, one per argument */
  s.func_count = 2;
  s.funcs[0] = (fn_spec){"main", 0, 4, main_code, zero_spans, count, 0};
  s.funcs[1] = (fn_spec){"block", block_params, 2, block, zero_spans, 5, 0};
  return run_spec(s, stdout);
}

static void try_step_outside_lazy_tests(void) {
  /* List.map is a native loop, not a stepper. */
  static const agc_instr map_main[] = {{AGC_OP_STEP, 1, 0, 0},         {AGC_OP_CONST, 1, 2, 0},
                                       {AGC_OP_LIST, 0, 1, 1},         {AGC_OP_CLOSURE, 1, 1, 0},
                                       {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  agc_outcome map = try_step_in_block("List.map", 2, map_main, 6, 1, "e", 0);
  assert(map.kind == AGC_FAILED && strcmp(map.code, "RUNTIME-INTERNAL") == 0);
#if defined(__linux__) || defined(__APPLE__)
  /* File.each_line is a stepper, but not a Lazy terminal: its block must not escape. */
  const char *tmp = getenv("TMPDIR");
  char path[4096];
  snprintf(path, sizeof path, "%s/agc-try-step-XXXXXX", tmp && *tmp ? tmp : "/tmp");
  int fd = mkstemp(path);
  assert(fd >= 0);
  assert(write(fd, "x\n", 2) == 2);
  close(fd);
  static const agc_instr each_main[] = {{AGC_OP_STEP, 1, 0, 0},     {AGC_OP_CONST, 0, 2, 0},
                                        {AGC_OP_CONST, 1, 3, 0},    {AGC_OP_CONST, 2, 3, 0},
                                        {AGC_OP_CLOSURE, 3, 1, 0},  {AGC_OP_CALL_BUILTIN, 0, 0, 0},
                                        {AGC_OP_RETURN, 0, 0, 0}};
  agc_outcome each = try_step_in_block("File.each_line", 4, each_main, 7, 1, path, 60000);
  remove(path);
  assert(each.kind == AGC_FAILED && strcmp(each.code, "RUNTIME-INTERNAL") == 0);
#endif
}

/* agc_load_session of the file EXTENSION over the program BASE: NULL when it is refused with a message that holds
   REASON (an unexpected answer fails the test). */
static agc_program *session_load(const agc_program *base, spec extension, const char *reason) {
  buffer b = build(extension);
  agc_program *p = NULL;
  char error[160] = "";
  bool ok = agc_load_session(b.data, b.len, base, &p, error, sizeof error, NULL);
  assert_collector_on();
  free(b.data);
  if (ok == (reason != NULL) || (reason && !strstr(error, reason)))
    fprintf(stderr, "session load: expected \"%s\", got \"%s\"\n", reason ? reason : "a load", error);
  assert(ok == (reason == NULL));
  assert(!reason || strstr(error, reason));
  return ok ? p : NULL;
}

/* A session file over the base of session_tests: what base() writes, which comes after the base's entries (its source
   record adds its text to the base's), and the function CODE, numbered 2, which is the entry. */
static spec added(const agc_instr *code, uint32_t globals) {
  spec s = base();
  s.extra_kind = 6;
  s.extra_string = "ab";
  s.globals = globals;
  s.entry = 2;
  s.func_count = 1;
  s.funcs[0] = (fn_spec){"add", 0, 4, code, zero_spans, 5, 0};
  return s;
}

static void session_tests(void) {
  /* The session starts with the init function (slot 0), main, and the constants 1, void and "ab". An entry adds a
     function that writes slot 1 and is the new entry. */
  static const agc_instr init_code[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_TAIL_CALL, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr main_code[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr add_code[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 2, 0}, {AGC_OP_GLOBAL_SET, 0, 1, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr call_main[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL, 0, 1, 0}, {AGC_OP_GLOBAL_SET, 0, 1, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr call_init[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 1, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  agc_program *base_program = loaded(pair_spec(init_code, 5, main_code, 3, 1, 0));
  base_program->globals[0] = agc_int(7);

  spec grown = added(add_code, 2);
  agc_program *p = session_load(base_program, grown, NULL);
  assert(p->function_count == 3 && p->entry == 2 && p->global_count == 2 && p->constant_count == 6);
  assert(p->functions[1].code == base_program->functions[1].code && p->span_count == 6 && p->builtin_count == 2);
  assert(agc_value_word(p->globals[0]) == agc_value_word(agc_int(7)) && p->globals[1].tag == AGC_T_VOID);
  const agc_source *held = &base_program->sources[0], *text = &p->sources[0];
  assert(p->source_count == 1 && text->text->bytes == 2 * held->text->bytes && text->lines == 2 * held->lines - 1);

  spec s = grown;
  s.funcs[0].code = call_main;
  assert(session_load(base_program, s, NULL));
  s.funcs[0].code = call_init;
  assert(!session_load(base_program, s, "init function of an earlier entry"));
  s = grown;
  s.name = "other.agc";
  assert(!session_load(base_program, s, "source 0 is not the session's"));
  s = grown;
  s.globals = 0;
  assert(!session_load(base_program, s, "fewer Globals slots"));
  s = pair_spec(init_code, 5, main_code, 3, 1, 0);
  s.second_source = "x\n";
  assert(!session_load(loaded(s), grown, "fewer sources"));
  /* A text larger than the file's load budget grows by a small file: only what it adds counts. */
  size_t size = (size_t)2 << 20;
  char *large = malloc(size + 1);
  assert(large);
  memset(large, 'x', size);
  large[size] = 0;
  s.second_source = large;
  agc_program *long_text = loaded(s);
  spec more = grown;
  more.second_source = "y";
  p = session_load(long_text, more, NULL);
  assert(p && p->sources[1].text->bytes == size + 1 && p->sources[1].text->data[size] == 'y');
  free(large);

  /* The new init sets only new slots, and new slots need a new init. */
  static const agc_instr set_old[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 2, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  s = added(set_old, 2);
  assert(!session_load(base_program, s, "slot of an earlier entry"));
  s = grown;
  s.entry = 0;
  assert(!session_load(base_program, s, "without a new init function"));
}

/* The slot is the only reference to its String once the registers are cleared, so it must stay readable across
   collections: junk of the String's size class (0xAB) takes its place if the collector frees it. Not run under
   AGC_NO_GC, which never frees. */
static void expect_global_alive(agc_vm *vm, const agc_program *p) {
  agc_gc_info info;
  if (!agc_gc_stats(&info)) return;
  if (vm->rt->main->regs) memset(vm->rt->main->regs, 0, vm->rt->main->reg_capacity * sizeof(agc_value));
  uint64_t stop = info.collections + 3;
  for (size_t round = 0; info.collections < stop; round++) {
    assert(round < 4000000);
    memset(agc_alloc_atomic(24), 0xAB, 24);
    agc_gc_stats(&info);
  }
  for (size_t round = 0; round < 20000; round++) memset(agc_alloc_atomic(24), 0xAB, 24);
  const agc_string *text = agc_as_string(vm, p->globals[1]);
  assert(text->bytes == 4 && memcmp(text->data, "abab", 4) == 0);
}

static void globals_tests(void) {
  /* The entry sets slot 0 to the Int 1 and slot 1 to the String "abab", then tail-calls main; main clears the
     registers the entry used and prints both slots. */
  static const agc_instr start_code[] = {
    {AGC_OP_STEP, 1, 0, 0},    {AGC_OP_CONST, 0, 0, 0},      {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_CONST, 1, 2, 0},
    {AGC_OP_CONCAT, 1, 1, 1},  {AGC_OP_GLOBAL_SET, 1, 1, 0}, {AGC_OP_TAIL_CALL, 0, 1, 0},  {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr read_code[] = {
    {AGC_OP_STEP, 3, 0, 0},         {AGC_OP_CONST, 1, 1, 0},  {AGC_OP_GLOBAL, 0, 0, 0},     {AGC_OP_CALL_BUILTIN, 0, 0, 0},
    {AGC_OP_GLOBAL, 0, 1, 0},       {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  buffer used = build(pair_spec(start_code, 8, read_code, 8, 2, 0));
  char error[160];
  agc_program *p;
  for (size_t n = 0; n < used.len; n++) {
    agc_program *q;
    assert(!agc_load(used.data, n, &q, error, sizeof error));
  }
  assert(agc_load(used.data, used.len, &p, error, sizeof error));
  free(used.data);
  assert(p->global_count == 2 && p->globals[0].tag == AGC_T_VOID && p->globals[1].tag == AGC_T_VOID);
  FILE *out = tmpfile();
  assert(out);
  agc_vm vm;
  agc_vm_init(&vm, p, out, out, INT64_MAX);
  assert(agc_vm_run(&vm).kind == AGC_DONE);
  expect_output(out, "1\nabab\n");
  expect_global_alive(&vm, p);

  /* The count: 65535 slots load, one more does not, and the array is charged to the load budget. */
  spec s = base();
  s.globals = AGC_MAX_GLOBALS;
  assert(loads(s, NULL));
  s.globals = AGC_MAX_GLOBALS + 1;
  assert(!loads(s, "too many globals"));
  s.globals = UINT32_MAX;
  assert(!loads(s, "too many globals"));
  s = base();
  s.extra_voids = 60000;
  s.globals = 1000;
  assert(loads(s, NULL));
  s.globals = AGC_MAX_GLOBALS;
  assert(!loads(s, "too much memory"));

  /* Slot and register operands. A count of zero has no slot, so no GLOBAL and no GLOBAL_SET loads. */
  static const agc_instr read_one[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_GLOBAL, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr write_one[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr read_wide[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_GLOBAL, 0, 0, 1}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr read_last[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_GLOBAL, 0, 65534, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr read_far[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_GLOBAL, 4, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr write_far[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_GLOBAL_SET, 4, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  assert(loads(pair_spec(read_one, 3, helper_code, 2, 2, 0), NULL));
  assert(!loads(pair_spec(read_one, 3, helper_code, 2, 1, 0), "global index out of range"));
  assert(!loads(pair_spec(read_one, 3, helper_code, 2, 0, 0), "global index out of range"));
  assert(loads(pair_spec(write_one, 4, helper_code, 2, 2, 0), NULL));
  assert(!loads(pair_spec(write_one, 4, helper_code, 2, 1, 0), "global index out of range"));
  assert(!loads(pair_spec(write_one, 4, helper_code, 2, 0, 0), "global index out of range"));
  assert(!loads(pair_spec(read_wide, 3, helper_code, 2, AGC_MAX_GLOBALS, 0), "global index out of range"));
  assert(loads(pair_spec(read_last, 3, helper_code, 2, AGC_MAX_GLOBALS, 0), NULL));
  assert(!loads(pair_spec(read_far, 3, helper_code, 2, 1, 0), "register out of range"));
  assert(!loads(pair_spec(write_far, 3, helper_code, 2, 1, 0), "register out of range"));

  /* Only the entry writes, and in straight-line code. */
  static const agc_instr enter_code[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr set_code[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  assert(loads(pair_spec(set_code, 5, helper_code, 2, 1, 0), NULL));
  assert(loads(pair_spec(helper_code, 2, set_code, 5, 1, 1), NULL));
  assert(!loads(pair_spec(enter_code, 3, set_code, 5, 1, 0), "GLOBAL_SET outside the entry"));
  assert(!loads(pair_spec(set_code, 5, set_code, 5, 1, 0), "GLOBAL_SET outside the entry"));
  static const agc_instr set_loop[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  static const agc_instr loop_then_set[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr set_then_skip[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_JUMP, 0, 5, 0},
    {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr spin_code[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  assert(!loads(pair_spec(set_loop, 4, helper_code, 2, 1, 0), "GLOBAL_SET in a function with a backward jump"));
  assert(!loads(pair_spec(loop_then_set, 5, helper_code, 2, 1, 0), "GLOBAL_SET in a function with a backward jump"));
  assert(loads(pair_spec(set_then_skip, 6, helper_code, 2, 1, 0), NULL));
  assert(loads(pair_spec(enter_code, 3, spin_code, 2, 1, 0), NULL));

  /* With slots, nothing may run the entry again. Without, it is plain main and may be called. */
  static const agc_instr call_entry[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr tail_entry[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr closure_entry[] = {{AGC_OP_CLOSURE, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr call_second[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL, 0, 1, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  const char *entry_reason = "entry function of a file with globals";
  assert(!loads(pair_spec(enter_code, 3, call_entry, 4, 1, 0), entry_reason));
  assert(!loads(pair_spec(enter_code, 3, tail_entry, 3, 1, 0), entry_reason));
  assert(!loads(pair_spec(enter_code, 3, closure_entry, 2, 1, 0), entry_reason));
  assert(!loads(pair_spec(call_second, 4, helper_code, 2, 1, 1), entry_reason));
  assert(loads(pair_spec(call_second, 4, helper_code, 2, 1, 0), NULL));
  assert(loads(pair_spec(enter_code, 3, call_entry, 4, 0, 0), NULL));
  assert(loads(pair_spec(enter_code, 3, tail_entry, 3, 0, 0), NULL));
  assert(loads(pair_spec(enter_code, 3, closure_entry, 2, 0, 0), NULL));
  assert(loads(pair_spec(call_second, 4, helper_code, 2, 0, 1), NULL));

  /* main() inside main with no constants loads and runs: it recurses until the step limit. */
  static const agc_instr recurse[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  s = base();
  s.code = recurse;
  s.code_spans = zero_spans;
  s.count = 3;
  buffer recursive = build(s);
  assert(agc_load(recursive.data, recursive.len, &p, error, sizeof error));
  free(recursive.data);
  agc_vm_init(&vm, p, stdout, stdout, 50);
  agc_outcome spun = agc_vm_run(&vm);
  assert(spun.kind == AGC_FAILED && strcmp(spun.code, "RUNTIME-STEP-LIMIT") == 0);
  s.globals = 1;
  assert(!loads(s, entry_reason));

  /* A slot that was never set is RUNTIME-INTERNAL, whichever slot a hand-made file reads. */
  static const agc_instr read_unset[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_GLOBAL, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const agc_instr read_set[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_GLOBAL_SET, 0, 0, 0}, {AGC_OP_GLOBAL, 1, 0, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  agc_outcome unset = run_spec(pair_spec(read_unset, 5, helper_code, 2, 2, 0), stdout);
  assert(unset.kind == AGC_FAILED && strcmp(unset.code, "RUNTIME-INTERNAL") == 0);
  assert(strstr(unset.message, "before it was set"));
  assert(run_spec(pair_spec(read_set, 5, helper_code, 2, 2, 0), stdout).kind == AGC_DONE);
}

/* Runs agc_program_set_source_root over a program that stores `names`; the joined names go to `joined`. */
static bool join_names(agc_string *const *names, size_t count, const char *root, agc_string **joined) {
  agc_program p;
  memset(&p, 0, sizeof p);
  agc_source sources[8];
  assert(count <= sizeof sources / sizeof sources[0]);
  memset(sources, 0, sizeof sources);
  for (size_t k = 0; k < count; k++) sources[k].name = names[k];
  p.sources = sources;
  p.source_count = (uint32_t)count;
  size_t root_chars;
  assert(agc_utf8_chars((const uint8_t *)root, strlen(root), &root_chars));
  bool ok = agc_program_set_source_root(&p, root, root_chars);
  for (size_t k = 0; k < count; k++) joined[k] = sources[k].name;
  return ok;
}

static bool is_name(const agc_string *name, const char *expected) {
  size_t chars;
  return name->bytes == strlen(expected) && memcmp(name->data, expected, name->bytes) == 0 &&
         agc_utf8_chars((const uint8_t *)name->data, name->bytes, &chars) && name->chars == chars;
}

/* "rrr...r" of `bytes` bytes, with a "/" as its last byte when `slash` is set. */
static char *long_root(size_t bytes, bool slash) {
  char *root = malloc(bytes + 1);
  assert(root);
  memset(root, 'r', bytes);
  if (slash) root[bytes - 1] = '/';
  root[bytes] = '\0';
  return root;
}

/* The bytes that the root adds, root + "/" per joined name, may be SOURCE_ROOT_BUDGET (64 MiB) and not more. Two
 * names of `half` bytes each reach the cap exactly, so a root of half - 1 bytes plus its "/" is on it. */
static void source_root_budget_tests(void) {
  size_t half = (size_t)1 << 25;
  agc_string *two[] = {agc_make_string("m.agc", 5, 5), agc_make_string("n.agc", 5, 5)};
  agc_string *joined[2];
  static const struct {
    int delta; /* root bytes = half + delta */
    bool slash;
    bool passes;
  } cases[] = {
    {-1, false, true},  /* half - 1 bytes + "/" per name: exactly the cap */
    {0, false, false},  /* one byte over: the "/" is counted */
    {0, true, true},    /* half bytes ending in "/": no extra "/", exactly the cap */
    {1, true, false},   /* one byte over, ending in "/" */
  };
  for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
    size_t bytes = half + (size_t)(cases[c].delta);
    char *root = long_root(bytes, cases[c].slash);
    bool ok = join_names(two, 2, root, joined);
    assert(ok == cases[c].passes);
    if (ok) {
      /* One "/" between the root and the name, whether the root ended in one or not. */
      size_t expected = bytes + (cases[c].slash ? 0 : 1) + 5;
      assert(joined[0]->bytes == expected && joined[1]->bytes == expected);
      assert(memcmp(joined[0]->data, root, bytes) == 0 && joined[0]->data[expected - 6] == '/');
      assert(memcmp(joined[0]->data + expected - 5, "m.agc", 5) == 0);
    } else {
      assert(joined[0] == two[0] && joined[1] == two[1]);
    }
    free(root);
  }
  /* std/ and absolute names add nothing, so they are not in the count: one joined name on the cap passes. */
  agc_string *mixed[] = {agc_make_string("std/a.agc", 9, 9), agc_make_string("m.agc", 5, 5),
                               agc_make_string("std/b.agc", 9, 9), agc_make_string("/abs.agc", 8, 8)};
  agc_string *mixed_joined[4];
  char *root = long_root((size_t)1 << 26, true);
  assert(join_names(mixed, 4, root, mixed_joined));
  assert(mixed_joined[0] == mixed[0] && mixed_joined[2] == mixed[2] && mixed_joined[3] == mixed[3]);
  assert(mixed_joined[1]->bytes == ((size_t)1 << 26) + 5);
  free(root);
}

/* --source-root: relative names that are not under std/ go under the root; std/, absolute and empty-root cases stay.
 * The last three names are the edges of the "./" rule: a lone ".", "./" and the empty name. */
static void source_root_tests(void) {
  enum { NAMES = 8 };
  static const char *const names[NAMES] = {"main.agc", "std/queue.agc", "stdx.agc", "/abs/x.agc", "./std/helper.agc",
                                           ".", "./", ""};
  static const struct {
    const char *root;
    const char *expected[NAMES];
  } cases[] = {
    {"", {"main.agc", "std/queue.agc", "stdx.agc", "/abs/x.agc", "./std/helper.agc", ".", "./", ""}},
    {"a", {"a/main.agc", "std/queue.agc", "a/stdx.agc", "/abs/x.agc", "a/std/helper.agc", "a/.", "a/", "a/"}},
    {"a/", {"a/main.agc", "std/queue.agc", "a/stdx.agc", "/abs/x.agc", "a/std/helper.agc", "a/.", "a/", "a/"}},
    {"/", {"/main.agc", "std/queue.agc", "/stdx.agc", "/abs/x.agc", "/std/helper.agc", "/.", "/", "/"}},
    {"\xC3\xA9", {"\xC3\xA9/main.agc", "std/queue.agc", "\xC3\xA9/stdx.agc", "/abs/x.agc",
                  "\xC3\xA9/std/helper.agc", "\xC3\xA9/.", "\xC3\xA9/", "\xC3\xA9/"}},
  };
  for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
    agc_string *stored[NAMES];
    agc_string *joined[NAMES];
    for (size_t k = 0; k < NAMES; k++) stored[k] = agc_make_string(names[k], strlen(names[k]), strlen(names[k]));
    assert(join_names(stored, NAMES, cases[c].root, joined));
    for (size_t k = 0; k < NAMES; k++) assert(is_name(joined[k], cases[c].expected[k]));
  }
  /* The "./" test reads the length, not the memory behind it: a one-byte "." whose next byte is "/" stays ".". */
  agc_string *dot = agc_new_string(2, 2);
  memcpy(dot->data, "./", 2);
  dot->bytes = 1;
  dot->chars = 1;
  agc_string *lone[] = {dot};
  agc_string *lone_joined[1];
  assert(join_names(lone, 1, "a", lone_joined));
  assert(is_name(lone_joined[0], "a/."));
  source_root_budget_tests();
}

/* The prelude flag of version 6: what the loader checks, and the span a
 * runtime error of a prelude function is reported at. Constant 0 is the Int 1 and constant 2 the String below, which
 * is both the code and the message of every __fail_arg call. */
static const char fail_code[] = "RUNTIME-INVALID-COUNT";

/* A prelude function of two parameters that calls __fail_arg(code, 1, message): its registers 2 to 4 are the window. */
static const agc_instr fail_arg_code[] = {
  {AGC_OP_STEP, 1, 0, 0},    {AGC_OP_CONST, 2, 2, 0},        {AGC_OP_CONST, 3, 0, 0},
  {AGC_OP_CONST, 4, 2, 0},   {AGC_OP_CALL_BUILTIN, 2, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
static const uint32_t fail_arg_spans[] = {0, 0, 0, 0, 0, 0};

/* main: STEP, two arguments, CALL of function 1 (the call's span is span 0, so its arguments are spans 1 and 2),
 * RETURN. */
static const agc_instr call_two[] = {
  {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_CALL, 0, 1, 0},
  {AGC_OP_RETURN, 0, 0, 0}};
static const uint32_t call_two_spans[] = {1, 1, 1, 0, 1};

static spec prelude_spec(const agc_instr *callee, const uint32_t *callee_spans, uint32_t callee_count,
                         uint32_t callee_registers) {
  spec s = base();
  s.more_spans = 2;
  s.extra_kind = 6;
  s.extra_string = fail_code;
  s.builtin = "__fail_arg";
  s.builtin_arity = 3;
  s.func_count = 2;
  s.funcs[0] = (fn_spec){"main", 0, 3, call_two, call_two_spans, 5, 0};
  s.funcs[1] = (fn_spec){"find", 2, callee_registers, callee, callee_spans, callee_count, 1};
  return s;
}

static agc_outcome run_quiet(spec s) {
  FILE *out = tmpfile();
  assert(out);
  agc_outcome outcome = run_spec(s, out);
  fclose(out);
  return outcome;
}

static void prelude_tests(void) {
  char error[160] = "";
  agc_program *p;

  /* The flag is 0 or 1. Version 5, the format before it, is refused by both loaders like any other old format. */
  spec s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  assert(loads(s, NULL));
  s.funcs[1].prelude = 2;
  assert(!loads(s, "bad prelude flag"));
  s = base();
  s.version = AGC_FORMAT_VERSION - 1;
  buffer old = build(s);
  assert(!agc_load(old.data, old.len, &p, error, sizeof error) && strstr(error, "format version"));
  assert(!agc_load_front_end(old.data, old.len, &p, error, sizeof error, NULL) && strstr(error, "format version"));
  free(old.data);

  /* __fail_arg belongs to prelude functions only. */
  s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  s.funcs[1].prelude = 0;
  assert(!loads(s, "prelude-only builtin outside the prelude"));

  /* A CALL of a prelude function carries the spans of its arguments after its own: they must exist. */
  static const uint32_t last_span[] = {1, 1, 1, 4, 1};
  s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  s.funcs[0].spans = last_span;
  assert(!loads(s, "span index out of range"));
  s.funcs[1].prelude = 0;
  s.builtin = "puts";
  s.builtin_arity = 1;
  static const agc_instr puts_helper[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  s.funcs[1].code = puts_helper;
  s.funcs[1].count = 2;
  s.funcs[1].spans = two_spans;
  assert(loads(s, NULL));

  /* The error is reported at the argument of the call the user wrote: argument 1 is span 2, since the call is span 0.
   The stack shows main and no frame of the prelude. */
  s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  agc_outcome failed = run_quiet(s);
  assert(failed.kind == AGC_FAILED && strcmp(failed.code, fail_code) == 0 && failed.span == 2);
  assert(!failed.stack.shown || (failed.stack.count == 1 && failed.stack.lines[0].function == 0));

  /* An argument the call does not have (6 of a call of 2 arguments) falls back to the call span. */
  static const agc_instr far_index[] = {
    {AGC_OP_STEP, 1, 0, 0},    {AGC_OP_CONST, 2, 2, 0},   {AGC_OP_ADD_I, 3, 1, 1}, {AGC_OP_ADD_I, 3, 3, 1},
    {AGC_OP_ADD_I, 3, 3, 1},   {AGC_OP_ADD_I, 3, 3, 1},   {AGC_OP_ADD_I, 3, 3, 1}, {AGC_OP_CONST, 4, 2, 0},
    {AGC_OP_CALL_BUILTIN, 2, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t far_spans[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  s = prelude_spec(far_index, far_spans, 10, 5);
  agc_outcome past = run_quiet(s);
  assert(past.kind == AGC_FAILED && strcmp(past.code, fail_code) == 0 && past.span == 0);

  /* A tail call into the prelude, or a call through a function value, has no argument spans: the call's span. */
  static const agc_instr via_value[] = {
    {AGC_OP_STEP, 1, 0, 0},  {AGC_OP_CLOSURE, 0, 1, 0}, {AGC_OP_CONST, 1, 0, 0},
    {AGC_OP_CONST, 2, 0, 0}, {AGC_OP_CALL_VALUE, 0, 2, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t via_value_spans[] = {1, 1, 1, 1, 1, 1};
  s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  s.funcs[0] = (fn_spec){"main", 0, 4, via_value, via_value_spans, 6, 0};
  agc_outcome by_value = run_quiet(s);
  assert(by_value.kind == AGC_FAILED && strcmp(by_value.code, fail_code) == 0 && by_value.span == 1);
  static const agc_instr tail[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_TAIL_CALL, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  s.funcs[0] = (fn_spec){"main", 0, 3, tail, call_two_spans, 5, 0};
  agc_outcome by_tail = run_quiet(s);
  assert(by_tail.kind == AGC_FAILED && by_tail.span == 0);

  /* No frame of the user below the run (a crafted file that flags main): the span stays the instruction's own. */
  s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  static const agc_instr main_fails[] = {
    {AGC_OP_STEP, 1, 0, 0},  {AGC_OP_CONST, 0, 2, 0},        {AGC_OP_CONST, 1, 0, 0},
    {AGC_OP_CONST, 2, 2, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t main_fails_spans[] = {1, 1, 1, 1, 1, 1};
  s.funcs[0] = (fn_spec){"main", 0, 3, main_fails, main_fails_spans, 6, 1};
  agc_outcome crafted = run_quiet(s);
  assert(crafted.kind == AGC_FAILED && strcmp(crafted.code, fail_code) == 0 && crafted.span == 1);
  assert(!crafted.stack.shown);

  /* The code must start with RUNTIME-: anything else is RUNTIME-INTERNAL, whatever the file asks for. */
  static const char other_code[] = "CHECK-TYPE-MISMATCH";
  s = prelude_spec(fail_arg_code, fail_arg_spans, 6, 5);
  s.extra_string = other_code;
  agc_outcome wrong = run_quiet(s);
  assert(wrong.kind == AGC_FAILED && strcmp(wrong.code, "RUNTIME-INTERNAL") == 0);
}

/* agc_fuzz_one runs without a wall clock (no_files), so a loop of hour-long recvs on a channel nobody sends to ends
   at its 10,000 steps at once instead of waiting an hour per recv (agc_timeout_length), in the interpreter and with
   the JIT. */
static void test_fuzz_timed_waits(void) {
  static const agc_instr recv_loop[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_STEP, 1, 0, 0},
    {AGC_OP_MOVE, 1, 0, 0}, {AGC_OP_CONST, 2, 2, 0}, {AGC_OP_CALL_BUILTIN, 1, 1, 0}, {AGC_OP_JUMP, 0, 3, 0}};
  static const uint32_t recv_spans[] = {0, 0, 0, 0, 0, 0, 0, 0};
  spec s = base();
  s.builtin = "Channel.new";
  s.builtin_arity = 1;
  s.builtin2 = "Channel.recv";
  s.builtin2_arity = 2;
  s.second_int = 3600000;
  s.code = recv_loop;
  s.code_spans = recv_spans;
  s.count = 8;
  s.registers = 3;
  buffer b = build(s);
  uint64_t start = agc_clock_ms();
  assert(agc_fuzz_one(b.data, b.len, AGC_JIT_OFF, NULL, NULL) == 1);
  assert(agc_fuzz_one(b.data, b.len, AGC_JIT_ALWAYS, NULL, NULL) == 1);
  assert(agc_clock_ms() - start < 5000);
  free(b.data);
}

/* The Decodable enums section (docs/vm/18-bytecode-format.md 18.3.4). The tables have no structs, an Int type (0) and an
   enum type (1) of enum `enum_arg`, and the enums E(A(Int), B) and F(C(Int, Int)); the tail has records of E and F, in the order and with the type indexes the arguments give. */
static buffer enum_tables(uint32_t enum_arg) {
  buffer t;
  t.data = malloc(512);
  assert(t.data);
  t.len = 0;
  u32(&t, 0);
  u32(&t, 2);
  u8(&t, 0);
  u8(&t, 9);
  u32(&t, enum_arg);
  u32(&t, 0);
  u32(&t, 2);
  str(&t, "E");
  u32(&t, 2);
  str(&t, "A");
  u32(&t, 1);
  str(&t, "B");
  u32(&t, 0);
  str(&t, "F");
  u32(&t, 1);
  str(&t, "C");
  u32(&t, 2);
  return t;
}

static buffer enum_tail(uint32_t first, const char *first_name, uint32_t second, uint32_t payload, bool two) {
  buffer t;
  t.data = malloc(512);
  assert(t.data);
  t.len = 0;
  u32(&t, two ? 2 : 1);
  u32(&t, first);
  str(&t, first_name);
  u32(&t, payload);
  if (two) {
    u32(&t, second);
    str(&t, "F");
    u32(&t, 0);
    u32(&t, 0);
  }
  return t;
}

/* The program of a file that loads, whose every shorter prefix is refused. */
static agc_program *loaded_whole(spec s) {
  buffer file = build(s);
  agc_program *p;
  char error[160] = "";
  assert(agc_load(file.data, file.len, &p, error, sizeof error));
  agc_program *cut;
  for (size_t n = 0; n < file.len; n++) assert(!agc_load(file.data, n, &cut, error, sizeof error));
  free(file.data);
  return p;
}

static bool loads_enums(uint32_t enum_arg, const buffer *tail, const char *reason) {
  buffer t = enum_tables(enum_arg);
  spec s = base();
  s.tables = &t;
  s.tail = tail;
  bool ok = loads(s, reason);
  free(t.data);
  return ok;
}

/* agc_source.stored, which the location of an error shows: the stored name without the "./" of a user file in a std/
 * folder, kept when --source-root joins a folder to the name. */
static void stored_name_tests(void) {
  static const char *const names[][2] = {{"main.agc", "main.agc"}, {"./std/helper.agc", "std/helper.agc"}, {"./", ""}};
  for (size_t k = 0; k < sizeof names / sizeof names[0]; k++) {
    spec s = base();
    s.name = names[k][0];
    agc_program *p = loaded(s);
    assert(is_name(p->sources[0].stored, names[k][1]));
    assert(agc_program_set_source_root(p, "root", 4));
    assert(is_name(p->sources[0].stored, names[k][1]) && p->sources[0].name->bytes > p->sources[0].stored->bytes);
  }
}

/* The builtin Error struct (#671): a struct named Error with FIELDS, and the Optional enum when OPTIONAL. With TYPES
   (indexes into Int, String, Optional[Int], Map[String, String], Error, Optional[Error]; needs OPTIONAL) the struct
   is decodable with those field types, as the front end writes a builtin record. */
static buffer error_tables(const char *const *fields, uint32_t count, bool optional, const uint32_t *types) {
  static const uint8_t kinds[] = {AGC_TYPE_INT, AGC_TYPE_STRING, AGC_TYPE_OPTIONAL, AGC_TYPE_MAP, AGC_TYPE_STRUCT,
                                  AGC_TYPE_OPTIONAL};
  static const uint32_t args[] = {0, 0, 0, 1, 0, 4};
  buffer t;
  t.data = malloc(512);
  assert(t.data);
  t.len = 0;
  u32(&t, 1);
  str(&t, "Error");
  u32(&t, count);
  for (uint32_t k = 0; k < count; k++) str(&t, fields[k]);
  u32(&t, types ? 6 : 0);
  for (uint32_t k = 0; types && k < 6; k++) {
    u8(&t, kinds[k]);
    if (!agc_type_scalar(kinds[k])) u32(&t, args[k]);
  }
  u32(&t, types ? 1 : 0);
  if (types) {
    u32(&t, 0);
    str(&t, "Error");
    for (uint32_t k = 0; k < count; k++) u32(&t, types[k]);
  }
  u32(&t, optional ? 1 : 0);
  if (optional) {
    str(&t, "Optional");
    u32(&t, 2);
    str(&t, "None");
    u32(&t, 0);
    str(&t, "Some");
    u32(&t, 1);
  }
  return t;
}

/* What error("boom") gives in a file with TABLES (none when NULL): the payload, and the struct the run found. */
static agc_value error_payload(const buffer *tables, uint32_t *found) {
  spec s = base();
  s.tables = tables;
  agc_vm *vm = agc_alloc(sizeof *vm);
  agc_vm_init(vm, loaded(s), stdout, stderr, INT64_MAX);
  *found = vm->rt->error_struct;
  agc_value message = agc_string_value(agc_make_string("boom", 4, 4));
  const agc_result *r = agc_as_result(vm, agc_find_builtin((const uint8_t *)"error", 5, 1)->fn(vm, &message, 0));
  assert(!r->ok);
  assert(is_name(agc_error_message(vm, r->value), "boom"));
  return r->value;
}

/* agc_vm_init finds the Error struct by its name, exact fields and field types, with the Optional enum its code and
 * cause need; a look-alike (other fields, other types, no types), a file without it or without Optional keep String
 * errors, as an older front end makes them. */
static void error_struct_tests(void) {
  static const char *const exact[] = {"kind", "message", "code", "details", "cause", "location"};
  static const char *const moved[] = {"message", "kind", "code", "details", "cause", "location"};
  static const uint32_t typed[] = {1, 1, 2, 3, 5, 1};
  static const uint32_t retyped[] = {1, 1, 2, 3, 5, 0};
  uint32_t found;
  buffer t = error_tables(exact, 6, true, typed);
  agc_value e = error_payload(&t, &found);
  assert(found == 0 && agc_is(e, AGC_T_STRUCT));
  const agc_struct *fields = e.as.p;
  assert(fields->type == 0 && fields->n == AGC_ERROR_FIELDS);
  assert(is_name(fields->fields[AGC_ERROR_KIND].as.p, "error"));
  assert(agc_is(fields->fields[AGC_ERROR_CODE], AGC_T_ENUM) && agc_is(fields->fields[AGC_ERROR_CAUSE], AGC_T_ENUM));
  assert(((const agc_map *)fields->fields[AGC_ERROR_DETAILS].as.p)->size == 0);
  /* No frame of the program runs: the location is empty, as for a detached job's done half. */
  assert(is_name(fields->fields[AGC_ERROR_LOCATION].as.p, ""));
  free(t.data);
  const buffer others[] = {error_tables(moved, 6, true, typed), error_tables(exact, 5, true, NULL),
                           error_tables(exact, 6, false, NULL), error_tables(exact, 6, true, NULL),
                           error_tables(exact, 6, true, retyped)};
  for (size_t k = 0; k < sizeof others / sizeof others[0]; k++) {
    assert(agc_is(error_payload(&others[k], &found), AGC_T_STRING) && found == UINT32_MAX);
    free(others[k].data);
  }
  assert(agc_is(error_payload(NULL, &found), AGC_T_STRING) && found == UINT32_MAX);
}

static void json_enum_tests(void) {
  buffer good = enum_tail(0, "E", 1, 0, true);
  assert(loads_enums(0, &good, NULL));
  buffer one = enum_tail(0, "E", 0, 0, false);
  assert(loads_enums(0, &one, NULL));
  assert(!loads_enums(0, NULL, "type names an enum without payload types"));
  assert(loads_enums(1, &good, NULL));
  assert(!loads_enums(1, &one, "type names an enum without payload types"));
  assert(!loads_enums(2, &good, "enum index out of range"));
  buffer range = enum_tail(2, "E", 0, 0, false);
  assert(!loads_enums(0, &range, "enum index out of range"));
  buffer type = enum_tail(0, "E", 0, 2, false);
  assert(!loads_enums(0, &type, "type index out of range"));
  buffer order = enum_tail(1, "F", 0, 0, false);
  order.len = 0;
  u32(&order, 2);
  u32(&order, 1);
  str(&order, "F");
  u32(&order, 0);
  u32(&order, 0);
  u32(&order, 0);
  str(&order, "E");
  u32(&order, 0);
  assert(!loads_enums(0, &order, "decodable enums out of order"));
  buffer same = enum_tail(0, "F", 1, 0, true);
  assert(!loads_enums(0, &same, "duplicate JSON type name"));
  /* The record of E needs one type index for A, and F two for C. */
  buffer cut = enum_tail(0, "E", 1, 0, true);
  cut.len -= 2;
  assert(!loads_enums(0, &cut, "payload type count exceeds the file"));
  buffer big = enum_tail(0, "E", 0, 0, false);
  big.data[0] = 0xff;
  big.data[1] = 0xff;
  assert(!loads_enums(0, &big, "decodable enum count exceeds the file"));

  /* The section is never empty, and fewer than the 4 bytes of a count are stray bytes. */
  buffer empty = enum_tail(0, "E", 0, 0, false);
  empty.len = 0;
  u32(&empty, 0);
  assert(!loads_enums(0, &empty, "empty decodable enums section"));
  buffer three = enum_tail(0, "E", 0, 0, false);
  three.len = 3;
  assert(!loads_enums(0, &three, "trailing bytes"));
  buffer t = enum_tables(0);
  spec s = base();
  s.tables = &t;
  s.tail = &good;
  s.trailing = true;
  assert(!loads(s, "trailing bytes"));
  s.trailing = false;
  agc_program *p = loaded_whole(s);
  assert(p->enums[0].json_name->bytes == 1 && p->enums[1].json_name->bytes == 1);
  assert(p->enums[0].payload_types[0] == 0 && p->variants[1].arity == 0);
  assert(p->enums[1].payload_types[1] == 0);
  free(t.data);
  free(good.data);
  free(one.data);
  free(range.data);
  free(type.data);
  free(order.data);
  free(same.data);
  free(cut.data);
  free(big.data);
  free(empty.data);
  free(three.data);
}

/* The Instances section (docs/vm/18-bytecode-format.md 18.3.4). The tables have the struct Box(value), a type of kind
   `field` (0, Int in instance_tables) and a type of kind instance (1) of instance `instance_arg`, and no decodable
   struct or enum. */
static buffer field_tables(uint8_t field, uint32_t kind, uint32_t instance_arg) {
  buffer t;
  t.data = malloc(512);
  assert(t.data);
  t.len = 0;
  u32(&t, 1);
  str(&t, "Box");
  u32(&t, 1);
  str(&t, "value");
  u32(&t, 2);
  u8(&t, field);
  u8(&t, (uint8_t)kind);
  u32(&t, instance_arg);
  u32(&t, 0);
  u32(&t, 0);
  return t;
}

static buffer instance_tables(uint32_t kind, uint32_t instance_arg) {
  return field_tables(AGC_TYPE_INT, kind, instance_arg);
}

/* An empty Decodable enums section, then the instances: each of struct `index`, named `names[k]`, with the field type
   `field`. */
static buffer instance_tail(uint32_t count, uint32_t index, const char *const *names, uint32_t field) {
  buffer t;
  t.data = malloc(512);
  assert(t.data);
  t.len = 0;
  u32(&t, 0);
  u32(&t, count);
  for (uint32_t k = 0; k < count; k++) {
    u32(&t, index);
    str(&t, names[k]);
    u32(&t, field);
  }
  return t;
}

static bool loads_instances(uint32_t kind, uint32_t instance_arg, const buffer *tail, const char *reason) {
  buffer t = instance_tables(kind, instance_arg);
  spec s = base();
  s.tables = &t;
  s.tail = tail;
  bool ok = loads(s, reason);
  free(t.data);
  return ok;
}

/* An instance that shares its JSON name with a decodable enum E(A) is refused. */
static void instance_named_as_enum(void) {
  buffer t = instance_tables(AGC_TYPE_INSTANCE, 0);
  t.len -= 4;
  u32(&t, 1);
  str(&t, "E");
  u32(&t, 1);
  str(&t, "A");
  u32(&t, 0);
  buffer tail = instance_tail(1, 0, (const char *const[]){"Box[Int]"}, 0);
  tail.len = 0;
  u32(&tail, 1);
  u32(&tail, 0);
  str(&tail, "Box[Int]");
  u32(&tail, 1);
  u32(&tail, 0);
  str(&tail, "Box[Int]");
  u32(&tail, 0);
  spec s = base();
  s.tables = &t;
  s.tail = &tail;
  assert(!loads(s, "duplicate JSON type name"));
  free(t.data);
  free(tail.data);
}

static void json_instance_tests(void) {
  static const char *const one[] = {"Box[Int]"};
  static const char *const twice[] = {"Box[Int]", "Box[Int]"};
  buffer good = instance_tail(1, 0, one, 0);
  assert(loads_instances(AGC_TYPE_INSTANCE, 0, &good, NULL));
  assert(!loads_instances(AGC_TYPE_INT_MAP + 1, 0, &good, "unknown type kind"));
  assert(!loads_instances(AGC_TYPE_INSTANCE, 1, &good, "instance index out of range"));
  assert(!loads_instances(AGC_TYPE_INSTANCE, 0, NULL, "instance index out of range"));
  buffer range = instance_tail(1, 1, one, 0);
  assert(!loads_instances(AGC_TYPE_INSTANCE, 0, &range, "struct index out of range"));
  buffer type = instance_tail(1, 0, one, 2);
  assert(!loads_instances(AGC_TYPE_INSTANCE, 0, &type, "type index out of range"));
  buffer same = instance_tail(2, 0, twice, 0);
  assert(!loads_instances(AGC_TYPE_INSTANCE, 0, &same, "duplicate JSON type name"));
  buffer empty = instance_tail(0, 0, one, 0);
  assert(!loads_instances(AGC_TYPE_INSTANCE, 0, &empty, "empty struct instances section"));
  instance_named_as_enum();
  /* An empty enums section is allowed only before the instances. */
  buffer bare = instance_tail(0, 0, one, 0);
  bare.len = 4;
  assert(!loads_instances(AGC_TYPE_INSTANCE, 0, &bare, "empty decodable enums section"));
  buffer big = instance_tail(1, 0, one, 0);
  big.data[4] = 0xff;
  big.data[5] = 0xff;
  assert(!loads_instances(AGC_TYPE_INSTANCE, 0, &big, "struct instance count exceeds the file"));

  buffer t = instance_tables(AGC_TYPE_INSTANCE, 0);
  spec s = base();
  s.tables = &t;
  s.tail = &good;
  agc_program *p = loaded_whole(s);
  assert(p->instance_count == 1 && p->instances[0].struct_index == 0 && p->instances[0].field_types[0] == 0);
  assert(is_name(p->instances[0].json_name, "Box[Int]") && !p->structs[0].json_name);
  free(t.data);
  free(good.data);
  free(range.data);
  free(type.data);
  free(same.data);
  free(empty.data);
  free(bare.data);
  free(big.data);
}

/* The instances tail of `instances` instances of Box[Int], then a Field defaults section of one record. */
static buffer defaults_tail(uint32_t instances, uint32_t field, uint32_t kind, uint32_t number) {
  static const char *const one[] = {"Box[Int]"};
  buffer t = instance_tail(instances, 0, one, 0);
  u32(&t, 1);
  u32(&t, 0);
  u32(&t, field);
  u32(&t, kind);
  u32(&t, number);
  return t;
}

static bool loads_default(uint32_t instances, uint32_t field, uint32_t kind, uint32_t number, const char *reason) {
  buffer tail = defaults_tail(instances, field, kind, number);
  bool ok = loads_instances(AGC_TYPE_INSTANCE, 0, &tail, reason);
  free(tail.data);
  return ok;
}

/* The defaults JSON.decode gives a missing key: constant 0 is the Int 1 and constant 1 a Void. */
static void field_default_tests(void) {
  assert(loads_default(1, 0, AGC_DEFAULT_CONSTANT, 0, NULL));
  assert(!loads_default(1, 0, AGC_DEFAULT_CONSTANT, 1, "field default does not fit its type"));
  assert(!loads_default(1, 0, AGC_DEFAULT_CONSTANT, 9, "constant index out of range"));
  assert(!loads_default(1, 0, AGC_DEFAULT_LIST, 0, "field default does not fit its type"));
  assert(!loads_default(1, 0, AGC_DEFAULT_MAP, 1, "bad field default"));
  assert(!loads_default(1, 0, AGC_DEFAULT_VARIANT, 0, "bad field default variant"));
  assert(!loads_default(1, 0, 9, 0, "bad field default kind"));
  assert(!loads_default(1, 1, AGC_DEFAULT_CONSTANT, 0, "field out of range"));
  assert(!loads_default(0, 0, AGC_DEFAULT_CONSTANT, 0, "field default of a struct JSON.decode cannot build"));

  buffer t = instance_tables(AGC_TYPE_INSTANCE, 0);
  buffer tail = defaults_tail(1, 0, AGC_DEFAULT_CONSTANT, 0);
  spec s = base();
  s.tables = &t;
  s.tail = &tail;
  agc_program *p = loaded(s);
  assert(p->field_defaults[0][0].kind == AGC_DEFAULT_CONSTANT && p->field_defaults[0][0].number == 0);
  tail.len -= 16;
  tail.data[tail.len - 4] = 0;
  assert(!loads(s, "empty field defaults section"));
  free(t.data);
  free(tail.data);
}

/* The struct Box(value, other) with the instance Box[Int] of field types Int (0) and E (2), the enums E(A) and F(C),
   with E decodable, then a Field defaults section of `count` records of four words each. */
static bool loads_enum_defaults(const uint32_t *records, uint32_t count, const char *reason) {
  buffer t = {malloc(512), 0, 0, 0};
  assert(t.data);
  u32(&t, 1);
  str(&t, "Box");
  u32(&t, 2);
  str(&t, "value");
  str(&t, "other");
  u32(&t, 3);
  u8(&t, AGC_TYPE_INT);
  u8(&t, AGC_TYPE_INSTANCE);
  u32(&t, 0);
  u8(&t, AGC_TYPE_ENUM);
  u32(&t, 0);
  u32(&t, 0);
  u32(&t, 2);
  str(&t, "E");
  u32(&t, 1);
  str(&t, "A");
  u32(&t, 0);
  str(&t, "F");
  u32(&t, 1);
  str(&t, "C");
  u32(&t, 0);
  buffer tail = {malloc(512), 0, 0, 0};
  assert(tail.data);
  u32(&tail, 1);
  u32(&tail, 0);
  str(&tail, "E");
  u32(&tail, 1);
  u32(&tail, 0);
  str(&tail, "Box[Int]");
  u32(&tail, 0);
  u32(&tail, 2);
  u32(&tail, count);
  for (uint32_t k = 0; k < count * 4; k++) u32(&tail, records[k]);
  spec s = base();
  s.tables = &t;
  s.tail = &tail;
  bool ok = loads(s, reason);
  free(t.data);
  free(tail.data);
  return ok;
}

/* The records go in increasing (struct, field) order, a variant must be of the field's enum, and an empty Map fits
   only a Map field. */
static void field_default_order_tests(void) {
  static const uint32_t good[] = {0, 0, AGC_DEFAULT_CONSTANT, 0, 0, 1, AGC_DEFAULT_VARIANT, 0};
  static const uint32_t backwards[] = {0, 1, AGC_DEFAULT_VARIANT, 0, 0, 0, AGC_DEFAULT_CONSTANT, 0};
  static const uint32_t twice[] = {0, 0, AGC_DEFAULT_CONSTANT, 0, 0, 0, AGC_DEFAULT_CONSTANT, 0};
  static const uint32_t other_enum[] = {0, 1, AGC_DEFAULT_VARIANT, 1};
  static const uint32_t map_on_enum[] = {0, 1, AGC_DEFAULT_MAP, 0};
  assert(loads_enum_defaults(good, 2, NULL));
  assert(!loads_enum_defaults(backwards, 2, "field defaults out of order"));
  assert(!loads_enum_defaults(twice, 2, "field defaults out of order"));
  assert(!loads_enum_defaults(other_enum, 1, "field default does not fit its type"));
  assert(!loads_enum_defaults(map_on_enum, 1, "field default does not fit its type"));
  assert(!loads_default(1, 0, AGC_DEFAULT_MAP, 0, "field default does not fit its type"));
}

/* Each field default checks only the instances of its own struct (#2231). Big has `fields` fields, each with a default
   of struct `of`, and its one instance Big[Int] comes after `many` instances of the empty struct Z: with 65535 fields,
   a scan of every instance per default takes minutes. With `bad`, the last field of Big[Int] is a String and its Int
   default does not fit. */
#ifdef AGC_GC_STRESS
#define MANY_INSTANCES 1024u
#else
#define MANY_INSTANCES (1u << 18)
#endif
static bool loads_many_instances(uint32_t many, uint32_t fields, uint32_t of, bool bad, const char *reason) {
  buffer t = {malloc(64 + (size_t)fields * 4), 0, 0, 0};
  assert(t.data);
  u32(&t, 2);
  str(&t, "Big");
  u32(&t, fields);
  for (uint32_t k = 0; k < fields; k++) str(&t, "");
  str(&t, "Z");
  u32(&t, 0);
  u32(&t, 2);
  u8(&t, AGC_TYPE_INT);
  u8(&t, AGC_TYPE_STRING);
  u32(&t, 0);
  u32(&t, 0);
  buffer tail = {malloc(64 + (size_t)many * 32 + (size_t)fields * 20), 0, 0, 0};
  assert(tail.data);
  u32(&tail, 0);
  u32(&tail, many + 1);
  for (uint32_t k = 0; k < many; k++) {
    char name[24];
    snprintf(name, sizeof name, "Z%013u", (unsigned)k);
    u32(&tail, 1);
    str(&tail, name);
  }
  u32(&tail, 0);
  str(&tail, "Big[Int]");
  for (uint32_t k = 0; k < fields; k++) u32(&tail, bad && k == fields - 1 ? 1 : 0);
  u32(&tail, fields);
  for (uint32_t k = 0; k < fields; k++) {
    u32(&tail, of);
    u32(&tail, k);
    u32(&tail, AGC_DEFAULT_CONSTANT);
    u32(&tail, 0);
  }
  spec s = base();
  s.tables = &t;
  s.tail = &tail;
  uint64_t start = agc_clock_ms();
  bool ok = loads(s, reason);
#ifndef AGC_GC_STRESS
  assert(agc_clock_ms() - start < 10000);
#endif
  (void)start;
  free(t.data);
  free(tail.data);
  return ok;
}

static void field_default_scale_tests(void) {
  assert(loads_many_instances(MANY_INSTANCES, 65535, 0, false, NULL));
  assert(!loads_many_instances(MANY_INSTANCES, 65535, 0, true, "field default does not fit its type"));
  assert(loads_many_instances(0, 1, 0, false, NULL));
  assert(!loads_many_instances(3, 1, 1, false, "field out of range"));
  assert(!loads_many_instances(3, 1, 2, false, "struct index out of range"));
}

/* A narrow integer kind is a scalar with no operand, and a field default of one must be an Int in its range. A UInt64
   is a scalar too, and its default is a constant of kind 8 (the 64 bits), which no other type takes. */
static void narrow_default_tests(void) {
  static const struct {
    uint8_t field;
    int kind;
    int64_t value;
    const char *reason;
  } cases[] = {
    {AGC_TYPE_UINT16, 4, 300, NULL},
    {AGC_TYPE_UINT8, 4, 300, "field default does not fit its type"},
    {AGC_TYPE_INT8, 4, -128, NULL},
    {AGC_TYPE_INT8, 4, -129, "field default does not fit its type"},
    {AGC_TYPE_UINT32, 4, 4294967295, NULL},
    {AGC_TYPE_UINT32, 4, -1, "field default does not fit its type"},
    {AGC_TYPE_UINT64, 8, -1, NULL},
    {AGC_TYPE_UINT64, 8, 0, NULL},
    {AGC_TYPE_UINT64, 4, 1, "field default does not fit its type"},
    {AGC_TYPE_INT, 8, 1, "field default does not fit its type"},
    {AGC_TYPE_UINT32, 8, 1, "field default does not fit its type"},
  };
  for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
    buffer t = field_tables(cases[k].field, AGC_TYPE_INSTANCE, 0);
    buffer tail = defaults_tail(1, 0, AGC_DEFAULT_CONSTANT, 2);
    spec s = base();
    s.tables = &t;
    s.tail = &tail;
    s.extra_kind = cases[k].kind;
    s.extra_int = cases[k].value;
    assert(loads(s, cases[k].reason) == (cases[k].reason == NULL));
    free(t.data);
    free(tail.data);
  }
}

/* The sized integer kinds (11 to 17), Float32 (18), Bytes (19) and Nil (20) are scalars with no operand in a file of
   this format; 21 is a Map from Int, which has one, and 22 is unknown. The Int default reaches the fit check of a
   Float32, Bytes or Nil field, past the operand. */
static void narrow_kind_tests(void) {
  for (uint32_t kind = AGC_TYPE_INT8; kind <= AGC_TYPE_INT_MAP + 1; kind++) {
    if (kind == AGC_TYPE_INT_MAP) continue;
    bool wide = kind == AGC_TYPE_UINT64;
    buffer t = field_tables((uint8_t)kind, AGC_TYPE_INSTANCE, 0);
    buffer tail = defaults_tail(1, 0, AGC_DEFAULT_CONSTANT, wide ? 2 : 0);
    spec s = base();
    s.tables = &t;
    s.tail = &tail;
    s.extra_kind = wide ? 8 : -1;
    const char *reason = kind >= AGC_TYPE_FLOAT32 && kind <= AGC_TYPE_NIL ? "field default does not fit its type"
                         : kind > AGC_TYPE_NIL                            ? "unknown type kind 22"
                                                                          : NULL;
    assert(loads(s, reason) == (reason == NULL));
    free(t.data);
    free(tail.data);
  }
}

/* The tail of a session file over session_json_names' base: the file's struct is 1, its Int type 2 and its instance
   type 3. Of the file's four instances the first is of the session's struct 0 and the others of struct 1, the middle
   one with the field type `middle`; then a default of struct 1. */
static buffer session_tail(uint32_t middle) {
  static const char *const one[] = {"Box[Int]"};
  buffer t = instance_tail(1, 0, one, 0);
  t.data[4] = 4;
  for (int k = 0; k < 3; k++) {
    u32(&t, 1);
    str(&t, "Box[Int]");
    u32(&t, k == 1 ? middle : 2);
  }
  static const uint32_t record[] = {1, 1, 0, AGC_DEFAULT_CONSTANT, 0};
  for (size_t k = 0; k < sizeof record / sizeof record[0]; k++) u32(&t, record[k]);
  return t;
}

/* A session may repeat a JSON name, which a type declared again keeps: a second Box[Int] loads over the first. A field
   default may be given only to a struct the file adds. */
static void session_json_names(void) {
  buffer t = instance_tables(AGC_TYPE_INSTANCE, 0);
  buffer first = defaults_tail(1, 0, AGC_DEFAULT_CONSTANT, 0);
  spec s = base();
  s.tables = &t;
  s.tail = &first;
  agc_program *held = loaded(s);
  assert(!held->json_names_repeat);
  assert(!session_load(held, s, "a field default of a struct of the session"));
  buffer second = session_tail(2);
  s.tail = &second;
  agc_program *p = session_load(held, s, NULL);
  assert(p && p->instance_count == 5 && p->struct_count == 2 && p->json_names_repeat);
  assert(p->field_defaults[0] == held->field_defaults[0] && p->field_defaults[1][0].kind == AGC_DEFAULT_CONSTANT);
  buffer bad = session_tail(3);
  s.tail = &bad;
  assert(!session_load(held, s, "field default does not fit its type"));
  free(t.data);
  free(first.data);
  free(second.data);
  free(bad.data);
}

/* The file of one row; t and u hold the tables and updates it may point to, and the caller frees them. */
static spec case_spec(const code_case *c, buffer *t, buffer *u) {
  *t = make_tables(1);
  *u = make_updates(2, good_updates, sizeof good_updates / sizeof good_updates[0]);
  spec s = base();
  if (c->file != BASE) s.tables = t;
  if (c->file == UPDATES) s.updates = u;
  s.code = c->code;
  s.code_spans = c->spans;
  s.count = c->count;
  if (c->registers) s.registers = c->registers;
  return s;
}

/* One rule of the code checks per row, with the case just inside a bound next to the refused one. */
static void code_load_tests(void) {
  static const code_case cases[] = {
    {"bad_register", BASE, 0, 2, {{AGC_OP_CONST, 1, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_constant", BASE, 0, 2, {{AGC_OP_CONST, 0, 2, 0}, RETURN0}, {0}, "constant index"},
    {"bad_span", BASE, 0, 2, {{AGC_OP_CONST, 0, 1, 0}, RETURN0}, {0, 3}, "span index"},
    {"bad_jump", BASE, 0, 2, {{AGC_OP_CONST, 0, 1, 0}, {AGC_OP_JUMP, 0, 9, 0}}, {0}, "jump target"},
    {"step_zero", BASE, 0, 3, {{AGC_OP_STEP, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, RETURN0}, {1}, "STEP count"},
    {"step_wide", BASE, 0, 3, {{AGC_OP_STEP, 3, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, RETURN0}, {1}, "span index"},
    {"builtin_wide", BASE, 0, 5,
     {{AGC_OP_STEP, 2, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, RETURN0},
     {1, 2, 2}, "span index"},
    {"tail_far", BASE, 0, 4, {STEP1, {AGC_OP_TAIL_CALL, 0, 2, 0}, {AGC_OP_CONST, 0, 1, 0}, RETURN0}, {1, 1},
     "function index out of range"},
    {"tail_without_step", BASE, 0, 2, {{AGC_OP_TAIL_CALL, 0, 0, 0}, RETURN0}, {0}, "does not start with STEP"},
    {"builtin_window", BASE, 0, 4, {STEP1, {AGC_OP_CALL_BUILTIN, 1, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, RETURN0}, {1, 1},
     "register out of range"},
    {"back_to_const", BASE, 0, 3, {STEP1, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_JUMP, 0, 1, 0}}, {1}, "backward jump"},
    {"call_without_step", BASE, 0, 3, {{AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0}, RETURN0}, {0, 1},
     "does not start with STEP"},
    {"long_without_step", BASE, 0, 3, {{AGC_OP_CONST, 0, 1, 0}, {AGC_OP_MOVE, 0, 0, 0}, RETURN0}, {1},
     "does not start with STEP"},
    {"unknown_op", BASE, 0, 2, {{AGC_OP_COUNT, 0, 0, 0}, RETURN0}, {0}, "unknown opcode"},
    {"no_return", BASE, 0, 2, {{AGC_OP_CONST, 0, 1, 0}, {AGC_OP_MOVE, 0, 0, 0}}, {0}, "does not end with RETURN"},
    {"bad_float_op", BASE, 0, 2, {{AGC_OP_ADD_F, 0, 0, 1}, RETURN0}, {0}, "register out of range"},
    {"bad_unsigned_add", BASE, 0, 2, {{AGC_OP_ADD_U, 0, 0, 2}, RETURN0}, {0}, "register out of range"},
    {"bad_unsigned_less", BASE, 0, 2, {{AGC_OP_LE_U, 2, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_float_neg", BASE, 0, 2, {{AGC_OP_NEG_F, 0, 1, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_concat", BASE, 0, 2, {{AGC_OP_CONCAT, 0, 0, 1}, RETURN0}, {0}, "register out of range"},
    {"bad_to_text", BASE, 0, 2, {{AGC_OP_TO_TEXT, 0, 1, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_inspect", BASE, 0, 2, {{AGC_OP_INSPECT, 1, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_list_target", BASE, 0, 2, {{AGC_OP_LIST, 1, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_list_start", BASE, 0, 2, {{AGC_OP_LIST, 0, 1, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_list_window", BASE, 0, 2, {{AGC_OP_LIST, 0, 0, 2}, RETURN0}, {0}, "register range out of range"},
    {"exact_window", BASE, 2, 2, {{AGC_OP_LIST, 0, 0, 2}, RETURN0}, {0}, NULL},
    {"bad_list_len", BASE, 0, 2, {{AGC_OP_LIST_LEN, 0, 1, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_list_get", BASE, 0, 2, {{AGC_OP_LIST_GET, 0, 0, 1}, RETURN0}, {0}, "register out of range"},
    {"bad_no_match", BASE, 0, 2, {{AGC_OP_NO_MATCH, 1, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_field without tables", BASE, 0, 2, {{AGC_OP_FIELD, 0, 0, 2}, RETURN0}, {0}, "field index out of range"},
    {"value_without_step", BASE, 0, 2, {{AGC_OP_CALL_VALUE, 0, 0, 0}, RETURN0}, {0}, "does not start with STEP"},
    {"value_window", BASE, 0, 3, {STEP1, {AGC_OP_CALL_VALUE, 0, 1, 0}, RETURN0}, {1}, "register range"},
    {"closure_far", BASE, 0, 2, {{AGC_OP_CLOSURE, 0, 1, 0}, RETURN0}, {0}, "function index out of range"},
    {"closure_target", BASE, 0, 2, {{AGC_OP_CLOSURE, 1, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"update_without_table", BASE, 0, 2, {{AGC_OP_STRUCT_WITH, 0, 0, 0}, RETURN0}, {0},
     "struct update index out of range"},
    {"bad_struct_type", TABLES, 4, 2, {{AGC_OP_STRUCT, 0, 0, 2}, RETURN0}, {0}, "struct index out of range"},
    {"bad_struct_window", TABLES, 4, 2, {{AGC_OP_STRUCT, 0, 3, 1}, RETURN0}, {0}, "register range out of range"},
    {"bad_struct_target", TABLES, 4, 2, {{AGC_OP_STRUCT, 4, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"exact_struct", TABLES, 4, 2, {{AGC_OP_STRUCT, 0, 2, 1}, RETURN0}, {0}, NULL},
    {"bad_enum_variant", TABLES, 4, 2, {{AGC_OP_ENUM, 0, 0, 2}, RETURN0}, {0}, "variant index out of range"},
    {"bad_enum_window", TABLES, 4, 2, {{AGC_OP_ENUM, 0, 4, 1}, RETURN0}, {0}, "register out of range"},
    {"bad_nullary_start", TABLES, 4, 2, {{AGC_OP_ENUM, 0, 4, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_is_variant", TABLES, 4, 2, {{AGC_OP_IS_VARIANT, 0, 0, 2}, RETURN0}, {0}, "variant index out of range"},
    {"bad_is_variant_reg", TABLES, 4, 2, {{AGC_OP_IS_VARIANT, 0, 4, 0}, RETURN0}, {0}, "register out of range"},
    {"jump_variant_empty", TABLES, 4, 4, {STEP1, {AGC_OP_JUMP_VARIANT, 0, 0, 0}, {AGC_OP_JUMP, 0, 3, 0}, RETURN0}, {1},
     "variant jump table is empty"},
    {"jump_variant_range", TABLES, 4, 5,
     {STEP1, {AGC_OP_JUMP_VARIANT, 0, 1, 2}, {AGC_OP_JUMP, 0, 4, 0}, {AGC_OP_JUMP, 0, 4, 0}, RETURN0}, {1},
     "variant jump table out of range"},
    {"jump_variant_wide", TABLES, 4, 4, {STEP1, {AGC_OP_JUMP_VARIANT, 0, 65535, 1}, {AGC_OP_JUMP, 0, 3, 0}, RETURN0},
     {1}, "variant jump table out of range"},
    {"jump_variant_reg", TABLES, 4, 5,
     {STEP1, {AGC_OP_JUMP_VARIANT, 4, 0, 2}, {AGC_OP_JUMP, 0, 4, 0}, {AGC_OP_JUMP, 0, 4, 0}, RETURN0}, {1},
     "register out of range"},
    {"jump_variant_past_end", TABLES, 4, 4,
     {STEP1, {AGC_OP_JUMP_VARIANT, 0, 0, 2}, {AGC_OP_JUMP, 0, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}}, {1},
     "variant jump table runs past the function"},
    {"jump_variant_not_jump", TABLES, 4, 5,
     {STEP1, {AGC_OP_JUMP_VARIANT, 0, 0, 2}, {AGC_OP_JUMP, 0, 4, 0}, {AGC_OP_MOVE, 0, 0, 0}, RETURN0}, {1},
     "variant jump table entry is not a JUMP"},
    {"jump_variant_target", TABLES, 4, 5,
     {STEP1, {AGC_OP_JUMP_VARIANT, 0, 0, 2}, {AGC_OP_JUMP, 0, 5, 0}, {AGC_OP_JUMP, 0, 4, 0}, RETURN0}, {1},
     "jump target out of range"},
    {"jump_variant_back", TABLES, 4, 5,
     {STEP1, {AGC_OP_JUMP_VARIANT, 0, 0, 2}, {AGC_OP_JUMP, 0, 1, 0}, {AGC_OP_JUMP, 0, 4, 0}, RETURN0}, {1},
     "backward jump does not target a STEP"},
    {"exact_jump_variant", TABLES, 4, 5,
     {STEP1, {AGC_OP_JUMP_VARIANT, 0, 0, 2}, {AGC_OP_JUMP, 0, 4, 0}, {AGC_OP_JUMP, 0, 0, 0}, RETURN0}, {1}, NULL},
    {"bad_field", TABLES, 4, 2, {{AGC_OP_FIELD, 0, 0, 2}, RETURN0}, {0}, "field index out of range"},
    {"bad_field_reg", TABLES, 4, 2, {{AGC_OP_FIELD, 4, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_payload", TABLES, 4, 2, {{AGC_OP_PAYLOAD, 0, 0, 1}, RETURN0}, {0}, "payload index out of range"},
    {"bad_payload_reg", TABLES, 4, 2, {{AGC_OP_PAYLOAD, 0, 4, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_same", TABLES, 4, 2, {{AGC_OP_SAME, 0, 0, 4}, RETURN0}, {0}, "register out of range"},
    {"bad_try", TABLES, 4, 2, {{AGC_OP_TRY, 0, 4, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_try_step", TABLES, 4, 2, {{AGC_OP_TRY_STEP, 4, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_try_step_source", TABLES, 4, 2, {{AGC_OP_TRY_STEP, 0, 4, 0}, RETURN0}, {0}, "register out of range"},
    {"wide_try_step", TABLES, 4, 2, {{AGC_OP_TRY_STEP, 0, 65535, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_is_ok", TABLES, 4, 2, {{AGC_OP_IS_OK, 4, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_result_value", TABLES, 4, 2, {{AGC_OP_RESULT_VALUE, 0, 4, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_map_target", TABLES, 4, 2, {{AGC_OP_MAP, 4, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_map_start", TABLES, 4, 2, {{AGC_OP_MAP, 0, 4, 0}, RETURN0}, {0}, "register out of range"},
    {"bad_map_window", TABLES, 4, 2, {{AGC_OP_MAP, 0, 1, 2}, RETURN0}, {0}, "register range out of range"},
    {"huge_map_window", TABLES, 65535, 2, {{AGC_OP_MAP, 0, 0, 65535}, RETURN0}, {0}, "map literal chunk too large"},
    {"big_map_chunk", TABLES, 1024, 2, {{AGC_OP_MAP, 0, 0, 256}, RETURN0}, {0}, "map literal chunk too large"},
    {"max_map_chunk", TABLES, 510, 2, {{AGC_OP_MAP, 0, 0, 255}, RETURN0}, {0}, NULL},
    {"exact_map_window", TABLES, 4, 2, {{AGC_OP_MAP, 0, 0, 2}, RETURN0}, {0}, NULL},
    {"bad_map_get", TABLES, 4, 2, {{AGC_OP_MAP_GET, 0, 0, 4}, RETURN0}, {0}, "register out of range"},
    {"bad_map_get_target", TABLES, 4, 2, {{AGC_OP_MAP_GET, 4, 0, 0}, RETURN0}, {0}, "register out of range"},
    /* STRUCT_WITH: the entry, the window of the receiver and the values, the target. */
    {"bad_update_index", UPDATES, 4, 2, {{AGC_OP_STRUCT_WITH, 0, 0, 2}, RETURN0}, {0},
     "struct update index out of range"},
    {"bad_update_window", UPDATES, 4, 2, {{AGC_OP_STRUCT_WITH, 0, 3, 0}, RETURN0}, {0}, "register range out of range"},
    {"bad_update_wide_window", UPDATES, 4, 2, {{AGC_OP_STRUCT_WITH, 0, 2, 1}, RETURN0}, {0},
     "register range out of range"},
    {"bad_update_target", UPDATES, 4, 2, {{AGC_OP_STRUCT_WITH, 4, 0, 0}, RETURN0}, {0}, "register out of range"},
    {"exact_update", UPDATES, 4, 2, {{AGC_OP_STRUCT_WITH, 3, 1, 1}, RETURN0}, {0}, NULL},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    buffer t, u;
    bool ok = loads(case_spec(&cases[i], &t, &u), cases[i].reason) == !cases[i].reason;
    free(t.data);
    free(u.data);
    if (!ok) fprintf(stderr, "code case %s\n", cases[i].name);
    assert(ok);
  }
}

/* Files that load but hold a value of the wrong kind where an instruction reads it, which only a hand-made file can
 * do: each run must end in RUNTIME-INTERNAL, not in a crash. */
static void internal_run_tests(void) {
  static const code_case cases[] = {
    {"int_as_float", BASE, 0, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_ADD_F, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"int_as_unsigned", BASE, 0, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_ADD_U, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"int_unsigned_divide", BASE, 0, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_DIV_U, 0, 0, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"int_concat", BASE, 0, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONCAT, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"void_text", BASE, 0, 2, {{AGC_OP_TO_TEXT, 0, 0, 0}, RETURN0}, {0}, NULL},
    {"void_inspect", BASE, 0, 2, {{AGC_OP_INSPECT, 0, 0, 0}, RETURN0}, {0}, NULL},
    {"int_list_len", BASE, 0, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_LIST_LEN, 0, 0, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"int_list_get", BASE, 0, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_LIST_GET, 0, 0, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"void_item_puts", BASE, 0, 4, {STEP1, {AGC_OP_LIST, 0, 0, 1}, {AGC_OP_CALL_BUILTIN, 0, 0, 0}, RETURN0},
     {1, 2, 1}, NULL},
    {"void_item_inspect", BASE, 0, 4, {STEP1, {AGC_OP_LIST, 0, 0, 1}, {AGC_OP_INSPECT, 0, 0, 0}, RETURN0}, {1, 2, 1},
     NULL},
    {"call_int", BASE, 0, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CALL_VALUE, 0, 0, 0}, RETURN0}, {1, 1}, NULL},
    {"field_past_own", TABLES, 4, 4, {STEP1, {AGC_OP_STRUCT, 0, 0, 0}, {AGC_OP_FIELD, 0, 0, 1}, RETURN0}, {1, 2, 2},
     NULL},
    {"payload_of_nullary", TABLES, 4, 4, {STEP1, {AGC_OP_ENUM, 0, 0, 0}, {AGC_OP_PAYLOAD, 0, 0, 0}, RETURN0},
     {1, 2, 2}, NULL},
    {"field_of_int", TABLES, 4, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_FIELD, 0, 0, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"variant_of_struct", TABLES, 4, 4, {STEP1, {AGC_OP_STRUCT, 0, 0, 0}, {AGC_OP_IS_VARIANT, 0, 0, 0}, RETURN0},
     {1, 2, 2}, NULL},
    {"jump_on_struct", TABLES, 4, 5,
     {STEP1, {AGC_OP_STRUCT, 0, 0, 0}, {AGC_OP_JUMP_VARIANT, 0, 0, 1}, {AGC_OP_JUMP, 0, 4, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"same_lists", TABLES, 4, 4, {STEP1, {AGC_OP_LIST, 0, 0, 0}, {AGC_OP_SAME, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"same_structs", TABLES, 4, 4, {STEP1, {AGC_OP_STRUCT, 0, 0, 0}, {AGC_OP_SAME, 0, 0, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"same_enums", TABLES, 4, 4, {STEP1, {AGC_OP_ENUM, 0, 0, 0}, {AGC_OP_SAME, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"try_step_int", TABLES, 4, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_TRY_STEP, 0, 0, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"try_int", TABLES, 4, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_TRY, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"is_ok_int", TABLES, 4, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_IS_OK, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"value_of_int", TABLES, 4, 4, {STEP1, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_RESULT_VALUE, 0, 0, 0}, RETURN0},
     {1, 2, 2}, NULL},
    {"map_get_of_list", TABLES, 4, 4, {STEP1, {AGC_OP_LIST, 0, 0, 0}, {AGC_OP_MAP_GET, 0, 0, 0}, RETURN0}, {1, 2, 2},
     NULL},
    {"map_void_key", TABLES, 4, 4, {STEP1, {AGC_OP_MAP, 0, 0, 1}, {AGC_OP_NOT, 0, 0, 0}, RETURN0}, {1, 2, 2}, NULL},
    {"map_get_void_key", TABLES, 4, 4, {STEP1, {AGC_OP_MAP, 1, 1, 0}, {AGC_OP_MAP_GET, 0, 1, 0}, RETURN0}, {1, 2, 2},
     NULL},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    buffer t, u;
    agc_outcome run = run_quiet(case_spec(&cases[i], &t, &u));
    free(t.data);
    free(u.data);
    bool ok = run.kind == AGC_FAILED && strcmp(run.code, "RUNTIME-INTERNAL") == 0;
    if (!ok) fprintf(stderr, "internal run case %s\n", cases[i].name);
    assert(ok);
  }
}

/* One run of S: with the file's opcodes put back in place of the fused ones, as loaded, or in compiled code. */
static read_run run_reads(spec s, read_mode mode, int64_t max_steps) {
  static const agc_trace quiet = {0};
  buffer b = build(s);
  agc_program *p;
  char error[160];
  assert(agc_load(b.data, b.len, &p, error, sizeof error));
  free(b.data);
  agc_function *f = &p->functions[p->entry];
  for (uint32_t pc = 0; mode == PLAIN && pc < f->count; pc++) f->code[pc].op = (uint16_t)agc_plain_op(f->code[pc].op);
  FILE *out = tmpfile();
  assert(out);
  agc_vm vm;
  agc_vm_init(&vm, p, out, out, max_steps);
  if (mode == COMPILED) vm.rt->jit = agc_jit_new(p, AGC_JIT_ALWAYS, &quiet);
  read_run run = {.outcome = agc_vm_run(&vm)};
  run.left = vm.next_stop;
  if (run.outcome.kind == AGC_FAILED) run.pc = vm.task->frames[0].pc;
  rewind(out);
  size_t got = fread(run.text, 1, sizeof run.text - 1, out);
  run.text[got] = 0;
  fclose(out);
  return run;
}

/* Chains of FIELD over DEPTH structs of one field around the Int 1, in R1, read into R0: fused and compiled reads
   print, fail and stop as the plain ones. A row with no output fails with RUNTIME-INTERNAL. */
static void field_chain_tests(void) {
  enum { MOVE = AGC_OP_MOVE, FIELD = AGC_OP_FIELD, JUMP = AGC_OP_JUMP };
  static const struct {
    const char *name;
    uint32_t depth, count;
    agc_instr code[6];
    const char *text;
  } rows[] = {
    {"pair", 2, 2, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}}, "1\n"},
    {"three", 3, 3, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 0}}, "1\n"},
    {"four", 4, 4, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 0}}, "1\n"},
    {"over the source", 2, 3, {{FIELD, 1, 1, 0}, {FIELD, 1, 1, 0}, {MOVE, 0, 1, 0}}, "1\n"},
    {"another target", 2, 3, {{FIELD, 2, 1, 0}, {FIELD, 0, 2, 0}, {FIELD, 0, 2, 0}}, "1\n"},
    {"another source", 2, 3, {{FIELD, 2, 1, 0}, {FIELD, 2, 1, 0}, {FIELD, 0, 2, 0}}, "1\n"},
    {"jump to the second", 1, 4, {{MOVE, 0, 1, 0}, {JUMP, 0, 7, 0}, {FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}}, "1\n"},
    {"first of an Int", 0, 2, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}}, NULL},
    {"first past the end", 2, 2, {{FIELD, 0, 1, 1}, {FIELD, 0, 0, 0}}, NULL},
    {"second of an Int", 1, 2, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}}, NULL},
    {"second past the end", 2, 2, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 1}}, NULL},
    {"third of an Int", 2, 3, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 0}}, NULL},
    {"third past the end", 3, 3, {{FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 1}}, NULL},
    {"jump into a chain that fails", 3, 6,
     {{MOVE, 0, 1, 0}, {JUMP, 0, 9, 0}, {FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 1}}, NULL},
  };
  buffer tables = make_tables(1);
  for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
    agc_instr code[16] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 1, 0, 0}};
    uint32_t spans[16] = {1}, n = 2;
    for (uint32_t k = 0; k < rows[i].depth; k++) code[n++] = (agc_instr){AGC_OP_STRUCT, 1, 1, 0};
    spans[n] = 2;
    code[n++] = (agc_instr){AGC_OP_STEP, 1, 0, 0};
    for (uint32_t k = 0; k < rows[i].count; k++) code[n++] = rows[i].code[k];
    spans[n] = 1;
    code[n++] = (agc_instr){AGC_OP_CALL_BUILTIN, 0, 0, 0};
    code[n++] = (agc_instr){AGC_OP_CONST, 0, 1, 0};
    code[n++] = (agc_instr){AGC_OP_RETURN, 0, 0, 0};
    spec s = base();
    s.tables = &tables;
    s.code = code;
    s.code_spans = spans;
    s.count = n;
    s.registers = 3;
    for (int64_t steps = 1; steps <= 3; steps++) {
      read_run want = run_reads(s, PLAIN, steps);
      if (steps == 3) {
        assert(want.outcome.kind == (rows[i].text ? AGC_DONE : AGC_FAILED));
        assert(rows[i].text ? strcmp(want.text, rows[i].text) == 0 : strcmp(want.outcome.code, "RUNTIME-INTERNAL") == 0);
      }
      for (read_mode mode = FUSED; mode <= COMPILED; mode++) {
        read_run got = run_reads(s, mode, steps);
        bool same = got.outcome.kind == want.outcome.kind && got.outcome.span == want.outcome.span &&
                    got.pc == want.pc && got.left == want.left && strcmp(got.text, want.text) == 0;
        if (same && want.outcome.kind == AGC_FAILED)
          same = strcmp(got.outcome.code, want.outcome.code) == 0 &&
                 strcmp(got.outcome.message, want.outcome.message) == 0;
        if (!same) fprintf(stderr, "field chain %s, mode %d, %d steps\n", rows[i].name, (int)mode, (int)steps);
        assert(same);
      }
    }
  }
  /* A STEP and four reads run as STEP_FIELD_FIELD and FIELD_FIELD, each second FIELD still in its place. */
  static const agc_instr four[] = {{AGC_OP_STEP, 1, 0, 0}, {FIELD, 0, 1, 0}, {FIELD, 0, 0, 0}, {FIELD, 0, 0, 0},
                                   {FIELD, 0, 0, 0},       {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t four_spans[] = {1, 0, 0, 0, 0, 0};
  static const uint16_t fused[] = {AGC_FUSED_STEP_FIELD_FIELD, AGC_FUSED_FIELD_FIELD, FIELD, AGC_FUSED_FIELD_FIELD,
                                   FIELD, AGC_OP_RETURN};
  spec s = base();
  s.tables = &tables;
  s.code = four;
  s.code_spans = four_spans;
  s.count = 6;
  s.registers = 2;
  buffer b = build(s);
  agc_program *p;
  char error[160];
  assert(agc_load(b.data, b.len, &p, error, sizeof error));
  free(b.data);
  free(tables.data);
  for (uint32_t pc = 0; pc < 6; pc++) assert(p->functions[p->entry].code[pc].op == fused[pc]);
}

int main(void) {
  agc_init();
  buffer b = build(base());
  agc_program *p = NULL;
  char error[160];
  assert(agc_load(b.data, b.len, &p, error, sizeof error));

  FILE *out = tmpfile();
  assert(out);
  agc_vm vm;
  agc_vm_init(&vm, p, out, out, INT64_MAX);
  assert(agc_vm_run(&vm).kind == AGC_DONE);
  char text[8] = {0};
  rewind(out);
  assert(fread(text, 1, sizeof text, out) == 2 && strcmp(text, "1\n") == 0);
  fclose(out);

  agc_vm_init(&vm, p, stdout, stdout, 1);
  agc_outcome limited = agc_vm_run(&vm);
  assert(limited.kind == AGC_FAILED && strcmp(limited.code, "RUNTIME-STEP-LIMIT") == 0 && limited.span == 2);

  for (size_t n = 0; n < b.len; n++) {
    agc_program *q;
    assert(!agc_load(b.data, n, &q, error, sizeof error));
  }
  free(b.data);

  spec s = base();
  s.magic = "AGCX";
  assert(!loads(s, "bad magic"));
  s = base();
  s.version = AGC_FORMAT_VERSION + 1;
  assert(!loads(s, "format version"));
  s = base();
  s.agentica = "0.0.0-other";
  assert(!loads(s, "Agentica version"));
  front_end_tests();
  s = base();
  s.trailing = true;
  assert(!loads(s, "trailing bytes"));
  s = base();
  s.entry = 1;
  assert(!loads(s, "entry out of range"));
  s = base();
  s.code = helper_code;
  s.code_spans = two_spans;
  s.count = 2;
  s.params = 1;
  assert(!loads(s, "entry takes parameters"));
  s = base();
  s.builtin = "putz";
  assert(!loads(s, "unknown builtin"));
  s.builtin = "Serial.open";
  s.builtin_arity = 2;
  assert(!loads(s, "unknown builtin: Serial.open/2"));

  s = base();
  s.name = "\xC0\xAF";
  assert(!loads(s, "invalid UTF-8"));
  s.name = "\xED\xA0\x80";
  assert(!loads(s, "invalid UTF-8"));
  s.name = "\xF4\x90\x80\x80";
  assert(!loads(s, "invalid UTF-8"));

  s = base();
  s.spans[1][1] = 9;
  assert(!loads(s, "line out of range"));
  s = base();
  s.spans[2][2] = 0;
  assert(!loads(s, "column out of range"));
  s = base();
  s.spans[1][4] = 11;
  assert(!loads(s, "column out of range"));
  s = base();
  s.spans[2][4] = 3;
  assert(!loads(s, "starts after it ends"));
  s = base();
  s.spans[2][0] = 1;
  assert(!loads(s, "span source out of range"));
  s.second_source = "abc";
  assert(!loads(s, "line out of range"));
  s.spans[2][1] = 1;
  s.spans[2][2] = 2;
  s.spans[2][3] = 1;
  s.spans[2][4] = 4;
  assert(loads(s, NULL));
  s.spans[2][4] = 5;
  assert(!loads(s, "column out of range"));
  s.spans[2][4] = 4;
  s.spans[2][0] = 2;
  assert(!loads(s, "span source out of range"));

  s = base();
  s.params = 2;
  assert(!loads(s, "bad register count"));
  s = base();
  s.registers = 65536;
  assert(!loads(s, "bad register count"));
  static const agc_instr spin[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  static const uint32_t spin_spans[] = {1, 0};
  s = base();
  s.code = spin;
  s.code_spans = spin_spans;
  s.count = 2;
  assert(loads(s, NULL));
  s.registers = 0;
  assert(!loads(s, "bad register count"));

  s = base();
  s.extra_voids = 400000;
  assert(!loads(s, "too much memory"));

  assert(loads_code(helper_code, two_spans, 2, NULL));
  static const uint32_t three_spans[] = {1, 0, 0};

  static const agc_instr call_window[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL, 1, 1, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t four_spans[] = {1, 1, 0, 0};
  static const agc_instr tail_window[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 1, 1, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  const agc_instr *call_windows[] = {call_window, tail_window};
  for (int k = 0; k < 2; k++) {
    s = base();
    s.code = call_windows[k];
    s.code_spans = four_spans;
    s.count = 4;
    s.registers = 2;
    s.helper_params = 2;
    assert(!loads(s, "register range"));
    s.registers = 3;
    assert(loads(s, NULL));
  }
  /* s is the tail_window file that loaded. */
  out = tmpfile();
  assert(out);
  assert(run_spec(s, out).kind == AGC_DONE);
  expect_output(out, "");
  static const agc_instr tail_spin[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_TAIL_CALL, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t tail_spin_spans[] = {1, 1, 0};
  s = base();
  s.code = tail_spin;
  s.code_spans = tail_spin_spans;
  s.count = 3;
  buffer spin_file = build(s);
  assert(agc_load(spin_file.data, spin_file.len, &p, error, sizeof error));
  free(spin_file.data);
  agc_vm_init(&vm, p, stdout, stdout, 100000);
  agc_outcome spun = agc_vm_run(&vm);
  assert(spun.kind == AGC_FAILED && strcmp(spun.code, "RUNTIME-STEP-LIMIT") == 0 && spun.span == 1 && vm.task->depth == 1);
  static const agc_instr builtin_window[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CALL_BUILTIN, 1, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t builtin_spans[] = {1, 1, 0, 0};

  static const agc_instr back_to_step[] = {{AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_JUMP, 0, 0, 0}};
  assert(loads_code(back_to_step, three_spans, 3, NULL));

  /* The fused STEP forms are the loader's own: a file that holds one is rejected, and a checked STEP before a CONST
     becomes one while the CONST stays in place; a STEP before an opcode with no fused form stays a STEP. */
  for (uint32_t op = AGC_OP_COUNT; op < AGC_FUSED_END; op++) {
    const agc_instr fused[] = {{(uint16_t)op, 1, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
    assert(!loads_code(fused, two_spans, 2, "unknown opcode"));
  }
  s = base();
  s.code = back_to_step;
  s.code_spans = three_spans;
  s.count = 3;
  buffer fusable = build(s);
  assert(agc_load(fusable.data, fusable.len, &p, error, sizeof error));
  free(fusable.data);
  assert(p->functions[p->entry].code[0].op == AGC_FUSED_STEP_CONST);
  assert(p->functions[p->entry].code[1].op == AGC_OP_CONST && p->functions[p->entry].code[2].op == AGC_OP_JUMP);
  static const struct { uint16_t next, fused; } register_forms[] = {
    {AGC_OP_MOVE, AGC_FUSED_STEP_MOVE},     {AGC_OP_ADD_I, AGC_FUSED_STEP_ARITH_I},
    {AGC_OP_SUB_I, AGC_FUSED_STEP_ARITH_I}, {AGC_OP_MUL_I, AGC_FUSED_STEP_ARITH_I},
    {AGC_OP_LT_I, AGC_FUSED_STEP_LT_I},     {AGC_OP_LIST_GET, AGC_FUSED_STEP_LIST_GET},
    {AGC_OP_RETURN, AGC_FUSED_STEP_RETURN}};
  for (size_t i = 0; i < sizeof register_forms / sizeof register_forms[0]; i++) {
    const agc_instr pair[] = {{AGC_OP_STEP, 1, 0, 0}, {register_forms[i].next, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
    s = base();
    s.code = pair;
    s.code_spans = three_spans;
    s.count = 3;
    buffer form = build(s);
    assert(agc_load(form.data, form.len, &p, error, sizeof error));
    free(form.data);
    assert(p->functions[p->entry].code[0].op == register_forms[i].fused);
    assert(p->functions[p->entry].code[1].op == register_forms[i].next);
  }
  /* A checked CONST before an Int operator or a compare becomes the fused CONST form for it, and the STEP before
     that CONST the chained STEP form; the operator stays in place, so a jump to it runs it alone. The CONST of
     back_to_step above, before a JUMP, stayed a CONST. */
  static const struct { uint16_t next, fused, stepped; } const_forms[] = {
    {AGC_OP_ADD_I, AGC_FUSED_CONST_ARITH_I, AGC_FUSED_STEP_CONST_ARITH_I},
    {AGC_OP_SUB_I, AGC_FUSED_CONST_ARITH_I, AGC_FUSED_STEP_CONST_ARITH_I},
    {AGC_OP_MUL_I, AGC_FUSED_CONST_ARITH_I, AGC_FUSED_STEP_CONST_ARITH_I},
    {AGC_OP_DIV_I, AGC_FUSED_CONST_DIV_I, AGC_FUSED_STEP_CONST_DIV_I},
    {AGC_OP_MOD_I, AGC_FUSED_CONST_MOD_I, AGC_FUSED_STEP_CONST_MOD_I},
    {AGC_OP_LT_I, AGC_FUSED_CONST_LT_I, AGC_FUSED_STEP_CONST_LT_I},
    {AGC_OP_LE_I, AGC_FUSED_CONST_LE_I, AGC_FUSED_STEP_CONST_LE_I},
    {AGC_OP_EQ, AGC_FUSED_CONST_EQ, AGC_FUSED_STEP_CONST_EQ},
    {AGC_OP_NE, AGC_FUSED_CONST_NE, AGC_FUSED_STEP_CONST_NE}};
  static const uint32_t const_spans[] = {1, 0, 0, 0};
  for (size_t i = 0; i < sizeof const_forms / sizeof const_forms[0]; i++) {
    const agc_instr chain[] = {
      {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {const_forms[i].next, 0, 0, 1}, {AGC_OP_RETURN, 0, 0, 0}};
    s = base();
    s.code = chain;
    s.code_spans = const_spans;
    s.count = 4;
    s.registers = 2;
    buffer form = build(s);
    assert(agc_load(form.data, form.len, &p, error, sizeof error));
    free(form.data);
    const agc_instr *code = p->functions[p->entry].code;
    assert(code[0].op == const_forms[i].stepped && code[1].op == const_forms[i].fused);
    assert(code[1].a == 1 && code[1].b == 0 && code[1].c == 0);
    assert(code[2].op == const_forms[i].next && code[3].op == AGC_OP_RETURN);
  }
  /* A jump to the ADD_I of a fused CONST runs the ADD_I alone (40 + 40), and falling into the fused CONST runs both
     (1 + 1). The front end never jumps there, but a file may. */
  for (uint16_t target = 3; target <= 4; target++) {
    const agc_instr jump_in[] = {
      {AGC_OP_STEP, 2, 0, 0},         {AGC_OP_CONST, 1, 2, 0}, {AGC_OP_JUMP, 0, target, 0},
      {AGC_OP_CONST, 1, 0, 0},        {AGC_OP_ADD_I, 0, 1, 1}, {AGC_OP_CALL_BUILTIN, 0, 0, 0},
      {AGC_OP_CONST, 0, 1, 0},        {AGC_OP_RETURN, 0, 0, 0}};
    static const uint32_t jump_in_spans[] = {1, 0, 0, 0, 0, 1, 0, 0};
    s = base();
    s.code = jump_in;
    s.code_spans = jump_in_spans;
    s.count = 8;
    s.registers = 2;
    s.second_int = 40;
    out = tmpfile();
    assert(out);
    assert(run_spec(s, out).kind == AGC_DONE);
    expect_output(out, target == 4 ? "80\n" : "2\n");
  }
  /* The operator of a fused CONST fails as it does alone: the overflow of MUL_I is reported at its own span. */
  static const agc_instr overflow[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 1, 2, 0}, {AGC_OP_MUL_I, 0, 1, 1}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t overflow_spans[] = {1, 0, 2, 0};
  s = base();
  s.code = overflow;
  s.code_spans = overflow_spans;
  s.count = 4;
  s.registers = 2;
  s.second_int = INT64_MAX;
  agc_outcome overflowed = run_spec(s, stdout);
  assert(overflowed.kind == AGC_FAILED && strcmp(overflowed.code, "RUNTIME-INTEGER-OVERFLOW") == 0);
  assert(overflowed.span == 2);
  s = base();
  s.code = builtin_window;
  s.code_spans = builtin_spans;
  s.count = 4;
  s.registers = 2;
  buffer unfused = build(s);
  assert(agc_load(unfused.data, unfused.len, &p, error, sizeof error));
  free(unfused.data);
  assert(p->functions[p->entry].code[0].op == AGC_OP_STEP);

  static const agc_instr puts_extra[] = {
    {AGC_OP_STEP, 2, 0, 0}, {AGC_OP_CONST, 0, 2, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0},
    {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  const char *printed[] = {"nil\n", "1.5\n"};
  for (int k = 0; k < 2; k++) {
    s = base();
    s.extra_kind = k == 0 ? 1 : 5;
    s.code = puts_extra;
    buffer extra = build(s);
    for (size_t n = 0; n < extra.len; n++) {
      agc_program *q;
      assert(!agc_load(extra.data, n, &q, error, sizeof error));
    }
    free(extra.data);
    out = tmpfile();
    assert(out);
    assert(run_spec(s, out).kind == AGC_DONE);
    expect_output(out, printed[k]);
  }
  s = base();
  s.extra_kind = 8;
  s.extra_int = -2;
  agc_value u64 = loaded_constant(s);
  assert(agc_is(u64, AGC_T_UINT64) && agc_as_uint64(NULL, u64) == UINT64_MAX - 1);
  s.extra_kind = 10;
  assert(!loads(s, "unsupported constant kind 10"));
  bytes_constant_tests();
  float32_constant_tests();
  float32_turn_tests();
  s = base();
  s.extra_kind = 6;
  s.extra_string = "\xE2\x82";
  assert(!loads(s, "invalid UTF-8"));

  static const agc_instr nested_list[] = {
    {AGC_OP_STEP, 2, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_LIST, 0, 0, 1}, {AGC_OP_LIST, 0, 0, 1},
    {AGC_OP_LIST, 1, 0, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t nested_spans[] = {1, 2, 2, 2, 2, 1, 0, 0};
  s = base();
  s.code = nested_list;
  s.code_spans = nested_spans;
  s.count = 8;
  s.registers = 2;
  out = tmpfile();
  assert(out);
  assert(run_spec(s, out).kind == AGC_DONE);
  expect_output(out, "[[1]]\n");

  static const agc_instr concat_ints[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t concat_spans[] = {1, 2, 2, 0, 0};
  s = base();
  s.builtin = "List.concat";
  s.builtin_arity = 2;
  s.code = concat_ints;
  s.code_spans = concat_spans;
  s.count = 5;
  s.registers = 2;
  agc_outcome wrong = run_spec(s, stdout);
  assert(wrong.kind == AGC_FAILED && strcmp(wrong.code, "RUNTIME-INTERNAL") == 0);
  s.builtin_arity = 3;
  s.registers = 3;
  assert(!loads(s, "unknown builtin"));

  static const agc_instr list_get_outside[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_LIST, 1, 0, 1}, {AGC_OP_LIST_GET, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t outside_spans[] = {1, 2, 2, 2, 0};
  s = base();
  s.code = list_get_outside;
  s.code_spans = outside_spans;
  s.count = 5;
  s.registers = 2;
  wrong = run_spec(s, stdout);
  assert(wrong.kind == AGC_FAILED && strcmp(wrong.code, "RUNTIME-INDEX-OUT-OF-RANGE") == 0 && wrong.span == 2);
  assert(strcmp(wrong.message, "index 1 is outside a list of length 1") == 0);
  static const agc_instr list_get_negative[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_LIST, 1, 0, 1}, {AGC_OP_CONST, 0, 2, 0},
    {AGC_OP_LIST_GET, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t negative_spans[] = {1, 2, 2, 2, 2, 0};
  const int64_t negatives[] = {-1, INT64_MIN};
  const char *negative_messages[] = {"index -1 is outside a list of length 1",
                                     "index -9223372036854775808 is outside a list of length 1"};
  for (int k = 0; k < 2; k++) {
    s = base();
    s.extra_kind = 4;
    s.extra_int = negatives[k];
    s.code = list_get_negative;
    s.code_spans = negative_spans;
    s.count = 6;
    s.registers = 2;
    wrong = run_spec(s, stdout);
    assert(wrong.kind == AGC_FAILED && strcmp(wrong.code, "RUNTIME-INDEX-OUT-OF-RANGE") == 0 && wrong.span == 2);
    assert(strcmp(wrong.message, negative_messages[k]) == 0);
  }

  static const agc_instr data_code[] = {
    {AGC_OP_STEP, 1, 0, 0},        {AGC_OP_CONST, 0, 0, 0},       {AGC_OP_STRUCT, 1, 0, 0},
    {AGC_OP_ENUM, 2, 1, 1},        {AGC_OP_MOVE, 3, 2, 0},        {AGC_OP_CALL_BUILTIN, 3, 0, 0},
    {AGC_OP_PAYLOAD, 3, 2, 0},     {AGC_OP_FIELD, 3, 3, 0},       {AGC_OP_SAME, 3, 3, 0},
    {AGC_OP_CALL_BUILTIN, 3, 0, 0}, {AGC_OP_IS_VARIANT, 3, 2, 0}, {AGC_OP_CALL_BUILTIN, 3, 0, 0},
    {AGC_OP_ENUM, 3, 3, 0},        {AGC_OP_CALL_BUILTIN, 3, 0, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t data_spans[] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 0, 1, 0, 0};
  out = tmpfile();
  assert(out);
  assert(run_with_tables(data_code, data_spans, 16, out).kind == AGC_DONE);
  expect_output(out, "E.B(P(x: 1))\ntrue\nfalse\nE.A\n");
  buffer t = make_tables(1);
  s = base();
  s.tables = &t;
  s.code = data_code;
  s.code_spans = data_spans;
  s.count = 16;
  s.registers = 4;
  buffer with_tables = build(s);
  for (size_t n = 0; n < with_tables.len; n++) {
    agc_program *q;
    assert(!agc_load(with_tables.data, n, &q, error, sizeof error));
  }
  free(with_tables.data);
  free(t.data);

  assert(!loads_tables(65536, "variant arity too large"));
  assert(loads_tables(65535, NULL));

  for (uint32_t fields = 65535; fields <= 65536; fields++) {
    buffer wide;
    wide.data = malloc((size_t)fields * 5 + 64);
    assert(wide.data);
    wide.len = 0;
    u32(&wide, 1);
    str(&wide, "W");
    u32(&wide, fields);
    for (uint32_t k = 0; k < fields; k++) str(&wide, "f");
    u32(&wide, 0);
    u32(&wide, 0);
    u32(&wide, 0);
    s = base();
    s.tables = &wide;
    assert(fields == 65535 ? loads(s, NULL) : !loads(s, "too many fields"));
    free(wide.data);
  }

  buffer many;
  many.data = malloc(65535 * 9 + 64);
  assert(many.data);
  many.len = 0;
  u32(&many, 0);
  u32(&many, 0);
  u32(&many, 0);
  u32(&many, 1);
  str(&many, "E");
  u32(&many, 65535);
  for (uint32_t k = 0; k < 65535; k++) {
    str(&many, "V");
    u32(&many, 0);
  }
  static const agc_instr last_variant[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_ENUM, 0, 0, 65534}, {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t last_spans[] = {1, 0, 1, 0, 0};
  s = base();
  s.tables = &many;
  s.code = last_variant;
  s.code_spans = last_spans;
  s.count = 5;
  out = tmpfile();
  assert(out);
  assert(run_spec(s, out).kind == AGC_DONE);
  expect_output(out, "E.V\n");
  free(many.data);

  static const agc_instr same_floats[] = {
    {AGC_OP_STEP, 1, 0, 0},       {AGC_OP_CONST, 0, 2, 0},       {AGC_OP_SAME, 1, 0, 0},
    {AGC_OP_CALL_BUILTIN, 1, 0, 0}, {AGC_OP_CONST, 0, 3, 0},     {AGC_OP_SUB_F, 0, 0, 0},
    {AGC_OP_NEG_F, 1, 0, 0},      {AGC_OP_SAME, 1, 0, 1},        {AGC_OP_CALL_BUILTIN, 1, 0, 0},
    {AGC_OP_MOVE, 1, 0, 0},       {AGC_OP_SAME, 1, 0, 1},        {AGC_OP_CALL_BUILTIN, 1, 0, 0},
    {AGC_OP_CONST, 0, 1, 0},      {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t same_spans[] = {1, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0};
  s = base();
  s.extra_kind = 5;
  s.extra_float = NAN;
  s.second_float = 1.5;
  s.code = same_floats;
  s.code_spans = same_spans;
  s.count = 14;
  s.registers = 2;
  out = tmpfile();
  assert(out);
  assert(run_spec(s, out).kind == AGC_DONE);
  expect_output(out, "true\nfalse\ntrue\n");

  /* An arity-2 variant takes a window of two registers; the code_case files have only arity 1. */
  buffer pair_tables = make_tables(2);
  static const agc_instr bad_pair_window[] = {{AGC_OP_ENUM, 0, 3, 1}, {AGC_OP_RETURN, 0, 0, 0}};
  s = base();
  s.tables = &pair_tables;
  s.code = bad_pair_window;
  s.code_spans = two_spans;
  s.count = 2;
  s.registers = 4;
  assert(!loads(s, "register range out of range"));
  free(pair_tables.data);

  static const agc_instr try_error_in_main[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 2, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0},
    {AGC_OP_TRY, 1, 0, 0},  {AGC_OP_NOT, 0, 0, 0},   {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t try_error_spans[] = {1, 0, 1, 0, 0, 0};
  s = base();
  s.builtin = "error";
  s.extra_kind = 6;
  s.extra_string = "e";
  s.code = try_error_in_main;
  s.code_spans = try_error_spans;
  s.count = 6;
  s.registers = 2;
  agc_outcome emptied = run_spec(s, stdout);
  assert(emptied.kind == AGC_FAILED && strcmp(emptied.code, "RUNTIME-INTERNAL") == 0);
  /* A failed TRY_STEP must return to a Lazy terminal; in main no stepper is below it. */
  static const agc_instr try_step_in_main[] = {
    {AGC_OP_STEP, 1, 0, 0},     {AGC_OP_CONST, 0, 2, 0}, {AGC_OP_CALL_BUILTIN, 0, 0, 0},
    {AGC_OP_TRY_STEP, 1, 0, 0}, {AGC_OP_NOT, 0, 0, 0},   {AGC_OP_RETURN, 0, 0, 0}};
  s.code = try_step_in_main;
  agc_outcome outside = run_spec(s, stdout);
  assert(outside.kind == AGC_FAILED && strcmp(outside.code, "RUNTIME-INTERNAL") == 0);
  try_step_outside_lazy_tests();

  static const agc_instr map_get_missing[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_MAP, 1, 1, 0}, {AGC_OP_MAP_GET, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t missing_spans[] = {1, 0, 0, 2, 0};
  agc_outcome missing = run_with_tables(map_get_missing, missing_spans, 5, stdout);
  assert(missing.kind == AGC_FAILED && strcmp(missing.code, "RUNTIME-KEY-NOT-FOUND") == 0 && missing.span == 2);
  assert(strcmp(missing.message, "key 1 is not in the map") == 0);
  static const agc_instr no_arm[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_NO_MATCH, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t no_arm_spans[] = {1, 0, 2, 0};
  s = base();
  s.code = no_arm;
  s.code_spans = no_arm_spans;
  s.count = 4;
  s.registers = 1;
  agc_outcome unmatched = run_spec(s, stdout);
  assert(unmatched.kind == AGC_FAILED && strcmp(unmatched.code, "RUNTIME-CASE-NO-MATCH") == 0 && unmatched.span == 2);
  assert(strcmp(unmatched.message, "no case arm matches 1") == 0);
  static const agc_instr map_puts[] = {
    {AGC_OP_STEP, 1, 0, 0},    {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_MAP, 3, 0, 1},
    {AGC_OP_MAP_GET, 2, 3, 0}, {AGC_OP_MAP, 0, 2, 1},   {AGC_OP_CALL_BUILTIN, 0, 0, 0},
    {AGC_OP_CONST, 0, 1, 0},   {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t map_puts_spans[] = {1, 0, 0, 0, 0, 0, 1, 0, 0};
  out = tmpfile();
  assert(out);
  assert(run_with_tables(map_puts, map_puts_spans, 9, out).kind == AGC_DONE);
  expect_output(out, "{1: {1: 1}}\n");

  s = base();
  s.builtin = "Map.put";
  s.builtin_arity = 2;
  assert(!loads(s, "unknown builtin"));

  static const agc_instr value_call[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_CLOSURE, 0, 1, 0}, {AGC_OP_CALL_VALUE, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t value_spans[] = {1, 0, 0, 1, 0};
  s = base();
  s.code = value_call;
  s.code_spans = value_spans;
  s.count = 5;
  s.registers = 2;
  s.helper_params = 1;
  assert(loads(s, NULL));
  out = tmpfile();
  assert(out);
  assert(run_spec(s, out).kind == AGC_DONE);
  expect_output(out, "");
  s.registers = 1;
  assert(!loads(s, "register"));
  s.registers = 2;
  s.helper_captures = 3;
  assert(!loads(s, "register range"));
  s.registers = 3;
  assert(loads(s, NULL));
  s.helper_captures = 0;
  s.helper_params = 2;
  s.registers = 3;
  agc_outcome arity = run_spec(s, stdout);
  assert(arity.kind == AGC_FAILED && strcmp(arity.code, "RUNTIME-INTERNAL") == 0);
  s = base();
  s.code = call_window;
  s.code_spans = four_spans;
  s.count = 4;
  s.registers = 3;
  s.helper_params = 1;
  s.helper_captures = 1;
  assert(!loads(s, "direct call to a function with captures"));
  s.code = tail_window;
  assert(!loads(s, "direct call to a function with captures"));
  s = base();
  s.captures = 2;
  assert(!loads(s, "bad register count"));
  s.registers = 2;
  assert(!loads(s, "entry has captures"));

  static const agc_instr map_callback[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_LIST, 0, 1, 1}, {AGC_OP_CLOSURE, 1, 1, 0},
    {AGC_OP_CALL_BUILTIN, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t map_callback_spans[] = {1, 0, 0, 0, 0, 0};
  s = base();
  s.builtin = "List.map";
  s.builtin_arity = 2;
  s.code = map_callback;
  s.code_spans = map_callback_spans;
  s.count = 6;
  s.registers = 2;
  s.helper_params = 1;
  assert(run_spec(s, stdout).kind == AGC_DONE);
  s.helper_params = 2;
  s.registers = 2;
  agc_outcome callback_arity = run_spec(s, stdout);
  assert(callback_arity.kind == AGC_FAILED && strcmp(callback_arity.code, "RUNTIME-INTERNAL") == 0);
  s.builtin_arity = 3;
  assert(!loads(s, "unknown builtin"));

  static const agc_instr range_code[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_RANGE, 0, 0, 1}, {AGC_OP_RANGE_BOUNDS, 0, 0, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t range_spans[] = {1, 0, 0, 0, 0, 0};
  s = base();
  s.code = range_code;
  s.code_spans = range_spans;
  s.count = 6;
  s.registers = 3;
  assert(loads(s, NULL));
  agc_outcome bounds = run_spec(s, stdout);
  assert(bounds.kind == AGC_DONE);
  s.registers = 2;
  assert(!loads(s, "register range out of range"));
  static const agc_instr range_kind[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_RANGE, 0, 0, 2}, {AGC_OP_RETURN, 0, 0, 0}};
  s.code = range_kind;
  s.count = 5;
  assert(!loads(s, "bad range kind"));
  static const agc_instr range_window[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_RANGE, 0, 1, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  s.code = range_window;
  assert(!loads(s, "register range out of range"));
  static const agc_instr bounds_of_int[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_RANGE_BOUNDS, 0, 0, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  s.code = bounds_of_int;
  s.count = 4;
  s.registers = 3;
  agc_outcome range_wrong = run_spec(s, stdout);
  assert(range_wrong.kind == AGC_FAILED && strcmp(range_wrong.code, "RUNTIME-INTERNAL") == 0);

  assert(loads_types(0, NULL));
  assert(!loads_types(1, "unknown type kind 22"));
  assert(!loads_types(2, "element type is not an earlier type"));
  assert(!loads_types(3, "struct index out of range"));
  assert(!loads_types(4, "type index out of range"));
  assert(!loads_types(5, "decodable structs out of order"));
  assert(!loads_types(6, "type names a struct without field types"));
  assert(!loads_types(7, "too many types"));
  assert(!loads_types(8, "type count exceeds the file"));
  assert(!loads_types(9, "struct index out of range"));
  assert(!loads_types(10, "type nesting too deep"));
  assert(!loads_types(11, "duplicate JSON type name"));
  assert(loads_types(12, NULL));
  assert(!loads_types(13, "JSON.Field type without the JSON.Field enum"));
  assert(loads_types(14, NULL));
  assert(!loads_types(15, "bad JSON.Field enum"));
  assert(!loads_types(16, "bad JSON.Field enum"));
  assert(!loads_types(17, "bad JSON.Field enum"));
  assert(!loads_types(18, "duplicate JSON.Field enum"));
  assert(!loads_types(19, "Optional type without the Optional enum"));
  assert(loads_types(20, NULL));
  assert(!loads_types(21, "Optional type without the Optional enum"));
  assert(!loads_types(22, "duplicate Optional enum"));
  assert(!loads_types(23, "a List or Map JSON target needs one field"));
  assert(loads_types(24, NULL));
  assert(!loads_types(25, "a List or Map JSON target needs one field"));
  assert(!loads_types(26, "JSON.Field type without the JSON.Field enum"));
  assert(loads_types(27, NULL));
  assert(!loads_types(28, "bad JSON.Node enum"));
  assert(!loads_types(29, "bad JSON.Node enum"));
  assert(!loads_types(30, "duplicate JSON.Node enum"));
  assert(!loads_types(31, "bad JSON.Node enum"));
  assert(loads_types(32, NULL));
  assert(!loads_types(33, "element type is not an earlier type"));
  buffer typed = type_tables(0);
  s = base();
  s.tables = &typed;
  buffer typed_file = build(s);
  for (size_t n = 0; n < typed_file.len; n++) {
    agc_program *q;
    assert(!agc_load(typed_file.data, n, &q, error, sizeof error));
  }
  free(typed_file.data);
  free(typed.data);

  /* STRUCT_WITH: the copy gets the new values and the receiver is untouched. Constant 2 is the Int 7. */
  static const agc_instr update_one[] = {
    {AGC_OP_STEP, 1, 0, 0},         {AGC_OP_CONST, 0, 0, 0},   {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_STRUCT, 2, 0, 1},
    {AGC_OP_MOVE, 3, 2, 0},         {AGC_OP_CONST, 4, 2, 0},   {AGC_OP_STRUCT_WITH, 5, 3, 0},
    {AGC_OP_MOVE, 6, 5, 0},         {AGC_OP_CALL_BUILTIN, 6, 0, 0}, {AGC_OP_MOVE, 6, 2, 0},
    {AGC_OP_CALL_BUILTIN, 6, 0, 0}, {AGC_OP_CONST, 0, 1, 0},   {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t update_one_spans[] = {1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0};
  out = tmpfile();
  assert(out);
  assert(run_with_updates(update_one, update_one_spans, 13, 7, 7, out).kind == AGC_DONE);
  expect_output(out, "Q(a: 1, b: 7)\nQ(a: 1, b: 1)\n");
  static const agc_instr update_both[] = {
    {AGC_OP_STEP, 1, 0, 0},         {AGC_OP_CONST, 0, 0, 0},   {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_STRUCT, 2, 0, 1},
    {AGC_OP_MOVE, 3, 2, 0},         {AGC_OP_CONST, 4, 2, 0},   {AGC_OP_CONST, 5, 2, 0}, {AGC_OP_STRUCT_WITH, 6, 3, 1},
    {AGC_OP_MOVE, 7, 6, 0},         {AGC_OP_CALL_BUILTIN, 7, 0, 0}, {AGC_OP_CONST, 0, 1, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t update_both_spans[] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0};
  out = tmpfile();
  assert(out);
  assert(run_with_updates(update_both, update_both_spans, 12, 8, 7, out).kind == AGC_DONE);
  expect_output(out, "Q(a: 7, b: 7)\n");

  /* A hand-made file may put another struct, or no struct, where the update expects its receiver. */
  static const agc_instr update_wrong_struct[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_STRUCT, 1, 0, 0}, {AGC_OP_MOVE, 2, 1, 0},
    {AGC_OP_CONST, 3, 2, 0}, {AGC_OP_STRUCT_WITH, 4, 2, 0}, {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t update_wrong_spans[] = {1, 0, 0, 0, 0, 0, 0};
  agc_outcome wrong_struct = run_with_updates(update_wrong_struct, update_wrong_spans, 7, 6, 7, stdout);
  assert(wrong_struct.kind == AGC_FAILED && strcmp(wrong_struct.code, "RUNTIME-INTERNAL") == 0);
  assert(strstr(wrong_struct.message, "struct update of another struct"));
  static const agc_instr update_of_int[] = {
    {AGC_OP_STEP, 1, 0, 0}, {AGC_OP_CONST, 0, 0, 0}, {AGC_OP_CONST, 1, 0, 0}, {AGC_OP_STRUCT_WITH, 2, 0, 0},
    {AGC_OP_RETURN, 0, 0, 0}};
  static const uint32_t update_of_int_spans[] = {1, 0, 0, 0, 0};
  agc_outcome int_receiver = run_with_updates(update_of_int, update_of_int_spans, 5, 4, 7, stdout);
  assert(int_receiver.kind == AGC_FAILED && strcmp(int_receiver.code, "RUNTIME-INTERNAL") == 0);

  /* The section: each entry names a struct and strictly increasing fields below that struct's field count. */
  assert(loads_updates(2, good_updates, 7, NULL));
  assert(loads_updates(0, NULL, 0, NULL));
  static const uint32_t update_bad_struct[] = {2, 1, 0};
  assert(!loads_updates(1, update_bad_struct, 3, "struct index out of range"));
  static const uint32_t update_no_fields[] = {1, 0};
  assert(!loads_updates(1, update_no_fields, 2, "bad updated field count"));
  static const uint32_t update_too_many[] = {0, 2, 0, 1};
  assert(!loads_updates(1, update_too_many, 4, "bad updated field count"));
  static const uint32_t update_field_past[] = {1, 1, 2};
  assert(!loads_updates(1, update_field_past, 3, "updated field out of range"));
  static const uint32_t update_repeated[] = {1, 2, 1, 1};
  assert(!loads_updates(1, update_repeated, 4, "updated fields out of order"));
  static const uint32_t update_descending[] = {1, 2, 1, 0};
  assert(!loads_updates(1, update_descending, 4, "updated fields out of order"));
  assert(!loads_updates(1000000, good_updates, 3, "struct update count exceeds the file"));
  static const uint32_t update_field_count_huge[] = {1, 4000000000u, 0};
  assert(!loads_updates(1, update_field_count_huge, 3, "updated field count exceeds the file"));
  buffer table = make_tables(1);
  buffer updates = make_updates(2, good_updates, 7);
  s = base();
  s.tables = &table;
  s.updates = &updates;
  buffer updated_file = build(s);
  for (size_t n = 0; n < updated_file.len; n++) {
    agc_program *q;
    assert(!agc_load(updated_file.data, n, &q, error, sizeof error));
  }
  free(updated_file.data);
  free(table.data);
  free(updates.data);

  code_load_tests();
  internal_run_tests();
  field_chain_tests();
  globals_tests();
  session_tests();
  prelude_tests();
  source_root_tests();
  line_index_tests();
  table_count_tests();
  json_enum_tests();
  json_instance_tests();
  field_default_tests();
  field_default_order_tests();
  field_default_scale_tests();
  narrow_default_tests();
  narrow_kind_tests();
  session_json_names();
  error_struct_tests();
  stored_name_tests();
  collector_tests();
  test_fuzz_timed_waits();

  puts("loader tests passed");
  return 0;
}
