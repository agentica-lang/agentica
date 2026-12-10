/*
 * The builtin Test module: Test.test, Test.eq, Test.ok?, Test.error?,
 * Test.assert and Test.skip (a failed assertion or a skip records a note on
 * the test's task; a failure replaces a skip, never the other way), and
 * Test.run, which runs each test as its own task for agentica test and reports
 * over the parent channel. Service layer.
 */
#include "services.h"

#include <string.h>

typedef enum { MODE_NONE, MODE_LIST, MODE_RUN } run_mode;

typedef enum { AFTER_RECORD, AFTER_FINISH, AFTER_EXIT } after_record;

struct agc_test_run {
  run_mode mode;
  after_record after;
  agc_string *line, *record;
  agc_task *current;
  const agc_test_case *test;
};

static agc_string *lit(const char *text) {
  size_t n = strlen(text);
  return agc_make_string(text, n, n);
}

static agc_value ok_void(void) { return agc_result_value(true, agc_void()); }

/* A note and a test case outlive the turns of the task that makes them, and other tasks read them. */
static agc_string *kept(agc_vm *vm, agc_string *s) {
  return s ? agc_as_string(vm, agc_escape(agc_string_value(s))) : NULL;
}

/* The note of the running test: the first failure, or a skip until a failure comes. */
static agc_test_note *note_test(agc_vm *vm, uint32_t span, agc_string *message, agc_string *expected,
                                agc_string *actual, bool skip) {
  agc_task *test = vm->task->test;
  if (!test || test->state == AGC_TASK_DONE || (test->note && (skip || !test->note->skip))) return NULL;
  agc_test_note *n = agc_alloc(sizeof(agc_test_note));
  n->message = kept(vm, message);
  n->expected = kept(vm, expected);
  n->actual = kept(vm, actual);
  n->span = span;
  n->skip = skip;
  test->note = n;
  return n;
}

static agc_value failed(agc_vm *vm, uint32_t span, agc_string *message, agc_string *expected, agc_string *actual) {
  (void)note_test(vm, span, message, expected, actual, false);
  agc_string *text = expected ? agc_concat(lit("expected "), expected) : message;
  if (actual) text = agc_concat(agc_concat(text, lit("; actual ")), actual);
  return agc_error_string(vm, AGC_KIND_TEST_FAILED, text);
}

static agc_value builtin_test(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_test_case *c = agc_alloc(sizeof(agc_test_case));
  c->name = kept(vm, agc_as_string(vm, args[0]));
  agc_as_fn(vm, args[1]);
  c->body = agc_escape(args[1]);
  c->span = span;
  return agc_test_case_value(c);
}

static agc_value builtin_eq(agc_vm *vm, agc_value *args, uint32_t span) {
  if (agc_equal(vm, args[0], args[1], span)) return ok_void();
  return failed(vm, span, lit("values are not equal"), agc_test_text(vm, args[1]), agc_test_text(vm, args[0]));
}

static agc_value builtin_ok(agc_vm *vm, agc_value *args, uint32_t span) {
  if (agc_as_result(vm, args[0])->ok) return ok_void();
  return failed(vm, span, lit("expected ok"), NULL, agc_test_text(vm, args[0]));
}

static agc_value builtin_error(agc_vm *vm, agc_value *args, uint32_t span) {
  if (!agc_as_result(vm, args[0])->ok) return ok_void();
  return failed(vm, span, lit("expected an error"), NULL, agc_test_text(vm, args[0]));
}

static agc_value builtin_skip(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_string *reason = agc_as_string(vm, args[0]);
  /* The test is skipped when its result is this very error: it leaves the task's chunks here, so no copy is made
     of it later. */
  agc_value error = agc_escape(agc_error_string(vm, AGC_KIND_TEST_SKIPPED, agc_concat(lit("skipped: "), reason)));
  agc_test_note *n = note_test(vm, span, reason, NULL, NULL, true);
  agc_value payload = agc_as_result(vm, error)->value;
  if (n && agc_is_error(vm, payload)) n->skipped_by = agc_as_struct(vm, payload);
  return error;
}

static agc_value builtin_assert(agc_vm *vm, agc_value *args, uint32_t span) {
  if (agc_as_bool(vm, args[0])) return ok_void();
  return failed(vm, span, agc_as_string(vm, args[1]), NULL, NULL);
}

static const agc_test_case *case_at(agc_vm *vm, const agc_list *tests, size_t k) {
  return agc_as_test_case(vm, agc_list_get(tests, k));
}

static void check_names(agc_vm *vm, const agc_list *tests) {
  agc_map *seen = agc_new_map();
  agc_list_cursor cursor;
  agc_value item;
  agc_list_cursor_begin(&cursor, tests, 0);
  while (agc_list_cursor_next(&cursor, &item)) {
    const agc_test_case *c = agc_as_test_case(vm, item);
    agc_value name = agc_string_value(c->name);
    agc_value found;
    if (!c->name->bytes) agc_fail(vm, "RUNTIME-TEST-NAME", "a test name must not be empty", c->span);
    if (agc_map_get(vm, seen, name, &found))
      agc_fail_text(vm, "RUNTIME-TEST-NAME", agc_around("two tests are named ", c->name, ""), c->span);
    seen = agc_map_put(vm, seen, name, agc_bool(true));
  }
}

static bool is_text(agc_vm *vm, agc_value v, const char *text) {
  const agc_string *s = agc_as_string(vm, v);
  return s->bytes == strlen(text) && memcmp(s->data, text, s->bytes) == 0;
}

static run_mode mode_of(agc_vm *vm) {
  const agc_list *args = agc_as_list(vm, vm->rt->args);
  if (agc_list_len(args) != 2 || !is_text(vm, agc_list_get(args, 0), "--agentica-test")) return MODE_NONE;
  if (is_text(vm, agc_list_get(args, 1), "list")) return MODE_LIST;
  if (is_text(vm, agc_list_get(args, 1), "run")) return MODE_RUN;
  return MODE_NONE;
}

static agc_value json_text(agc_string *s) { return agc_json_leaf(AGC_JSON_STRING, agc_string_value(s)); }

static agc_json_member *members(size_t n) { return agc_alloc(agc_size_mul(n, sizeof(agc_json_member))); }

static agc_string *event_line(agc_vm *vm, const char *event) {
  agc_json_member *m = members(1);
  m[0] = agc_json_pair("event", json_text(lit(event)));
  return agc_json_line(vm, m, 1);
}

static agc_string *list_lines(agc_vm *vm, const agc_list *tests) {
  const agc_program *p = vm->rt->program;
  size_t n = agc_list_len(tests);
  agc_string **lines = agc_alloc(agc_size_mul(agc_size_add(n, 1), sizeof(agc_string *)));
  size_t bytes = 0, chars = 0;
  agc_list_cursor cursor;
  agc_value item;
  agc_list_cursor_begin(&cursor, tests, 0);
  for (size_t k = 0; k <= n; k++) {
    if (!agc_list_cursor_next(&cursor, &item)) {
      lines[k] = event_line(vm, "ready");
    } else {
      const agc_test_case *c = agc_as_test_case(vm, item);
      const agc_span *at = &p->spans[c->span];
      agc_json_member *m = members(4);
      m[0] = agc_json_pair("column", agc_json_number(at->start_column));
      m[1] = agc_json_pair("event", json_text(lit("test")));
      m[2] = agc_json_pair("line", agc_json_number(at->start_line));
      m[3] = agc_json_pair("name", json_text(c->name));
      lines[k] = agc_json_line(vm, m, 4);
    }
    bytes = agc_size_add(bytes, lines[k]->bytes);
    chars = agc_size_add(chars, lines[k]->chars);
  }
  agc_string *all = agc_new_string(bytes, chars);
  char *at = all->data;
  for (size_t k = 0; k <= n; k++) {
    memcpy(at, lines[k]->data, lines[k]->bytes);
    at += lines[k]->bytes;
  }
  return all;
}

static agc_string *fail_line(agc_vm *vm, const char *code, agc_string *message, uint32_t span, const agc_test_note *n,
                             const agc_stack *stack) {
  const agc_program *p = vm->rt->program;
  const agc_span *at = &p->spans[span];
  agc_json_member *m = members(10);
  size_t count = 0;
  m[count++] = agc_json_pair("code", json_text(lit(code)));
  m[count++] = agc_json_pair("event", json_text(lit("fail")));
  m[count++] = agc_json_pair("file", json_text(p->sources[at->source].name));
  m[count++] = agc_json_pair("message", json_text(message));
  m[count++] = agc_json_pair("range", agc_span_range(at));
  if (n && n->expected) m[count++] = agc_json_pair("expected", json_text(n->expected));
  if (n && n->actual) m[count++] = agc_json_pair("actual", json_text(n->actual));
  if (stack) count += agc_stack_members(p, stack, m + count);
  return agc_json_line(vm, m, count);
}

static agc_string *skip_line(agc_vm *vm, agc_string *reason) {
  agc_json_member *m = members(2);
  m[0] = agc_json_pair("event", json_text(lit("skip")));
  m[1] = agc_json_pair("reason", json_text(reason));
  return agc_json_line(vm, m, 2);
}

static uint64_t test_seed(uint64_t seed, const agc_string *name) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t k = 0; k < name->bytes; k++) {
    h ^= (uint8_t)name->data[k];
    h *= 0x100000001b3ULL;
  }
  return seed ^ h;
}

static agc_task *start_test(agc_vm *vm, const agc_test_case *c) {
  return agc_task_spawn_test(vm, c->body, c->span, test_seed(vm->rt->seed, c->name));
}

/* A test's running descendants moved to the caller when the test task
   ended; they are the caller's children spawned under this test. */
static void cancel_leftovers(agc_vm *vm, const agc_task *caller, const agc_task *test) {
  for (;;) {
    agc_task *k = caller->children;
    while (k && (k->test != test || k->cancelled)) k = k->next_sibling;
    if (!k) return;
    agc_task_cancel(vm, k);
  }
}

static agc_task *unobserved_of(const agc_vm *vm, const agc_task *test) {
  for (agc_task *t = vm->rt->crashes; t; t = t->crash_next)
    if (!t->observed && t->test == test && t != test) return t;
  return NULL;
}

static void observe_test(agc_vm *vm, const agc_task *test) {
  for (agc_task *t = vm->rt->crashes, *next; t; t = next) {
    next = t->crash_next;
    if (t->test == test) agc_task_observe(vm, t);
  }
}

/* Whether a test's error result is the very error its Test.skip returned: any other error still fails it. */
static bool skipped_by(agc_vm *vm, const agc_test_note *n, agc_value error) {
  return n->skip && agc_is_error(vm, error) && (const void *)agc_as_struct(vm, error) == n->skipped_by;
}

static agc_string *report(agc_vm *vm, agc_task *t, const agc_test_case *c) {
  cancel_leftovers(vm, vm->task, t);
  agc_task *crashed = unobserved_of(vm, t);
  agc_string *record;
  if (t->crashed) {
    record = fail_line(vm, t->crash_code, t->crash_message, t->crash_span, NULL, t->crash_stack);
  } else if (t->note && !t->note->skip) {
    record = fail_line(vm, "RUNTIME-TEST-ASSERTION", t->note->message, t->note->span, t->note, NULL);
  } else if (!agc_as_result(vm, t->result)->ok && !(t->note && skipped_by(vm, t->note, agc_as_result(vm, t->result)->value))) {
    agc_string *text = agc_error_halt_text(vm, agc_as_result(vm, t->result)->value);
    record = fail_line(vm, "RUNTIME-TEST-ERROR", text, c->span, NULL, NULL);
  } else if (t->left_children) {
    record = fail_line(vm, "RUNTIME-TEST-PENDING-TASKS", lit("the test returned while its tasks were still running"),
                       c->span, NULL, NULL);
  } else if (crashed) {
    record = fail_line(vm, "RUNTIME-TASK-CRASHED", crashed->crash, c->span, NULL, NULL);
  } else if (t->note) {
    record = skip_line(vm, t->note->message);
  } else {
    record = event_line(vm, "pass");
  }
  observe_test(vm, t);
  return record;
}

static void next_test(agc_vm *vm, agc_test_run *r, const agc_list *tests, uint32_t span) {
  int64_t index = 0;
  const agc_string *line = r->line;
  bool digits = line->bytes > 0 && (line->bytes == 1 || line->data[0] != '0');
  for (size_t k = 0; k < line->bytes; k++) digits = digits && line->data[k] >= '0' && line->data[k] <= '9';
  if (digits && agc_parse_int((const uint8_t *)line->data, line->bytes, &index) == AGC_NUMBER_OK &&
      (uint64_t)index < agc_list_len(tests)) {
    r->test = case_at(vm, tests, (size_t)index);
    r->line = NULL;
    return;
  }
  r->record = fail_line(vm, "RUNTIME-BDD-INFRA", agc_around("invalid test index ", line, ""), span, NULL, NULL);
  r->after = AFTER_EXIT;
}

static bool deliver(agc_vm *vm, agc_test_run *r) {
  if (!agc_drain(vm) || !agc_parent_send(vm, r->record)) return false;
  r->record = NULL;
  return true;
}

/* Ends the run as a return from main would: a crash nobody observed, such
   as one outside every test, makes it exit 1 with the summary line. */
static _Noreturn void finish_run(agc_vm *vm) {
  agc_flush(vm);
  agc_exit(vm, agc_report_unobserved(vm) ? 1 : 0);
}

/* Run mode is a retry builtin: each wake re-enters here and goes on from the
   state kept on the calling task. */
static agc_value builtin_run(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_list *tests = agc_as_list(vm, args[0]);
  agc_test_run *r = vm->task->test_run;
  if (!r) {
    if (vm->task != vm->rt->main) agc_fail(vm, "RUNTIME-TEST-RUN", "call Test.run from main, outside every test", span);
    check_names(vm, tests);
    run_mode mode = mode_of(vm);
    if (mode == MODE_NONE) {
      agc_string *usage = agc_output_waiting(vm, &vm->rt->err) ? NULL : lit("run this file with agentica test\n");
      if (!agc_write(vm, &vm->rt->err, usage, false)) return agc_void();
      agc_exit(vm, 2);
    }
    if (!agc_parent_open(vm))
      agc_fail(vm, "RUNTIME-TEST-RUN", "Test.run needs the parent channel that agentica test opens", span);
    r = agc_alloc(sizeof(agc_test_run));
    r->mode = mode;
    vm->task->test_run = r;
    if (mode == MODE_LIST) {
      r->record = list_lines(vm, tests);
      r->after = AFTER_FINISH;
    } else {
      /* Run mode says ready before it reads the first index: the parent starts the clock of a test after this
         record, so the start of the child VM is not in the time of the file's first test (#1276). */
      r->record = event_line(vm, "ready");
      r->after = AFTER_RECORD;
    }
  }
  for (;;) {
    if (r->record) {
      if (!deliver(vm, r)) return agc_void();
      if (r->after == AFTER_FINISH) finish_run(vm);
      if (r->after == AFTER_EXIT) agc_exit(vm, 1);
    }
    if (r->current) {
      if (agc_task_join(vm, r->current)) return agc_void();
      r->record = report(vm, r->current, r->test);
      r->current = NULL;
      continue;
    }
    if (!r->line) {
      agc_input_status status = agc_parent_line(vm, &r->line);
      if (status == AGC_INPUT_WAIT) return agc_void();
      if (status == AGC_INPUT_FAILED) {
        /* A test index cut off by the parent's end (no LF, "process: line cut off") fails here too: an infra error
           is the honest answer, and it happens only when the parent died in the middle of the line. */
        if (!agc_parent_open(vm)) agc_exit(vm, 1);
        r->record = fail_line(vm, "RUNTIME-BDD-INFRA", lit("invalid test index"), span, NULL, NULL);
        r->after = AFTER_EXIT;
        continue;
      }
      if (status != AGC_INPUT_OK) finish_run(vm);
    }
    next_test(vm, r, tests, span);
    if (!r->record) r->current = start_test(vm, r->test);
  }
}

const agc_builtin agc_test_builtins[] = {
  {"Test.test", 2, builtin_test, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Test.run", 1, builtin_run, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"Test.eq", 2, builtin_eq, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Test.ok?", 1, builtin_ok, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Test.error?", 1, builtin_error, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Test.assert", 2, builtin_assert, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Test.skip", 1, builtin_skip, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
};

const size_t agc_test_builtin_count = sizeof agc_test_builtins / sizeof agc_test_builtins[0];
