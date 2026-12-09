/*
 * vm/input.c with hand-made tasks and a pipe as stdin, one pool thread: waiting reads leave the pool free, readers
 * share the read in flight, EOF reaches each task once, a cancelled read (also of a stdin that cannot be opened again)
 * leaves later bytes in the pipe for the next reader, and the loop closes or another thread starts a read safely.
 */
#include "../core.h"
#include "io_harness.h"
#include "test_support.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)

#ifdef _WIN32
#define close _close
#define write _write
#endif

/* One call of gets on a scheduler thread: the task, and what the call gave. */
typedef struct {
  agc_task *task;
  agc_string *line;
  agc_input_status status;
} reader_call;

static agc_vm vm;
static int pipe_fds[2];

static void open_pipe(void) {
#ifdef _WIN32
  assert(_pipe(pipe_fds, 4096, _O_BINARY) == 0);
#else
  assert(pipe(pipe_fds) == 0);
#endif
}

static void put(const char *text) { assert(write(pipe_fds[1], text, (unsigned)strlen(text)) == (int)strlen(text)); }

static void fresh(void) {
  open_pipe();
  agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
  agc_input_open(&vm, pipe_fds[0], false);
}

/* One call of gets by T: OK, EOF, or WAIT with the task parked as a scheduler would leave it. */
static agc_input_status gets_as(agc_task *t, agc_string **line) {
  vm.task = t;
  t->state = AGC_TASK_RUNNING;
  if (t->parked) {
    vm.in_turn = true;
    agc_io_finish(&vm, t);
    vm.in_turn = false;
  }
  t->parking = t->retry = false;
  while (agc_runq_pop(vm.rt->runq)) {}
  agc_input_status status = agc_input_line(&vm, line);
  assert((status == AGC_INPUT_WAIT) == t->parking);
  if (t->parking) {
    assert(t->retry);
    t->parking = false;
    t->state = AGC_TASK_PARKED;
  }
  return status;
}

static void expect_line(agc_task *t, const char *text) {
  agc_string *line = NULL;
  assert(gets_as(t, &line) == AGC_INPUT_OK);
  assert(line->bytes == strlen(text) && memcmp(line->data, text, line->bytes) == 0);
}

static void pump_until_ready(agc_task *t) {
  for (int round = 0; round < 10000 && t->state == AGC_TASK_PARKED; round++) {
    (void)agc_io_poll(&vm, false);
    uv_sleep(1);
  }
  assert(t->state == AGC_TASK_READY);
}

static void pool_work(uv_work_t *req) { (void)req; }

static void pool_after(uv_work_t *req, int status) {
  assert(status == 0);
  *(bool *)req->data = true;
}

/* A file call needs the pool: with one pool thread, it runs only if no stdin read keeps that thread. */
static void expect_the_pool_free(void) {
  bool ran = false;
  uv_work_t work = {.data = &ran};
  assert(agc_io_queue_work(agc_io_uv(&vm), &work, pool_work, pool_after) == 0);
  for (int round = 0; round < 5000 && !ran; round++) {
    (void)agc_io_poll(&vm, false);
    uv_sleep(1);
  }
  assert(ran);
}

static void test_readers_share_a_read_that_leaves_the_pool_free_and_each_gets_eof_once(void) {
  fresh();
  agc_task *a = agc_test_task(), *b = agc_test_task(), *c = agc_test_task();
  agc_string *line;
  assert(gets_as(a, &line) == AGC_INPUT_WAIT);
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  assert(b->parked == NULL);
  expect_the_pool_free();
  put("one\ntwo\n");
  /* The read is a's job: its end, taken when a resumes, wakes b. */
  pump_until_ready(a);
  expect_line(a, "one");
  assert(b->state == AGC_TASK_READY);
  expect_line(b, "two");
  assert(gets_as(a, &line) == AGC_INPUT_WAIT);
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  close(pipe_fds[1]);
  pump_until_ready(a);
  assert(gets_as(a, &line) == AGC_INPUT_EOF);
  assert(b->state == AGC_TASK_READY);
  assert(gets_as(b, &line) == AGC_INPUT_EOF);
  /* A task that comes after the EOF reads again and gets its own EOF. */
  agc_input_status status = gets_as(c, &line);
  if (status == AGC_INPUT_WAIT) {
    pump_until_ready(c);
    status = gets_as(c, &line);
  }
  assert(status == AGC_INPUT_EOF);
  assert(agc_io_close(&vm));
  close(pipe_fds[0]);
}

#ifndef _WIN32
static int bytes_in_pipe(void) {
  int waiting = -1;
  assert(ioctl(pipe_fds[0], FIONREAD, &waiting) == 0);
  return waiting;
}

/* Long enough for a read left behind to take what was just written. */
static void let_the_loop_run(void) {
  for (int round = 0; round < 50; round++) {
    (void)agc_io_poll(&vm, false);
    uv_sleep(1);
  }
}

static void close_the_pipe(void) {
  close(pipe_fds[0]);
  close(pipe_fds[1]);
}

/* A builtin of stdin called by T, which runs. */
static agc_value call_io(agc_task *t, const char *name, uint32_t arity, agc_value *args) {
  const agc_builtin *builtin = agc_find_builtin((const uint8_t *)name, strlen(name), arity);
  assert(builtin);
  vm.task = t;
  t->state = AGC_TASK_RUNNING;
  return builtin->fn(&vm, args, 0);
}

static bool cancelled_error(agc_value v) {
  const agc_result *r = agc_as_result(&vm, v);
  const agc_string *s = r->ok ? NULL : agc_as_string(&vm, r->value);
  return s && s->bytes == strlen("task: cancelled") && memcmp(s->data, "task: cancelled", s->bytes) == 0;
}

/* A task cancelled while it runs takes no stdin in that last turn (#2170): IO.gets and IO.read_bytes give
   error("task: cancelled"), IO.gets! and IO.read, which have no Result, stop it with RUNTIME-TASK-CANCELLED (its end
   is then a cancel, not a crash), and the line stays for the next reader. */
static void test_a_cancelled_task_takes_no_input(void) {
  fresh();
  put("kept\n");
  agc_task *a = agc_test_task(), *b = agc_test_task();
  atomic_store(&a->cancelled, true);
  agc_value count = agc_int(4);
  assert(cancelled_error(call_io(a, "IO.gets", 0, NULL)));
  assert(cancelled_error(call_io(a, "IO.read_bytes.bytes", 1, &count)));
  const char *stops[] = {"IO.gets!", "IO.read"};
  for (size_t k = 0; k < sizeof stops / sizeof stops[0]; k++) {
    if (AGC_CATCH(vm.fail) == 0) {
      (void)call_io(a, stops[k], 0, NULL);
      assert(!"a cancelled task read stdin");
    }
    assert(strcmp(vm.outcome->code, "RUNTIME-TASK-CANCELLED") == 0);
  }
  agc_string *line;
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  pump_until_ready(b);
  expect_line(b, "kept");
  assert(agc_io_close(&vm));
  close_the_pipe();
}

/* A fresh input where A starts the read and B waits for it. */
static void two_readers_wait(agc_task **a, agc_task **b) {
  fresh();
  agc_string *line;
  *a = agc_test_task();
  *b = agc_test_task();
  assert(gets_as(*a, &line) == AGC_INPUT_WAIT);
  assert(gets_as(*b, &line) == AGC_INPUT_WAIT);
}

/* A cancelled task leaves its read: the bytes that come later stay in the pipe (for a child process, too), and a reader
   that waited for that read starts its own. */
static void test_a_cancelled_read_takes_no_byte_that_comes_later(void) {
  agc_task *a, *b;
  agc_string *line;
  two_readers_wait(&a, &b);
  agc_io_detach(&vm, a);
  pump_until_ready(b);
  put("late\n");
  let_the_loop_run();
  assert(bytes_in_pipe() == 5);
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  pump_until_ready(b);
  expect_line(b, "late");
  /* The poll starts again for a new read, and stops again for a second cancel. */
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  agc_io_detach(&vm, b);
  agc_task *c = agc_test_task();
  assert(gets_as(c, &line) == AGC_INPUT_WAIT);
  pump_until_ready(c);
  assert(gets_as(c, &line) == AGC_INPUT_WAIT);
  put("more\n");
  pump_until_ready(c);
  expect_line(c, "more");
  assert(agc_io_close(&vm));
  close_the_pipe();
}

#ifdef __linux__
/* A fresh input whose pipe has no permissions, so it cannot be opened again, where A waits in a read; false as root,
   which opens it whatever its mode and never takes that path. */
static bool locked_reader_waits(agc_task **a) {
  if (geteuid() == 0) {
    puts("skipped as root: root opens a pipe whatever its mode");
    return false;
  }
  fresh();
  assert(fchmod(pipe_fds[0], 0) == 0);
  *a = agc_test_task();
  agc_string *line;
  assert(gets_as(*a, &line) == AGC_INPUT_WAIT);
  return true;
}

/* A stdin that cannot be opened again (no permission on it, as a tty after `su`): its duplicate is polled while the pool
   stays free, a cancel stops that poll so later bytes stay in the pipe, and the next read takes them with a pool job
   once the poll says they are there. Root opens it whatever its mode, so it never takes this path. */
static void test_a_stdin_that_cannot_be_opened_again_is_polled_and_its_cancelled_read_takes_nothing(void) {
  agc_task *a;
  agc_string *line;
  if (!locked_reader_waits(&a)) return;
  assert(vm.rt->in.poll_blocking && vm.rt->in.poller);
  expect_the_pool_free();
  agc_io_detach(&vm, a);
  let_the_loop_run();
  put("late\n");
  let_the_loop_run();
  assert(bytes_in_pipe() == 5);
  agc_task *b = agc_test_task();
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  pump_until_ready(b);
  /* The poll said ready and took nothing; b's next call ends that wait and starts the pool read. */
  assert(bytes_in_pipe() == 5);
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  assert(!vm.rt->in.ready);
  pump_until_ready(b);
  expect_line(b, "late");
  assert(agc_io_close(&vm));
  close_the_pipe();
}

/* The writer closes while a read of such a stdin waits: the poll says ready (POLLHUP), and the pool read gives EOF. */
static void test_the_end_of_a_stdin_that_cannot_be_opened_again_is_eof(void) {
  agc_task *a;
  agc_string *line;
  if (!locked_reader_waits(&a)) return;
  put("tail");
  close(pipe_fds[1]);
  /* Each wait is a poll that says ready, then a pool read: of the bytes, then of the end. */
  agc_input_status status = AGC_INPUT_WAIT;
  for (int step = 0; step < 8 && status == AGC_INPUT_WAIT; step++) {
    pump_until_ready(a);
    status = gets_as(a, &line);
  }
  assert(status == AGC_INPUT_OK && line->bytes == 4 && memcmp(line->data, "tail", 4) == 0);
  status = gets_as(a, &line);
  for (int step = 0; step < 8 && status == AGC_INPUT_WAIT; step++) {
    pump_until_ready(a);
    status = gets_as(a, &line);
  }
  assert(status == AGC_INPUT_EOF);
  assert(agc_io_close(&vm));
  close(pipe_fds[0]);
}

static atomic_bool pool_held;

static void hold_the_pool(uv_work_t *req) {
  (void)req;
  while (atomic_load(&pool_held)) uv_sleep(1);
}

/* The pool read was queued while input was there, but another process took it before a pool thread ran the job: the
   job checks again, ends with no bytes, and the reader goes back to the poll, so the pool is free and a later line is
   read. */
static void test_a_pool_read_that_finds_no_input_any_more_goes_back_to_the_poll(void) {
  agc_task *a;
  agc_string *line;
  if (!locked_reader_waits(&a)) return;
  put("x\n");
  pump_until_ready(a);
  atomic_store(&pool_held, true);
  bool held_done = false;
  uv_work_t held = {.data = &held_done};
  assert(agc_io_queue_work(agc_io_uv(&vm), &held, hold_the_pool, pool_after) == 0);
  assert(gets_as(a, &line) == AGC_INPUT_WAIT);
  char taken[8];
  assert(read(pipe_fds[0], taken, sizeof taken) == 2);
  atomic_store(&pool_held, false);
  pump_until_ready(a);
  assert(gets_as(a, &line) == AGC_INPUT_WAIT);
  let_the_loop_run();
  assert(held_done && a->state == AGC_TASK_PARKED);
  expect_the_pool_free();
  put("late\n");
  agc_input_status status = AGC_INPUT_WAIT;
  for (int step = 0; step < 4 && status == AGC_INPUT_WAIT; step++) {
    pump_until_ready(a);
    status = gets_as(a, &line);
  }
  assert(status == AGC_INPUT_OK && line->bytes == 4 && memcmp(line->data, "late", 4) == 0);
  assert(agc_io_close(&vm));
  close_the_pipe();
}

/* The poll said ready, but its reader was cancelled and another process took the input: the next read waits on the
   poll again, not in a pool read that a cancel cannot stop, so a line that comes after its cancel stays too. */
static void test_a_readiness_that_nobody_took_is_checked_again(void) {
  agc_task *a;
  agc_string *line;
  if (!locked_reader_waits(&a)) return;
  put("x\n");
  pump_until_ready(a);
  agc_io_detach(&vm, a);
  let_the_loop_run();
  char taken[8];
  assert(read(pipe_fds[0], taken, sizeof taken) == 2);
  agc_task *b = agc_test_task();
  assert(gets_as(b, &line) == AGC_INPUT_WAIT);
  let_the_loop_run();
  agc_io_detach(&vm, b);
  let_the_loop_run();
  put("late\n");
  let_the_loop_run();
  assert(bytes_in_pipe() == 5);
  agc_task *c = agc_test_task();
  assert(gets_as(c, &line) == AGC_INPUT_WAIT);
  pump_until_ready(c);
  assert(gets_as(c, &line) == AGC_INPUT_WAIT);
  pump_until_ready(c);
  expect_line(c, "late");
  assert(agc_io_close(&vm));
  close_the_pipe();
}
#endif

/* The read ended (its poll callback ran) before the cancel: the cancel half has nothing to stop, and the read keeps what
   it took for the reader that waited. */
static void test_a_read_that_ended_before_the_cancel_keeps_its_bytes(void) {
  agc_task *a, *b;
  two_readers_wait(&a, &b);
  put("kept\n");
  pump_until_ready(a);
  agc_io_detach(&vm, a);
  pump_until_ready(b);
  assert(bytes_in_pipe() == 0);
  expect_line(b, "kept");
  assert(agc_io_close(&vm));
  close_the_pipe();
}
#endif

static void test_the_loop_closes_while_a_read_waits(void) {
  fresh();
  agc_task *a = agc_test_task();
  agc_string *line;
  assert(gets_as(a, &line) == AGC_INPUT_WAIT);
  for (int round = 0; round < 20; round++) (void)agc_io_poll(&vm, false);
  agc_test_settle_loop(&vm);
  /* A reader still in its read ends with this input; it touches nothing of the closed loop. */
  /* pipe_fds[0] stays open on purpose: the reader thread may still be in _read on it. */
  put("late\n");
  close(pipe_fds[1]);
}

static void gets_then_status(void *arg) {
  reader_call *c = arg;
  c->status = gets_as(c->task, &c->line);
}

/* A scheduler thread starts the read and later takes its line; the loop's thread (the test's) runs the reader's start
   and its end, which come to it as requests in the order the scheduler posted them. */
static void test_a_read_started_by_another_thread_ends_on_the_loop(void) {
  fresh();
  assert(agc_io_share(&vm, false));
  agc_input_watch(&vm);
  reader_call c = {.task = agc_test_task()};
  agc_test_on_thread(gets_then_status, &c);
  assert(c.status == AGC_INPUT_WAIT);
  put("one\n");
  pump_until_ready(c.task);
  agc_test_on_thread(gets_then_status, &c);
  assert(c.status == AGC_INPUT_OK && c.line->bytes == 3 && memcmp(c.line->data, "one", 3) == 0);
  close(pipe_fds[1]);
  agc_test_on_thread(gets_then_status, &c);
  if (c.status == AGC_INPUT_WAIT) {
    pump_until_ready(c.task);
    agc_test_on_thread(gets_then_status, &c);
  }
  assert(c.status == AGC_INPUT_EOF);
  agc_test_settle_loop(&vm);
  close(pipe_fds[0]);
}

#ifndef _WIN32
static void detach_on_thread(void *task) { agc_io_detach(&vm, task); }

/* A scheduler thread cancels the task that waits in the read: the loop's thread stops the poll when it takes the request,
   a scheduler ends the job, and the byte that comes later stays in the pipe for the next reader. */
static void test_a_read_cancelled_from_another_thread_takes_no_byte_that_comes_later(void) {
  fresh();
  assert(agc_io_share(&vm, false));
  agc_input_watch(&vm);
  reader_call first = {.task = agc_test_task()};
  agc_test_on_thread(gets_then_status, &first);
  assert(first.status == AGC_INPUT_WAIT);
  agc_test_on_thread(detach_on_thread, first.task);
  agc_test_wait_for_hand_over(&vm);
  agc_test_on_thread(agc_test_service, &vm);
  put("late\n");
  let_the_loop_run();
  assert(bytes_in_pipe() == 5);
  reader_call next = {.task = agc_test_task()};
  agc_test_on_thread(gets_then_status, &next);
  while (next.status == AGC_INPUT_WAIT) {
    pump_until_ready(next.task);
    agc_test_on_thread(gets_then_status, &next);
  }
  assert(next.status == AGC_INPUT_OK && next.line->bytes == 4 && memcmp(next.line->data, "late", 4) == 0);
  agc_test_settle_loop(&vm);
  close_the_pipe();
}
#endif

int main(void) {
#ifdef _WIN32
  _putenv("UV_THREADPOOL_SIZE=1");
#else
  setenv("UV_THREADPOOL_SIZE", "1", 1);
#endif
  agc_init();
  agc_gc_allow_threads();
  agc_io_init();
  test_readers_share_a_read_that_leaves_the_pool_free_and_each_gets_eof_once();
#ifndef _WIN32
  test_a_cancelled_task_takes_no_input();
  test_a_cancelled_read_takes_no_byte_that_comes_later();
  test_a_read_that_ended_before_the_cancel_keeps_its_bytes();
#endif
#ifdef __linux__
  test_a_stdin_that_cannot_be_opened_again_is_polled_and_its_cancelled_read_takes_nothing();
  test_a_readiness_that_nobody_took_is_checked_again();
  test_the_end_of_a_stdin_that_cannot_be_opened_again_is_eof();
  test_a_pool_read_that_finds_no_input_any_more_goes_back_to_the_poll();
#endif
  test_the_loop_closes_while_a_read_waits();
  test_a_read_started_by_another_thread_ends_on_the_loop();
#ifndef _WIN32
  test_a_read_cancelled_from_another_thread_takes_no_byte_that_comes_later();
#endif
  puts("input tests passed");
  return 0;
}
#else
int main(void) {
  puts("input tests passed");
  return 0;
}
#endif
