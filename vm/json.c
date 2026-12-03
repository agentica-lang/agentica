/*
 * The JSON builtins (agc_json_builtins) and agc_json_parse, which builds Json
 * nodes from yyjson's reader. Service layer. Design:
 * docs/vm/02-reference-behavior.md §2.6.
 */
#include "services.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "yyjson.h"

typedef struct {
  union {
    yyjson_arr_iter arr;
    yyjson_obj_iter obj;
  } it;
  size_t next, n;
  agc_json *node;
  agc_list_builder items;
} parse_frame;

#ifndef AGC_NO_GC
/* yyjson's memory is malloc'd, outside the collector's heap, so under --max-heap it is counted here: each block
   keeps its size in front, and bytes that do not fit under the limit end the run as the heap's own growth does. */
typedef union {
  size_t size;
  max_align_t align;
} counted;

static atomic_size_t counted_bytes; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

static void counted_take(size_t more) {
  size_t held = atomic_fetch_add(&counted_bytes, more);
  if (held > SIZE_MAX - more || !agc_heap_room(held + more)) agc_heap_limit_reached();
}

static void *counted_malloc(void *ctx, size_t size) {
  (void)ctx;
  if (size > SIZE_MAX - sizeof(counted)) return NULL;
  counted_take(size);
  counted *block = malloc(sizeof *block + size);
  if (!block) {
    atomic_fetch_sub(&counted_bytes, size);
    return NULL;
  }
  block->size = size;
  return block + 1;
}

static void counted_free(void *ctx, void *ptr) {
  (void)ctx;
  counted *block = (counted *)ptr - 1;
  atomic_fetch_sub(&counted_bytes, block->size);
  free(block);
}

/* Only the bytes a block grows by are taken, so it never needs room for its old and new size at once. */
static void *counted_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
  (void)ctx;
  (void)old_size;
  counted *block = (counted *)ptr - 1;
  size_t had = block->size;
  if (size > SIZE_MAX - sizeof(counted)) return NULL;
  if (size > had) counted_take(size - had);
  counted *moved = realloc(block, sizeof *moved + size);
  if (!moved) {
    if (size > had) atomic_fetch_sub(&counted_bytes, size - had);
    return NULL;
  }
  if (size < had) atomic_fetch_sub(&counted_bytes, had - size);
  moved->size = size;
  return moved + 1;
}
#endif

const char *agc_json_version(void) { return YYJSON_VERSION_STRING; }

#ifdef AGC_NO_GC
static void *yy_malloc(void *ctx, size_t size) {
  (void)ctx;
  return agc_alloc_atomic(size);
}

static void *yy_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
  (void)ctx;
  void *p = agc_alloc_atomic(size);
  memcpy(p, ptr, old_size < size ? old_size : size);
  return p;
}

static void yy_free(void *ctx, void *ptr) {
  (void)ctx;
  (void)ptr;
}
#endif

static bool digit(uint8_t c) { return c >= '0' && c <= '9'; }

static bool json_space(uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* yyjson's reader rounds correctly on every system, unlike some C libraries' strtod (mingw-w64's reads
   3.839223843572815e-239 one ulp high). It gets the significant digits without trailing zeros, because past 768 digits
   it takes the digits it drops as nonzero, and an exponent, kept exact up to 10^17 so that a long mantissa can cancel
   it. Text yyjson refuses is past the largest Float. */
double agc_read_double(const char *s, size_t len) {
  size_t i = len > 0 && (s[0] == '+' || s[0] == '-') ? 1 : 0;
  bool negative = i == 1 && s[0] == '-', point = false;
  char small[64];
  char *text = len < sizeof small - 24 ? small : agc_alloc_atomic(agc_size_add(len, 24));
  size_t count = 0, kept = 0;
  int64_t e10 = 0;
  for (; i < len && s[i] != 'e' && s[i] != 'E'; i++) {
    if (s[i] == '.') {
      point = true;
    } else if (count > 0 || s[i] != '0') {
      text[count++] = s[i];
      if (s[i] != '0') kept = count;
    }
    e10 -= point && s[i] != '.';
  }
  e10 += (int64_t)(count - kept);
  if (i < len) {
    bool down = s[++i] == '-';
    i += s[i] == '+' || s[i] == '-';
    int64_t e = 0;
    for (; i < len; i++) e = e < INT64_C(100000000000000000) ? e * 10 + (s[i] - '0') : e;
    e10 += down ? -e : e;
  }
  double x = 0.0;
  int64_t lead = e10 + (int64_t)kept - 1;
  if (kept > 0 && lead > 310) {
    x = INFINITY;
  } else if (kept > 0 && lead >= -330) {
    snprintf(text + kept, 24, "e%lld", (long long)e10);
    yyjson_val v;
    x = yyjson_read_number(text, &v, 0, NULL, NULL) ? yyjson_get_real(&v) : INFINITY;
  }
  return negative ? -x : x;
}

static bool number_value(const uint8_t *s, size_t len, agc_value *out) {
  bool exact = true;
  size_t mantissa = len;
  for (size_t i = 0; i < len; i++) {
    if (s[i] == '.') exact = false;
    if (s[i] == 'e' || s[i] == 'E') {
      exact = false;
      mantissa = i;
      break;
    }
  }
  if (exact) {
    int64_t n;
    if (agc_parse_int(s, len, &n) == AGC_NUMBER_OK)
      *out = agc_json_leaf(AGC_JSON_INT, agc_int(n));
    else
      *out = agc_json_leaf(AGC_JSON_BIG, agc_string_value(agc_json_ascii((const char *)s, len)));
    return true;
  }
  bool zero = true;
  for (size_t i = 0; i < mantissa; i++)
    if (s[i] >= '1' && s[i] <= '9') zero = false;
  /* A mantissa of only zeros keeps its sign, as JSON.encode writes -0.0 and Python reads it. */
  double x = s[0] == '-' ? -0.0 : 0.0;
  if (!zero) {
    x = agc_read_double((const char *)s, len);
    if (isinf(x)) return false;
  }
  *out = agc_json_leaf(AGC_JSON_FLOAT, agc_float(x));
  double nearest;
  if (agc_f32_midpoint(x) && agc_read_float32((const char *)s, len, &nearest) && nearest != agc_round_f32(x))
    ((agc_json *)out->as.p)->count = nearest > agc_round_f32(x) ? AGC_JSON_ABOVE : AGC_JSON_BELOW;
  return true;
}

/* A key or string of the document: the empty String and a one-character ASCII String are the shared ones. */
static agc_string *json_string(agc_vm *vm, const char *text, size_t len) {
  if (len <= 1) return agc_small_string(vm, text, len, len);
  return agc_make_string(text, len, agc_utf8_count((const uint8_t *)text, len));
}

static yyjson_val *parse_child(agc_vm *vm, parse_frame *f) {
  if (f->node->kind == AGC_JSON_ARRAY) return yyjson_arr_iter_next(&f->it.arr);
  yyjson_val *key = yyjson_obj_iter_next(&f->it.obj);
  const char *text = yyjson_get_str(key);
  size_t len = yyjson_get_len(key);
  f->node->members[f->next].key = json_string(vm, text, len);
  return yyjson_obj_iter_get_val(key);
}

static bool parse_leaf(agc_vm *vm, yyjson_val *val, agc_value *out) {
  if (yyjson_is_raw(val)) return number_value((const uint8_t *)yyjson_get_raw(val), yyjson_get_len(val), out);
  if (yyjson_is_str(val)) {
    const char *text = yyjson_get_str(val);
    size_t len = yyjson_get_len(val);
    *out = agc_json_leaf(AGC_JSON_STRING, agc_string_value(json_string(vm, text, len)));
  } else if (yyjson_is_bool(val)) {
    *out = agc_json_leaf(AGC_JSON_BOOL, agc_bool(yyjson_get_bool(val)));
  } else {
    *out = agc_json_leaf(AGC_JSON_NULL, agc_nil());
  }
  return true;
}

static bool convert(agc_vm *vm, yyjson_val *val, agc_value *out) {
  size_t depth = 0, capacity = 16;
  parse_frame *stack = agc_alloc(agc_size_mul(capacity, sizeof(parse_frame)));
  for (;;) {
    agc_value v;
    if (yyjson_is_arr(val) || yyjson_is_obj(val)) {
      bool object = yyjson_is_obj(val);
      size_t n = yyjson_get_len(val);
      agc_list_builder items;
      agc_json *node = agc_json_container(object, n, &items);
      if (!n) {
        v = agc_json_value(node);
      } else {
        stack = agc_json_grow(stack, &capacity, depth, sizeof(parse_frame));
        parse_frame *f = &stack[depth++];
        f->next = 0;
        f->n = n;
        f->node = node;
        f->items = items;
        if (object)
          yyjson_obj_iter_init(val, &f->it.obj);
        else
          yyjson_arr_iter_init(val, &f->it.arr);
        val = parse_child(vm, f);
        continue;
      }
    } else if (!parse_leaf(vm, val, &v)) {
      return false;
    }
    for (;;) {
      if (depth == 0) {
        *out = v;
        return true;
      }
      parse_frame *f = &stack[depth - 1];
      agc_json_store(f->node, &f->items, f->next, v);
      if (++f->next < f->n) {
        val = parse_child(vm, f);
        break;
      }
      v = agc_json_finish(f->node, &f->items, f->n);
      depth--;
    }
  }
}

static bool scan_number(const uint8_t *s, size_t len, size_t i, size_t *end) {
  if (s[i] == '-') i++;
  if (i == len || !digit(s[i])) return false;
  if (s[i] == '0')
    i++;
  else
    while (i < len && digit(s[i])) i++;
  if (i < len && s[i] == '.') {
    if (++i == len || !digit(s[i])) return false;
    while (i < len && digit(s[i])) i++;
  }
  if (i < len && (s[i] == 'e' || s[i] == 'E')) {
    if (++i < len && (s[i] == '+' || s[i] == '-')) i++;
    if (i == len || !digit(s[i])) return false;
    while (i < len && digit(s[i])) i++;
  }
  *end = i;
  return true;
}

static bool word_char(uint8_t c) { return digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

static bool only_space(const uint8_t *s, size_t len, size_t i) {
  for (; i < len; i++)
    if (!json_space(s[i])) return false;
  return true;
}

static bool control_in_string(const uint8_t *s, size_t len) {
  bool quoted = false, escaped = false;
  for (size_t i = 0; i < len; i++) {
    if (quoted && s[i] < 0x20) return true;
    if (escaped)
      escaped = false;
    else if (quoted && s[i] == '\\')
      escaped = true;
    else if (s[i] == '"')
      quoted = !quoted;
  }
  return false;
}

static agc_json_status parse_value(agc_vm *vm, const uint8_t *s, size_t len, agc_value *out) {
  size_t i = 0;
  while (i < len && json_space(s[i])) i++;
  if (i == len) return AGC_JSON_EMPTY;
  uint8_t c = s[i];
  size_t end;
  if (c == '-' || digit(c)) {
    if (!scan_number(s, len, i, &end)) return AGC_JSON_INVALID;
    if (!only_space(s, len, end)) return AGC_JSON_TRAILING;
    return number_value(s + i, end - i, out) ? AGC_JSON_PARSED : AGC_JSON_NOT_FINITE;
  }
  if (c == 't' || c == 'f' || c == 'n') {
    const char *word = c == 't' ? "true" : c == 'f' ? "false" : "null";
    size_t n = strlen(word);
    if (len - i < n || memcmp(s + i, word, n) != 0) return AGC_JSON_INVALID;
    end = i + n;
    if (end < len && word_char(s[end])) return AGC_JSON_INVALID;
    if (!only_space(s, len, end)) return AGC_JSON_TRAILING;
    *out = c == 'n' ? agc_json_leaf(AGC_JSON_NULL, agc_nil()) : agc_json_leaf(AGC_JSON_BOOL, agc_bool(c == 't'));
    return AGC_JSON_PARSED;
  }
  if (c != '"' && c != '[' && c != '{') return AGC_JSON_INVALID;
  yyjson_read_err err;
#ifdef AGC_NO_GC
  yyjson_alc alc = {yy_malloc, yy_realloc, yy_free, NULL};
  const yyjson_alc *use = &alc;
#else
  yyjson_alc alc = {counted_malloc, counted_realloc, counted_free, NULL};
  const yyjson_alc *use = agc_heap_limit() ? &alc : NULL;
#endif
  yyjson_doc *doc = yyjson_read_opts((char *)(s + i), len - i,
                                     YYJSON_READ_STOP_WHEN_DONE | YYJSON_READ_NUMBER_AS_RAW, use, &err);
  if (!doc) {
    if (err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION) agc_out_of_memory();
    return AGC_JSON_INVALID;
  }
  if (!only_space(s, len, i + yyjson_doc_get_read_size(doc))) {
    yyjson_doc_free(doc);
    return AGC_JSON_TRAILING;
  }
  bool finite = convert(vm, yyjson_doc_get_root(doc), out);
  yyjson_doc_free(doc);
  return finite ? AGC_JSON_PARSED : AGC_JSON_NOT_FINITE;
}

/* yyjson rejects a control character in a string, so the scan that names that error runs only when the parse fails. */
agc_json_status agc_json_parse(agc_vm *vm, const uint8_t *s, size_t len, agc_value *out) {
  agc_json_status status = parse_value(vm, s, len, out);
  return status != AGC_JSON_PARSED && control_in_string(s, len) ? AGC_JSON_CONTROL : status;
}

static agc_value ok(agc_value v) { return agc_result_value(true, v); }

static agc_value failure(agc_vm *vm, agc_error_kind kind, const char *text) {
  return agc_error_string(vm, kind, agc_json_ascii(text, strlen(text)));
}

const char *agc_json_status_message(agc_json_status status) {
  switch (status) {
    case AGC_JSON_CONTROL: return "JSON.parse: unescaped control character in a JSON string";
    case AGC_JSON_EMPTY: return "JSON.parse: expected a JSON value";
    case AGC_JSON_TRAILING: return "JSON.parse: unexpected content after the JSON value";
    case AGC_JSON_NOT_FINITE: return "JSON.parse: JSON number is not finite";
    default: return "JSON.parse: invalid JSON";
  }
}

static agc_value builtin_parse(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_string *s = agc_as_string(vm, args[0]);
  agc_value out;
  agc_json_status status = agc_json_parse(vm, (const uint8_t *)s->data, s->bytes, &out);
  return status == AGC_JSON_PARSED ? ok(out) : failure(vm, AGC_KIND_JSON_PARSE, agc_json_status_message(status));
}

static bool named(const agc_string *json_name, const agc_string *text) {
  return json_name && json_name->bytes == text->bytes && memcmp(json_name->data, text->data, text->bytes) == 0;
}

/* The struct, enum or struct instance that JSON.decode and JSON.schema target: an Int is its entry in the type table
   (a session of `agentica repl` names them so, Ir.Imm.Type), a String its linked name, looked for in the structs,
   then the enums, then the instances. A name is refused where the program repeats one (json_names_repeat). */
static uint32_t decodable_type(agc_vm *vm, agc_value target, uint32_t span, uint32_t *kind) {
  const agc_program *p = vm->rt->program;
  if (agc_is(target, AGC_T_INT)) {
    int64_t index = agc_as_int(vm, target);
    if (index < 0 || index >= (int64_t)p->type_count) agc_fail(vm, "RUNTIME-INTERNAL", "JSON type out of range", span);
    const agc_type *t = &p->types[index];
    *kind = t->kind;
    /* The loader checked each index and gave every struct of the table its field types. */
    if (t->kind == AGC_TYPE_STRUCT || t->kind == AGC_TYPE_INSTANCE) return t->arg;
    if (t->kind == AGC_TYPE_ENUM && p->enums[t->arg].json_name) return t->arg;
    agc_fail(vm, "RUNTIME-INTERNAL", "not a JSON type", span);
  }
  const agc_string *text = agc_as_string(vm, target);
  if (p->json_names_repeat) agc_fail(vm, "RUNTIME-INTERNAL", "a JSON type name that the program repeats", span);
  *kind = AGC_TYPE_STRUCT;
  for (uint32_t i = 0; i < p->struct_count; i++)
    if (named(p->structs[i].json_name, text)) return i;
  *kind = AGC_TYPE_ENUM;
  for (uint32_t i = 0; i < p->enum_count; i++)
    if (named(p->enums[i].json_name, text)) return i;
  *kind = AGC_TYPE_INSTANCE;
  for (uint32_t i = 0; i < p->instance_count; i++)
    if (named(p->instances[i].json_name, text)) return i;
  agc_fail(vm, "RUNTIME-INTERNAL", "unknown JSON type", span);
}

/* The type that a decode builtin builds from its target argument (JSON.decode, Term.decode): *kind is its kind in the
   type table and the result its operand. A List[T] or Map[String, T] target is a struct of one field (json_root, set
   by the loader): the root is decoded as that field's type. */
uint32_t agc_decode_target(agc_vm *vm, agc_value target, uint32_t span, uint32_t *kind) {
  uint32_t type = decodable_type(vm, target, span, kind);
  if (*kind == AGC_TYPE_STRUCT) {
    const agc_struct_def *def = &vm->rt->program->structs[type];
    if (def->json_root) {
      const agc_type *field = &vm->rt->program->types[def->field_types[0]];
      *kind = field->kind;
      type = field->arg;
    }
  }
  return type;
}

/* JSON.decode(source, Type) and JSON.decode(source, Type, strict: Bool): the source is JSON text or a Json value, which
   is decoded in place without text. Strict decoding refuses an object key that the struct or enum does not have. */
static agc_value decode_source(agc_vm *vm, agc_value *args, uint32_t span, bool strict) {
  uint32_t kind;
  uint32_t type = agc_decode_target(vm, args[1], span + 2, &kind);
  if (agc_is(args[0], AGC_T_JSON)) return agc_json_decode(vm, args[0], kind, type, strict);
  const agc_string *s = agc_as_string(vm, args[0]);
  agc_value root;
  agc_json_status status = agc_json_parse(vm, (const uint8_t *)s->data, s->bytes, &root);
  if (status != AGC_JSON_PARSED) return failure(vm, AGC_KIND_JSON_PARSE, agc_json_status_message(status));
  return agc_json_decode(vm, root, kind, type, strict);
}

static agc_value builtin_decode(agc_vm *vm, agc_value *args, uint32_t span) {
  return decode_source(vm, args, span, false);
}

static agc_value builtin_decode_strict(agc_vm *vm, agc_value *args, uint32_t span) {
  return decode_source(vm, args, span, agc_as_bool(vm, args[2]));
}

static agc_value builtin_schema(agc_vm *vm, agc_value *args, uint32_t span) {
  uint32_t kind;
  uint32_t type = decodable_type(vm, args[0], span + 1, &kind);
  return agc_json_schema(vm, kind, type);
}

static agc_value builtin_encode(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_string_value(agc_json_encode(vm, args[0], span));
}

static agc_value builtin_from(agc_vm *vm, agc_value *args, uint32_t span) { return agc_json_from(vm, args[0], span); }

static agc_value builtin_null(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)args;
  (void)span;
  return agc_json_leaf(AGC_JSON_NULL, agc_nil());
}

static agc_value builtin_is_null(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_bool(agc_as_json(vm, args[0])->kind == AGC_JSON_NULL);
}

static agc_value builtin_get(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_json *j = agc_as_json(vm, args[0]);
  agc_string *key = agc_as_string(vm, args[1]);
  if (j->kind != AGC_JSON_OBJECT) return failure(vm, AGC_KIND_JSON_DECODE, "expected a JSON object");
  const agc_json_member *member = agc_json_find(j, key);
  if (member) return ok(member->value);
  return agc_error_string(vm, AGC_KIND_JSON_DECODE, agc_around("missing JSON key ", key, ""));
}

static agc_value builtin_at(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_json *j = agc_as_json(vm, args[0]);
  int64_t index = agc_as_int(vm, args[1]);
  if (j->kind != AGC_JSON_ARRAY) return failure(vm, AGC_KIND_JSON_DECODE, "expected a JSON array");
  const agc_list *items = agc_as_list(vm, j->scalar);
  if (index < 0 || (uint64_t)index >= agc_list_len(items))
    return failure(vm, AGC_KIND_JSON_DECODE, "JSON array index is out of range");
  return ok(agc_list_get(items, (size_t)index));
}

static agc_value extract(agc_vm *vm, agc_value v, agc_json_kind kind, const char *expected) {
  const agc_json *j = agc_as_json(vm, v);
  if (j->kind != kind) return failure(vm, AGC_KIND_JSON_DECODE, expected);
  return ok(j->scalar);
}

static agc_value builtin_string(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return extract(vm, args[0], AGC_JSON_STRING, "expected a JSON string");
}

static agc_value builtin_int(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return extract(vm, args[0], AGC_JSON_INT, "expected a signed 64-bit JSON integer");
}

static agc_value builtin_bool(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return extract(vm, args[0], AGC_JSON_BOOL, "expected a JSON boolean");
}

static agc_value builtin_list(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return extract(vm, args[0], AGC_JSON_ARRAY, "expected a JSON array");
}

bool agc_json_to_float(agc_vm *vm, const agc_json *j, double *out) {
  if (j->kind == AGC_JSON_FLOAT) {
    *out = agc_as_float(vm, j->scalar);
    return true;
  }
  if (j->kind == AGC_JSON_INT) {
    *out = (double)agc_as_int(vm, j->scalar);
    return true;
  }
  if (j->kind != AGC_JSON_BIG) return false;
  const agc_string *s = agc_as_string(vm, j->scalar);
  *out = agc_read_double(s->data, s->bytes);
  return isfinite(*out);
}

bool agc_json_to_float32(agc_vm *vm, const agc_json *j, double *out) {
  double x;
  if (j->kind == AGC_JSON_INT) {
    x = (double)(float)agc_as_int(vm, j->scalar);
  } else if (j->kind == AGC_JSON_BIG) {
    const agc_string *s = agc_as_string(vm, j->scalar);
    if (!agc_read_float32(s->data, s->bytes, &x)) return false;
  } else if (j->kind == AGC_JSON_FLOAT) {
    x = agc_as_float(vm, j->scalar);
    if (j->count) x = nextafter(x, j->count == AGC_JSON_ABOVE ? INFINITY : -INFINITY);
    x = agc_round_f32(x);
  } else {
    return false;
  }
  *out = x;
  return isfinite(x);
}

static agc_value builtin_float(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  double x;
  if (agc_json_to_float(vm, agc_as_json(vm, args[0]), &x)) return ok(agc_float(x));
  return failure(vm, AGC_KIND_JSON_DECODE, "expected a JSON number representable as a finite Float");
}

/* Names the kind without encoding: an exact number outside Int (AGC_JSON_BIG) is still "int", so "int" means
 * JSON.int may succeed and "float" means JSON.float succeeds (parse and JSON.from keep floats finite). */
static agc_value builtin_kind(agc_vm *vm, agc_value *args, uint32_t span) {
  const char *name;
  switch (agc_as_json(vm, args[0])->kind) {
    case AGC_JSON_NULL: name = "null"; break;
    case AGC_JSON_BOOL: name = "bool"; break;
    case AGC_JSON_INT:
    case AGC_JSON_BIG: name = "int"; break;
    case AGC_JSON_FLOAT: name = "float"; break;
    case AGC_JSON_STRING: name = "string"; break;
    case AGC_JSON_ARRAY: name = "array"; break;
    case AGC_JSON_OBJECT: name = "object"; break;
    default: agc_fail(vm, "RUNTIME-INTERNAL", "unknown JSON kind", span);
  }
  return agc_string_value(agc_json_ascii(name, strlen(name)));
}

static agc_value builtin_node(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_program *p = vm->rt->program;
  if (p->json_node == UINT32_MAX)
    agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: the JSON.Node enum is missing", span);
  const agc_json *j = agc_as_json(vm, args[0]);
  uint32_t which;
  agc_value payload = j->scalar;
  switch (j->kind) {
    case AGC_JSON_NULL: return agc_enum_value(p->variants[p->json_node + AGC_JSON_NODE_NULL].shared);
    case AGC_JSON_BOOL: which = AGC_JSON_NODE_BOOL; break;
    case AGC_JSON_INT: which = AGC_JSON_NODE_INT; break;
    case AGC_JSON_BIG: which = AGC_JSON_NODE_BIG_INT; break;
    case AGC_JSON_FLOAT: which = AGC_JSON_NODE_FLOAT; break;
    case AGC_JSON_STRING: which = AGC_JSON_NODE_STRING; break;
    case AGC_JSON_ARRAY: which = AGC_JSON_NODE_ARRAY; break;
    case AGC_JSON_OBJECT: {
      /* The Map gets the members in their order, as the object writes them. */
      agc_map *m = agc_as_map(vm, vm->rt->empty_map);
      for (size_t k = 0; k < j->count; k++)
        m = agc_map_put(vm, m, agc_string_value(j->members[k].key), j->members[k].value);
      which = AGC_JSON_NODE_OBJECT;
      payload = agc_map_value(m);
      break;
    }
    default: agc_fail(vm, "RUNTIME-INTERNAL", "unknown JSON kind", span);
  }
  agc_enum *e = agc_new_enum(p->json_node + which, 1);
  e->payload[0] = payload;
  return agc_enum_value(e);
}

const agc_builtin agc_json_builtins[] = {
  {"JSON.parse", 1, builtin_parse, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"JSON.encode", 1, builtin_encode, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.from", 1, builtin_from, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.object", 1, builtin_from, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.array", 1, builtin_from, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.null", 0, builtin_null, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.null?", 1, builtin_is_null, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.get", 2, builtin_get, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"JSON.at", 2, builtin_at, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.string", 1, builtin_string, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.int", 1, builtin_int, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.float", 1, builtin_float, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.bool", 1, builtin_bool, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.list", 1, builtin_list, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"JSON.decode", 2, builtin_decode, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.decode", 3, builtin_decode_strict, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.schema", 1, builtin_schema, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.kind", 1, builtin_kind, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"JSON.node", 1, builtin_node, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
};

const size_t agc_json_builtin_count = sizeof agc_json_builtins / sizeof agc_json_builtins[0];
