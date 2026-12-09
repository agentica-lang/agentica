#ifndef AGC_TEST_SUPPORT_H
#define AGC_TEST_SUPPORT_H

#include "../core.h"

#include <assert.h>
#include <string.h>
#ifndef _WIN32
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <uv.h>
#endif

/* The case that AGC_TEST_RUN started last, which the deadline names when it fires. */
static const char *volatile agc_test_current_case;

/* Runs one case of a test binary under its name: `AGC_TEST_RUN(test_x(true))`. */
#define AGC_TEST_RUN(call) (agc_test_current_case = #call, (call))

/* A broken park or wake path leaves a test waiting for ever instead of failing it. The deadline ends the process with
   SIGALRM's default action, so `make vm-test` fails. Before that it writes the case that was running (AGC_TEST_RUN) to
   stderr, with write() alone, as a signal handler may. Windows has no alarm; its job has the time limit of the CI
   step. */
#ifndef _WIN32
static inline void agc_test_on_deadline(int sig) {
  static const char head[] = "deadline passed in ";
  const char *name = agc_test_current_case;
  if (name) {
    size_t n = 0;
    while (name[n]) n++;
    (void)!write(2, head, sizeof head - 1);
    (void)!write(2, name, n);
    (void)!write(2, "\n", 1);
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

static inline void agc_test_deadline(unsigned seconds) {
  signal(SIGALRM, agc_test_on_deadline);
  alarm(seconds);
}

/* Runs RUN(ARG) in a child process, which then exits 0. What the child wrote to stderr goes to TEXT (CAP bytes with
   the end), and the result is its wait status. */
static inline int agc_test_child(void (*run)(void *arg), void *arg, char *text, size_t cap) {
  int out[2];
  assert(pipe(out) == 0);
  fflush(NULL);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    dup2(out[1], 2);
    run(arg);
    _exit(0);
  }
  close(out[1]);
  size_t n = 0;
  ssize_t got;
  while (n < cap - 1 && (got = read(out[0], text + n, cap - 1 - n)) > 0) n += (size_t)got;
  text[n] = 0;
  close(out[0]);
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  return status;
}
#else
static inline void agc_test_deadline(unsigned seconds) { (void)seconds; }
#endif

/* The body of a busy wait between threads that wait for each other in turn. When they outnumber the free cores (a
   macOS ARM runner has three, shared by the C tests that `make vm-test` runs side by side), a waiter that spins through
   its time slice keeps the thread it waits for off the core, and each turn costs a slice: a test of many turns then
   meets its deadline. Giving the core away lets the other thread run at once. */
static inline void agc_test_yield(void) {
#ifndef _WIN32
  (void)sched_yield();
#else
  uv_sleep(0);
#endif
}

/* A String value of the C string S. */
static inline agc_value agc_test_str(const char *s) {
  return agc_string_value(agc_make_string(s, strlen(s), strlen(s)));
}

/* A running task with the next id of this test binary, as a scheduler would hand it to a builtin. */
static inline agc_task *agc_test_task(void) {
  static uint64_t ids;
  agc_task *t = agc_alloc(sizeof(agc_task));
  t->id = ++ids;
  t->state = AGC_TASK_RUNNING;
  return t;
}

/* The first ready task, left in the queue: it pops every task and pushes them back in order. For tests that run on
   one thread. */
static inline agc_task *agc_test_ready_head(agc_runq *q) {
  agc_task *all[64];
  size_t n = 0;
  for (agc_task *t; n < sizeof all / sizeof all[0] && (t = agc_runq_pop(q));) all[n++] = t;
  for (size_t k = 0; k < n; k++) agc_runq_push(q, all[k]);
  return n ? all[0] : NULL;
}

/* One struct S(x) and one enum E with variants v/1 and w/2, as a loaded program holds them, for tests that print
   records and enums through the runtime's program (TO_TEXT walks the defs before it formats the fields). All of the
   storage lives in the struct: point the runtime's program at program while the test runs, then restore it. */
typedef struct {
  agc_string *names[5];
  agc_string *fields[1];
  agc_struct_def structs[1];
  agc_enum_def enums[1];
  agc_variant_def variants[2];
  agc_program program;
} agc_test_shapes;

static inline void agc_test_shapes_init(agc_test_shapes *shapes) {
  shapes->names[0] = agc_make_string("S", 1, 1);
  shapes->names[1] = agc_make_string("x", 1, 1);
  shapes->names[2] = agc_make_string("E", 1, 1);
  shapes->names[3] = agc_make_string("v", 1, 1);
  shapes->names[4] = agc_make_string("w", 1, 1);
  shapes->fields[0] = shapes->names[1];
  shapes->structs[0].name = shapes->names[0];
  shapes->structs[0].count = 1;
  shapes->structs[0].fields = shapes->fields;
  shapes->structs[0].json_name = NULL;
  shapes->structs[0].field_types = NULL;
  shapes->enums[0].name = shapes->names[2];
  shapes->enums[0].first = 0;
  shapes->enums[0].count = 2;
  shapes->variants[0].name = shapes->names[3];
  shapes->variants[0].owner = 0;
  shapes->variants[0].arity = 1;
  shapes->variants[0].shared = NULL;
  shapes->variants[1].name = shapes->names[4];
  shapes->variants[1].owner = 0;
  shapes->variants[1].arity = 2;
  shapes->variants[1].shared = NULL;
  memset(&shapes->program, 0, sizeof shapes->program);
  shapes->program.json_field = UINT32_MAX;
  shapes->program.json_node = UINT32_MAX;
  shapes->program.optional = UINT32_MAX;
  shapes->program.struct_count = 1;
  shapes->program.structs = shapes->structs;
  shapes->program.enum_count = 1;
  shapes->program.enums = shapes->enums;
  shapes->program.variant_count = 2;
  shapes->program.variants = shapes->variants;
}

/* A Process.Options as the catalog lays it out (OPTION_* in vm/process.c: timeout_ms, chdir, env, out, err, pgroup, pty):
   CHDIR in its slot, a timeout of 5000 ms and the defaults elsewhere. The C tests spawn with the `.options` keys, as
   the front end does. */
static inline agc_value agc_test_process_options(agc_value chdir) {
  agc_struct *o = agc_new_struct(0, 7);
  o->fields[0] = agc_int(5000);
  o->fields[1] = chdir;
  o->fields[2] = agc_map_value(agc_new_map());
  o->fields[3] = agc_string_value(agc_make_string("", 0, 0));
  o->fields[4] = o->fields[3];
  o->fields[5] = agc_bool(false);
  o->fields[6] = agc_bool(false);
  return agc_struct_value(o);
}

#endif
