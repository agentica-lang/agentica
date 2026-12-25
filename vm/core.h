/*
 * What only the core and the driver call: VM setup and the scheduler entry
 * points, the loader, the diagnostic printers, stdin, output and the loop,
 * the opcode helpers (`agc_op_*`) and the builtin table type. Core
 * header. Design: docs/vm/15-layers.md §15.4.
 */
#ifndef AGC_CORE_H
#define AGC_CORE_H

#include "port.h"

#include <time.h>

typedef struct {
  const agc_builtin *entries;
  const size_t *count;
} agc_builtin_table;

/* What a call of a leaf or direct builtin must not change (agc_builtin.leaf and .direct), taken before the call. */
typedef struct {
  int64_t cost, stop, left;
  uint32_t frames, depth;
  bool yielded, retry;
} agc_call_rule;

typedef struct {
  agc_output *out;
  FILE *file;
  agc_memstream *mem;
  char *text;
  size_t len;
} agc_notice;

typedef enum { AGC_NOTICE_QUEUED, AGC_NOTICE_KEPT, AGC_NOTICE_FINAL } agc_notice_mode;

/* What agc_runq_stats reports: the schedulers that spin and that wait now, and the condvar signals sent for tasks. */
typedef struct {
  uint32_t spinning, idle;
  uint64_t signals;
} agc_runq_counts;

extern const agc_builtin agc_core_builtins[];
extern const size_t agc_core_builtin_count;
extern const agc_builtin agc_profile_builtins[];
extern const size_t agc_profile_builtin_count;
extern const agc_builtin agc_task_builtins[];
extern const size_t agc_task_builtin_count;
extern const agc_builtin agc_task_map_builtins[];
extern const size_t agc_task_map_builtin_count;
extern const agc_builtin agc_channel_builtins[];
extern const size_t agc_channel_builtin_count;
extern const agc_builtin agc_mutex_builtins[];
extern const size_t agc_mutex_builtin_count;
extern const agc_builtin agc_waker_builtins[];
extern const size_t agc_waker_builtin_count;
extern const agc_builtin_table agc_builtin_tables[];
extern const size_t agc_builtin_table_count;
const agc_builtin *agc_find_builtin(const uint8_t *name, size_t len, uint32_t arity);
/* True for a builtin that only a prelude function may call: its name starts with two underscores.
   The loader refuses a call of one from any other function. */
bool agc_builtin_prelude_only(const agc_builtin *b);

bool agc_load(const uint8_t *data, size_t len, agc_program **program, char *error, size_t error_size);
bool agc_load_traced(const uint8_t *data, size_t len, agc_program **program, char *error, size_t error_size,
                     const agc_trace *trace);

/* Loads the front end that the binary carries or that --front-end names: the same checks as agc_load_traced except
 * that the Agentica version in the header may differ (the file format version must still match). It is not for user
 * programs: only the driver of the single binary calls it. */
bool agc_load_front_end(const uint8_t *data, size_t len, agc_program **program, char *error, size_t error_size,
                        const agc_trace *trace);

/* Puts "root/" before every source name of a freshly loaded program that is relative and does not start with "std/"
 * (those are the embedded standard modules). A leading "./" of a joined name is dropped, not only in "./std/NAME.agc":
 * the root "r" turns "./x.agc" into "r/x.agc". No "/" is added when the root already ends in one, and an empty root
 * changes nothing. The root must be valid UTF-8 and root_chars its exact character count. Call it once, right after
 * the load and before the program runs: a second call would join the root again. It returns false, and changes no
 * name, when the bytes it would add pass SOURCE_ROOT_BUDGET (64 MiB) in loader.c. */
bool agc_program_set_source_root(agc_program *program, const char *root, size_t root_chars);

/* The global run queue (docs/vm/16-architecture.md §16.3): one FIFO of ready tasks for every scheduler. The caller
 * sets the state of a task before it pushes it. agc_runq_pop returns NULL when the queue is empty. agc_runq_remove
 * takes a task out of the middle (a cancel) and says whether it found it. A new queue is solo: its one thread takes no
 * lock and never waits. Whoever starts a second thread that touches the queue calls agc_runq_share first, before that
 * thread exists. agc_runq_push_own is the push of the task whose turn just ended, by the scheduler that pops next: it
 * wakes no other scheduler when the queue was empty. agc_runq_kick is the wake that such a push skipped, for a
 * scheduler that runs another task first. */
agc_runq *agc_runq_new(void);
void agc_runq_share(agc_runq *q);
void agc_runq_push(agc_runq *q, agc_task *t);
void agc_runq_push_own(agc_runq *q, agc_task *t);
void agc_runq_kick(agc_runq *q);
agc_task *agc_runq_pop(agc_runq *q);
bool agc_runq_remove(agc_runq *q, const agc_task *t);
/* agc_runq_wait is the pop of an idle scheduler: it blocks until a task is queued, and returns NULL once agc_runq_end
 * has been called (the run is over, also on a solo queue), when a nudge is pending (agc_runq_nudge), or, on a solo
 * queue, when it is empty. */
agc_task *agc_runq_wait(agc_runq *q);
void agc_runq_end(agc_runq *q);
/* The same wait with a deadline (an agc_clock_ms value): NULL also when the clock reaches it. */
agc_task *agc_runq_wait_until(agc_runq *q, uint64_t due_ms);
/* The spin of an idle scheduler before agc_runq_wait (docs/vm/16-architecture.md §16.9, "Wakes between schedulers"):
 * agc_runq_spin_setup allows MAX spinners at once for BUDGET_NS each (none until it is called); agc_runq_spin busy-waits
 * for a task without the lock and returns it, or NULL when none came (then the caller waits). A push skips the condvar
 * signal while a scheduler spins. *LEVEL is the caller's own count (agc_vm.spin_level), 0 at first: a spin that starts
 * while no other scheduler spins lasts BUDGET_NS times two to that level, and raises the level when it took a task and
 * lowers it when it took none, from 0 to AGC_SPIN_LEVEL_MAX. agc_runq_stats is for the tests (agc_runq_counts). */
#define AGC_SPIN_LEVEL_MAX 4u
/* The spin of an idle scheduler and of an idle compute pool thread at level 0. */
#define AGC_SPIN_BUDGET_NS UINT64_C(10000)
void agc_runq_spin_setup(agc_runq *q, uint32_t max, uint64_t budget_ns);
/* How many AGC_CPU_PAUSE take about NS nanoseconds on this machine: the spins count pauses and read no clock, which
 * can cost a system call (a machine whose clock source is not the TSC). Timed once, at the first call. */
uint64_t agc_pauses_for(uint64_t ns);
agc_task *agc_runq_spin(agc_runq *q, uint32_t *level);
/* The same spin for the one scheduler of a solo queue, for something other than a task: polls FOUND(ARG) for the
 * budget of LEVEL and says whether it came (agc_io_compute_spin). agc_runq_adapt moves a level up or down. */
bool agc_runq_spin_until(const agc_runq *q, uint32_t level, bool (*found)(void *arg), void *arg);
void agc_runq_adapt(uint32_t *level, bool up);
agc_runq_counts agc_runq_stats(agc_runq *q);
/* A nudge is work for a scheduler that is not a task: agc_runq_nudge ends one wait with NULL, agc_runq_nudged is the
 * test of a busy scheduler at its turn boundary, and agc_runq_take_nudge clears it for the one that runs the work. */
void agc_runq_nudge(agc_runq *q);
bool agc_runq_nudged(const agc_runq *q);
bool agc_runq_take_nudge(agc_runq *q);
/* The stall check of several schedulers (docs/vm/16-architecture.md §16.9, "Stall"): the queue counts the schedulers
 * that use it and those that wait in it, calls the on-idle hook when all of them wait, and answers whether all still do
 * with no work queued (agc_runq_quiet, then agc_runq_still_quiet with the epoch it gave). */
void agc_runq_add_scheduler(agc_runq *q);
void agc_runq_on_idle(agc_runq *q, void (*fn)(void *data), void *data);
bool agc_runq_quiet(agc_runq *q, uint64_t *epoch);
bool agc_runq_still_quiet(agc_runq *q, uint64_t epoch);
/* Scheduler threads, as libuv threads (vm/sync.c): an array of N ids, the start of one with its entry and argument
 * (0, or libuv's error when the system refuses), and its join or detach (a thread that is never joined: a busy compute
 * thread). agc_thread_start_failed ends the process when a thread the run needs cannot start (a low ulimit -v or
 * ulimit -u): one line on stderr, naming WHAT, libuv's ERR (0: none known) and what else FIX can do, and exit status
 * 70, as out of memory. It only writes and exits, so a signal handler may call it. */
void *agc_threads_new(size_t n);
void agc_threads_free(void *threads);
int agc_thread_start(void *threads, size_t k, void (*fn)(void *arg), void *arg);
_Noreturn void agc_thread_start_failed(const char *what, int err, const char *fix);
void agc_thread_join(void *threads, size_t k);
void agc_thread_detach(void *threads, size_t k);
/* The end of a run with several schedulers (vm/task.c): the first caller of agc_run_over records the end (the
 * caller's failure, or an end it wrote into its own record) and every caller ends the run queue and wakes the I/O
 * thread. agc_run_stall is the end of a run where every task waits and nothing can wake one. */
void agc_run_over(agc_vm *vm);
void agc_run_over_untasked(agc_vm *vm);
void agc_run_stall(agc_vm *vm);
void agc_sync_reset(agc_vm *vm);
/* Turns on the lock of the resource registry (made here if it does not exist yet); agc_share calls it. */
void agc_registry_share(agc_vm *vm);
/* Turns on the locks of the run queue, rt->sync and the two streams, and rt->shared. It runs on the thread that starts
 * the others, before the second one exists. Only the C tests call it until the scheduler threads exist. */
void agc_share(agc_vm *vm);
bool agc_task_commit_park(agc_task *t);
bool agc_task_claim(agc_task *t);
agc_task *agc_task_next(agc_vm *vm);
void agc_young_sweep(agc_vm *vm);
bool agc_task_end_turn(agc_vm *vm, agc_task *t, agc_turn_result r, bool ran);

/* The inbox of the I/O thread (docs/vm/16-architecture.md §16.4): requests from any thread, handled on the loop's
 * thread. A request is malloc'd by the poster and freed by the handler; `subject` and `arg` mean what the handler says.
 * agc_inbox_post links it under the inbox's lock and then wakes the loop (wake after publish). The handler gets every
 * request that was queued, as one list in posting order, and keeps none. */
typedef struct agc_request {
  struct agc_request *next;
  int kind;
  void *subject;
  int64_t arg;
  /* A call request (agc_io_call) runs this with `subject`. */
  void (*call)(void *data);
} agc_request;
typedef struct agc_inbox agc_inbox;
typedef void (*agc_inbox_fn)(void *owner, agc_request *list);
agc_inbox *agc_inbox_open(struct uv_loop_s *loop, agc_inbox_fn handle, void *owner);
void agc_inbox_keep(agc_inbox *in, bool keep);
bool agc_inbox_run(agc_inbox *in);
void agc_inbox_post(agc_inbox *in, agc_request *entry);
void agc_inbox_close(agc_inbox *in);
void agc_inbox_wake(agc_inbox *in);
bool agc_inbox_full(agc_inbox *in);
void agc_inbox_watch(agc_inbox *in, bool watch);

/* The compute pool (vm/compute.c, docs/vm/16-architecture.md §16.9, "Compute pool"): the work of the jobs that
 * agc_io_compute starts, on at most SIZE threads of its own, in the order it came. open, submit and close run on LOOP's
 * thread. submit gives ITEM to WORK on a pool thread and returns false when no thread exists and none can start;
 * FINISHED(ITEM) runs on LOOP's thread once the work is over. The pool keeps the loop alive while items run. close
 * drops the items no thread took, joins the idle threads and detaches a thread that still works, which ends by itself
 * after its work, and its item is never finished. submit_direct may run on any thread: its ITEM ends with ENDED(ITEM)
 * on the pool thread, under the pool's lock, unless the pool is closed by then; such items do not keep the loop
 * alive, and direct_busy says whether any is queued or running (false from submit_direct when ENDED is NULL).
 * end_direct (LOOP's thread, once no other thread submits) turns the direct items still queued or running into the
 * loop's own: they end with FINISHED and keep the loop alive, and submit_direct refuses from then on. open_external
 * makes a pool that starts no thread: the thread that calls serve is its one worker, for as long as the pool is open;
 * close does not wait for it. An item of such a pool that runs a UI toolkit's loop calls attach first, on the worker
 * (serving). Until the item returns, WAKE(CTX) says from any thread that drain has items to run, once until the next
 * drain, and quit calls QUIT(CTX), once in the pool's life; after quit no attach succeeds. A submit to such a pool is
 * followed by wake, which may call WAKE, so with no lock held that WAKE may want. drain, on the worker, runs the items
 * that wait; false when no loop is attached. attached stays true until the last hook has returned. */
typedef struct agc_compute agc_compute;
agc_compute *agc_compute_open(struct uv_loop_s *loop, uint32_t size, void (*finished)(void *item),
                              void (*ended)(void *item));
agc_compute *agc_compute_open_external(struct uv_loop_s *loop, void (*finished)(void *item),
                                       void (*ended)(void *item));
void agc_compute_serve(agc_compute *pool);
bool agc_compute_serving(const agc_compute *pool);
agc_attach_result agc_compute_attach(agc_compute *pool, void (*wake)(void *ctx), void (*quit)(void *ctx), void *ctx);
bool agc_compute_drain(agc_compute *pool);
void agc_compute_wake(agc_compute *pool);
void agc_compute_quit(agc_compute *pool);
bool agc_compute_attached(agc_compute *pool);
bool agc_compute_submit(agc_compute *pool, void (*work)(void *item), void *item);
bool agc_compute_submit_direct(agc_compute *pool, void (*work)(void *item), void *item);
void agc_compute_end_direct(agc_compute *pool);
bool agc_compute_direct_busy(agc_compute *pool);
/* For the loop's thread that spins while its calls run (agc_io_compute_spin): whether items it gave still run, whether
 * one has ended (any thread may ask), and the delivery of those that have, as the inbox's wake would. */
bool agc_compute_running(const agc_compute *pool);
bool agc_compute_ended(agc_compute *pool);
bool agc_compute_deliver(agc_compute *pool);
/* The loop's thread, around such a spin: the ends of its items skip the inbox's wake meanwhile (agc_inbox_watch). */
void agc_compute_watch(agc_compute *pool, bool watch);
/* Any thread: false once every thread of the pool has started, so no submit starts one (or inherits a signal mask). */
bool agc_compute_may_grow(const agc_compute *pool);
void agc_compute_close(agc_compute *pool);

/* The outcome of a job and its reference count (docs/vm/16-architecture.md §16.5, rules 2 to 4). The outcome starts as
 * AGC_JOB_PENDING and is set once, by the first thread that gets a CAS through (release): the winner owns the wake, a
 * loser changes nothing. A reader takes it with acquire, so it sees what the winner wrote before it. The count starts
 * at the number of holders; agc_job_unref says whether the caller dropped the last one (acq_rel, so the freeing thread
 * sees every earlier use). */
typedef enum { AGC_JOB_PENDING, AGC_JOB_DONE, AGC_JOB_EXPIRED, AGC_JOB_CANCELLED } agc_job_outcome;

static inline bool agc_job_settle(_Atomic int *outcome, agc_job_outcome value) {
  int pending = AGC_JOB_PENDING;
  return atomic_compare_exchange_strong_explicit(outcome, &pending, value, memory_order_acq_rel,
                                                 memory_order_acquire);
}

static inline agc_job_outcome agc_job_outcome_of(const _Atomic int *outcome) {
  return (agc_job_outcome)atomic_load_explicit(outcome, memory_order_acquire);
}

static inline void agc_job_ref(_Atomic int *refs) { atomic_fetch_add_explicit(refs, 1, memory_order_relaxed); }

static inline bool agc_job_unref(_Atomic int *refs) {
  return atomic_fetch_sub_explicit(refs, 1, memory_order_acq_rel) == 1;
}

void agc_vm_init(agc_vm *vm, const agc_program *program, FILE *out, FILE *err, int64_t max_steps);
void agc_vm_init_context(agc_vm *vm, agc_runtime *rt);
agc_task *agc_new_task(agc_vm *vm);
/* Pushes the frame of the function value FN on T, as the interpreter's CALL_VALUE does: its registers at WINDOW, the
   ARGC values at ARGS copied there first (none when ARGS is NULL: they are in place), then its captures, and its
   result to register RET. Fails as there on a value that does not match the call or on the depth limit. */
void agc_task_call(agc_vm *vm, agc_task *t, agc_value fn, uint32_t window, const agc_value *args, uint32_t argc,
                   uint32_t ret, uint32_t span);
void agc_task_enter(agc_vm *vm, agc_task *t, uint32_t function);
void agc_count_step(agc_vm *vm, uint32_t span);
void agc_task_remove(agc_task **head, agc_task **tail, const agc_task *t);
void agc_turn_begin(agc_vm *vm);
uint64_t agc_turn_finish(agc_vm *vm);
void agc_steps_reset(agc_vm *vm, int64_t steps);
uint64_t agc_task_steps(const agc_vm *vm);
bool agc_frame_runs(const agc_task *t, uint32_t at, const agc_stepper *stepper);
agc_turn_result agc_run_turn(agc_vm *vm);

/* Opcode helpers: the arithmetic, comparison, equality, string, list and constructor opcodes, shared by the interpreter
 * (vm/interp.c inlines them) and the JIT (docs/vm/05-values-execution-builtins.md §6.4, "Helper contract"). Values go
 * by pointer: `dst` is the result register, written only on AGC_STATUS_OK, and it may be an operand. A helper never
 * fails itself (no agc_fail, no longjmp): it returns a status, and the caller turns a status other than OK into the
 * failure with agc_op_fail, outside compiled code. The caller also keeps the step count and the turn cost: EQ, NE and
 * SAME on Strings add to the task's turn cost (agc_charge), as do CONCAT (the joined bytes) and TO_TEXT (agc_text
 * charges a compound, String or Json form itself), which the caller applies after the instruction as the
 * interpreter's apply_cost does. */
typedef enum {
  AGC_STATUS_OK = 0,
  AGC_STATUS_OVERFLOW,           /* RUNTIME-INTEGER-OVERFLOW at the instruction's span */
  AGC_STATUS_DIVISION_BY_ZERO,   /* RUNTIME-DIVISION-BY-ZERO at the instruction's span */
  AGC_STATUS_INDEX_OUT_OF_RANGE, /* RUNTIME-INDEX-OUT-OF-RANGE at the instruction's span */
  AGC_STATUS_WRONG_TAG,          /* RUNTIME-INTERNAL at span 0 (agc_wrong_tag): only hand-made bytecode */
  AGC_STATUS_KEY_NOT_FOUND,      /* RUNTIME-KEY-NOT-FOUND at the instruction's span */
  AGC_STATUS_FOREIGN_UPDATE,     /* RUNTIME-INTERNAL at span 0: a struct update of another struct (hand-made) */
  AGC_STATUS_COUNT               /* not a status: the number of them, which stays last */
} agc_status;

agc_status agc_op_add_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_sub_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_mul_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_div_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_mod_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_neg_i(agc_vm *vm, agc_value *dst, const agc_value *a);
agc_status agc_op_add_f(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_sub_f(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_mul_f(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_div_f(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_neg_f(agc_vm *vm, agc_value *dst, const agc_value *a);
agc_status agc_op_lt_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_le_i(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_lt_f(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_le_f(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_add_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_sub_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_mul_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_div_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_mod_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_lt_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_le_u(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_eq(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_ne(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_same(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_list_len(agc_vm *vm, agc_value *dst, const agc_value *list);
agc_status agc_op_list_get(agc_vm *vm, agc_value *dst, const agc_value *list, const agc_value *index);
agc_status agc_op_concat(agc_vm *vm, agc_value *dst, const agc_value *a, const agc_value *b);
agc_status agc_op_to_text(agc_vm *vm, agc_value *dst, const agc_value *v);
/* MAP_GET: a String or Bytes key charges its bytes, which the caller applies. */
agc_status agc_op_map_get(agc_vm *vm, agc_value *dst, const agc_value *map, const agc_value *key);
/* MAP and STRUCT_WITH read the window the loader checked and allocate. MAP's String or Bytes keys and STRUCT_WITH's
 * copy charge their bytes, which the caller applies. A key that cannot be hashed or a receiver that is not a struct is
 * WRONG_TAG, and a struct that is not of U's type with its declared field count is FOREIGN_UPDATE, with nothing charged
 * or written. */
agc_status agc_op_map(agc_vm *vm, agc_value *dst, const agc_value *pairs, uint32_t count);
agc_status agc_op_struct_with(agc_vm *vm, agc_value *dst, const agc_value *window, const agc_update_def *u);
/* The constructors LIST, CLOSURE (WINDOW[0] = the function value that holds the CAPTURES values at WINDOW), STRUCT and
 * ENUM (the shared value of V when it has no payload): they read the window the loader checked, allocate, charge
 * nothing and never fail, so they return no status. */
void agc_op_list(agc_vm *vm, agc_value *dst, const agc_value *items, uint32_t count);
void agc_op_closure(agc_value *window, uint32_t function, uint32_t captures);
void agc_op_struct(agc_value *dst, const agc_value *fields, uint32_t type, uint32_t count);
void agc_op_enum(agc_value *dst, const agc_value *payload, const agc_variant_def *v, uint32_t variant);
/* The failure of a helper's status, with agc_fail. `a` and `b` are the operands the helper was given:
 * AGC_STATUS_INDEX_OUT_OF_RANGE needs both (the list and the index, named in the message), AGC_STATUS_KEY_NOT_FOUND
 * needs `b` (the key), the other statuses read neither (NULL is fine). `span` is the span of the running instruction.
 * It is called on the VM's C stack, never from compiled code. */
_Noreturn void agc_op_fail(agc_vm *vm, agc_status status, const agc_value *a, const agc_value *b, uint32_t span);
/* NO_MATCH: RUNTIME-CASE-NO-MATCH at SPAN, with the debug form of VALUE. Defined after the turn loops of vm/interp.c,
   so its cold code does not move them. */
_Noreturn void agc_no_match(agc_vm *vm, agc_value value, uint32_t span);
agc_outcome agc_vm_run(agc_vm *vm);
/* The builds of AGC_LEAF_CHECK take the rule before a call of B, a leaf or direct row, and check it after: a call that
 * parked (or asked to retry), started a stepper, moved the frames or left rt->sync taken, or, with LEAF (a leaf row, or
 * a plain row that compiled code calls as one), charged turn cost, counted a step or asked to yield, stops the run with
 * a line that names B and what it did. */
agc_call_rule agc_call_rule_take(const agc_vm *vm);
void agc_call_rule_check(const agc_vm *vm, const agc_call_rule *was, const agc_builtin *b, bool leaf);

void agc_profile_start(agc_vm *vm);
void agc_profile_start_cover(agc_vm *vm);
void agc_profile_report(agc_vm *vm);

/* Line coverage (vm/cover.c, `--coverage PATH`): agc_cover_new makes a zero counter for each span of PROGRAM, and
 * agc_cover_step adds one to each of the first RAN spans of the instruction at PC of F when it is a STEP of N steps (the
 * one that just ran), from any scheduler.
 * agc_cover_lcov gives the LCOV text of the counts to EMIT, piece by piece, once the schedulers are joined: a record
 * for each source of the program's own (not std/, the prelude or a fetched package), with its functions and the lines
 * that start a span of a STEP. */
typedef void (*agc_cover_emit)(void *context, const char *text, size_t size);
agc_cover *agc_cover_new(const agc_program *program);
void agc_cover_step(agc_cover *cover, const agc_function *f, uint32_t pc, int64_t n, int64_t ran);
void agc_cover_lcov(const agc_cover *cover, const agc_program *program, agc_cover_emit emit, void *context);
const char *agc_opcode_name(uint32_t op);

/* A frame of a folded stack (vm/profile.c) is one code: its kind in the high 32 bits and an index in the low ones (a
   function, a builtin of the program's table, a Profile.measure label). CUT stands for the frames that a stack deeper
   than AGC_PROFILE_FRAMES leaves out. */
#define AGC_PROFILE_FRAMES 512
enum { AGC_PROFILE_FUNCTION, AGC_PROFILE_BUILTIN, AGC_PROFILE_LABEL, AGC_PROFILE_CUT };
#define AGC_PROFILE_CODE(kind, id) (((uint64_t)(kind) << 32) | (uint64_t)(id))
agc_step agc_profile_measure_step(agc_vm *vm, agc_stepper *self, agc_value last);
uint32_t agc_profile_measure_label(const agc_stepper *stepper);
void agc_profile_add_stack(agc_profile *profile, const uint64_t *codes, uint32_t n, uint64_t weight);

const char *agc_uv_version(void);
bool agc_io_init(void);
bool agc_io_poll(agc_vm *vm, bool wait);
/* One scheduler (N = 1), with no task to run while compute calls it gave run: spins for the end of one, and when it
 * comes delivers it and wakes its task (true). False with no call running, at once when the process may run on one
 * CPU only, or when no call ended within the spin: the caller then waits as usual. */
bool agc_io_compute_spin(agc_vm *vm);
/* Whether a compute call that the loop gave has ended and waits to be delivered (the C tests). */
bool agc_io_compute_ended(agc_vm *vm);
/* The work that the I/O role leaves for a scheduler once a second thread runs the schedulers: the end of each detached
 * job (its `done` half). A scheduler calls it when agc_runq_nudged says so, with no task current. Returns whether it ran
 * anything. At N = 1 the drain runs the job itself and the list is always empty. When a `done` half raises (agc_fail),
 * vm->task is left on the scratch task, and the failure target calls agc_io_service_reset to give the task back. */
bool agc_io_service(agc_vm *vm);
void agc_io_service_reset(agc_vm *vm);
agc_value agc_io_finish(agc_vm *vm, agc_task *t);
void agc_io_detach(agc_vm *vm, agc_task *t);
bool agc_io_share(agc_vm *vm, bool keep);
/* While ON, the drain hands each ready detached job to a scheduler (agc_io_service) instead of ending it itself.
 * agc_io_share turns it on; the end of a run with scheduler threads turns it off once they have joined. */
void agc_io_hand_off(agc_vm *vm, bool on);
/* The I/O thread of a run with several schedulers (docs/vm/16-architecture.md §16.9, "Threads"): it runs the loop and
 * the inbox until the run is over, and it ends the run on a stop signal or a stall. */
void agc_io_serve(agc_vm *vm);
/* The main pool of a run in UI mode (docs/vm/16-architecture.md §16.9, "The main thread"), which the main thread
 * serves with agc_compute_serve; NULL when it cannot be made. Call it before the thread that runs the VM starts. */
agc_compute *agc_io_open_main(agc_vm *vm);
/* The end of the run asks the loop that is attached to the main pool, if any, to return (agc_compute_quit), on a thread
 * apart, since a hook that blocks must not hold up the exit, which waits for it up to the flush limit, a second at
 * least. */
void agc_io_quit_main(agc_vm *vm);
/* Wakes the I/O thread from any thread (uv_async_send on the inbox). agc_io_wake_idle is the same, as the run queue's
 * on-idle hook (its argument is the vm). */
void agc_io_wake(agc_vm *vm);
void agc_io_wake_idle(void *vm);
/* Blocks the stop signals on the calling thread, so that only the I/O thread handles them. No-op on Windows. */
void agc_io_thread_signals(void);
bool agc_io_close(agc_vm *vm);

void agc_io_watch_stop(agc_vm *vm, int64_t driver);
int agc_io_stop_signal(void);
void agc_io_children_stopped(void);
/* The subscribed signals (docs/vm/10-io-scheduler.md §10.2.2, "Stop signals"), masks by AGC_SIGNAL_* bit. The handler
 * records a subscribed signal in a pending mask and wakes the loop; a scheduler takes the mask between turns
 * (agc_signals_deliver, vm/channel.c, true when it gave a channel a value). `set` stores the subscribed mask and keeps the loop alive while it is not 0;
 * `stop` sends a taken signal that no channel wants any more down the stop path; `end` drops every subscription at the
 * end of the run, so a later signal takes the stop path. `supported` is the mask of the signals that can be subscribed
 * to (on Windows only Winch); `ignored` holds the signals the VM started ignored (nohup); `number` is the OS number of a variant. */
void agc_io_signals_set(agc_vm *vm, unsigned mask);
bool agc_io_signals_pending(void);
unsigned agc_io_signals_take(void);
void agc_io_signals_stop(unsigned index);
void agc_io_signals_end(agc_vm *vm);
unsigned agc_io_signals_supported(void);
unsigned agc_io_signals_ignored(void);
int agc_io_signal_number(unsigned index);
bool agc_signals_deliver(agc_vm *vm);
#if !defined(_WIN32)
/* Dies by the stop signal SIG in the calling thread (default action, SIG unblocked, raise); returns only if the
   signal does not end the process. */
void agc_io_die_by(int sig);
#else
/* The Windows form of _exit (vm/stdio_windows.c): TerminateProcess of the process itself, so no atexit handler, C
   stream flush or DLL detach code runs. A compute thread may still be inside a native call and hold a lock that
   those would wait for. ExitProcess only if TerminateProcess fails. */
_Noreturn void agc_exit_now(unsigned code);
#endif
void agc_io_goodbye(agc_vm *vm);
void agc_io_flush_files(agc_vm *vm);
_Noreturn void agc_stop(agc_vm *vm, int sig);

agc_resource *agc_owned_of(agc_vm *vm, agc_value v);
void agc_hand_over(agc_resource *r, agc_task *to);
void agc_close_owned(agc_vm *vm, agc_task *t);
void agc_handle_leave(agc_vm *vm, agc_task *t);
void agc_channel_leave(agc_vm *vm, agc_task *t);
void agc_channel_mark_actor(agc_vm *vm, agc_channel *inbox);
void agc_channel_close_watched(agc_vm *vm, agc_channel *inbox);
size_t agc_channel_watch_count(const agc_channel *c);
/* Native.Mutex (vm/mutex.c): a cancelled task leaves the mutex it waits for, and an ending task gives back the
   mutexes it holds. Under rt->sync. */
void agc_mutex_leave(agc_vm *vm, agc_task *t);
void agc_mutex_release_held(agc_vm *vm, agc_task *t);
/* The loop of the run closes: a wake of a Native.Waker (vm/waker.c) that comes later does nothing. */
void agc_wakers_close(agc_vm *vm);
bool agc_channel_offer(agc_vm *vm, agc_channel *c, agc_value v);
agc_resource *agc_channel_claim(agc_vm *vm, agc_channel *c);
/* The number that an Address prints with (vm/channel.c). */
uint64_t agc_address_id(agc_vm *vm, agc_value v);
/* Runs the loop once, for at most MS milliseconds (NOWAIT when MS is zero or a job is ready), and hands the finished
   jobs to the scheduler. With ALIVE_REQUIRED a loop with nothing alive is not run and the call returns false, so the
   caller stops waiting; without it the call always waits and returns true. */
bool agc_io_run_for(agc_vm *vm, uint64_t ms, bool alive_required);
/* One wait of a scheduler that may not park, for the jobs of others to end (a print inside a callback of native code,
   vm/output.c): a loop run of at most MS milliseconds where this thread runs the loop (agc_io_here), else a sleep of a
   millisecond while the other schedulers end the jobs (agc_io_service). */
void agc_io_pause(agc_vm *vm, uint64_t ms);
uint64_t agc_clock_ms(void);
/* The OS side of a clock that costs no system call (vm/clock_posix.c, vm/clock_windows.c): Linux's coarse monotonic
   clock, which is never ahead of agc_clock_ms. It steps once a tick, but a step can come late, so it lags by up to
   about two ticks, and its lag swings by about a tick (for example, an HPET host at HZ 250: lag 1.5-6.8 ms, swing
   4.0-4.3 ms). Fills NOW_MS and TICK_MS (its resolution, rounded up); false where the system has no such clock, its
   tick is over 10 ms, or an exact read is cheap (no system call: a TSC or an arm64 counter through the vDSO), decided
   once per process. */
bool agc_coarse_clock_ms(uint64_t *now_ms, uint64_t *tick_ms);
/* The tick of the event loop's clock: agc_coarse_clock_ms's tick where it answers, as libuv's loop time is then the
   coarse clock (agc_uv_clock_getres), else 0, where it is CLOCK_MONOTONIC. */
uint64_t agc_loop_clock_tick_ms(void);
#ifdef __linux__
/* libuv's clock_getres (vm/clock_posix.c), the only libuv coupling of the clock files: it succeeds for the coarse
   clock, with 1 ms, exactly when agc_coarse_clock_ms answers, and fails for it otherwise, so libuv's loop clock is the
   coarse one exactly then. */
int agc_uv_clock_getres(clockid_t id, struct timespec *res);
#endif

/* Timers (vm/timers.c). A task that waits for a deadline marks itself PARKING (agc_task_parking), registers its other
 * waits, and calls agc_task_park_until; the deadline is an agc_clock_ms value. Each takes the lock of the heap it
 * changes; none needs rt->sync. */
/* Makes the lock of this context's heap. Called once the VM is shared, before another thread uses the context. */
void agc_timers_share(agc_vm *vm);
void agc_task_park_until(agc_vm *vm, uint64_t deadline_ms, bool retry);
/* The deadline of a wait of MS milliseconds that starts at NOW, an agc_clock_ms value. That clock is the time rounded
 * down to the millisecond, and a timer fires once the clock reaches its deadline, so NOW + MS could end the wait up to
 * 1 ms early: the deadline counts one more millisecond, so the wait never ends early and is at most 1 ms late (#1195).
 * A wait of 0 ms keeps NOW: it has no time to keep, and ends at the next turn boundary. */
static inline uint64_t agc_deadline_ms(uint64_t now, uint64_t ms) { return ms ? now + ms + 1 : now; }
/* The same, with retry, for a wait that another task usually ends soon: it reads no clock, and the deadline is
 * TIMEOUT_MS after the moment the scheduler starts the clock, at the end of its next turn or before it goes idle. */
void agc_task_park_within(agc_vm *vm, int64_t timeout_ms);
/* The length to wait for a timeout of MS milliseconds (MS >= 0): MS, or 0 in a run without a wall clock (the fuzz
 * driver). The channel, Task.await and Task.map timeouts pass through it. */
int64_t agc_timeout_length(const agc_vm *vm, int64_t ms);
void agc_timers_disarm(agc_vm *vm, agc_task *t);
/* Wakes the tasks whose deadline has passed in this scheduler's heap, after it starts the clock of a wait parked before
 * the turn that just ran. Called at the turn boundary and when the run queue is empty; true when it woke any. With no
 * timer it costs two relaxed loads. */
bool agc_timers_run(agc_vm *vm);
/* Starts the clock of the wait that agc_task_park_within left pending. Called before the scheduler sleeps. */
void agc_timers_settle(agc_vm *vm);
/* The earliest deadline of this scheduler's heap, or UINT64_MAX. */
uint64_t agc_timers_next_due(const agc_vm *vm);
/* True when a task timer of any heap is armed. */
bool agc_timers_armed(const agc_vm *vm);

void agc_input_open(agc_vm *vm, int fd, bool flush_out);
void agc_input_watch(agc_vm *vm);
void agc_input_close(agc_vm *vm);
agc_input_status agc_input_peek(agc_vm *vm, int *byte);
agc_input_status agc_input_line(agc_vm *vm, agc_string **line);
agc_input_status agc_input_all(agc_vm *vm, agc_string **text);
agc_input_status agc_input_bytes(agc_vm *vm, size_t count, const agc_bytes **out);

void agc_output_open(agc_vm *vm, agc_output *out, int fd);
void agc_output_leave(agc_vm *vm, agc_task *t);
bool agc_output_busy(agc_vm *vm);
/* The last call before the process exits: each stream with no write in flight ends its target (agc_stdio_end). */
void agc_output_end(agc_vm *vm);
void agc_output_close(agc_vm *vm);
FILE *agc_notice_begin(agc_output *out, agc_notice *n);
/* VM is the calling thread's context: it owns the stream lock and starts the write. */
void agc_notice_end(agc_vm *vm, agc_notice *n, agc_notice_mode mode);

/* The OS side of the copy that a Native.wait_* poller polls (vm/poll_posix.c, vm/poll_windows.c); loop.c owns the
   poller, the one-wait list and the order of the steps. copy_open makes COPY->fd, a descriptor the poller then owns:
   on POSIX a new open of the file of FD (agc_fd_reopen), or a duplicate when that cannot be done (a socket, a terminal
   master, an eventfd); on Windows FD is a Winsock SOCKET and the copy a duplicate socket. 0, or a libuv error. copied
   runs once uv_poll_init has made the copy non-blocking: on POSIX a duplicate gets FD's flags back; Windows cannot read
   a socket's mode, so FD stays non-blocking. close closes a descriptor that a poller owns. one_wait: whether a
   descriptor takes one wait at a time (Windows: libuv's fast poll of a socket is exclusive, and every duplicate shares
   its endpoint). */
typedef struct {
  int fd, flags;
  bool shared;
} agc_poll_copy;
int agc_poll_copy_open(int fd, agc_poll_copy *copy);
void agc_poll_copied(const agc_poll_copy *copy);
void agc_poll_close(int fd);
bool agc_poll_one_wait(void);

/* The front end names a block block@FILE:LINE:COL and a lambda lambda@FILE:LINE:COL. For such a name, the length of
   its word ("block", "lambda"), which a stack line shows and after which the name already says where it is; else 0. */
size_t agc_block_word(const char *name, size_t len);
void agc_stack_capture(const agc_vm *vm, agc_outcome *outcome);
/* Where an error built in C is made: "path:line:col" of the call that the innermost frame of the current task makes,
   skipping prelude and native frames as a stack trace does, and the frame of an extern function that is calling C
   (so an error of a native module points at the user's call), with the source name the file stores (not joined with
   --source-root). The empty String when no frame of the program runs (a detached job's done half, whose value is
   dropped; a C test). */
agc_string *agc_error_location(const agc_vm *vm);
agc_string *agc_crash_text(const agc_program *program, const agc_outcome *outcome);
void agc_print_unobserved(FILE *err, uint64_t count, const agc_string *first, agc_style style);
void agc_print_flush_timeout(FILE *err, int64_t ms, bool files, bool natives, agc_style style);
/* The warning about LIBRARY, a stored path that Native.load could not open, nor its file name in DIR. */
void agc_print_native_missing(FILE *err, const char *library, const char *dir, agc_style style);
void agc_print_flush_failed(FILE *err, const char *code, const char *message, size_t len, bool natives,
                            agc_style style);

/* vm/fuzz.c: one fuzz input, run in the interpreter or with the JIT in JIT_MODE (an agc_jit_mode of vm/jit/jit.h).
   The program's stdout goes to OUT, its stderr, the diagnostic and the end of the run to ERR (NULL: discarded).
   Returns 0 when the loader refuses the input, 1 after a run, 2 past the allocation limit, -1 without a sink. */
int agc_fuzz_one(const uint8_t *data, size_t len, int jit_mode, FILE *out, FILE *err);

/* The opcode of a file that OP starts with: OP itself, or the STEP, CONST or FIELD of a fused one. */
static inline uint32_t agc_plain_op(uint32_t op) {
  if (op < AGC_OP_COUNT || op >= AGC_FUSED_END) return op;
  if (op < AGC_FUSED_CONST_FIRST) return AGC_OP_STEP;
  return op == AGC_FUSED_FIELD_FIELD ? AGC_OP_FIELD : AGC_OP_CONST;
}

/* Whether NEXT is a FIELD that reads the value the FIELD or fused FIELD before it wrote, into the same register. */
static inline bool agc_reads_on(agc_instr field, agc_instr next) {
  return agc_plain_op(next.op) == AGC_OP_FIELD && next.a == field.a && next.b == field.a;
}

#endif
