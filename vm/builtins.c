/*
 * The core builtins (IO, System, List, Map, Set, Result and Range, with a few
 * Int and String helpers), agc_find_builtin over the table of every library,
 * and the lookup of builtin structs and enum variants by name in a program.
 * Core layer. Design: docs/vm/05-values-execution-builtins.md §7.
 */
#include "core.h"

#include <string.h>

static agc_string *text_of(agc_vm *vm, agc_value v) {
  if (agc_is(v, AGC_T_NIL) || agc_is(v, AGC_T_BOOL) || agc_is(v, AGC_T_INT) || agc_is(v, AGC_T_FLOAT) ||
      agc_is(v, AGC_T_UINT64) || agc_is(v, AGC_T_FLOAT32)) {
    char text[AGC_SCALAR_TEXT];
    size_t n = agc_scalar_text(vm, v, text);
    return agc_small_string(vm, text, n, n);
  }
  return agc_text(vm, v);
}

static void write_text(agc_vm *vm, agc_output *out, agc_value v, bool newline) {
  agc_write(vm, out, agc_output_waiting(vm, out) ? NULL : text_of(vm, v), newline);
}

static agc_value builtin_puts(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  write_text(vm, &vm->rt->out, args[0], true);
  return agc_void();
}

static agc_value builtin_print(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  write_text(vm, &vm->rt->out, args[0], false);
  return agc_void();
}

static agc_value builtin_warn(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  write_text(vm, &vm->rt->err, args[0], true);
  return agc_void();
}

static agc_value builtin_inspect(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_value v = args[0];
  agc_write(vm, &vm->rt->out, agc_output_waiting(vm, &vm->rt->out) ? NULL : agc_debug(vm, v), true);
  return v;
}

static const char end_of_input[] = "IO.gets reached the end of input";

/* A cancelled task reads no input (agc_read_cancelled): the reads with no Result stop the task, which ends as cancelled
   at the end of its turn. */
static void stop_cancelled(agc_vm *vm, uint32_t span) {
  agc_value result;
  if (agc_read_cancelled(vm, &result)) agc_fail(vm, "RUNTIME-TASK-CANCELLED", "task was cancelled", span);
}

static agc_value builtin_gets(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  agc_value cancelled;
  if (agc_read_cancelled(vm, &cancelled)) return cancelled;
  agc_string *line = NULL;
  agc_input_status status = agc_input_line(vm, &line);
  if (status == AGC_INPUT_WAIT) return agc_void();
  if (status == AGC_INPUT_OK) return agc_result_value(true, agc_string_value(line));
  size_t n = sizeof end_of_input - 1;
  return agc_error_string(vm, AGC_KIND_IO_EOF, agc_make_string(end_of_input, n, n));
}

static agc_value builtin_gets_bang(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  stop_cancelled(vm, span);
  agc_string *line = NULL;
  agc_input_status status = agc_input_line(vm, &line);
  if (status == AGC_INPUT_WAIT) return agc_void();
  if (status != AGC_INPUT_OK) agc_fail(vm, "RUNTIME-END-OF-INPUT", end_of_input, span);
  return agc_string_value(line);
}

static agc_value builtin_read(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  stop_cancelled(vm, span);
  agc_string *text = NULL;
  if (agc_input_all(vm, &text) == AGC_INPUT_WAIT) return agc_void();
  return agc_string_value(text);
}

static agc_value text_error(agc_vm *vm, agc_error_kind kind, const char *text) {
  size_t n = strlen(text);
  return agc_error_string(vm, kind, agc_make_string(text, n, n));
}

/* IO.read_bytes(count): up to count bytes of stdin, as a Bytes. */
static agc_value builtin_read_bytes(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  int64_t count = agc_as_int(vm, args[0]);
  if (count < 0 || count > AGC_MAX_READ_BYTES)
    return text_error(vm, AGC_KIND_ARGUMENT, "byte count must be between 0 and 1048576");
  agc_value cancelled;
  if (agc_read_cancelled(vm, &cancelled)) return cancelled;
  const agc_bytes *bytes = NULL;
  agc_input_status status = agc_input_bytes(vm, (size_t)count, &bytes);
  if (status == AGC_INPUT_WAIT) return agc_void();
  if (status == AGC_INPUT_FAILED) return text_error(vm, AGC_KIND_IO_FAILED, "input read failed");
  return agc_result_value(true, agc_bytes_value(bytes));
}

static agc_value builtin_flush(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  agc_drain(vm);
  return agc_void();
}

static agc_value builtin_eof(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  int byte;
  agc_input_status status = agc_input_peek(vm, &byte);
  if (status == AGC_INPUT_WAIT) return agc_void();
  return agc_bool(status == AGC_INPUT_EOF);
}

static agc_value builtin_args(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  return vm->rt->args;
}

/* agc_launch_vm sets the name; a VM made another way (the fuzzers) has none and gives "". */
static agc_value builtin_program_name(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  agc_value name = vm->rt->program_name;
  return agc_is(name, AGC_T_STRING) ? name : agc_string_value(vm->rt->empty_string);
}

/* Ref.new: one atomic add, so Refs made by any scheduler thread differ, and a Ref made after another (in the order
   that tasks see) has a larger number. */
static agc_value builtin_ref_new(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  return agc_ref(atomic_fetch_add_explicit(&vm->rt->next_ref, 1, memory_order_relaxed) + 1);
}

static agc_value builtin_exit(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  int64_t code = agc_as_int(vm, args[0]);
  vm->task->leaving = true;
  agc_exit(vm, code);
}

static agc_value builtin_from_int(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_string_value(agc_text(vm, agc_int(agc_as_int(vm, args[0]))));
}

static agc_value builtin_from_float(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_string_value(agc_text(vm, agc_float(agc_as_float(vm, args[0]))));
}

static agc_value builtin_list_concat(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_list *a = agc_as_list(vm, args[0]);
  const agc_list *b = agc_as_list(vm, args[1]);
  if (agc_list_len(b) > AGC_LIST_WIDTH) agc_charge(vm, 2 * ((uint64_t)agc_list_len(a) + agc_list_len(b)));
  return agc_list_value(agc_list_concat(a, b));
}

static agc_value builtin_map_put(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_map_value(agc_map_put(vm, agc_as_map(vm, args[0]), args[1], args[2]));
}

/* In plain_leaves (vm/jit/jit.c): it must never agc_fail once its argument tags are right. */
static agc_value builtin_list_size(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int((int64_t)agc_list_len(agc_as_list(vm, args[0])));
}

/* In plain_leaves (vm/jit/jit.c): it must never agc_fail once its argument tags are right. */
static agc_value builtin_list_append(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_list_value(agc_list_append(agc_as_list(vm, args[0]), args[1]));
}

static size_t list_index(agc_vm *vm, const agc_list *l, agc_value index, uint32_t span) {
  int64_t i = agc_as_int(vm, index);
  if (i < 0 || (uint64_t)i >= agc_list_len(l))
    agc_fail(vm, "RUNTIME-INDEX-OUT-OF-RANGE", "list index is out of range", span + 2);
  return (size_t)i;
}

static agc_value builtin_list_at(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_list *a = agc_as_list(vm, args[0]);
  return agc_list_get(a, list_index(vm, a, args[1], span));
}

static agc_value builtin_list_set(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_list *a = agc_as_list(vm, args[0]);
  size_t k = list_index(vm, a, args[1], span);
  return agc_list_value(agc_list_set(a, k, args[2]));
}

static agc_value builtin_list_repeat(agc_vm *vm, agc_value *args, uint32_t span) {
  int64_t count = agc_as_int(vm, args[1]);
  if (count < 0 || count > AGC_MAX_LIST_COUNT)
    agc_fail(vm, "RUNTIME-INVALID-COUNT", "count must be between 0 and 1048576", span + 2);
  if (count == 0) return vm->rt->empty_list;
  return agc_list_value(agc_list_repeat(args[0], (size_t)count));
}

static size_t list_count(agc_vm *vm, const agc_list *l, agc_value count, uint32_t span) {
  int64_t n = agc_as_int(vm, count);
  if (n < 0) agc_fail(vm, "RUNTIME-INVALID-COUNT", "count must be nonnegative", span + 2);
  size_t len = agc_list_len(l);
  return (uint64_t)n < len ? (size_t)n : len;
}

static agc_value builtin_list_take(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_list *a = agc_as_list(vm, args[0]);
  size_t count = list_count(vm, a, args[1], span);
  if (count == 0) return vm->rt->empty_list;
  return agc_list_value(agc_list_slice(a, 0, count));
}

static agc_value builtin_list_drop(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_list *a = agc_as_list(vm, args[0]);
  size_t k = list_count(vm, a, args[1], span);
  if (k == agc_list_len(a)) return vm->rt->empty_list;
  return agc_list_value(agc_list_slice(a, k, agc_list_len(a) - k));
}

static agc_value builtin_list_reverse(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_list *a = agc_as_list(vm, args[0]);
  if (agc_list_len(a) < 2) return args[0];
  return agc_list_value(agc_list_reverse(a));
}

static agc_value builtin_list_sort(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_list *a = agc_as_list(vm, args[0]);
  return agc_sort_by_keys(vm, a, a);
}

static agc_value builtin_map_has_key(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_value value;
  return agc_bool(agc_map_get(vm, agc_as_map(vm, args[0]), args[1], &value));
}

static agc_value builtin_map_size(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int((int64_t)agc_as_map(vm, args[0])->size);
}

static agc_value map_walk(agc_vm *vm, const agc_map *m, bool values, uint32_t span) {
  if (m->size == 0) return vm->rt->empty_list;
  agc_value *keys = agc_map_keys(vm, m, span);
  agc_list_builder b;
  agc_list_builder_sized(&b, m->size);
  for (size_t k = 0; k < m->size; k++) {
    agc_value item = keys[k];
    if (values && !agc_map_get(vm, m, keys[k], &item))
      agc_fail(vm, "RUNTIME-INTERNAL", "map key list does not match its table", span);
    agc_list_builder_push(&b, item);
  }
  return agc_list_value(agc_list_builder_finish(&b));
}

static agc_value builtin_map_keys(agc_vm *vm, agc_value *args, uint32_t span) {
  return map_walk(vm, agc_as_map(vm, args[0]), false, span);
}

static agc_value builtin_map_values(agc_vm *vm, agc_value *args, uint32_t span) {
  return map_walk(vm, agc_as_map(vm, args[0]), true, span);
}

/* m.get(k): some(value), or none when the key is missing. */
static agc_value builtin_map_get_optional(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_value value;
  bool found = agc_map_get(vm, agc_as_map(vm, args[0]), args[1], &value);
  return agc_optional_value(vm, found, found ? value : agc_void(), span);
}

static agc_value builtin_map_get_default(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_value value;
  return agc_map_get(vm, agc_as_map(vm, args[0]), args[1], &value) ? value : args[2];
}

static agc_value builtin_map_delete(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_map_value(agc_map_delete(vm, agc_as_map(vm, args[0]), args[1]));
}

/* Adds x to a set. An element that is already in returns the same map, so
   Set.add of a member and Set.new of repeated items allocate nothing for it and
   the first insertion keeps its place. */
static agc_map *set_with(agc_vm *vm, const agc_map *set, agc_value x) {
  return agc_map_add_hash(vm, set, agc_key_hash(vm, x), x, agc_nil());
}

static agc_value builtin_set_new(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_map *set = agc_as_set(vm, vm->rt->empty_set);
  agc_list_cursor cursor;
  agc_value item;
  agc_list_cursor_begin(&cursor, agc_as_list(vm, args[0]), 0);
  while (agc_list_cursor_next(&cursor, &item)) set = set_with(vm, set, item);
  return agc_set_value(set);
}

static agc_value builtin_set_add(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_set_value(set_with(vm, agc_as_set(vm, args[0]), args[1]));
}

static agc_value builtin_set_delete(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_set_value(agc_map_delete(vm, agc_as_set(vm, args[0]), args[1]));
}

static agc_value builtin_set_include(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_value present;
  return agc_bool(agc_map_get(vm, agc_as_set(vm, args[0]), args[1], &present));
}

static agc_value builtin_set_size(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int((int64_t)agc_as_set(vm, args[0])->size);
}

static agc_value builtin_set_empty(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_bool(agc_as_set(vm, args[0])->size == 0);
}

static agc_value builtin_set_to_a(agc_vm *vm, agc_value *args, uint32_t span) {
  return map_walk(vm, agc_as_set(vm, args[0]), false, span);
}

/* The elements of a, then the elements of b that a lacks. A union that adds
   nothing is the first set itself. */
static agc_value builtin_set_union(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_map *a = agc_as_set(vm, args[0]), *b = agc_as_set(vm, args[1]);
  if (b->size == 0) return args[0];
  if (a->size == 0) return args[1];
  const agc_map *out = a;
  const agc_value *keys = agc_map_keys(vm, b, span);
  for (size_t k = 0; k < b->size; k++) out = set_with(vm, out, keys[k]);
  return agc_set_value((agc_map *)out);
}

/* The elements of a, in a's order, that are (intersection) or are not
   (difference) in b. A first pass only counts them, so a filter that drops
   nothing returns the first set itself without building one. The second pass
   builds the result: the kept elements are distinct, so each put adds. */
static agc_value set_filter(agc_vm *vm, agc_value *args, uint32_t span, bool in_b) {
  const agc_map *a = agc_as_set(vm, args[0]), *b = agc_as_set(vm, args[1]);
  const agc_value *keys = agc_map_keys(vm, a, span);
  agc_value present;
  size_t kept = 0;
  for (size_t k = 0; k < a->size; k++)
    if (agc_map_get(vm, b, keys[k], &present) == in_b) kept++;
  if (kept == a->size) return args[0];
  agc_map *out = agc_as_set(vm, vm->rt->empty_set);
  for (size_t k = 0; k < a->size; k++) {
    uint64_t hash = agc_key_hash(vm, keys[k]);
    if (agc_map_get_hash(vm, b, hash, keys[k], &present) == in_b)
      out = agc_map_put_hash(vm, out, hash, keys[k], agc_nil());
  }
  return agc_set_value(out);
}

static agc_value builtin_set_intersection(agc_vm *vm, agc_value *args, uint32_t span) {
  return set_filter(vm, args, span, true);
}

static agc_value builtin_set_difference(agc_vm *vm, agc_value *args, uint32_t span) {
  return set_filter(vm, args, span, false);
}

static agc_value builtin_set_subset(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_bool(agc_set_subset(vm, agc_as_set(vm, args[0]), agc_as_set(vm, args[1])));
}

/* In plain_leaves (vm/jit/jit.c): it must never agc_fail once its argument tags are right. */
static agc_value builtin_ok(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)span;
  return agc_result_value(true, args[0]);
}

static agc_value builtin_ok_void(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)args;
  (void)span;
  return agc_result_value(true, agc_void());
}

/* error(x): a String from a front end that has no Error record becomes an error of kind "error" made here, when the
   program has the struct; an Error is kept as it is (re-raised), unless its location is empty. Lowering leaves it empty
   in a prelude function, whose own position would mean nothing to the user, so it is filled here with the place of
   the user's call, which agc_error_location finds by skipping the prelude frames. */
static agc_value builtin_error(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  if (!agc_is_error(vm, args[0])) {
    agc_string *message = agc_as_string(vm, args[0]);
    if (vm->rt->error_struct == UINT32_MAX) return agc_result_value(false, args[0]);
    return agc_error_string(vm, AGC_KIND_ERROR, message);
  }
  const agc_struct *e = agc_as_struct(vm, args[0]);
  if (agc_as_string(vm, e->fields[AGC_ERROR_LOCATION])->bytes) return agc_result_value(false, args[0]);
  agc_struct *placed = agc_new_struct(e->type, e->n);
  memcpy(placed->fields, e->fields, AGC_ERROR_FIELDS * sizeof(agc_value));
  placed->fields[AGC_ERROR_LOCATION] = agc_string_value(agc_error_location(vm));
  return agc_result_value(false, agc_struct_value(placed));
}

/* e.is_a?(family) (#671): the kind is the family, or starts with the family and a dot, so "db" takes "db" and
   "db.constraint" but not "dbx". The receiver must be the program's Error record: a hostile file may call this on
   another struct, which agc_wrong_tag stops before any field is read. */
static agc_value builtin_error_is_a(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  if (!agc_is_error(vm, args[0])) agc_wrong_tag(vm);
  const agc_string *kind = agc_as_string(vm, agc_as_struct(vm, args[0])->fields[AGC_ERROR_KIND]);
  const agc_string *family = agc_as_string(vm, args[1]);
  if (family->bytes > kind->bytes || memcmp(kind->data, family->data, family->bytes) != 0) return agc_bool(false);
  return agc_bool(kind->bytes == family->bytes || kind->data[family->bytes] == '.');
}

/* In plain_leaves (vm/jit/jit.c): it must never agc_fail once its argument tags are right. */
static agc_value builtin_result_ok(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_bool(agc_as_result(vm, args[0])->ok);
}

static agc_value builtin_result_unwrap(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_result *r = agc_as_result(vm, args[0]);
  if (!r->ok) agc_fail_text(vm, "RUNTIME-UNWRAP-ERROR", agc_error_halt_text(vm, r->value), span);
  return r->value;
}

static agc_value builtin_result_unwrap_or(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_result *r = agc_as_result(vm, args[0]);
  return r->ok ? r->value : args[1];
}

static agc_value builtin_result_message(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_result *r = agc_as_result(vm, args[0]);
  if (r->ok) return agc_string_value(vm->rt->empty_string);
  return agc_string_value(agc_error_message(vm, r->value));
}

/* == and != on two lists, maps, sets, Results, Optionals, structs or enums (Value.equal and Optional.equal): the deep
   equality of Test.eq (vm/equal.c). The checker allows it only for two values of one type with equality; hand-made
   bytecode gets false for two different tags and RUNTIME-INTERNAL from agc_equal for a pair with no equality (two
   functions, two handles). Two enums (an Optional among them) of different variants, or two unit variants, are
   answered here, without the work stack of agc_equal: `x == none` is the common case. A direct row: it never parks,
   starts a stepper or moves a frame, so compiled loops call it without leaving. */
static agc_value builtin_value_equal(agc_vm *vm, agc_value *args, uint32_t span) {
  if (agc_is(args[0], AGC_T_ENUM) && agc_is(args[1], AGC_T_ENUM)) {
    const agc_enum *a = agc_as_enum(vm, args[0]);
    const agc_enum *b = agc_as_enum(vm, args[1]);
    if (a->variant != b->variant) return agc_bool(false);
    if (a->n == 0 && b->n == 0) return agc_bool(true);
  }
  return agc_bool(agc_equal(vm, args[0], args[1], span));
}

static const agc_variant_def *variant_of(agc_vm *vm, uint32_t variant, uint32_t span) {
  const agc_program *p = vm->rt->program;
  if (variant >= p->variant_count) agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: unknown enum variant", span);
  return &p->variants[variant];
}

/* Enum.name(value): the name of the variant of an enum value, without the name of the enum (`Plain` for
   `Model.Rule.Plain(x)`). The front end writes it for `value.name` and checks that the value is an enum. */
static agc_value builtin_enum_name(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_string_value(variant_of(vm, agc_as_enum(vm, args[0])->variant, span)->name);
}

static char *put(char *at, const char *data, size_t bytes) {
  memcpy(at, data, bytes);
  return at + bytes;
}

/* How many names the error of Enum.parse lists; a wider enum ends the list with "...", as the "expected one of" error of
   JSON.decode does (MAX_LISTED_VARIANTS in vm/json_typed.c). */
#define MAX_LISTED_NAMES 20

/* The error of Enum.parse: `unknown name "x" for Color; valid names: Red, Green`. Only the variants without a payload
   are names. */
static agc_value enum_parse_error(agc_vm *vm, const agc_enum_def *d, const agc_string *shown, const agc_string *text) {
  static const char head[] = "unknown name ", middle[] = " for ", tail[] = "; valid names: ", comma[] = ", ";
  static const char more[] = ", ...";
  const agc_program *p = vm->rt->program;
  const agc_variant_def *listed[MAX_LISTED_NAMES];
  size_t shown_count = 0;
  bool truncated = false;
  for (uint32_t k = d->first; k < d->first + d->count; k++) {
    if (p->variants[k].arity != 0) continue;
    if (shown_count == MAX_LISTED_NAMES) {
      truncated = true;
      break;
    }
    listed[shown_count++] = &p->variants[k];
  }
  size_t chars, form = agc_write_form(text, NULL, &chars);
  size_t fixed = sizeof head - 1 + sizeof middle - 1 + sizeof tail - 1 + (truncated ? sizeof more - 1 : 0);
  size_t bytes = agc_size_add(agc_size_add(fixed, form), shown->bytes);
  size_t total = agc_size_add(agc_size_add(fixed, chars), shown->chars);
  for (size_t k = 0; k < shown_count; k++) {
    size_t gap = k ? sizeof comma - 1 : 0;
    bytes = agc_size_add(bytes, agc_size_add(listed[k]->name->bytes, gap));
    total = agc_size_add(total, agc_size_add(listed[k]->name->chars, gap));
  }
  agc_string *message = agc_new_string(bytes, total);
  char *at = put(message->data, head, sizeof head - 1);
  at += agc_write_form(text, at, &chars);
  at = put(at, middle, sizeof middle - 1);
  at = put(at, shown->data, shown->bytes);
  at = put(at, tail, sizeof tail - 1);
  for (size_t k = 0; k < shown_count; k++) {
    if (k) at = put(at, comma, sizeof comma - 1);
    at = put(at, listed[k]->name->data, listed[k]->name->bytes);
  }
  if (truncated) put(at, more, sizeof more - 1);
  return agc_error_string(vm, AGC_KIND_ARGUMENT, message);
}

/* Enum.parse(first, shown, text): ok(the variant of that name) of the enum that variant `first` belongs to, else an
   error that lists the first MAX_LISTED_NAMES names. `shown` is the name of the enum for the message. The front end writes it for
   `Color.parse(text)`, for an enum whose variants have no payload; a variant with one is never a name here. */
static agc_value builtin_enum_parse(agc_vm *vm, agc_value *args, uint32_t span) {
  int64_t first = agc_as_int(vm, args[0]);
  const agc_string *shown = agc_as_string(vm, args[1]);
  const agc_string *text = agc_as_string(vm, args[2]);
  const agc_program *p = vm->rt->program;
  if (first < 0 || first > UINT32_MAX) agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: unknown enum variant", span);
  const agc_enum_def *d = &p->enums[variant_of(vm, (uint32_t)first, span)->owner];
  for (uint32_t k = d->first; k < d->first + d->count; k++) {
    const agc_variant_def *v = &p->variants[k];
    if (v->arity == 0 && v->shared && agc_same_string(vm, v->name, text))
      return agc_result_value(true, agc_enum_value(v->shared));
  }
  return enum_parse_error(vm, d, shown, text);
}

static bool range_size(agc_vm *vm, agc_value v, uint64_t *size) {
  int64_t first, last;
  if (!agc_range_bounds(agc_as_range(vm, v), &first, &last)) {
    *size = 0;
    return true;
  }
  uint64_t gap = (uint64_t)last - (uint64_t)first;
  if (gap >= (uint64_t)INT64_MAX) return false;
  *size = gap + 1;
  return true;
}

static agc_value builtin_range_size(agc_vm *vm, agc_value *args, uint32_t span) {
  uint64_t size;
  if (!range_size(vm, args[0], &size))
    agc_fail(vm, "RUNTIME-INTEGER-OVERFLOW", "Int result is outside the 64-bit range", span + 1);
  return agc_int((int64_t)size);
}

static agc_value builtin_range_to_a(agc_vm *vm, agc_value *args, uint32_t span) {
  uint64_t size;
  if (!range_size(vm, args[0], &size) || size > (uint64_t)AGC_MAX_LIST_COUNT)
    agc_fail(vm, "RUNTIME-INVALID-COUNT", "to_a needs a range of at most 1048576 values", span + 1);
  if (size == 0) return vm->rt->empty_list;
  agc_list_builder b;
  agc_list_builder_sized(&b, (size_t)size);
  int64_t first = agc_as_range(vm, args[0])->start;
  for (size_t k = 0; k < (size_t)size; k++) agc_list_builder_push(&b, agc_int(first + (int64_t)k));
  return agc_list_value(agc_list_builder_finish(&b));
}

static agc_value builtin_range_include(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  int64_t first, last, x = agc_as_int(vm, args[1]);
  bool more = agc_range_bounds(agc_as_range(vm, args[0]), &first, &last);
  return agc_bool(more && first <= x && x <= last);
}

static agc_value range_end(agc_vm *vm, agc_value v, bool first_end) {
  int64_t first, last;
  if (!agc_range_bounds(agc_as_range(vm, v), &first, &last))
    return text_error(vm, AGC_KIND_ARGUMENT, "the range is empty");
  return agc_result_value(true, agc_int(first_end ? first : last));
}

static agc_value builtin_range_first(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return range_end(vm, args[0], true);
}

static agc_value builtin_range_last(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return range_end(vm, args[0], false);
}

/* __fail_arg(code, index, message): the compiler prelude's way to raise a RUNTIME- error at argument `index` of the
   call the user wrote (agc_fail_argument). The code is checked here, since the file is untrusted: RUNTIME- and then
   capitals, digits and dashes only, so a crafted file cannot print another family of codes. */
static agc_value builtin_fail_arg(agc_vm *vm, agc_value *args, uint32_t span) {
  static const char prefix[] = "RUNTIME-";
  const agc_string *code = agc_as_string(vm, args[0]);
  int64_t index = agc_as_int(vm, args[1]);
  const agc_string *message = agc_as_string(vm, args[2]);
  bool valid = code->bytes > sizeof prefix - 1 && code->bytes <= 64 && memcmp(code->data, prefix, sizeof prefix - 1) == 0;
  for (size_t k = 0; valid && k < code->bytes; k++) {
    char c = code->data[k];
    valid = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
  }
  if (!valid) agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: __fail_arg needs a RUNTIME- code", span);
  char *text = agc_alloc_atomic(code->bytes + 1);
  memcpy(text, code->data, code->bytes);
  text[code->bytes] = '\0';
  agc_fail_argument(vm, text, message, index, span);
}

static agc_value builtin_gc_start(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  agc_gc_start();
  agc_charge(vm, AGC_TURN_STEPS);
  return agc_void();
}

static agc_value builtin_gc_stat(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  static const char *const fields[] = {"count", "heap_bytes", "free_bytes"};
  agc_gc_info info = {0};
  agc_gc_stats(&info);
  agc_struct *s = agc_new_struct(agc_builtin_struct(vm, "GC.Stat", fields, 3), 3);
  s->fields[0] = agc_int((int64_t)info.collections);
  s->fields[1] = agc_int((int64_t)info.heap);
  s->fields[2] = agc_int((int64_t)info.free);
  return agc_struct_value(s);
}

const agc_builtin agc_core_builtins[] = {
  {"puts", 1, builtin_puts, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"IO.print", 1, builtin_print, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"IO.warn", 1, builtin_warn, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"IO.inspect", 1, builtin_inspect, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"IO.gets", 0, builtin_gets, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, true},
  {"IO.gets!", 0, builtin_gets_bang, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, true},
  {"IO.read", 0, builtin_read, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, true},
  {"IO.read_bytes.bytes", 1, builtin_read_bytes, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, true},
  {"IO.flush", 0, builtin_flush, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"IO.eof?", 0, builtin_eof, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"System.args", 0, builtin_args, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"System.program_name", 0, builtin_program_name, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Ref.new", 0, builtin_ref_new, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"System.exit", 1, builtin_exit, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"String.from_int", 1, builtin_from_int, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"String.from_float", 1, builtin_from_float, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"List.concat", 2, builtin_list_concat, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Map.put", 3, builtin_map_put, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"List.size", 1, builtin_list_size, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"List.append", 2, builtin_list_append, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"List.at", 2, builtin_list_at, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"List.set", 3, builtin_list_set, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"List.repeat", 2, builtin_list_repeat, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"List.take", 2, builtin_list_take, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"List.drop", 2, builtin_list_drop, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"List.reverse", 1, builtin_list_reverse, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"List.sort", 1, builtin_list_sort, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Map.has_key?", 2, builtin_map_has_key, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Map.size", 1, builtin_map_size, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Map.keys", 1, builtin_map_keys, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"Map.values", 1, builtin_map_values, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"Map.get.optional", 2, builtin_map_get_optional, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Map.get", 3, builtin_map_get_default, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Map.delete", 2, builtin_map_delete, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Set.new", 1, builtin_set_new, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"Set.add", 2, builtin_set_add, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Set.delete", 2, builtin_set_delete, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Set.include?", 2, builtin_set_include, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Set.size", 1, builtin_set_size, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Set.empty?", 1, builtin_set_empty, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Set.to_a", 1, builtin_set_to_a, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"Set.union", 2, builtin_set_union, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"Set.intersection", 2, builtin_set_intersection, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"Set.difference", 2, builtin_set_difference, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"Set.subset?", 2, builtin_set_subset, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"ok", 1, builtin_ok, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"ok", 0, builtin_ok_void, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"error", 1, builtin_error, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Result.ok?", 1, builtin_result_ok, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Result.unwrap!", 1, builtin_result_unwrap, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Result.unwrap_or", 2, builtin_result_unwrap_or, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Result.message", 1, builtin_result_message, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Error.is_a?", 2, builtin_error_is_a, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Optional.equal", 2, builtin_value_equal, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Value.equal", 2, builtin_value_equal, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"List.map", 2, NULL, AGC_NATIVE_MAP, AGC_COST_NONE, false, false, false, false},
  {"List.filter", 2, NULL, AGC_NATIVE_FILTER, AGC_COST_NONE, false, false, false, false},
  {"List.reduce", 3, NULL, AGC_NATIVE_REDUCE, AGC_COST_NONE, false, false, false, false},
  {"List.each", 2, NULL, AGC_NATIVE_EACH, AGC_COST_NONE, false, false, false, false},
  {"List.any?", 2, NULL, AGC_NATIVE_ANY, AGC_COST_NONE, false, false, false, false},
  {"List.all?", 2, NULL, AGC_NATIVE_ALL, AGC_COST_NONE, false, false, false, false},
  {"List.sort_by", 2, NULL, AGC_NATIVE_SORT_BY, AGC_COST_NONE, false, false, false, false},
  {"__fail_arg", 3, builtin_fail_arg, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, true, false},
  {"Range.size", 1, builtin_range_size, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Range.to_a", 1, builtin_range_to_a, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Range.include?", 2, builtin_range_include, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Range.first", 1, builtin_range_first, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Range.last", 1, builtin_range_last, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Range.each", 2, NULL, AGC_NATIVE_RANGE_EACH, AGC_COST_NONE, false, false, false, false},
  {"Int.times", 2, NULL, AGC_NATIVE_TIMES, AGC_COST_NONE, false, false, false, false},
  {"Int.upto", 3, NULL, AGC_NATIVE_UPTO, AGC_COST_NONE, false, false, false, false},
  {"Int.downto", 3, NULL, AGC_NATIVE_DOWNTO, AGC_COST_NONE, false, false, false, false},
  {"Enum.name", 1, builtin_enum_name, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Enum.parse", 3, builtin_enum_parse, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, true, false},
  {"GC.start", 0, builtin_gc_start, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"GC.stat", 0, builtin_gc_stat, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
};

const size_t agc_core_builtin_count = sizeof agc_core_builtins / sizeof agc_core_builtins[0];

const agc_builtin *agc_find_builtin(const uint8_t *name, size_t len, uint32_t arity) {
  for (size_t t = 0; t < agc_builtin_table_count; t++) {
    for (size_t i = 0; i < *agc_builtin_tables[t].count; i++) {
      const agc_builtin *b = &agc_builtin_tables[t].entries[i];
      if (b->arity == arity && strlen(b->name) == len && memcmp(b->name, name, len) == 0) return b;
    }
  }
  return NULL;
}

bool agc_builtin_prelude_only(const agc_builtin *b) { return b->name[0] == '_' && b->name[1] == '_'; }

static uint32_t find_struct(const agc_program *p, const char *name, const char *const *fields, uint32_t count) {
  for (uint32_t k = 0; k < p->struct_count; k++) {
    const agc_struct_def *d = &p->structs[k];
    if (d->name->bytes != strlen(name) || memcmp(d->name->data, name, d->name->bytes) != 0 || d->count != count) continue;
    bool same = true;
    for (uint32_t f = 0; f < count; f++)
      same = same && d->fields[f]->bytes == strlen(fields[f]) && memcmp(d->fields[f]->data, fields[f], d->fields[f]->bytes) == 0;
    if (same) return k;
  }
  return UINT32_MAX;
}

/* Whether type index AT of P is KIND and, for a Map or an Optional, holds an item of kind ITEM (with arg ITEM_ARG
   when ITEM is AGC_TYPE_STRUCT). The loader checked every index, so the reads stay in the table. */
static bool type_is(const agc_program *p, uint32_t at, uint32_t kind, uint32_t item, uint32_t item_arg) {
  const agc_type *t = &p->types[at];
  if (t->kind != kind) return false;
  if (kind != AGC_TYPE_MAP && kind != AGC_TYPE_OPTIONAL) return true;
  const agc_type *in = &p->types[t->arg];
  return in->kind == item && (item != AGC_TYPE_STRUCT || in->arg == item_arg);
}

/* The field types of struct K are those of the builtin Error: String, String, Optional[Int], Map[String, String],
   Optional[Error] and String. The front end gives a builtin record of JSON-able fields its types (builtin_decodable,
   compiler/lower/lower_program.agc), so a struct without them is not the builtin one. */
static bool error_types(const agc_program *p, uint32_t k) {
  const uint32_t *t = p->structs[k].field_types;
  return t && type_is(p, t[AGC_ERROR_KIND], AGC_TYPE_STRING, 0, 0) &&
         type_is(p, t[AGC_ERROR_MESSAGE], AGC_TYPE_STRING, 0, 0) &&
         type_is(p, t[AGC_ERROR_CODE], AGC_TYPE_OPTIONAL, AGC_TYPE_INT, 0) &&
         type_is(p, t[AGC_ERROR_DETAILS], AGC_TYPE_MAP, AGC_TYPE_STRING, 0) &&
         type_is(p, t[AGC_ERROR_CAUSE], AGC_TYPE_OPTIONAL, AGC_TYPE_STRUCT, k) &&
         type_is(p, t[AGC_ERROR_LOCATION], AGC_TYPE_STRING, 0, 0);
}

uint32_t agc_error_struct(const agc_program *program) {
  static const char *const fields[AGC_ERROR_FIELDS] = {"kind", "message", "code", "details", "cause", "location"};
  /* code and cause are Optionals: without the enum an Error could not be built, so the program keeps String errors. */
  if (!program || program->optional == UINT32_MAX || program->optional >= program->variant_count ||
      !program->variants[program->optional].shared)
    return UINT32_MAX;
  /* The name is reserved, but a .agcb from before the reservation, or a hand-made one, may hold a struct Error of its
     own whose fields the checker typed otherwise: filling it with an Error's values would break those types. */
  uint32_t found = find_struct(program, "Error", fields, AGC_ERROR_FIELDS);
  return found != UINT32_MAX && error_types(program, found) ? found : UINT32_MAX;
}

void agc_time_structs(const agc_program *program, uint32_t *out) {
  static const char *const fields[] = {"year", "month", "day", "hour", "min", "sec", "usec", "utc_offset"};
  /* A time of day has the four clock fields, from hour. */
  static const struct {
    const char *name;
    uint32_t first, count;
  } records[AGC_TIME_RECORDS] = {
      {"Time.Date", 0, 3}, {"Time.TimeOfDay", 3, 4}, {"Time.NaiveDateTime", 0, 7}, {"Time.DateTime", 0, 8}};
  for (uint32_t k = 0; k < AGC_TIME_RECORDS; k++)
    out[k] = program ? find_struct(program, records[k].name, fields + records[k].first, records[k].count) : UINT32_MAX;
}

uint32_t agc_builtin_struct(agc_vm *vm, const char *name, const char *const *fields, uint32_t count) {
  uint32_t found = find_struct(vm->rt->program, name, fields, count);
  if (found != UINT32_MAX) return found;
  size_t size = agc_size_add(strlen(name), 48);
  char *message = agc_alloc_atomic(size);
  snprintf(message, size, "invalid bytecode: the %s struct is missing", name);
  agc_fail(vm, "RUNTIME-INTERNAL", message, 0);
}

static bool named(const agc_string *s, const char *text) { return s->bytes == strlen(text) && memcmp(s->data, text, s->bytes) == 0; }

uint32_t agc_builtin_variant(agc_vm *vm, const char *enum_name, const char *variant_name, uint32_t arity) {
  const agc_program *p = vm->rt->program;
  for (uint32_t k = 0; k < p->enum_count; k++) {
    const agc_enum_def *d = &p->enums[k];
    if (!named(d->name, enum_name)) continue;
    for (uint32_t v = d->first; v < d->first + d->count; v++)
      if (named(p->variants[v].name, variant_name) && p->variants[v].arity == arity) return v;
  }
  size_t size = agc_size_add(strlen(enum_name), 48);
  char *message = agc_alloc_atomic(size);
  snprintf(message, size, "invalid bytecode: the %s enum is missing", enum_name);
  agc_fail(vm, "RUNTIME-INTERNAL", message, 0);
}
