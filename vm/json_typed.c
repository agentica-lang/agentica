/*
 * Typed JSON: JSON.decode into a struct type and JSON.schema. Both run over
 * one explicit frame stack and the program's type table. Service layer.
 * Design: docs/vm/02-reference-behavior.md §2.7.
 */
#include "services.h"

#include <inttypes.h>
#include <string.h>

/* One open container of the decode: a List, a Map, a struct, an enum variant with payloads, or a JSON.Field.Value or an
   Optional some whose T is not a scalar (n is 1 and value holds the decoded T until the frame closes). An enum frame
   walks the "values" array of the variant: items are its items, payload_types their types and tagged the enum being built.
   A struct frame reads its fields as field_types, those of the struct or of the instance it was opened for. */
typedef struct {
  const agc_json *node;
  const agc_list *items;
  const agc_struct_def *def;
  const uint32_t *payload_types;
  const uint32_t *field_types;
  uint32_t kind, arg;
  size_t next, n;
  agc_list_builder list;
  agc_struct *record;
  agc_enum *tagged;
  agc_map *map;
  agc_value value;
} decode_frame;

/* The names of the types of one document. A type has the name its source writes. The second type of that name that the
   document reaches is Name-2, the third Name-3: no declared name has a `-`, and the order depends on the described
   type alone, never on the imports of the program. */
typedef struct {
  agc_vm *vm;
  agc_map *shown; /* a linked name (@2::Leaf) to its name in the document */
  agc_map *uses;  /* a source name (Leaf) to the number of types that have it */
} def_names;

/* Not a kind of the type table: a JSON.Field or Optional struct field whose key is missing, decoded as JSON.Field.Absent
   or none (arg is the kind of the field's type). */
#define ABSENT_FIELD UINT32_MAX
/* Not a kind of the type table either: a field with a default whose key is missing; the item is the default. */
#define DEFAULT_FIELD (UINT32_MAX - 1)

/* The default of field k of struct s for a missing key, or NULL when it has none. */
static const agc_field_default *field_default(const agc_program *p, uint32_t s, size_t k) {
  if (!p->field_defaults || !p->field_defaults[s] || p->field_defaults[s][k].kind == AGC_DEFAULT_NONE) return NULL;
  return &p->field_defaults[s][k];
}

static agc_value default_value(const agc_runtime *rt, const agc_field_default *d) {
  const agc_program *p = rt->program;
  switch (d->kind) {
    case AGC_DEFAULT_CONSTANT: return p->constants[d->number];
    case AGC_DEFAULT_LIST: return rt->empty_list;
    case AGC_DEFAULT_MAP: return rt->empty_map;
    default: return agc_enum_value(p->variants[d->number].shared);
  }
}

static agc_string *utf8_string(const char *text, size_t len) {
  return agc_make_string(text, len, agc_utf8_count((const uint8_t *)text, len));
}

static agc_string *buffer_string(const agc_json_buffer *b) {
  return utf8_string(b->data, b->len);
}

/* The error Result "path: expected what", or "path: what" when expected is false. The path is the keys and indexes of
   the open frames; field, when not NULL, is a key of the object being decoded (the "tag" or "values" of an enum, or a
   key that strict decoding refuses) that comes last, field_len bytes long. */
static agc_value path_error(agc_vm *vm, const decode_frame *stack, size_t depth, const char *field, size_t field_len,
                            bool expected, const char *what) {
  agc_json_buffer b;
  b.cap = 64;
  b.len = 0;
  b.data = agc_alloc_atomic(b.cap);
  for (size_t i = 0; i < depth; i++) {
    const decode_frame *f = &stack[i];
    if (f->kind == AGC_TYPE_STRUCT) {
      const agc_string *key = f->def->fields[f->next];
      if (b.len) agc_json_put(&b, ".", 1);
      agc_json_put(&b, key->data, key->bytes);
    } else if (f->kind == AGC_TYPE_JSON_FIELD || f->kind == AGC_TYPE_OPTIONAL) {
      continue; /* JSON.Field.Value and some add no step to the path */
    } else if (f->kind == AGC_TYPE_ENUM) {
      char index[48];
      int n = snprintf(index, sizeof index, "%svalues[%zu]", b.len ? "." : "", f->next);
      agc_json_put(&b, index, (size_t)n);
    } else if (f->kind == AGC_TYPE_LIST) {
      char index[32];
      int n = snprintf(index, sizeof index, "[%zu]", f->next);
      agc_json_put(&b, index, (size_t)n);
    } else {
      const agc_string *key = agc_around("[", f->node->members[f->next].key, "]");
      agc_json_put(&b, key->data, key->bytes);
    }
  }
  if (field) {
    if (b.len && field[0] != '[') agc_json_put(&b, ".", 1);
    agc_json_put(&b, field, field_len);
  }
  if (!b.len) agc_json_put(&b, "$", 1);
  if (expected)
    agc_json_put(&b, ": expected ", 11);
  else
    agc_json_put(&b, ": ", 2);
  agc_json_put(&b, what, strlen(what));
  return agc_error_string(vm, AGC_KIND_JSON_DECODE, buffer_string(&b));
}

static agc_value decode_error_in(agc_vm *vm, const decode_frame *stack, size_t depth, const char *field,
                                 const char *expected) {
  return path_error(vm, stack, depth, field, field ? strlen(field) : 0, true, expected);
}

static agc_value decode_error(agc_vm *vm, const decode_frame *stack, size_t depth, const char *expected) {
  return decode_error_in(vm, stack, depth, NULL, expected);
}

static bool named_one_of(const agc_string *key, const agc_string *const *names, size_t n) {
  for (size_t k = 0; k < n; k++)
    if (names[k]->bytes == key->bytes && memcmp(names[k]->data, key->data, key->bytes) == 0) return true;
  return false;
}

/* The most bytes of a refused key that its error shows. */
#define KEY_SHOWN 64

static bool plain_name(const agc_string *key) {
  if (!key->bytes || key->bytes > KEY_SHOWN) return false;
  for (size_t i = 0; i < key->bytes; i++) {
    unsigned char c = (unsigned char)key->data[i];
    bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    if (!letter && (i == 0 || c < '0' || c > '9')) return false;
  }
  return true;
}

/* A refused key as the last step of its path: the key itself when it is a plain name, else ["key"] as the step of a
   map key is written, with at most KEY_SHOWN bytes of the key, cut on a character boundary and ended by "...". */
static const agc_string *key_step(const agc_string *key) {
  if (plain_name(key)) return key;
  size_t n = key->bytes;
  if (n > KEY_SHOWN) {
    n = KEY_SHOWN;
    while (n && ((unsigned char)key->data[n] & 0xC0) == 0x80) n--;
  }
  agc_json_buffer b;
  b.cap = n + 4;
  b.len = 0;
  b.data = agc_alloc_atomic(b.cap);
  agc_json_put(&b, key->data, n);
  if (n < key->bytes) agc_json_put(&b, "...", 3);
  return agc_around("[", buffer_string(&b), "]");
}

/* Strict decoding: the first key of the object j that is not one of the n names, as the error "path.key: unknown key"
   with the path of the depth open frames of stack; false when every key is known. The names are distinct (the fields
   of a struct), so the keys are all known when each name found accounts for one member; only otherwise is a key
   looked for, member by member. */
static bool unknown_key(agc_vm *vm, const agc_json *j, const agc_string *const *names, size_t n,
                        const decode_frame *stack, size_t depth, agc_value *error) {
  agc_charge(vm, n);
  size_t known = 0;
  for (size_t k = 0; k < n; k++)
    if (agc_json_find(j, names[k])) known++;
  if (known == j->count) return false;
  for (size_t m = 0; m < j->count; m++) {
    agc_charge(vm, n);
    const agc_string *key = j->members[m].key;
    if (named_one_of(key, names, n)) continue;
    const agc_string *step = key_step(key);
    *error = path_error(vm, stack, depth, step->data, step->bytes, false, "unknown key");
    return true;
  }
  return false;
}

/* The next child of a List, Map or struct frame and the kind and operand of its type. A missing key is false, except
   for a JSON.Field or Optional field, whose kind is then ABSENT_FIELD, and a field with a default, DEFAULT_FIELD with
   the default as the item. */
static bool next_child(const agc_runtime *rt, const decode_frame *f, agc_value *item, uint32_t *kind, uint32_t *arg) {
  const agc_program *p = rt->program;
  uint32_t index = f->arg;
  if (f->kind == AGC_TYPE_LIST) {
    *item = agc_list_get(f->items, f->next);
  } else if (f->kind == AGC_TYPE_ENUM) {
    *item = agc_list_get(f->items, f->next);
    index = f->payload_types[f->next];
  } else if (f->kind == AGC_TYPE_MAP) {
    *item = f->node->members[f->next].value;
  } else {
    index = f->field_types[f->next];
    const agc_json_member *member = agc_json_find(f->node, f->def->fields[f->next]);
    uint32_t field = p->types[index].kind;
    if (!member && field != AGC_TYPE_JSON_FIELD && field != AGC_TYPE_OPTIONAL) {
      const agc_field_default *d = field_default(p, f->arg, f->next);
      if (!d) return false;
      *item = default_value(rt, d);
      *kind = DEFAULT_FIELD;
      return true;
    }
    if (!member) {
      *kind = ABSENT_FIELD;
      *arg = field;
      return true;
    }
    *item = member->value;
  }
  *kind = p->types[index].kind;
  *arg = p->types[index].arg;
  return true;
}

static agc_value json_field_value(const agc_program *p, uint32_t which, agc_value v) {
  uint32_t variant = p->json_field + which;
  if (which != AGC_JSON_FIELD_VALUE) return agc_enum_value(p->variants[variant].shared);
  agc_enum *e = agc_new_enum(variant, 1);
  e->payload[0] = v;
  return agc_enum_value(e);
}

static void store_child(agc_vm *vm, decode_frame *f, agc_value v) {
  if (f->kind == AGC_TYPE_LIST)
    agc_list_builder_push(&f->list, v);
  else if (f->kind == AGC_TYPE_MAP)
    f->map = agc_map_put(vm, f->map, agc_string_value(f->node->members[f->next].key), v);
  else if (f->kind == AGC_TYPE_JSON_FIELD || f->kind == AGC_TYPE_OPTIONAL)
    f->value = v;
  else if (f->kind == AGC_TYPE_ENUM)
    f->tagged->payload[f->next] = v;
  else
    f->record->fields[f->next] = v;
}

static agc_value frame_value(const agc_program *p, decode_frame *f) {
  if (f->kind == AGC_TYPE_LIST) return agc_list_value(agc_list_builder_finish(&f->list));
  if (f->kind == AGC_TYPE_MAP) return agc_map_value(f->map);
  if (f->kind == AGC_TYPE_JSON_FIELD) return json_field_value(p, AGC_JSON_FIELD_VALUE, f->value);
  if (f->kind == AGC_TYPE_OPTIONAL) return agc_optional_make(p, true, f->value);
  if (f->kind == AGC_TYPE_ENUM) return agc_enum_value(f->tagged);
  return agc_struct_value(f->record);
}

/* The error text of a narrow integer kind, without and with "or null". */
static const char *const narrow_expected[][2] = {
  {"Int8 from -128 to 127", "Int8 from -128 to 127 or null"},
  {"Int16 from -32768 to 32767", "Int16 from -32768 to 32767 or null"},
  {"Int32 from -2147483648 to 2147483647", "Int32 from -2147483648 to 2147483647 or null"},
  {"UInt8 from 0 to 255", "UInt8 from 0 to 255 or null"},
  {"UInt16 from 0 to 65535", "UInt16 from 0 to 65535 or null"},
  {"UInt32 from 0 to 4294967295", "UInt32 from 0 to 4294967295 or null"},
};

#define UINT64_EXPECTED "UInt64 from 0 to 18446744073709551615"

/* True when j is an integer that a UInt64 holds: an Int from 0, or a big integer of plain digits that fits. */
static bool uint64_of(agc_vm *vm, const agc_json *j, uint64_t *out) {
  if (j->kind == AGC_JSON_INT) {
    *out = (uint64_t)agc_as_int(vm, j->scalar);
    return agc_as_int(vm, j->scalar) >= 0;
  }
  if (j->kind != AGC_JSON_BIG) return false;
  const agc_string *s = agc_as_string(vm, j->scalar);
  return agc_parse_uint64((const uint8_t *)s->data, s->bytes, out) == AGC_NUMBER_OK;
}

/* True when j is an integer that the narrow kind holds. */
static bool narrow_fits(const agc_json *j, int64_t least, int64_t greatest) {
  return j->kind == AGC_JSON_INT && j->scalar.as.i >= least && j->scalar.as.i <= greatest;
}

/* The top kind check that a JSON.Field or an Optional makes before it decodes its T, the type `inner`
   (docs/vm/02-reference-behavior.md §2.7): the text of the error, with "or null", or NULL when the JSON value has the
   kind T starts with (a string or an object for a nullary enum). A failure deeper inside T keeps its own path and
   text. An Optional T makes its own check. */
static const char *nullable_mismatch(agc_vm *vm, const agc_json *j, const agc_type *inner) {
  uint32_t kind = inner->kind;
  bool number = j->kind == AGC_JSON_INT || j->kind == AGC_JSON_BIG || j->kind == AGC_JSON_FLOAT;
  int64_t least, greatest;
  uint64_t whole;
  if (kind == AGC_TYPE_UINT64) return uint64_of(vm, j, &whole) ? NULL : UINT64_EXPECTED " or null";
  if (agc_type_narrow(kind, &least, &greatest))
    return narrow_fits(j, least, greatest) ? NULL : narrow_expected[kind - AGC_TYPE_INT8][1];
  switch (kind) {
    case AGC_TYPE_OPTIONAL: return NULL;
    case AGC_TYPE_INT: return j->kind == AGC_JSON_INT ? NULL : "signed 64-bit Int or null";
    case AGC_TYPE_FLOAT: return number ? NULL : "finite Float or null";
    case AGC_TYPE_FLOAT32: return number ? NULL : "finite Float32 or null";
    case AGC_TYPE_BOOL: return j->kind == AGC_JSON_BOOL ? NULL : "Bool or null";
    case AGC_TYPE_STRING: return j->kind == AGC_JSON_STRING ? NULL : "String or null";
    case AGC_TYPE_LIST: return j->kind == AGC_JSON_ARRAY ? NULL : "array or null";
    case AGC_TYPE_ENUM:
      if (!vm->rt->program->enums[inner->arg].nullary) return j->kind == AGC_JSON_OBJECT ? NULL : "object or null";
      return j->kind == AGC_JSON_STRING || j->kind == AGC_JSON_OBJECT ? NULL : "String or null";
    default: return j->kind == AGC_JSON_OBJECT ? NULL : "object or null";
  }
}

static void open_frame(agc_vm *vm, decode_frame *f, const agc_json *node, uint32_t kind, uint32_t arg) {
  f->node = node;
  f->kind = kind;
  f->arg = arg;
  f->next = 0;
  f->items = NULL;
  f->def = NULL;
  f->payload_types = NULL;
  f->field_types = NULL;
  f->list = (agc_list_builder){0};
  f->record = NULL;
  f->tagged = NULL;
  f->map = NULL;
  f->value = agc_void();
  if (kind == AGC_TYPE_ENUM) {
    f->n = 0; /* the caller fills in the variant (decode_variant) */
  } else if (kind == AGC_TYPE_JSON_FIELD || kind == AGC_TYPE_OPTIONAL) {
    f->n = 1;
  } else if (kind == AGC_TYPE_LIST) {
    f->items = agc_as_list(vm, node->scalar);
    f->n = agc_list_len(f->items);
    agc_list_builder_sized(&f->list, f->n);
  } else if (kind == AGC_TYPE_MAP) {
    f->n = node->count;
    f->map = agc_as_map(vm, vm->rt->empty_map);
  } else {
    const agc_program *p = vm->rt->program;
    if (kind == AGC_TYPE_INSTANCE) {
      const agc_instance_def *instance = &p->instances[arg];
      f->kind = AGC_TYPE_STRUCT;
      f->arg = arg = instance->struct_index;
      f->field_types = instance->field_types;
    } else {
      f->field_types = p->structs[arg].field_types;
    }
    f->def = &p->structs[arg];
    f->n = f->def->count;
    f->record = agc_new_struct(arg, f->def->count);
  }
}

/* How many variant names the "expected one of" error lists; a wider enum ends the list with "...". */
#define MAX_LISTED_VARIANTS 20

/* The variant of the enum named `text`, with *offset the payload types of the variants before it; NULL when no variant
   has that name, and *error then the error at the path of `key` ("tag", or NULL for the value itself) that lists the
   names. */
static const agc_variant_def *variant_named(agc_vm *vm, const agc_enum_def *def, const agc_string *text,
                                            size_t *offset, const char *key, agc_value *error,
                                            const decode_frame *stack, size_t depth) {
  const agc_program *p = vm->rt->program;
  *offset = 0;
  for (uint32_t k = 0; k < def->count; k++) {
    const agc_variant_def *candidate = &p->variants[def->first + k];
    if (candidate->name->bytes == text->bytes && memcmp(candidate->name->data, text->data, text->bytes) == 0)
      return candidate;
    *offset += candidate->arity;
  }
  agc_json_buffer b;
  b.cap = 64;
  b.len = 0;
  b.data = agc_alloc_atomic(b.cap);
  agc_json_put(&b, "one of ", 7);
  for (uint32_t k = 0; k < def->count && k < MAX_LISTED_VARIANTS; k++) {
    const agc_string *candidate = p->variants[def->first + k].name;
    if (k) agc_json_put(&b, ", ", 2);
    agc_json_put(&b, candidate->data, candidate->bytes);
  }
  if (def->count > MAX_LISTED_VARIANTS) agc_json_put(&b, ", ...", 5);
  agc_json_put(&b, "", 1);
  *error = key ? decode_error_in(vm, stack, depth, key, b.data) : decode_error(vm, stack, depth, b.data);
  return NULL;
}

/* The enum value of a JSON object {"tag": "Variant", "values": [...]} (docs/vm/02-reference-behavior.md §2.7): "tag"
   names a variant and "values" is an array of its payload items, which a variant with no payload may leave out. A
   variant with no payload is the shared value, left in *v with f->tagged NULL. Otherwise f is opened as an enum frame
   (f->tagged set) for the caller to push. False means a failure, and *error is the error Result; depth frames of
   stack are open, which gives its path. */
static bool decode_variant(agc_vm *vm, const agc_json *j, uint32_t index, decode_frame *f, agc_value *v,
                           agc_value *error, const decode_frame *stack, size_t depth, bool strict) {
  const agc_program *p = vm->rt->program;
  const agc_enum_def *def = &p->enums[index];
  f->tagged = NULL; /* the slot may hold a frame that closed before */
  const agc_string *const keys[] = {agc_json_ascii("tag", 3), agc_json_ascii("values", 6)};
  if (strict && unknown_key(vm, j, keys, 2, stack, depth, error)) return false;
  const agc_json_member *tag = agc_json_find(j, keys[0]);
  if (!tag) {
    *error = decode_error_in(vm, stack, depth, "tag", "required field");
    return false;
  }
  const agc_json *name = agc_as_json(vm, tag->value);
  if (name->kind != AGC_JSON_STRING) {
    *error = decode_error_in(vm, stack, depth, "tag", "String");
    return false;
  }
  size_t offset; /* the payload types of the variants before the one found */
  const agc_variant_def *found =
      variant_named(vm, def, agc_as_string(vm, name->scalar), &offset, "tag", error, stack, depth);
  if (!found) return false;
  uint32_t id = (uint32_t)(found - p->variants);
  const agc_json_member *values = agc_json_find(j, keys[1]);
  const agc_list *items = NULL;
  size_t n = 0;
  if (values) {
    const agc_json *array = agc_as_json(vm, values->value);
    if (array->kind != AGC_JSON_ARRAY) {
      *error = decode_error_in(vm, stack, depth, "values", "array");
      return false;
    }
    items = agc_as_list(vm, array->scalar);
    n = agc_list_len(items);
  } else if (found->arity) {
    *error = decode_error_in(vm, stack, depth, "values", "required field");
    return false;
  }
  if (n != found->arity) {
    char expected[48];
    snprintf(expected, sizeof expected, "array of %u items", (unsigned)found->arity);
    *error = decode_error_in(vm, stack, depth, "values", expected);
    return false;
  }
  if (!found->arity) {
    *v = agc_enum_value(found->shared);
    return true;
  }
  open_frame(vm, f, j, AGC_TYPE_ENUM, index);
  f->items = items;
  f->payload_types = def->payload_types + offset;
  f->n = found->arity;
  f->tagged = agc_new_enum(id, found->arity);
  return true;
}

agc_value agc_json_decode(agc_vm *vm, agc_value root, uint32_t root_kind, uint32_t type, bool strict) {
  const agc_program *p = vm->rt->program;
  size_t depth = 0, capacity = 16;
  decode_frame *stack = agc_alloc(agc_size_mul(capacity, sizeof(decode_frame)));
  agc_value item = root;
  uint32_t kind = root_kind, arg = type;
  for (;;) {
    agc_value v = agc_void();
    double x;
    int64_t least, greatest;
    agc_charge(vm, 1);
    if (kind == AGC_TYPE_BYTES || kind == AGC_TYPE_NIL || kind == AGC_TYPE_INT_MAP)
      return decode_error(vm, stack, depth, "a type that JSON can hold"); /* the checker keeps these out */
    const agc_json *j = kind == ABSENT_FIELD || kind == DEFAULT_FIELD ? NULL : agc_as_json(vm, item);
    if (kind == DEFAULT_FIELD) {
      v = item;
    } else if (kind == ABSENT_FIELD && arg == AGC_TYPE_OPTIONAL) {
      v = agc_optional_make(p, false, agc_void());
    } else if (kind == ABSENT_FIELD) {
      v = json_field_value(p, AGC_JSON_FIELD_ABSENT, agc_void());
    } else if (kind == AGC_TYPE_OPTIONAL && j->kind == AGC_JSON_NULL) {
      v = agc_optional_make(p, false, agc_void());
    } else if (kind == AGC_TYPE_JSON_FIELD && j->kind == AGC_JSON_NULL) {
      v = json_field_value(p, AGC_JSON_FIELD_NULL, agc_void());
    } else if (kind == AGC_TYPE_JSON_FIELD || kind == AGC_TYPE_OPTIONAL) {
      const agc_type *inner = &p->types[arg];
      const char *mismatch = nullable_mismatch(vm, j, inner);
      if (mismatch) return decode_error(vm, stack, depth, mismatch);
      stack = agc_json_grow(stack, &capacity, depth, sizeof(decode_frame));
      open_frame(vm, &stack[depth++], j, kind, arg);
      kind = inner->kind;
      arg = inner->arg;
      continue;
    } else if (kind == AGC_TYPE_INT) {
      if (j->kind != AGC_JSON_INT) return decode_error(vm, stack, depth, "signed 64-bit Int");
      v = j->scalar;
    } else if (kind == AGC_TYPE_UINT64) {
      uint64_t whole;
      if (!uint64_of(vm, j, &whole)) return decode_error(vm, stack, depth, UINT64_EXPECTED);
      v = agc_uint64(whole);
    } else if (agc_type_narrow(kind, &least, &greatest)) {
      if (!narrow_fits(j, least, greatest))
        return decode_error(vm, stack, depth, narrow_expected[kind - AGC_TYPE_INT8][0]);
      v = j->scalar;
    } else if (kind == AGC_TYPE_FLOAT) {
      if (!agc_json_to_float(vm, j, &x)) return decode_error(vm, stack, depth, "finite Float");
      v = agc_float(x);
    } else if (kind == AGC_TYPE_FLOAT32) {
      if (!agc_json_to_float32(vm, j, &x)) return decode_error(vm, stack, depth, "finite Float32");
      v = agc_float32(x);
    } else if (kind == AGC_TYPE_BOOL) {
      if (j->kind != AGC_JSON_BOOL) return decode_error(vm, stack, depth, "Bool");
      v = j->scalar;
    } else if (kind == AGC_TYPE_STRING) {
      if (j->kind != AGC_JSON_STRING) return decode_error(vm, stack, depth, "String");
      v = j->scalar;
    } else if (kind == AGC_TYPE_ENUM && p->enums[arg].nullary && j->kind == AGC_JSON_STRING) {
      /* A nullary enum is its variant name; the object form of older data reads too. */
      size_t offset;
      agc_value error;
      const agc_variant_def *found =
          variant_named(vm, &p->enums[arg], agc_as_string(vm, j->scalar), &offset, NULL, &error, stack, depth);
      if (!found) return error;
      v = agc_enum_value(found->shared);
    } else if (kind == AGC_TYPE_ENUM) {
      if (j->kind != AGC_JSON_OBJECT) return decode_error(vm, stack, depth, p->enums[arg].nullary ? "String" : "object");
      stack = agc_json_grow(stack, &capacity, depth, sizeof(decode_frame));
      agc_value error;
      if (!decode_variant(vm, j, arg, &stack[depth], &v, &error, stack, depth, strict)) return error;
      if (stack[depth].tagged) {
        depth++;
        if (!next_child(vm->rt, &stack[depth - 1], &item, &kind, &arg)) return decode_error(vm, stack, depth, "required field");
        continue;
      }
    } else {
      bool list = kind == AGC_TYPE_LIST;
      if (j->kind != (list ? AGC_JSON_ARRAY : AGC_JSON_OBJECT))
        return decode_error(vm, stack, depth, list ? "array" : "object");
      stack = agc_json_grow(stack, &capacity, depth, sizeof(decode_frame));
      decode_frame *f = &stack[depth];
      open_frame(vm, f, j, kind, arg);
      agc_value error;
      /* open_frame sets def for a struct frame, and only for one. */
      if (strict && f->kind == AGC_TYPE_STRUCT &&
          unknown_key(vm, j, (const agc_string *const *)f->def->fields, f->def->count, stack, depth, &error))
        return error;
      if (f->n) {
        depth++;
        if (!next_child(vm->rt, f, &item, &kind, &arg)) return decode_error(vm, stack, depth, "required field");
        continue;
      }
      v = frame_value(p, f);
    }
    for (;;) {
      if (!depth) return agc_result_value(true, v);
      decode_frame *top = &stack[depth - 1];
      store_child(vm, top, v);
      if (++top->next < top->n) {
        if (!next_child(vm->rt, top, &item, &kind, &arg)) return decode_error(vm, stack, depth, "required field");
        break;
      }
      v = frame_value(p, top);
      depth--;
    }
  }
}

static agc_value json_text(const char *text) {
  return agc_json_leaf(AGC_JSON_STRING, agc_string_value(agc_json_ascii(text, strlen(text))));
}

static agc_value object_of(size_t n, const char *const *keys, const agc_value *values) {
  agc_json_member *members = agc_alloc(agc_size_mul(n, sizeof(agc_json_member)));
  for (size_t i = 0; i < n; i++) {
    members[i].key = agc_json_ascii(keys[i], strlen(keys[i]));
    members[i].value = values[i];
  }
  return agc_json_object(members, n);
}

static agc_value typed(const char *name) {
  static const char *const keys[] = {"type"};
  agc_value values[] = {json_text(name)};
  return object_of(1, keys, values);
}

// A URI fragment (RFC 3986) holding a JSON pointer: `~` and `/` are escaped as the pointer asks, then every byte a
// fragment may not hold is percent-encoded, so Box[Int] is #/$defs/Box%5BInt%5D.
static bool fragment_byte(unsigned char c) {
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
  return c != 0 && strchr("-._!$&'()*+,;=:@?", c) != NULL;
}

static agc_value reference(const agc_string *name) {
  static const char hex[] = "0123456789ABCDEF";
  agc_json_buffer b;
  b.cap = agc_size_add(agc_size_mul(name->bytes, 3), 16);
  b.len = 0;
  b.data = agc_alloc_atomic(b.cap);
  agc_json_put(&b, "#/$defs/", 8);
  for (size_t i = 0; i < name->bytes; i++) {
    unsigned char c = (unsigned char)name->data[i];
    if (c == '~' || c == '/') {
      agc_json_put(&b, c == '~' ? "~0" : "~1", 2);
    } else if (fragment_byte(c)) {
      agc_json_put(&b, (const char *)&c, 1);
    } else {
      char escaped[3] = {'%', hex[c >> 4], hex[c & 15]};
      agc_json_put(&b, escaped, 3);
    }
  }
  static const char *const keys[] = {"$ref"};
  agc_value values[] = {agc_json_leaf(AGC_JSON_STRING, agc_string_value(buffer_string(&b)))};
  return object_of(1, keys, values);
}

/* The structs, enums and instances to describe in $defs are numbered together: a struct by its index, an enum by
   struct_count plus its index and an instance by struct_count plus enum_count plus its index. */
static size_t def_id(const agc_program *p, uint32_t kind, uint32_t index) {
  if (kind == AGC_TYPE_STRUCT) return index;
  if (kind == AGC_TYPE_ENUM) return (size_t)p->struct_count + index;
  return (size_t)p->struct_count + p->enum_count + index;
}

static const agc_string *linked_name(const agc_program *p, size_t id) {
  size_t enums_at = p->struct_count, instances_at = enums_at + p->enum_count;
  if (id < enums_at) return p->structs[id].json_name;
  return id < instances_at ? p->enums[id - enums_at].json_name : p->instances[id - instances_at].json_name;
}

static const agc_string *declared_name(def_names *names, const char *text, size_t len) {
  agc_value linked = agc_string_value(utf8_string(text, len)), found;
  if (agc_map_get(names->vm, names->shown, linked, &found)) return agc_as_string(names->vm, found);
  size_t prefix = agc_link_prefix(text, len);
  agc_string *name = utf8_string(text + prefix, len - prefix);
  agc_value key = agc_string_value(name);
  int64_t uses = 1;
  if (agc_map_get(names->vm, names->uses, key, &found)) uses += agc_as_int(names->vm, found);
  names->uses = agc_map_put(names->vm, names->uses, key, agc_int(uses));
  if (uses > 1) {
    char number[24];
    int n = snprintf(number, sizeof number, "-%" PRId64, uses);
    name = agc_concat(name, agc_json_ascii(number, (size_t)n));
  }
  names->shown = agc_map_put(names->vm, names->shown, linked, agc_string_value(name));
  return name;
}

/* The name in the document of a linked name, each name of an instance on its own: Box[Leaf-2] for @2::Box[@3::Leaf]. */
static agc_string *def_name(def_names *names, const agc_string *linked) {
  agc_json_buffer b;
  b.cap = agc_size_add(linked->bytes, 16);
  b.len = 0;
  b.data = agc_alloc_atomic(b.cap);
  for (size_t at = 0; at < linked->bytes;) {
    size_t end = at;
    while (end < linked->bytes && !strchr("[], ", linked->data[end])) end++;
    if (end == at) {
      agc_json_put(&b, linked->data + at++, 1);
      continue;
    }
    const agc_string *name = declared_name(names, linked->data + at, end - at);
    agc_json_put(&b, name->data, name->bytes);
    at = end;
  }
  return buffer_string(&b);
}

/* names holds the name of each type of $defs by its def_id. */
static agc_value type_schema(const agc_program *p, const agc_type *t, const agc_value *schemas,
                             agc_string *const *names) {
  int64_t least = INT64_MIN, greatest = INT64_MAX;
  if (t->kind == AGC_TYPE_INT || agc_type_narrow(t->kind, &least, &greatest)) {
    static const char *const keys[] = {"type", "minimum", "maximum"};
    agc_value values[] = {json_text("integer"), agc_json_leaf(AGC_JSON_INT, agc_int(least)),
                          agc_json_leaf(AGC_JSON_INT, agc_int(greatest))};
    return object_of(3, keys, values);
  }
  if (t->kind == AGC_TYPE_UINT64) {
    static const char *const keys[] = {"type", "minimum", "maximum"};
    agc_value values[] = {json_text("integer"), agc_json_leaf(AGC_JSON_INT, agc_int(0)),
                          agc_json_leaf(AGC_JSON_BIG, agc_string_value(agc_json_ascii("18446744073709551615", 20)))};
    return object_of(3, keys, values);
  }
  if (t->kind == AGC_TYPE_FLOAT || t->kind == AGC_TYPE_FLOAT32) return typed("number");
  if (t->kind == AGC_TYPE_BOOL) return typed("boolean");
  if (t->kind == AGC_TYPE_STRING || t->kind == AGC_TYPE_BYTES) return typed("string");
  if (t->kind == AGC_TYPE_NIL) return typed("null");
  if (t->kind == AGC_TYPE_STRUCT || t->kind == AGC_TYPE_ENUM || t->kind == AGC_TYPE_INSTANCE)
    return reference(names[def_id(p, t->kind, t->arg)]);
  if (t->kind == AGC_TYPE_JSON_FIELD || t->kind == AGC_TYPE_OPTIONAL) {
    agc_list_builder choices;
    agc_list_builder_sized(&choices, 2);
    agc_list_builder_push(&choices, schemas[t->arg]);
    agc_list_builder_push(&choices, typed("null"));
    static const char *const keys[] = {"anyOf"};
    agc_value values[] = {agc_json_array(agc_list_builder_finish(&choices))};
    return object_of(1, keys, values);
  }
  if (t->kind == AGC_TYPE_LIST) {
    static const char *const keys[] = {"type", "items"};
    agc_value values[] = {json_text("array"), schemas[t->arg]};
    return object_of(2, keys, values);
  }
  static const char *const keys[] = {"type", "additionalProperties"};
  agc_value values[] = {json_text("object"), schemas[t->arg]};
  return object_of(2, keys, values);
}

static bool required_field(const agc_program *p, uint32_t s, uint32_t k, uint32_t type) {
  uint32_t kind = p->types[type].kind;
  return kind != AGC_TYPE_JSON_FIELD && kind != AGC_TYPE_OPTIONAL && !field_default(p, s, k);
}

/* A JSON.Field or Optional field, or one with a default, is not required. With no required field the "required" key
   is left out, since draft-04 wants a non-empty list there. */
static agc_value struct_schema(const agc_program *p, const agc_struct_def *def, const uint32_t *field_types,
                               const agc_value *schemas, agc_value defs) {
  agc_json_member *properties = agc_alloc(agc_size_mul(def->count, sizeof(agc_json_member)));
  uint32_t s = (uint32_t)(def - p->structs);
  size_t needed = 0;
  for (uint32_t k = 0; k < def->count; k++) {
    properties[k].key = def->fields[k];
    properties[k].value = schemas[field_types[k]];
    if (required_field(p, s, k, field_types[k])) needed++;
  }
  const char *keys[4] = {"type", "properties"};
  agc_value values[4] = {json_text("object"), agc_json_object(properties, def->count)};
  size_t n = 2;
  if (needed) {
    agc_list_builder required;
    agc_list_builder_sized(&required, needed);
    for (uint32_t k = 0; k < def->count; k++)
      if (required_field(p, s, k, field_types[k]))
        agc_list_builder_push(&required, agc_json_leaf(AGC_JSON_STRING, agc_string_value(def->fields[k])));
    keys[n] = "required";
    values[n++] = agc_json_array(agc_list_builder_finish(&required));
  }
  if (!agc_is(defs, AGC_T_VOID)) {
    keys[n] = "$defs";
    values[n++] = defs;
  }
  return object_of(n, keys, values);
}

static void mark_type(const agc_program *p, uint32_t t, bool *needed, bool *seen, size_t *queue, size_t *count) {
  while (!needed[t]) {
    needed[t] = true;
    const agc_type *type = &p->types[t];
    if (type->kind == AGC_TYPE_STRUCT || type->kind == AGC_TYPE_ENUM || type->kind == AGC_TYPE_INSTANCE) {
      size_t id = def_id(p, type->kind, type->arg);
      if (!seen[id]) {
        seen[id] = true;
        queue[(*count)++] = id;
      }
      return;
    }
    if (agc_type_scalar(type->kind)) return;
    t = type->arg;
  }
}

static agc_value tag_schema(agc_string *name) {
  static const char *const keys[] = {"enum"};
  agc_list_builder names;
  agc_list_builder_sized(&names, 1);
  agc_list_builder_push(&names, agc_json_leaf(AGC_JSON_STRING, agc_string_value(name)));
  agc_value values[] = {agc_json_array(agc_list_builder_finish(&names))};
  return object_of(1, keys, values);
}

/* The object of one variant: "tag" is the name alone, and "values" an array of exactly the payload items
   (prefixItems is for 2020-12 validators, minItems and maxItems for all). A variant with no payload may leave "values"
   out, as the decoder accepts. */
static agc_value variant_schema(const agc_variant_def *v, const uint32_t *payload_types, const agc_value *schemas) {
  const char *keys[4] = {"type"};
  agc_value values[4] = {json_text("array")};
  size_t n = 1;
  if (v->arity) {
    agc_list_builder items;
    agc_list_builder_sized(&items, v->arity);
    for (uint32_t k = 0; k < v->arity; k++) agc_list_builder_push(&items, schemas[payload_types[k]]);
    keys[n] = "minItems";
    values[n++] = agc_json_number(v->arity);
    keys[n] = "prefixItems";
    values[n++] = agc_json_array(agc_list_builder_finish(&items));
  }
  keys[n] = "maxItems";
  values[n++] = agc_json_number(v->arity);
  static const char *const property_keys[] = {"tag", "values"};
  agc_value property_values[] = {tag_schema(v->name), object_of(n, keys, values)};
  agc_list_builder required;
  agc_list_builder_sized(&required, v->arity ? 2 : 1);
  agc_list_builder_push(&required, json_text("tag"));
  if (v->arity) agc_list_builder_push(&required, json_text("values"));
  static const char *const variant_keys[] = {"type", "properties", "required"};
  agc_value variant_values[] = {json_text("object"), object_of(2, property_keys, property_values),
                                agc_json_array(agc_list_builder_finish(&required))};
  return object_of(3, variant_keys, variant_values);
}

/* An enum as its encoder writes it: a nullary one is a string among the variant names, any other a oneOf of the tagged
   objects, one schema for each variant. */
static agc_value enum_schema(const agc_program *p, const agc_enum_def *def, const agc_value *schemas, agc_value defs) {
  if (def->nullary) {
    agc_list_builder names;
    agc_list_builder_sized(&names, def->count);
    for (uint32_t k = 0; k < def->count; k++)
      agc_list_builder_push(&names, agc_json_leaf(AGC_JSON_STRING, agc_string_value(p->variants[def->first + k].name)));
    /* No payload reaches another type, so a nullary enum never has $defs. */
    static const char *const keys[] = {"type", "enum"};
    agc_value values[] = {json_text("string"), agc_json_array(agc_list_builder_finish(&names))};
    return object_of(2, keys, values);
  }
  agc_list_builder choices;
  agc_list_builder_sized(&choices, def->count);
  const uint32_t *payload_types = def->payload_types;
  for (uint32_t k = 0; k < def->count; k++) {
    const agc_variant_def *v = &p->variants[def->first + k];
    agc_list_builder_push(&choices, variant_schema(v, payload_types, schemas));
    payload_types += v->arity;
  }
  const char *keys[2] = {"oneOf"};
  agc_value values[2] = {agc_json_array(agc_list_builder_finish(&choices))};
  size_t n = 1;
  if (!agc_is(defs, AGC_T_VOID)) {
    keys[n] = "$defs";
    values[n++] = defs;
  }
  return object_of(n, keys, values);
}

agc_value agc_json_schema(agc_vm *vm, uint32_t kind, uint32_t index) {
  const agc_program *p = vm->rt->program;
  size_t enums_at = p->struct_count, instances_at = enums_at + p->enum_count;
  size_t total = instances_at + p->instance_count;
  bool *needed = agc_alloc_atomic(p->type_count);
  memset(needed, 0, p->type_count);
  bool *seen = agc_alloc_atomic(total);
  memset(seen, 0, total);
  size_t *queue = agc_alloc_atomic(agc_size_mul(total, sizeof(size_t)));
  size_t count = 0;
  size_t current = def_id(p, kind, index);
  for (size_t head = 0;; current = queue[head++]) {
    if (current < enums_at) {
      const agc_struct_def *def = &p->structs[current];
      for (uint32_t k = 0; k < def->count; k++) mark_type(p, def->field_types[k], needed, seen, queue, &count);
    } else if (current >= instances_at) {
      const agc_instance_def *instance = &p->instances[current - instances_at];
      uint32_t fields = p->structs[instance->struct_index].count;
      for (uint32_t k = 0; k < fields; k++) mark_type(p, instance->field_types[k], needed, seen, queue, &count);
    } else {
      const agc_enum_def *def = &p->enums[current - enums_at];
      uint32_t items = 0;
      for (uint32_t k = 0; k < def->count; k++) items += p->variants[def->first + k].arity;
      for (uint32_t j = 0; j < items; j++) mark_type(p, def->payload_types[j], needed, seen, queue, &count);
    }
    if (head == count) break;
  }
  agc_string **names = agc_alloc(agc_size_mul(total, sizeof(agc_string *)));
  def_names shown = {vm, agc_new_map(), agc_new_map()};
  for (size_t i = 0; i < count; i++) names[queue[i]] = def_name(&shown, linked_name(p, queue[i]));
  agc_value *schemas = agc_alloc(agc_size_mul(p->type_count, sizeof(agc_value)));
  for (uint32_t i = 0; i < p->type_count; i++)
    if (needed[i]) schemas[i] = type_schema(p, &p->types[i], schemas, names);
  agc_value defs = agc_void();
  if (count) {
    agc_json_member *members = agc_alloc(agc_size_mul(count, sizeof(agc_json_member)));
    for (size_t i = 0; i < count; i++) {
      size_t id = queue[i];
      members[i].key = names[id];
      if (id < enums_at) {
        members[i].value = struct_schema(p, &p->structs[id], p->structs[id].field_types, schemas, agc_void());
      } else if (id >= instances_at) {
        const agc_instance_def *instance = &p->instances[id - instances_at];
        members[i].value =
            struct_schema(p, &p->structs[instance->struct_index], instance->field_types, schemas, agc_void());
      } else {
        members[i].value = enum_schema(p, &p->enums[id - enums_at], schemas, agc_void());
      }
    }
    defs = agc_json_object(members, count);
  }
  if (kind == AGC_TYPE_ENUM) return enum_schema(p, &p->enums[index], schemas, defs);
  if (kind == AGC_TYPE_INSTANCE) {
    const agc_instance_def *instance = &p->instances[index];
    return struct_schema(p, &p->structs[instance->struct_index], instance->field_types, schemas, defs);
  }
  return struct_schema(p, &p->structs[index], p->structs[index].field_types, schemas, defs);
}
