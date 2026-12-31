/*
 * The port between the core and the services: the runtime structs (vm, task
 * and runtime), and the calls that a service makes to park or wake a task, run
 * a job, own or close a handle, spawn a task, or charge and fail. Design:
 * docs/vm/15-layers.md §15.2 and docs/vm/14-core-invariants.md.
 */
#ifndef AGC_PORT_H
#define AGC_PORT_H

#if defined(__linux__) || defined(__APPLE__)
#include <locale.h>
#include <signal.h>
#endif
#include <stdatomic.h>
#include <stdio.h>

#include "value.h"

/* The sanitizer, TSan and GC-stress builds check after each call of a builtin marked leaf that it kept the rule of
   agc_builtin.leaf, and abort if not (vm/interp.c), and check each call of a native module (vm/native_module.c: the
   whole of its result, short or dirty, and the time of a short one); the release build trusts both. */
#if defined(AGC_NO_GC) || defined(AGC_GC_STRESS)
#define AGC_LEAF_CHECK 1
#else
#define AGC_LEAF_CHECK 0
#endif

typedef void (*agc_release_fn)(void *native);
typedef void (*agc_close_fn)(agc_vm *vm, agc_resource *r, agc_task *ender);

typedef enum { AGC_RESOURCE_NATIVE, AGC_RESOURCE_JOB } agc_resource_kind;

struct agc_resource {
  size_t slot;
  uint64_t id;
  agc_resource_kind kind;
  void *native;
  agc_release_fn release, goodbye;
  agc_value context;
  /* The task parked on this job. Atomic: the drain (I/O thread) takes it to wake the task while that task, resumed,
     may clear it in agc_io_finish (a job listed twice: done, then its timer fired before the close). */
  _Atomic(agc_task *) task;
  agc_resource *holder;
  agc_task *next_owner;
  agc_task *waiters, *waiters_tail;
  agc_task *owner, *ender;
  agc_resource *owned_prev, *owned_next;
  agc_close_fn close;
  bool closing, pool_close, keep_detached;
};

typedef void (*agc_end_fn)(agc_vm *vm, agc_task *t);

/* The System.Signal variants in catalog order (ENUMS in compiler/catalog/builtins_data.agc); bit k of a signal mask
   is variant k. The first AGC_SIGNAL_DELIVERED can be subscribed to (System.subscribe); Quit is the VM's force stop and
   Kill is never caught. Winch (a terminal resize) is no stop signal: it is only watched while subscribed. */
enum {
  AGC_SIGNAL_TERM,
  AGC_SIGNAL_INT,
  AGC_SIGNAL_HUP,
  AGC_SIGNAL_USR1,
  AGC_SIGNAL_USR2,
  AGC_SIGNAL_WINCH,
  AGC_SIGNAL_QUIT,
  AGC_SIGNAL_KILL,
  AGC_SIGNAL_COUNT,
  AGC_SIGNAL_DELIVERED = AGC_SIGNAL_QUIT
};

typedef struct agc_test_note agc_test_note;
typedef struct agc_test_run agc_test_run;
typedef struct agc_registry agc_registry;
typedef struct agc_runq agc_runq;
typedef struct agc_lock agc_lock;
#define AGC_CHANNEL_LOCKS 64
typedef struct agc_loop agc_loop;
typedef struct agc_io_job agc_io_job;
typedef struct agc_cover agc_cover;
/* A job's step on the I/O thread: after the pool work of a pool job (true keeps the job waiting on the loop, and
   agc_io_ready ends it), or, for a wait on the loop, the start of that wait, before the deadline is armed (the result
   is not used). */
typedef bool (*agc_more_fn)(void *data, agc_io_job *job);
typedef struct agc_poller agc_poller;
typedef struct agc_stdio agc_stdio;
typedef struct agc_stdin_reader agc_stdin_reader;
typedef struct agc_memstream agc_memstream;
typedef struct agc_native agc_native;

/* The halves of a blocking call. `done` owns `data`, may raise (agc_fail) and is the only half that frees it itself;
 * the job's owner count goes back before it runs, so a raise leaks nothing. `expired` must never raise: it runs
 * while the job still owns `data` (a pool work may be using it) and the owner's count is given back after it, so a
 * raise would leak the job, and at N > 1 the count cannot go back first because the I/O thread would then `drop`
 * the data under the call. Every `expired` in the tree (task, process, tcp, duplex, files, http_server, output) only
 * unlinks requests, shuts or closes handles and builds a value, and none calls agc_fail, except the compute call's
 * (vm/ffi.c), which cannot be reached and ends the run with RUNTIME-INTERNAL if it ever is. */
typedef struct {
  void (*work)(void *data);
  agc_value (*done)(agc_vm *vm, void *data, agc_value context);
  agc_value (*expired)(agc_vm *vm, void *data, agc_value context);
  void (*drop)(void *data);
  bool external;
  const char *name;
  /* Stops the wait (DEADLINE: at the job's deadline, else at a detach). It runs on the I/O thread, with the loop's own
     `vm` and without rt->sync, so it may only stop waits and handles of its own data (a socket that the data reaches
     belongs to the I/O thread), never scheduler state such as a resource, its owner's list or a task; true when the
     wait is stopped and the job can be dropped. */
  bool (*cancel)(agc_vm *vm, void *data, agc_value context, bool deadline);
  /* The halves change state that several schedulers reach: the interpreter runs them with rt->sync held (run_half in
     vm/loop.c). A kind whose halves only build a value from its own data leaves it false. */
  bool locked;
  /* Stops the wait of the job on the I/O thread when its timer fires, before the outcome says EXPIRED, so that
     `expired` (on a scheduler) never runs beside a callback of that wait. The same rule as `cancel` holds for what it
     may touch. NULL when the wait needs no stop. */
  void (*pause)(void *data);
} agc_io_kind;

/* Compiled code writes these fields by their offsets (agc_emit_call in vm/jit/emit_x64.c, which asserts them). */
typedef struct {
  uint32_t function, pc, base, ret;
  bool tail;
  agc_native *native;
} agc_frame;

/* The frames of a task below a callback of native code that runs now (agc_task_run_nested), which stack traces read
   after the callback's own: FRAMES[0..COUNT) of the outer stack, then the segment below them. Each one lives on the C
   stack of its nested run. */
typedef struct agc_frame_segment {
  const agc_frame *frames;
  uint32_t count;
  const struct agc_frame_segment *below;
} agc_frame_segment;

/* The stack of one level of callbacks of a task, kept for the next callback of that level (vm/interp.c). */
typedef struct agc_nested_stack agc_nested_stack;

/* What a stepper asks for next. CALL calls `fn` with `value` (CALL2 with `value` and `second`, CALL0 with no
   argument); a Void `fn` means the builtin's last argument, its block. WAIT parks on the job the step started. YIELD
   ends the turn between two items of work, so the task can be switched out; a step returns it only when agc_step_turn
   said the turn is over. END finishes the call with `value`. */
typedef enum { AGC_STEP_CALL, AGC_STEP_CALL2, AGC_STEP_WAIT, AGC_STEP_YIELD, AGC_STEP_END, AGC_STEP_CALL0 } agc_step_kind;

typedef struct {
  agc_step_kind kind;
  agc_value value;
  agc_value second;
  agc_value fn;
} agc_step;

typedef struct agc_stepper agc_stepper;

typedef agc_step (*agc_step_fn)(agc_vm *vm, agc_stepper *self, agc_value last);

/* Both flags are false in a zeroed state, the default. `unlocked`: the step touches only state its task owns (and
   immutable values), so the interpreter runs it without rt->sync. Such a step touches waiter, task or channel lists,
   the registry or the loop only inside a section it locks itself (agc_sync_take ... agc_sync_drop), parks only from
   inside such a section, and returns with the lock dropped; it returns AGC_STEP_WAIT only after such a park (the
   Lazy terminals over a file or a channel, vm/lazy.c). `no_block`: the builtin's last argument
   is not a block; every call the step makes names its `fn`. Otherwise the last argument must be a function value.
   `escaped`: set by the interpreter when a callback of this step returns through a failed TRY_STEP (a `try` in the
   block of a Lazy method), so the `last` it gets is an error Result that ends the run, not the block's value. Only
   the Lazy terminals read it, and they clear it. `lazy`: this step is a Lazy terminal, set by vm/lazy.c; a failed
   TRY_STEP whose frame below is any other native frame is RUNTIME-INTERNAL. `evac`: hands every value the state
   holds to an evacuation of its task (agc_evac_value, vm/nursery.c) and points again what it derived from one (the
   bytes of a text); agc_stepper_holds_none is the hook of a state without values. agc_task_stepper refuses a stepper
   without one. */
struct agc_stepper {
  agc_step_fn step;
  void (*evac)(agc_evac *e, agc_stepper *self);
  bool unlocked;
  bool no_block;
  bool escaped;
  bool lazy;
};

typedef struct {
  agc_channel *channel;
  agc_value value;
  uint64_t seq;
  bool sending, reserved;
} agc_channel_wait;

typedef enum { AGC_DONE, AGC_FAILED, AGC_EXITED } agc_outcome_kind;

typedef enum { AGC_STYLE_PLAIN, AGC_STYLE_AI, AGC_STYLE_JSON } agc_style;

#define AGC_STACK_HEAD 15
#define AGC_STACK_TAIL 5

typedef struct {
  uint32_t function, span, repeat;
  bool tail;
} agc_stack_line;

typedef struct {
  bool shown, spawned;
  uint32_t count, head, spawn_span;
  uint64_t omitted;
  agc_stack_line lines[AGC_STACK_HEAD + AGC_STACK_TAIL];
} agc_stack;

typedef struct {
  agc_outcome_kind kind;
  const char *code;
  const char *message;
  const agc_string *text;
  size_t message_len;
  uint32_t span;
  int64_t exit_code;
  agc_stack stack;
} agc_outcome;

typedef enum { AGC_INPUT_OK, AGC_INPUT_EOF, AGC_INPUT_WAIT, AGC_INPUT_FAILED } agc_input_status;

typedef struct {
  int fd, poll_fd;
  /* poll_blocking: the poller watches a duplicate of a stdin that could not be opened again, whose reads block, so the
     poll only says it is ready and a pool job reads it (vm/input.c); ready: it said so, and no read took it yet. */
  bool flush_out, pending_eof, reading, poll_tried, poll_socket, poll_blocking, ready;
  agc_poller *poller;
#ifdef _WIN32
  agc_stdin_reader *reader;
#endif
  int got;
  uint8_t *buf;
  size_t start, end, cap, scanned;
  /* The most bytes the next read may add, while agc_input_whole fills to its cap; 0 is no bound. */
  size_t bound;
  uint64_t eof_seq;
  agc_task *waiters, *waiters_tail;
} agc_input;

typedef struct {
  uint64_t dev, ino;
} agc_file_id;

typedef struct {
  agc_file_id *ids;
  size_t count, cap;
} agc_file_ids;

#define AGC_OUTPUT_BUFFER ((size_t)64 * 1024)
#define AGC_NOTICE_LIMIT ((size_t)1024 * 1024)

typedef struct agc_output agc_output;

/* A reader of bytes from outside the program (a child's stderr) that stopped reading because a stream's notice queue
   passed AGC_FORWARD_BOUND (agc_output_forward). The stream keeps it, under its lock, until the queue is back to
   AGC_FORWARD_RESUME or the stream fails or closes, then posts RESUME(DATA) to LOOP, the loop that owns the reader's
   handle. Its owner keeps it alive until RESUME runs. */
typedef struct agc_forward_wait agc_forward_wait;
struct agc_forward_wait {
  agc_forward_wait *next;
  agc_loop *loop;
  void (*resume)(void *data);
  void *data;
};

#define AGC_FORWARD_BOUND AGC_OUTPUT_BUFFER
/* Half the bound: the reader goes on while the queue still feeds the ring, so the pipe and the stream keep moving. */
#define AGC_FORWARD_RESUME (AGC_FORWARD_BOUND / 2)

typedef struct {
  agc_output *out;
  const agc_string *text;
  size_t done;
  /* The stream's queue_in when the writer joined the FIFO: the queued bytes before it go ahead of the writer. */
  uint64_t queue_mark;
  bool newline, flush;
} agc_output_wait;

/* How a standard stream is written. vm/output.c asks, vm/stdio_posix.c or vm/stdio_windows.c decides:
   - DISK: a pool job writes a file or a device that never waits for a reader; when the run is stopping the loop may
     write it itself.
   - POLL: the loop writes what the descriptor takes when its poller says it is ready (Linux and macOS pipes, sockets
     and terminals).
   - STREAM: a libuv stream takes one request at a time (a Windows pipe).
   - THREAD: a pool job writes a handle that can wait for its reader (a Windows console, or a socket or pipe that libuv
     refuses). The loop never writes it. */
typedef enum { AGC_WRITE_DISK, AGC_WRITE_POLL, AGC_WRITE_STREAM, AGC_WRITE_THREAD } agc_write_mode;

/* The first bytes of a UTF-8 character that one write cut off, kept for the next: a Windows console takes UTF-16. */
typedef struct {
  uint8_t bytes[4];
  size_t length;
} agc_utf8_cut;

/* One stream. While a pool job or a stream holds a request (writing, and mode is not POLL) the ring ranges of the
   request stay valid: nothing consumes the ring or fails the stream until the request is done, and text is only
   appended behind it. */
struct agc_output {
  FILE *file;
  agc_output *base;
  /* The lock of the stream (the base's, when two streams share one): it protects the ring, the FIFO and the state flags
     and is never held across a park (docs/vm/16-architecture.md §16.9). Solo until agc_share. */
  agc_lock *lock;
  agc_vm *vm;
  int fd;
  uint8_t *buf;
  size_t start, len;
  uint8_t *notice;
  /* The notice queue: bytes [notice_at, notice_len) of a buffer of notice_cap bytes, kept between uses while small. */
  size_t notice_at, notice_len, notice_cap;
  /* The bytes that have ever entered the queue; the ones that left it are queue_in minus what is queued. */
  uint64_t queue_in;
  agc_stdio *io;
  agc_write_mode mode;
  agc_utf8_cut cut;
  /* gone: the reader closed its end (agc_stdio_gone of the failure). */
  bool writing, failed, gone;
  /* Positions in the bytes of the stream since it opened: `sent` bytes have been written, the ring holds the next
     `len` and the queue the ones after. `own_end` is the position just past the last byte of text of the program or
     the VM (bytes forwarded from a child never move it), or UINT64_MAX once such text met the failed stream. Text of
     the program or the VM is still pending while own_end > sent; a failure freezes both, so a failed write fails the
     run only when it lost such text (agc_output_failed). Queued bytes before own_end hold a VM notice (or come before
     one) and go ahead of a waiting print. On the base stream. */
  uint64_t sent, own_end;
  agc_task *waiters, *waiters_tail;
  /* On the loop: the readers paused by a full queue, under the lock. On its FILE (base is null): file_busy while a
     pool thread writes a child's chunk, and the readers whose chunk waits for its turn, in order; both touched on the
     I/O thread only (agc_output_file_turn). */
  agc_forward_wait *forward_waits;
  bool file_busy;
};

#define AGC_LOG_NO_HANDLER 4

typedef struct {
  agc_value name, handler;
  int64_t rank;
} agc_log_handler;

/* The handler table and the global level of std/logger (vm/logger.c). LEVEL (-1 until the default handler is
   installed), LOWEST (the lowest handler rank) and FLOOR (-1 while LEVEL is, else the higher of the two) are written
   together under rt->sync, and read without it by the leaf rows LogRegistry.level, .lowest and .floor, so each is
   atomic; FLOOR is kept with them so that a reader gets one consistent value. */
typedef struct {
  _Atomic int64_t level, lowest, floor;
  agc_log_handler *items;
  size_t count, cap;
} agc_log_registry;

/* Sets an empty registry: level -1, no handler (vm/sync.c, as the ranks are the state that leaf rows read without
   rt->sync). Out of line, so agc_vm_init keeps its size and the turn loops after it keep their addresses (make
   layout-check). */
void agc_log_init(agc_log_registry *log);

/* One std/ source that the binary carries: PATH is relative to stdlib/ ("queue.agc", "bdd/gherkin.agc"). */
typedef struct {
  const char *path;
  const uint8_t *data;
  size_t len;
} agc_std_source;

/* The most words the front end may hand over. A run takes a handful of options; the arguments of a process are bounded
 * by what the system lets it start with, far below the second number. The caps keep the counts inside an int. */
#define AGC_FRONT_END_MAX_OPTIONS 64
#define AGC_FRONT_END_MAX_ARGUMENTS 1048576

/* The most bytes of standard input that FrontEnd.stdin_bytes takes, far below a source file the loader would accept
 * (AGC_MAX_FILE_BYTES). */
#define AGC_FRONT_END_MAX_STDIN ((size_t)16 * 1024 * 1024)

/* What the front end (the compiler that the binary loads from its own data) shares with the driver: the hand-off of
 * the program it compiled. The driver owns it and points the front end's runtime at it; a user program runs in a
 * runtime without one. The hand-off fields are GC memory the driver reads after the front end's run ends. Design:
 * docs/vm/08-loader-and-cli.md. */
typedef struct {
  bool handed;
  const uint8_t *program;
  size_t program_len;
  /* The image of the kernels of a carried program (carried.h), with its head first; NULL without one. */
  const uint8_t *image;
  size_t image_len;
  char **options, **arguments;
  size_t option_count, argument_count;
} agc_front_end;

#define AGC_ASCII_CHARS 128
#define AGC_FLUSH_TIMEOUT_MS 30000
#define AGC_FLUSH_TIMEOUT_MAX_MS 86400000

typedef struct {
  const agc_program *program;
  /* The most calls that nest in a task (--max-depth). Set before the run starts. Near the start of the struct, so the
     check of a call is no longer than with a constant and the turn loops keep their addresses (make layout-check). */
  uint32_t max_depth;
  agc_output out, err;
  /* args: System.args; program_name: System.program_name. */
  agc_value args, program_name;
  /* The shared small values of the run (docs/vm/05-values-execution-builtins.md §5.4), made once by agc_vm_init and never
     written: the empty List, Map, Set and String, and the one-character ASCII Strings by code. A builtin that computes
     one of them returns the shared value instead of allocating. Values are immutable and compared by content, so
     nothing can tell the object from a fresh one. */
  agc_value empty_list, empty_map, empty_set;
  agc_string *empty_string, *chars[AGC_ASCII_CHARS];
  /* The builtin Error struct of the program, found by agc_vm_init before any scheduler thread starts and never written
     after (agc_error_struct): UINT32_MAX when the program has none (an older front end, hand-made bytecode), and every
     error of the run is then a String payload, as before the struct existed. */
  uint32_t error_struct;
  /* The text of each kind (agc_error_kinds), made once by agc_vm_init: every error built in C shares it
     (agc_error_string). */
  agc_string **kinds;
  agc_string *cwd;
  bool no_files, no_turn_cost, deny_run, deny_net, deny_fs, deny_env, drop_uring_env, flush_expired;
  agc_style style;
  int64_t flush_timeout;
  /* The loop clock (ms) at which the one short wait that a stuck stream gets at exit ends; 0 until it starts. A stop
     signal and the final diagnostics share it, so that the exit does not wait once per stream and notice. */
  uint64_t settle_by;
  /* The loop clock (ms) at which the end of the run stops waiting for files, output and native frees (agc_ffi_end): one
     flush limit after the file flush starts (agc_io_flush_files sets it). */
  uint64_t flush_by;
  /* The frees given to the main thread that have not run (vm/ffi.c, free_on_main). */
  _Atomic uint64_t main_frees;
  agc_front_end *front_end;
  /* The state of `agentica run --session`, the child of a session of std/code (vm/session.c); NULL in any other
     runtime, so FrontEnd.serve_session is refused there. */
  struct agc_session *session;
  /* The prepared native calls of the run (vm/ffi.c), made at the first call of each extern function; NULL before. */
  struct agc_ffi_cache *ffi;
  /* The folder of the file of `agentica run -- FILE.agcb` (absolute, malloc'd, kept for the process): a native
     library stored by its path is opened from there first, by its file name (agc_ffi_beside). NULL in other runs. Set
     before the run starts and never written again. */
  char *native_dir;
  /* The native modules of the run (vm/native_module.c): those the binary carries, then each one loaded; malloc'd,
     under rt->sync. */
  struct agc_native_library *native_modules;
  /* The callbacks of the run, one per function and C types, whose closures are made once and never freed
     (vm/ffi.c, callback_data). GC memory, under rt->sync. */
  struct agc_ffi_callback *ffi_callbacks;
  /* The leases of Native.Mutex locks that running compute calls hold (vm/mutex.c, agc_mutex_lease), so the collector
     sees them from the malloc'd call; under rt->sync. */
  struct agc_mutex_lease *mutex_leases;
  /* The way from the Native.Wakers of the run to its loop (vm/waker.c), malloc'd; made under rt->sync. */
  struct agc_waker_hub *wakers;
  /* The std/ sources that the binary carries (Std.source, FrontEnd.std_source); NULL and 0 in a runtime without them,
     such as the C tests. Set before the run starts and never written again, over constant data of the binary, so every
     scheduler reads them without a lock. */
  const agc_std_source *std;
  size_t std_count;
  /* The compiled code of the run (vm/jit/jit.h), NULL when --jit is off: set before the run starts. */
  struct agc_jit *jit;
  agc_runq *runq;
  /* The state that every scheduler and the I/O role share (docs/vm/16-architecture.md §16.9, "The context split"): the
     main task, the resource registry and the loop, the process service's guard and parent channel, and the records of
     crashed and quiet tasks. The tasks' lists and counters are under rt->sync; the registry has its own lock. What stays
     in agc_vm is the scheduler's own context. */
  agc_task *main;
  agc_registry *registry;
  agc_loop *loop;
  agc_resource *process_guard, *parent;
  agc_lines parent_locks;
  agc_task *crashes, *crashes_tail, *quiet;
  uint64_t crash_count, observed_count;
  /* The cancel walks so far (cancel_tree), under rt->sync: the stamp of agc_task.held_walk. */
  uint64_t cancel_walks;
  _Atomic uint64_t tasks_done;
  /* The one lock for the shared state of the tasks (agc_sync_take): the task tree, the waiter lists, the Task.map
     groups and the logger table. `shared` is false until agc_share, and then the lock is real, and the
     interpreter takes it around each builtin whose row is marked `shared`. */
  agc_lock *sync;
  bool shared;
  /* The locks of the channels, made by agc_share: a channel's is picked by its address (vm/channel.c). */
  agc_lock **channel_locks;
  /* The read-write locks of the ATS tables, made by agc_share: a table's is picked by its address (vm/sync.c). */
  void *table_locks;
  /* The scheduler threads (docs/vm/16-architecture.md §16.9, "Threads"): `schedulers` is N (1 runs the scheduler on the
     loop's thread, the default), `scheds` their contexts (GC memory, so the collector sees them) and `threads` their
     malloc'd ids, of which `started` are running. `over` is set by the first agc_run_over, or at one scheduler by
     agc_launch_settle: the run is over and rt->outcome holds its end. `entry_done` opens the run queue to the other
     schedulers once the entry has written the Globals table. `timers_armed` counts the armed task timers of every
     heap, for the stall check. */
  int64_t schedulers;
  struct agc_vm **scheds;
  void *threads;
  _Atomic uint32_t started;
  _Atomic bool over, entry_done;
  _Atomic uint64_t timers_armed;
  uint64_t over_task;
#ifdef __linux__
  locale_t messages_locale;
#endif
  uint64_t hash_key[2], seed;
  uint32_t await_done, await_timed_out;
  bool await_found;
  /* The TaskDown struct and the TaskExit variants of a monitor's notice, found by the first Task.monitor (under
     rt->sync), so that the end of a task never looks them up and cannot fail. */
  uint32_t down_struct, exit_ok, exit_crashed, exit_cancelled;
  bool down_found;
  /* The addresses made so far (channel.address, vm/channel.c), under rt->sync: the last number given. */
  uint64_t addresses;
  /* The open signal channels of System.subscribe (vm/channel.c), linked by their signal_next, and the variant ids of
     the System.Signal values they deliver, found by the first subscribe; all under rt->sync. */
  struct agc_channel *signal_channels;
  uint32_t signal_variants[AGC_SIGNAL_COUNT];
  bool signal_found;
  _Atomic int64_t steps_left;
  /* The bytes of the young chunks of the tasks that can run and of their big objects (agc_young.sum, vm/nursery.c).
     Every scheduler writes it, so it has a cache line to itself. */
  char young_before[64];
  _Atomic size_t young_taken;
  char young_after[64 - sizeof(size_t)];
  /* The tasks that parked with young chunks, under `sync`: the scheduler that first sees that a collection ran
     evacuates them and lets their chunks go (young_sweep in vm/task.c). */
  agc_task **young_parked;
  uint32_t young_parked_n, young_parked_cap;
  /* The collections that had run at the last sweep (agc_gc_number): the scheduler that moves it on sweeps. */
  _Atomic uint64_t young_swept;
  /* A run started without --max-steps: only there may BddScenario.budget set steps_left, so --max-steps stays a hard
     limit for the whole run. Set once at launch. */
  bool budget_settable;
  _Atomic uint64_t next_task_id;
  /* The Refs made so far (Ref.new, vm/builtins.c): the last number given; every scheduler adds to it with no lock. */
  _Atomic uint64_t next_ref;
  agc_log_registry log;
  agc_trace trace;
  agc_outcome outcome;
  agc_input in;
  agc_file_ids inherited;
  /* The counters of --coverage (vm/cover.c) and the file the LCOV goes to at the end (vm/launch.c), NULL without the
     flag. Set before the run starts; every scheduler adds to the counters through its profile (agc_profile.cover). */
  agc_cover *cover;
  const char *cover_path;
  /* A builtin that compiled code calls may fail across it, straight to the turn's target, so the call sets no catch
     (AGC_JIT_UNWINDS; set before the run starts). False keeps the catch: Windows, and the C tests by default. */
  bool jit_unwinds;
  /* The monitors that Task.demonitor can still find, by the number of their Ref (vm/task.c): an open-addressing table
     of `monitor_cap` slots (a power of two, or 0), `monitor_count` of them used. A monitor leaves it when demonitor
     removes it or its notice is offered. Under rt->sync. */
  struct agc_monitor **monitor_slots;
  size_t monitor_cap, monitor_count;
  /* The kernels of the run (vm/aot.h), NULL without a library: set before the run starts. */
  struct agc_aot *aot;
} agc_runtime;

/* The life of a task (docs/vm/10-io-multicore.md §10.2.3, "Park and wake protocol"). READY: in the run queue, from a
   spawn, a yield or a wake. RUNNING: a scheduler runs its turn. PARKING: the turn is about to wait (agc_task_parking,
   before the wait is registered), and a wake that arrives now has to be seen by the task. PARKED: waiting, in no
   queue. WOKEN: a waker got in while the task was PARKING; nothing was queued, and the end of the turn sends the task
   back to the queue. DONE: ended. A task that is not running its turn changes state by agc_task_wake, by a claim
   of a PARKED task (agc_task_claim), and by the sweep after a collection, which takes a PARKED task back to PARKING
   while it evacuates it and then publishes the park again (young_sweep in vm/task.c). */
typedef enum {
  AGC_TASK_READY, AGC_TASK_RUNNING, AGC_TASK_PARKING, AGC_TASK_PARKED, AGC_TASK_WOKEN, AGC_TASK_DONE
} agc_task_state;

typedef enum { AGC_TURN_YIELD, AGC_TURN_PARKED, AGC_TURN_DONE } agc_turn_result;

typedef enum { AGC_LOCK_TAKEN, AGC_LOCK_WAIT, AGC_LOCK_TIMEOUT } agc_lock_status;

/* The timed wait of a task (docs/vm/16-architecture.md §16.9, "Timers"): the task is its own timer entry, so a deadline
   needs no job, no registry slot and no libuv. `home` is the heap of the task's last timed park, written only by the
   thread that runs or ends the task: it names the lock of the other fields. Under that lock: `heap` is the heap that
   holds the entry (NULL when it is not armed: a fire or a dropped pending wait clears it), `index` its place there,
   `seq` the order of arming that breaks a tie between equal deadlines, and `pending` says the entry is the `pending`
   slot of `heap`, not in its heap: its clock has not started, and `deadline` holds the length of the wait
   (agc_task_park_within). `timed` says that the task's last park armed a timer; only the scheduler running the task
   touches it, so `resume` disarms only when it is set. */
typedef struct {
  uint64_t deadline, seq;
  struct agc_timers *heap, *home;
  size_t index;
  bool timed, pending;
} agc_timer;

/* The armed timers of one scheduler: a binary min-heap of tasks ordered by (deadline, seq), in GC memory. Every change
   to a heap is made with its `lock` held, by any scheduler (a cancel or a resume on another scheduler removes the
   entry from the arming scheduler's heap); `next_due` is the earliest deadline (UINT64_MAX when empty), written under
   the lock and read without it at the turn boundary of the owner. In a zeroed heap `next_due` is 0, a timer due at
   once: every turn would then take the lock to find nothing, so every scheduler context is made by agc_vm_init, which
   sets UINT64_MAX. `pending` is the one wait parked by agc_task_park_within whose clock has not started yet; it is
   changed under the lock like the heap and read without it by the owner, at its turn boundary. */
typedef struct agc_timers {
  struct agc_task **items;
  size_t count, cap;
  uint64_t seq;
  _Atomic uint64_t next_due;
  _Atomic(struct agc_task *) pending;
  agc_lock *lock;
} agc_timers;

/* One end of a link between two tasks (Task.link, Task.spawn_link, vm/task.c): it sits in the `links` list of its task,
   `peer` is the task at the other end and `twin` the node in the peer's list, so either end removes both in O(1).
   Under rt->sync. */
typedef struct agc_link {
  struct agc_link *next, *prev, *twin;
  struct agc_task *peer;
} agc_link;

/* Where a monitor is: WAITING on its task's `monitors` list, FIRED (its wrap runs in a service task and the notice is
   not offered yet), or REMOVED (Task.demonitor took it, so it sends nothing), all under rt->sync. */
typedef enum { AGC_MONITOR_WAITING, AGC_MONITOR_FIRED, AGC_MONITOR_REMOVED } agc_monitor_state;

/* A Task.monitor registration on its task (`monitors`, a list linked both ways, changed under rt->sync). When the
   task settles, the runtime runs wrap(TaskDown) in a service task of its own and offers the result to channel without
   waiting (monitor_fire in vm/task.c); `span` is the call, the spawn site of that task. `observes`: a notice that goes
   in observes a crash of the task; false for a monitor through a TaskRef. `ref`: the number of the Ref that
   Task.monitor returned, in rt->monitor_slots until the notice is offered; 0 for the notice of a trapped exit. */
typedef struct agc_monitor {
  struct agc_monitor *next, *prev;
  struct agc_task *target;
  agc_channel *channel;
  agc_value wrap;
  uint64_t ref;
  uint32_t span;
  agc_monitor_state state;
  bool observes;
} agc_monitor;

struct agc_task {
  uint64_t id;
  agc_value *regs;
  size_t reg_capacity;
  agc_frame *frames;
  uint32_t frame_capacity, frame_count, depth;
  agc_random random;
  const agc_string *cursor;
  size_t cursor_index, cursor_offset;
  agc_resource *parked;
  uint32_t park_reg, closing;
  bool parking, retry;
  agc_stepper *stepper;
  int64_t turn_cost;
  uint64_t lock_deadline, await_deadline, input_seen;
  _Atomic agc_task_state state;
  /* Atomic: a canceller on another scheduler sets it while the task runs, and the scheduler reads it at the end of the
     turn, before it publishes PARKED (agc_vm_run). */
  _Atomic bool cancelled;
  /* `service`: the task is under a service root (a monitor's wrap), and so are all its descendants. `uncounted`: the
     task left Task.pending_count (BddScenario.uncount), so its end is not counted again; its descendants stay in. */
  bool crashed, observed, left_children, group, hidden, spawned, service, uncounted;
  uint32_t spawn_span;
  agc_value result;
  agc_string *crash, *crash_message;
  agc_stack *crash_stack;
  const char *crash_code;
  uint32_t crash_span;
  agc_task *crash_next, *crash_prev, *quiet;
  uint64_t quiet_more;
  agc_end_fn end;
  void *end_data;
  agc_task *test;
  agc_test_note *note;
  agc_test_run *test_run;
  agc_task *next, *wait_next;
  agc_task *waiters, *waiters_tail;
  agc_task *parent, *children, *prev_sibling, *next_sibling;
  agc_task *awaiting;
  agc_resource *lock_wait, *owned;
  agc_channel_wait channel;
  agc_output_wait output;
  agc_timer timer;
  /* The steps of the turns this task has finished (Profile.steps adds those of the turn that runs), and the innermost
     Profile.measure of this task that the profile counts (vm/profile.c), or NULL. At the end, so the fields the loop
     reads keep their offsets. */
  uint64_t steps;
  struct agc_measure *measures;
  /* Task.link and Task.spawn_link (vm/task.c): `links` are the task's links, until either end ends or unlinks, and
     `linked` says that one of them is to its tree parent. The crash of one end sets `link_origin` of the other (under
     rt->sync, the first one wins), which fails at the start of its next turn with that diagnostic (`link_failed`) and
     so crashes without a notice or a count of its own; `crash_root` is the task whose crash it repeats, the one whose
     observation counts for it. */
  _Atomic(agc_task *) link_origin;
  agc_task *crash_root;
  agc_link *links;
  bool linked, link_failed;
  /* Task.trap_exit: a `trapping` task is not failed by the crash of a linked task. The end of each linked task (a
     crash, a return or a cancel) sends trap_wrap(TaskDown) into trap_channel instead, through a monitor that
     finish_task adds to the ending task; `trap_span` is the call. */
  agc_channel *trap_channel;
  agc_value trap_wrap;
  uint32_t trap_span;
  bool trapping;
  /* The task whose end waits for this cancelled task to settle: a count in its `closing` (hold in vm/task.c), and the
     cancel walk (rt->cancel_walks) that last held it, so the walk does not climb its chain again (cancel_tree). */
  agc_task *holder;
  uint64_t held_walk;
  /* How many callbacks of native code run in this task now, one inside the other (agc_task_run_nested): while it is
     not 0, a wait (agc_task_parking) is RUNTIME-NATIVE-CALLBACK, since C waits on the scheduler's stack. `below` is
     the outer frames of the innermost one, for stack traces, and `nested` the stack of each level, made at its first
     callback (NULL until the task makes one). */
  uint32_t callbacks;
  const agc_frame_segment *below;
  agc_nested_stack **nested;
  /* The monitors of this task (Task.monitor), newest first, fired and cleared when it settles. */
  agc_monitor *monitors;
  /* The Native.Mutex this task waits for (in its FIFO, or woken to take it), and the ones it holds, newest first
     (vm/mutex.c); under rt->sync. */
  struct agc_mutex *mutex_wait, *mutexes;
  /* The inbox of the actor this task runs (ActorInbox.set, std/actor), a Channel; void in any other task. */
  agc_value inbox;
  /* The innermost Native.arena block that this task runs, or NULL (vm/ffi.c); only the task's own turns touch it. */
  struct agc_arena *arena;
  /* The buffer of an ended Bytes.build of this task and its size, kept for its next one (vm/bytes.c), or NULL. */
  agc_bytes *build_spare;
  size_t build_spare_cap;
  /* An init or entry task of a session (FrontEnd.serve_session, vm/session.c): its crash is the answer to the front
     end, which shows it, so crash() prints nothing. */
  bool session;
  /* It called System.exit (vm/session.c tells it from the exit of another task and from a stop signal). */
  bool leaving;
  /* Where the task's values are allocated while it runs (vm/nursery.c); only the thread that runs the task uses it,
     or the sweeper that holds the task in PARKING (young_sweep in vm/task.c). */
  agc_young young;
  /* In agc_runtime.young_parked: set by the scheduler that parks the task, cleared by the one that sweeps. */
  _Atomic bool young_listed;
};

/* Where agc_fail and agc_exit jump while compiled code calls a builtin (agc_jit_call_builtin, vm/jit/jit.c) in a run
   without rt->jit_unwinds, so that no longjmp crosses compiled code, which has no unwind info for Windows x64. Only
   the fuzz build's hard allocation limit (longjmp(*on_limit) in vm/value.c, Linux) may cross it, leaving jit_catch
   set, and agc_fuzz_one then discards the vm. POSIX takes sigsetjmp without the signal mask, as macOS's setjmp saves the mask with a system call at each
   call and its longjmp restores it on every thread of the process (#1529); Windows has setjmp only. */
#ifdef _WIN32
typedef jmp_buf agc_catch_buf;
#define AGC_CATCH(buf) setjmp(buf)
#define AGC_THROW(buf) longjmp((buf), 1)
#define AGC_JIT_UNWINDS false
#else
typedef sigjmp_buf agc_catch_buf;
#define AGC_CATCH(buf) sigsetjmp((buf), 0)
#define AGC_THROW(buf) siglongjmp((buf), 1)
/* siglongjmp only restores registers, so it may cross compiled code (agc_runtime.jit_unwinds). */
#define AGC_JIT_UNWINDS true
#endif

/* The counters of the profile trace category (AGENTICA_VM_TRACE=profile): calls and steps have one slot for each
 * function of the program and one more, the last, for the steps that a counting loop (Range#each, times, upto, downto)
 * or a stepper builtin takes for each pass; the builtin arrays have one slot for each builtin the program lists.
 * Allocated when the run starts and written as trace lines when it ends (profile.c). */
typedef struct {
  uint32_t functions, builtins;
  uint64_t start_ns;
  uint64_t *calls, *steps, *builtin_calls, *builtin_ns;
  /* The sections of Profile.measure, and with folded output (AGENTICA_PROFILE_FORMAT=folded) the stacks sampled every
     `every` steps, `left` steps from the next sample; `frames` is the scratch stack of a sample (vm/profile.c). */
  struct agc_profile_sections *sections;
  struct agc_profile_stacks *stacks;
  uint64_t every, left;
  uint64_t *frames;
  /* The bytecode instructions run, by opcode (`ops`, AGC_OP_COUNT slots) and by the opcode run before them in the same
     frame (`pairs[before * AGC_OP_COUNT + op]`; the first instruction after a reload has none). `reloads` counts the
     reloads of the turn loop's frame state, the start of each turn included. The CALL_BUILTIN calls split into those
     that took the leaf path, those that took the generic tail and those that started a native frame. The profile runs
     on one scheduler (agc_launch_supported), so these plain counters need no lock. */
  uint64_t *ops, *pairs;
  uint64_t reloads, builtin_leaf, builtin_tail, builtin_native;
  /* Writes the lines of the functions of native modules (vm/native_module.c), set by the first bind of one; NULL
     before. */
  void (*report_native)(const agc_vm *vm);
  /* The counters of --coverage (vm/cover.c), NULL without it: profile_steps (vm/interp.c) adds the STEPs to them. A run
     with --coverage has a profile on every scheduler, so the profiling copy of the turn loop runs and every STEP takes
     step_slow, which leaves the other copies as they are. `report` is false for a profile made for --coverage alone:
     it writes no report and counts nothing that schedulers share (AGC_PROFILE_REPORTS). */
  agc_cover *cover;
  bool report;
} agc_profile;

struct agc_vm {
  agc_runtime *rt;
  agc_task *task;
  int64_t next_stop, stop_set, turn_left, batch, turn_cost_used;
  uint64_t gc_seen;
  agc_profile *profile;
  bool yield, in_turn;
  /* How many times this scheduler has taken rt->sync and not dropped it (agc_sync_take), and the stream lock it holds, if
     any (output.c): agc_sync_reset gives both back after a failure. */
  uint32_t sync_depth;
  agc_lock *stream_lock;
  /* Where agc_fail, agc_exit and the crash of a task write the failure: rt->outcome for the context that agc_vm_init
     makes, `own` for each scheduler thread (and the I/O thread while they run), so that two schedulers that fail tasks
     at once never write the same record. A failure that ends the run is copied to rt->outcome once, by agc_run_over. */
  agc_outcome *outcome;
  agc_outcome own;
  /* The task that agc_io_service replaced with its scratch task (`servicing` is true meanwhile), given back by
     agc_io_service_reset when a `done` raises. */
  agc_task *service_saved;
  bool servicing;
  /* The chunks that this scheduler's tasks let go (vm/nursery.c). */
  agc_young_pool young_pool;
  /* The scheduler's number: 0 for the one that runs `main` first (docs/vm/16-architecture.md §16.9, "Threads"). */
  uint32_t index;
  /* The runnext slot of a scheduler thread (§16.9, "Wakes between schedulers"): a task that this scheduler wakes
     waits here, not in the global queue, if the slot is free; agc_task_next takes it first, at most RUNNEXT_LIMIT
     (vm/task.c) times in a row before it looks at the queue. Only this scheduler's thread reads or writes it, so it
     needs no lock: another scheduler never takes the task, and a cancel from another thread leaves it to
     agc_task_next. `runnext_on` is set for scheduler threads only, so one scheduler (N = 1) and the I/O thread always
     use the queue. */
  agc_task *runnext;
  uint32_t runnext_runs;
  /* How long this scheduler spins when it is the only idle one that does (agc_runq_spin). */
  uint32_t spin_level;
  bool runnext_on;
  /* Set when this scheduler's last turn pushed its task with agc_runq_push_own, which wakes nobody; the next pick
     reads and clears it, and if it takes the slot instead of that task it wakes another scheduler for it. */
  bool own_pending;
  /* The state of this scheduler's random draw of the turns the JIT samples (agc_jit_turn in vm/jit/jit.h), 0 until
     its first draw. Only this scheduler's thread touches it; it fills padding, so no field moves. */
  uint16_t jit_sample;
  /* The steps this turn took from rt->steps_left: what it spent is turn_taken less what is left of the batch. Kept
     after the fields the loop reads, so they keep their offsets. */
  int64_t turn_taken;
  /* Read at turn boundaries only, so it sits after every field the loop reads: a change of its size moves none of them
     (one such move cost logger-disabled 14%, #629). */
  agc_timers timers;
  /* Set only while compiled code runs a builtin (agc_jit_call_builtin): a failure or an exit jumps there first. */
  agc_catch_buf *jit_catch;
  agc_catch_buf fail, turn;
  /* Set while run_compiled runs compiled code, in the builds of AGC_LEAF_CHECK only (vm/port.h): a failure or an exit
     with no jit_catch would longjmp across it, which unwind aborts on, so a helper that fails where it must not shows
     on every system and not only as a crash on Windows x64. A callback of native code and an I/O pause clear it while
     they run, as they clear jit_catch. */
  bool in_code;
  /* A compute job that this scheduler's turn started, for agc_io_submit_direct to give to the pool once the turn is
     over: the builtin that starts it runs with rt->sync held, and the submit may wake a pool thread. */
  struct agc_io_job *direct;
  /* A job went to the main pool with rt->sync held: agc_sync_drop wakes the toolkit's loop once the lock is free. */
  bool wake_owed;
  /* The prepared calls of the native call sites that this scheduler ran (vm/ffi.c, call_entry), by the address of
     their signature String; GC memory, made at the first native call. Only this scheduler's thread touches it. */
  struct agc_ffi_memo *ffi_memo;
};

/* The one test of a profile hook: false at compile time when the trace points are compiled out (make TRACE=0). */
#define AGC_PROFILE_ON(vm) (AGC_TRACE_BUILD && __builtin_expect((vm)->profile != NULL, 0))
/* A profile that writes a report (AGENTICA_VM_TRACE=profile, one scheduler), not the one of --coverage alone. */
#define AGC_PROFILE_REPORTS(vm) (AGC_PROFILE_ON(vm) && (vm)->profile->report)

/* One CPU pause of a busy wait: `pause` on x86 and `yield` on AArch64 and on ARMv6K and later (older ARM has no such
   hint) tell the core that this is a busy wait (less power, the other hyperthread runs); elsewhere it is a compiler
   barrier only. Every compiler the VM builds with (GCC, Clang, llvm-mingw) takes these builtins and this asm. */
#if defined(__x86_64__) || defined(__i386__)
#define AGC_CPU_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__) || (defined(__arm__) && (__ARM_ARCH >= 7 || defined(__ARM_ARCH_6K__) || \
                                                    defined(__ARM_ARCH_6KZ__)))
#define AGC_CPU_PAUSE() __asm__ __volatile__("yield" ::: "memory")
#else
#define AGC_CPU_PAUSE() atomic_signal_fence(memory_order_seq_cst)
#endif

/* FN can be called with ARGC arguments: its function exists and takes ARGC parameters and FN's captures. */
static inline bool agc_fn_takes(const agc_program *p, const agc_fn *fn, uint32_t argc) {
  return fn->function < p->function_count && p->functions[fn->function].params == argc &&
         p->functions[fn->function].captures == fn->n;
}

/* One step of a busy wait that backs off: PAUSES pauses, and the count for the next step, doubled up to 32 between two
   looks. A spinner starts at 1 and adds each step's count to what it spent (agc_runq_spin, agc_lock_take_shared). */
#define AGC_SPIN_PAUSES_MAX 32u
static inline unsigned agc_spin_step(unsigned pauses) {
  for (unsigned k = 0; k < pauses; k++) AGC_CPU_PAUSE();
  return pauses < AGC_SPIN_PAUSES_MAX ? pauses * 2 : pauses;
}

/* A lock that costs one flag test until the VM is shared (agc_share) and is a mutex after it. Once shared, a thread that
   takes a lock it holds, or drops one it does not hold, ends the process with a message instead of deadlocking (or, on
   Windows, silently re-entering): `owner` is a per-thread token, zero when free. The mutex is an agc_sys_mutex made in
   vm/sync.c. */
struct agc_lock {
  /* What the lock guards ("sync", "stdout", ...), named in the message of a misuse. */
  const char *name;
  bool solo;
  _Atomic uintptr_t owner;
  void *mutex;
  /* The pauses a thread spins for the lock before it sleeps on the mutex (agc_lock_take_shared), set by agc_share. */
  uint64_t spin;
};

agc_lock *agc_lock_new(const char *name);
void agc_lock_share(agc_lock *l);
CC_ACQUIRES(l->mutex) void agc_lock_take_shared(agc_lock *l);
CC_RELEASES(l->mutex) void agc_lock_drop_shared(agc_lock *l);
bool agc_lock_held(const agc_lock *l);
/* A broken invariant of the VM's threads, where no diagnostic can be raised safely: writes "agentica: internal error: "
   and DETAIL to stderr and aborts. */
_Noreturn void agc_internal_abort(const char *detail);

CC_ACQUIRES(l->mutex) static inline void agc_lock_take(agc_lock *l) {
  if (__builtin_expect(!l->solo, 0)) agc_lock_take_shared(l);
}

CC_RELEASES(l->mutex) static inline void agc_lock_drop(agc_lock *l) {
  if (__builtin_expect(!l->solo, 0)) agc_lock_drop_shared(l);
}

/* The read-write lock of an ATS table (vm/ats.c): WRITE takes it alone, else with the other readers. Like agc_lock it
   costs one flag test until the VM is shared. Nothing raises while it is held, and no other lock is taken. A table
   shares its lock with one table in 64, and a call may hold it for the length of the table (a rebuild, the copy of a
   snapshot). A get takes it only when its tries without a lock keep meeting writes (read_at, vm/ats.c). */
#define AGC_TABLE_LOCKS 64
CC_ACQUIRES(rt->table_locks) void agc_table_lock_shared(const agc_runtime *rt, const void *table, bool write);
CC_RELEASES(rt->table_locks) void agc_table_unlock_shared(const agc_runtime *rt, const void *table, bool write);

CC_ACQUIRES(rt->table_locks) static inline void agc_table_lock(const agc_runtime *rt, const void *table, bool write) {
  if (__builtin_expect(rt->shared, 0)) agc_table_lock_shared(rt, table, write);
}

CC_RELEASES(rt->table_locks) static inline void agc_table_unlock(const agc_runtime *rt, const void *table, bool write) {
  if (__builtin_expect(rt->shared, 0)) agc_table_unlock_shared(rt, table, write);
}

/* The lock of a stdio FILE across several calls (flockfile; _lock_file on Windows). */
static inline void agc_file_lock(FILE *f) {
#ifdef _WIN32
  _lock_file(f);
#else
  flockfile(f);
#endif
}

static inline void agc_file_unlock(FILE *f) {
#ifdef _WIN32
  _unlock_file(f);
#else
  funlockfile(f);
#endif
}

/* rt->sync, the one lock of the shared state of the tasks (docs/vm/16-architecture.md §16.9). It protects the task tree
   (parent, children, waiters, awaiting), the waiter lists of handles and stdin, the Task.map groups and the
   logger table. The interpreter takes it around the builtins whose row is marked `shared` and the code that ends a task
   or hands a handle on takes it itself, so take it wherever such a list changes, and drop it before the builtin
   returns: never across a park or a turn. It is held across the libuv calls that those paths make inline at N = 1 (a job
   start, a close), which become requests to the I/O thread with the services. It nests (a count per scheduler), and a
   failure that jumps out of the code that holds it is undone by the scheduler (agc_sync_reset). Lock order: sync, then a
   stream's lock, then the I/O inbox's and the run queue's. With one scheduler (before agc_share) these are a test of
   one flag. In a shared VM agc_sync_assert fails when a mutator of those lists runs without it. */
/* CC_JUMP_RELEASES on these four: vm->sync_depth records the lock, and the scheduler's catch of a failure gives it
   back (agc_sync_reset). */
CC_JUMP_RELEASES CC_ACQUIRES(vm->rt->sync->mutex) void agc_sync_take_shared(agc_vm *vm);
CC_JUMP_RELEASES CC_RELEASES(vm->rt->sync->mutex) void agc_sync_drop_shared(agc_vm *vm);
CC_JUMPS _Noreturn void agc_sync_missing(agc_vm *vm);

CC_JUMP_RELEASES CC_ACQUIRES(vm->rt->sync->mutex) static inline void agc_sync_take(agc_vm *vm) {
  if (__builtin_expect(vm->rt->shared, 0)) agc_sync_take_shared(vm);
}

CC_JUMP_RELEASES CC_RELEASES(vm->rt->sync->mutex) static inline void agc_sync_drop(agc_vm *vm) {
  if (__builtin_expect(vm->rt->shared, 0)) agc_sync_drop_shared(vm);
}

static inline void agc_sync_assert(agc_vm *vm) {
  if (__builtin_expect(vm->rt->shared, 0) && !vm->sync_depth) agc_sync_missing(vm);
}

uint64_t agc_resource_id(agc_vm *vm);
agc_resource *agc_register(agc_vm *vm, void *native, agc_release_fn release);
void agc_own(agc_vm *vm, agc_resource *r, agc_close_fn close);
void agc_disown(agc_resource *r);
void agc_unregister(agc_vm *vm, agc_resource *r);
/* A copy of the registry in GC memory, which keeps its resources alive, for a walk at the end of the run (*COUNT
   entries, in no order). */
agc_resource **agc_registry_copy(agc_vm *vm, size_t *count);
/* For the end of the run (docs/vm/14-core-invariants.md §14.4), on the I/O thread once the schedulers have joined.
   compute_each calls FN(DATA, ARG) for the data of each compute call of KIND whose job still holds it (agc_io_compute;
   other kinds, such as the KDF and RSA key generation jobs of vm/crypto.c, hold other data).
   wait_for drives the loop until READY(VM, ARG) or BY (agc_clock_ms); true when READY. run_aside runs FN(DATA) on a
   thread of its own and waits for it until BY: true when it ended; else the thread is left to the exit, with DATA,
   and FN may still run. */
void agc_io_compute_each(agc_vm *vm, const agc_io_kind *kind, void (*fn)(void *data, void *arg), void *arg);
bool agc_io_wait_for(agc_vm *vm, bool (*ready)(agc_vm *vm, void *arg), void *arg, uint64_t by);
bool agc_io_run_aside(agc_vm *vm, void (*fn)(void *data), void *data, uint64_t by);
agc_lock_status agc_handle_wait(agc_vm *vm, agc_resource *handle, int64_t *timeout_ms);
/* The task that took HANDLE (agc_handle_wait) holds it without a job while it works with rt->sync dropped (the direct
   send of vm/tcp.c), so another task's wait parks; agc_handle_let_go ends the hold and hands HANDLE on, and a job that
   takes HANDLE as its context takes the hold over. Both under rt->sync. */
void agc_handle_hold(agc_vm *vm, agc_resource *handle);
void agc_handle_let_go(agc_vm *vm, agc_resource *handle);
/* The failure text of a negative channel timeout (Channel.send, Channel.recv, ch.lazy). */
#define AGC_CHANNEL_BAD_TIMEOUT "channel timeout must be nonnegative"
/* One receive from c, as Channel.recv does, for a stepper (Lazy over a channel). VALUE puts the value in *out; CLOSED
   means closed and drained; FAILED is CLOSED for a channel closed with a reason, whose failed Result it puts in *out,
   or a cancelled task, which takes nothing and gets error("task: cancelled") in *out; TIMED_OUT means the wait for this
   value passed timeout_ms; WAIT means the task parks (a retry park), and the stepper calls this again with the same c
   and timeout when it wakes. */
typedef enum { AGC_RECV_VALUE, AGC_RECV_CLOSED, AGC_RECV_FAILED, AGC_RECV_TIMED_OUT, AGC_RECV_WAIT } agc_recv_status;
agc_recv_status agc_channel_receive(agc_vm *vm, agc_channel *c, int64_t timeout_ms, agc_value *out);

/* Time.monotonic_ms without a read of the clock source (vm/timers.c): where the system has a coarse monotonic clock
   with a tick of at most 10 ms and an exact read is a system call (Linux, agc_coarse_clock_ms), *NOW_MS is the coarse
   time or the latest exact read of the monotonic clock in this process (agc_clock_ms, or a ms that agc_clock_note_ms
   got), whichever is later; false elsewhere, where the caller reads the clock itself. So it never goes back, is never
   behind a read that came before it, and lags the exact clock by up to about two ticks. agc_clock_note_ms takes a read
   in milliseconds of the same clock that is never ahead of it (an exact read of CLOCK_MONOTONIC on Linux, or the loop's
   coarse time). */
bool agc_clock_coarse_ms(uint64_t *now_ms);
void agc_clock_note_ms(uint64_t ms);
/* The CPU time the calling thread has used, in *NS, where the system counts it exactly (Linux, macOS); false
   elsewhere (vm/clock_posix.c, vm/clock_windows.c). */
bool agc_thread_cpu_ns(uint64_t *ns);

/* A compute call keeps the Native.Mutex locks of its task taken until it ends, even if the task ends first (a
   cancel), since its C still runs (vm/mutex.c). agc_mutex_lease takes a lease on each lock that the running task
   holds, or gives NULL when it holds none; agc_mutex_unlease (NULL does nothing) gives it back, and a lock that its
   holder gave back meanwhile goes to its next waiter. Both under rt->sync. */
struct agc_mutex_lease *agc_mutex_lease(agc_vm *vm);
void agc_mutex_unlease(agc_vm *vm, struct agc_mutex_lease *lease);

void agc_task_wake(agc_vm *vm, agc_task *t, const char *by);
bool agc_task_waiting(const agc_task *t);
void agc_task_parking(agc_vm *vm);
CC_JUMPS _Noreturn void agc_task_refuse_wait(agc_vm *vm);
/* The first step of a builtin that parks on a job made from malloc'd copies (a compute call, a KDF call, an RSA key
   generation, a TLS context): what would fail the park fails here, before the copies exist, so none leaks. A callback
   of native code cannot park (RUNTIME-NATIVE-CALLBACK with MESSAGE at SPAN), and the loop is made, which fails when it
   cannot start. */
void agc_task_check_park(agc_vm *vm, const char *message, uint32_t span);
/* The same check for a builtin whose park is certain once it allocates its op (a file call, a process or socket
   request, a read of stdin): called before the allocation, with the refusal of agc_task_parking (its message, at the
   running instruction's span). */
void agc_task_check_wait(agc_vm *vm);
void agc_task_unpark(agc_vm *vm);
void agc_task_park(agc_vm *vm, bool retry);
void agc_task_stepper(agc_vm *vm, agc_stepper *stepper);
void agc_stepper_holds_none(agc_evac *e, agc_stepper *self);
/* Asks the interpreter to call the builtin's last argument, a block of no parameters, in place of the builtin's result,
   with no native frame: the block's value is the call's (Profile.measure with the profile off). The call counts one
   step, as a stepper's call does. */
void agc_task_call_block(agc_vm *vm);
/* Counts one step of a stepper's own work (at span) and returns true when the turn is over: the step must then
   return AGC_STEP_YIELD. --max-steps fails the run here, as for any step. */
bool agc_step_turn(agc_vm *vm, uint32_t span);
/* Applies the turn cost charged so far (agc_charge); true when that ended the turn. */
bool agc_turn_charge(agc_vm *vm);
/* Runs the function value FN with the ARGC arguments ARGS to its end, inside the builtin that the running task's turn
   calls: a callback that C makes during a native call (vm/ffi.c), with C's frames on this thread's stack. The function
   runs in the task, on the stack of its level (the turn loop below keeps pointers into the task's), with the frames
   below linked for stack traces (agc_task.below); its steps count as the task's and against --max-steps, and a turn that ends meanwhile
   starts again at once, unless the task is cancelled or the run is over meanwhile. It may not wait
   (agc_task_parking). True with its value in *RESULT; false when it failed or exited, with that outcome in *FAILED
   (code, message, span and stack), for agc_raise once C has returned, or when it stopped for a cancel or the end of
   the run, with FAILED->kind AGC_DONE: the turn then ends after the native call. SPAN is the place of the call that
   started C. */
bool agc_task_run_nested(agc_vm *vm, agc_value fn, const agc_value *args, uint32_t argc, uint32_t span,
                         agc_value *result, agc_outcome *failed);
/* Clears the registers and frames of the callbacks that the native call of T that returns now ran, so that their
   values do not stay alive with the task. */
void agc_task_clear_nested(agc_task *t);
/* What the scheduler does between turns while a callback holds it: due timers fire, and the task in its runnext slot
   goes to the shared queue. */
void agc_task_nested_boundary(agc_vm *vm);
/* Raises again an outcome that agc_task_run_nested kept, as it was: the same failure and stack, or the same exit. */
CC_JUMPS _Noreturn void agc_raise(agc_vm *vm, const agc_outcome *failed);
void agc_task_enqueue(agc_task **head, agc_task **tail, agc_task *t);
void agc_task_wake_all(agc_vm *vm, agc_task **head, agc_task **tail, const char *by);
/* Spawns the body of one test of Test.run as a child of the caller: the task is its own test, with its own stream. */
agc_task *agc_task_spawn_test(agc_vm *vm, agc_value fn, uint32_t span, uint64_t seed);
agc_task *agc_task_spawn_seeded(agc_vm *vm, agc_task *parent, agc_value fn, const agc_value *args, uint32_t argc,
                                uint32_t span);
agc_task *agc_task_spawn_owning(agc_vm *vm, agc_task *parent, agc_value fn, agc_value handle, uint32_t span);
bool agc_task_owns(agc_vm *vm, agc_value handle);
/* The handle values inside V (*COUNT of them, each once), walked as Task.spawn_owning walks its argument; NULL when
   there is none. */
agc_value *agc_handles_in(agc_vm *vm, agc_value v, size_t *count);
void agc_task_close_done(agc_vm *vm, agc_task *t);
agc_task *agc_task_group(agc_vm *vm);
void agc_task_observe(agc_vm *vm, agc_task *t);
bool agc_report_unobserved(agc_vm *vm);
bool agc_task_join(agc_vm *vm, agc_task *target);
void agc_task_cancel(agc_vm *vm, agc_task *t);
/* A read takes no input in a cancelled task, which ends at the end of its turn (#2170, docs/vm/14 §14.3): true when
   the running task is cancelled, with error("task: cancelled") in *RESULT; the input stays for the next reader. A
   locked builtin reads the flag under rt->sync, which the cancel walk holds too, so it does not change meanwhile. */
bool agc_read_cancelled(agc_vm *vm, agc_value *result);

struct uv_loop_s *agc_io_uv(agc_vm *vm);
agc_io_job *agc_io_start(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context,
                         int64_t timeout_ms);
void agc_io_ready(agc_io_job *j);
/* Runs FN(DATA) on the I/O thread: at once where the caller is that thread (always while one thread plays both roles),
   else as a request in its inbox, after every request the caller posted before. A libuv step of a service that has no
   request of its own (the start of a stream write) goes through it. */
void agc_io_call(agc_vm *vm, void (*fn)(void *data), void *data);
/* The same for a service that keeps the loop in its malloc'd state (agc_io_loop) and has no vm at hand, as in a
   `release` or `drop` hook. Steps posted by one thread run in the order they were posted; a service whose builtins
   hold rt->sync while they post gets the order of those builtins across schedulers. */
void agc_loop_call(agc_loop *loop, void (*fn)(void *data), void *data);
agc_loop *agc_io_loop(agc_vm *vm);
/* The libuv loop, for code that runs on the I/O thread; it aborts on any other thread. */
struct uv_loop_s *agc_loop_uv(agc_loop *loop);
/* The loop that owns UV, a libuv loop that agc_loop_uv or agc_io_uv returned. */
agc_loop *agc_loop_of_uv(struct uv_loop_s *uv);
/* True where a step posted now runs at once on the calling thread: always while one thread plays both roles
   (N = 1). A service keeps a fast path that reads its own I/O state under this test only. */
bool agc_io_here(agc_vm *vm);
/* The OS number of a System.Signal value (vm/channel.c), 0 where the system has none (Windows). Under rt->sync. */
int agc_signal_number_of(agc_vm *vm, agc_value signal);
#define AGC_JOB_FLUSH 1u
#define AGC_JOB_QUIET 2u
/* Internal to vm/loop.c: set by agc_io_compute, agc_io_main and agc_io_main_always, never passed to agc_io_detached. */
#define AGC_JOB_COMPUTE 4u
#define AGC_JOB_MAIN 8u
#define AGC_JOB_ALWAYS 16u
agc_io_job *agc_io_detached(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context,
                             unsigned flags);
/* agc_io_start for a native call that may run without bound (a `compute def`), a key derivation or an RSA key
   generation (the KDF and RSA key generation jobs of vm/crypto.c): the kind's `work` runs on the compute pool
   (vm/compute.c), never on the libuv pool, which takes only bounded work (docs/vm/14-core-invariants.md §14.1). The
   task parks; there is no deadline, and like any pool work the call runs to its end, so a cancel only detaches the job
   and its result is dropped (a queued one skips its work). CONTEXT is the job's context: the registry keeps it alive
   until the job ends, also after a cancel detached it, so the work may read the GC values it reaches (a dirty call of a
   native module reads its arguments there). */
agc_io_job *agc_io_compute(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context);
/* agc_io_compute on the main thread, for a `main def`: the one worker of the main pool runs the jobs in the order they
   came. RUNTIME-INTERNAL in a run without that pool (only hand-made bytecode asks for it there). */
agc_io_job *agc_io_main(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context);
/* A detached job of the main pool, given to it at once, whose work runs also when the run is over: the free of a
   resource that a main def made. Only in a run with that pool. */
void agc_io_main_always(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context);
/* The toolkit's loop of a main def (vm/compute.c, agc_compute_attach), in a run with the main pool: here tells the main
   thread, attach and drain are its own, and attached may be asked on any thread. */
typedef enum { AGC_ATTACH_OK, AGC_ATTACH_TAKEN, AGC_ATTACH_ENDING } agc_attach_result;
bool agc_io_main_here(const agc_vm *vm);
agc_attach_result agc_io_main_attach(const agc_vm *vm, void (*wake)(void *ctx), void (*quit)(void *ctx), void *ctx);
bool agc_io_main_drain(const agc_vm *vm);
bool agc_io_main_attached(const agc_vm *vm);
/* Gives the pool the compute job that this scheduler's turn started, if any (vm->direct); run_task calls it once the
   turn is over and rt->sync is free. */
void agc_io_submit_direct(agc_vm *vm);
/* Wakes the loop attached to the main thread for the jobs that wait for it, now, or at the end of rt->sync when this
   thread holds it: the hook is a module's, which may want a lock that a native call holds while it waits for
   rt->sync. */
void agc_io_wake_main(agc_vm *vm);
#if !defined(_WIN32)
void agc_io_block_stop(sigset_t *saved);
#endif
#if defined(__APPLE__)
/* The body of the signal thread of UI mode; TO points to the agc_sys_thread of the loop's thread. */
_Noreturn void agc_io_relay_stop(void *to);
#endif
struct uv_work_s;
/* uv_queue_work with the stop signals blocked while it may start the pool threads, so they inherit the mask and a
   stop signal reaches the loop's thread only (nothing to block on Windows). */
int agc_io_queue_work(struct uv_loop_s *uv, struct uv_work_s *work, void (*run)(struct uv_work_s *work),
                      void (*after)(struct uv_work_s *work, int status));
struct uv_getaddrinfo_s;
struct addrinfo;
/* uv_getaddrinfo, which runs on the same pool, with the stop signals blocked the same way. */
int agc_io_getaddrinfo(struct uv_loop_s *uv, struct uv_getaddrinfo_s *req,
                       void (*done)(struct uv_getaddrinfo_s *req, int status, struct addrinfo *res), const char *node,
                       const char *service, const struct addrinfo *hints);
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
agc_io_job *agc_io_start_then(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context,
                              int64_t timeout_ms, agc_more_fn more);
/* agc_io_start_then with FLAGS: AGC_JOB_FLUSH makes the end of the run wait for the job's pool work, within the flush
   limit, even after its task gave it up (a timeout or a cancel), as for a detached flush. */
agc_io_job *agc_io_start_flags(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context,
                               int64_t timeout_ms, agc_more_fn more, unsigned flags);
/* agc_io_start_flags with GIVE_BACK, which runs at the job's detached end (its task was cancelled) if its work ran,
   before the job's context handle is handed on: it gives back to the handle what the job took and its task never got
   (a file read's line, #2205). It runs on a scheduler under rt->sync, or where the ready list is drained while one
   thread plays both roles. */
agc_io_job *agc_io_start_give_back(agc_vm *vm, const agc_io_kind *kind, CC_OWNS void *data, agc_value context,
                                   int64_t timeout_ms, agc_more_fn more, unsigned flags, void (*give_back)(void *data));
#endif
#if defined(__linux__) || defined(__APPLE__)
int agc_fd_reopen(int fd, int access);
#endif
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
agc_poller *agc_poller_open(agc_vm *vm, int fd, int *err);
/* For Native.wait_*: a poller of a copy of FD (a new open of its file, else a duplicate whose flags are put back), which
   the poller owns, so FD keeps its flags. It reports only what poll(2) does. On Windows FD is a Winsock SOCKET and the
   copy a duplicate socket, which shares FD's mode: FD becomes non-blocking, and a second wait on FD while one polls is
   refused (EBUSY). On the loop's thread; NULL with ERR, libuv's code negated (the errno on POSIX). */
agc_poller *agc_poller_open_copy(agc_vm *vm, int fd, int *err);
void agc_poller_wait(agc_poller *p, bool writing, void (*ready)(void *data, int status), void *data);
void agc_poller_pause(agc_poller *p);
void agc_poller_close(agc_poller *p);
#endif
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
/* The OS side of the standard streams (vm/stdio_posix.c, vm/stdio_windows.c). open fills OUT->fd, io and mode, or
   returns false for a descriptor that is left to the blocking FILE. same asks whether FD is the target of FIRST (stdout
   and stderr given as one pipe). try writes what the target takes now and never waits (DISK and POLL; -1 with EAGAIN
   when it is full). start asks for DONE to be called when a POLL descriptor can be written, or when a STREAM has
   written the two ranges. write is one blocking write on a pool thread (DISK and THREAD): like write(2), it returns
   the bytes written or -1 with errno. end runs just before the process exits, with no write of OUT in flight: it
   tells the reader of a Windows socket that the output is over, unless IN (stdin) is in a read of the same socket.
   try_first says a POLL target must be tried before the loop waits for it: a Unix socket polls writable only while a
   quarter of its buffer is used, so a wait can outlast the room a send would still find. */
bool agc_stdio_open(agc_vm *vm, agc_output *out, int fd);
bool agc_stdio_try_first(const agc_output *out);
bool agc_stdio_same(const agc_output *first, int fd);
void agc_stdio_end(agc_output *out, agc_input *in);
void agc_stdio_close(agc_stdio *io);
ssize_t agc_stdio_try(agc_output *out, const uint8_t *data, size_t n);
void agc_stdio_start(agc_output *out, const uint8_t *first, size_t first_len, const uint8_t *second, size_t second_len,
                     void (*done)(void *data, int status), void *data);
ssize_t agc_stdio_write(int fd, const uint8_t *data, size_t n, agc_utf8_cut *cut);
/* A FILE that keeps what is written to it in memory (open_memstream; Windows has none). NULL when none can be made.
   take closes it and gives the text (malloc'd) and its length; false when text was lost. */
FILE *agc_memstream_open(agc_memstream **ms);
bool agc_memstream_take(FILE *file, agc_memstream *ms, char **text, size_t *len);
#endif
/* A flush of the C stream stdout or stderr at the end of a run, which never waits for long on its lock: a compute call
   may hold it, blocked in a write to a pipe nobody reads (#616). BUSY when another thread holds the lock (POSIX:
   ftrylockfile), or, on Windows, which has no try-lock, when a thread of its own has not taken the lock within
   AGC_STDIO_FLUSH_WAIT_MS: that thread is left to the exit, and a later call while it runs is BUSY at once.
   Once it has the lock, the flush waits for its write.
   Only native code writes to these buffers (the VM writes its own output through vm/output.c), so a busy stream
   loses at most what native code left in its buffer. FAILED when fflush fails. */
typedef enum { AGC_STDIO_FLUSHED, AGC_STDIO_BUSY, AGC_STDIO_FAILED } agc_stdio_flush_result;
/* True when ERR, the errno of a failed write or flush or the status of a write or poller callback, says that the
   reader closed its end (EPIPE; vm/stdio_windows.c maps Windows' broken pipe to it). */
bool agc_stdio_gone(int err);
/* Called right after a failed fwrite or fflush, on its thread: on Windows it turns the UCRT's EINVAL for a pipe whose
   reader left into EPIPE; elsewhere it does nothing. */
void agc_stdio_failed(void);
#define AGC_STDIO_FLUSH_WAIT_MS 100
agc_stdio_flush_result agc_stdio_flush(FILE *stream);
/* The terminal of the standard streams, for Terminal (vm/terminal.c), in vm/stdio_posix.c and vm/stdio_windows.c.
   is: FD is a terminal (Windows: a console). raw puts the terminal of stdin in raw mode (ON) or gives back the mode it
   had before the first raw, which is kept for the process; 0 or an errno. restore gives that mode back, if raw changed
   it: the exit, a stop signal and the end on a crash call it, so it never waits and is async-signal-safe on POSIX.
   size reads the rows and columns of stdout's terminal, else stderr's; 0 or an errno. */
bool agc_tty_is(int fd);
int agc_tty_raw(bool on);
void agc_tty_restore(void);
int agc_tty_size(int64_t *rows, int64_t *cols);
#ifdef _WIN32
/* The reader of Windows stdin (vm/stdio_windows.c): a thread of its own makes one blocking read at a time, so a read
   that waits for input keeps no pool thread. new makes it for FD (no thread yet). read asks for up to ROOM bytes and
   ends JOB, an external job, when they are in (the thread and its wake are made on the I/O thread at the first read).
   take gives the result in the job's done half: the bytes read, 0 at EOF, -1, or AGC_STDIN_CANCELLED when cancel (the
   job's cancel half) stopped the read with nothing read, and where they are. close, on the I/O thread at the end of the
   run, leaves a read that Windows cannot cancel in flight to the thread, which ends when the read returns. */
#define AGC_STDIN_CANCELLED (-2)
agc_stdin_reader *agc_stdin_new(int fd);
void agc_stdin_read(agc_vm *vm, agc_stdin_reader *r, agc_io_job *job, size_t room);
int64_t agc_stdin_take(agc_stdin_reader *r, const uint8_t **data);
void agc_stdin_cancel(agc_stdin_reader *r);
void agc_stdin_close(agc_stdin_reader *r);
#endif
/* All of standard input to its end, for FrontEnd.stdin_bytes (vm/input.c, the one stdin reader). A runtime with no
   input stream (the front end's) opens descriptor 0 at the first call. The task parks while a read is in flight
   (AGC_INPUT_WAIT: return void, the builtin runs again); a failed read is AGC_INPUT_FAILED. At most MAX + 1 bytes are
   kept: more than MAX gives AGC_INPUT_OK with *OUT NULL, and no value is built. */
agc_input_status agc_input_whole(agc_vm *vm, size_t max, const agc_bytes **out);

void agc_charge(agc_vm *vm, uint64_t units);
void agc_charge_bytes(agc_vm *vm, size_t bytes);
uint64_t agc_value_units(agc_value v);
/* CODE and MESSAGE are kept by pointer in the outcome, which the driver reads after the longjmp, not copied: pass a
   literal, static data or GC memory, never a stack buffer. agc_fail_text keeps the string object instead.
   CC_JUMPS on the raises (these four, agc_raise, agc_sync_missing, agc_task_refuse_wait): each jumps to the
   scheduler's catch, so cchecker checks what a path to one holds. */
CC_JUMPS _Noreturn void agc_fail(agc_vm *vm, const char *code, const char *message, uint32_t span);
CC_JUMPS _Noreturn void agc_fail_text(agc_vm *vm, const char *code, const agc_string *message, uint32_t span);
CC_JUMPS _Noreturn void agc_fail_again(agc_vm *vm, const char *code, const agc_string *message, uint32_t span,
                                       const agc_stack *stack);
/* __fail_arg: fails at argument number `argument` of the call a prelude function was given (agc_fail's rule for the
   span), or at the call when there is no such argument span. */
CC_JUMPS _Noreturn void agc_fail_argument(agc_vm *vm, const char *code, const agc_string *message,
                                          int64_t argument, uint32_t span);
CC_JUMPS _Noreturn void agc_exit(agc_vm *vm, int64_t code);
size_t agc_stack_members(const agc_program *program, const agc_stack *stack, agc_json_member out[3]);
/* The `range` of a --json diagnostic: {"end": {column, line}, "start": {column, line}} of SPAN (vm/diag.c). */
agc_value agc_span_range(const agc_span *span);
/* The JSON object of the N MEMBERS and a line feed: one record of a line protocol (vm/testing.c, vm/session.c). */
agc_string *agc_json_line(agc_vm *vm, agc_json_member *members, size_t n);
/* The diagnostic of OUTCOME in STYLE, as a run prints it (vm/diag.c); TASK adds that a task crashed. */
void agc_print_diagnostic(FILE *err, const agc_program *program, const agc_outcome *outcome, agc_style style,
                          bool task);
/* Loads the next program of a session (vm/loader.c, for vm/session.c): the checks of agc_load_traced, and every table
   must start with the entries of BASE, unchanged, so the values and frames of the session keep their meaning. The
   functions of BASE are compared, not checked again, and no new one may call one that writes a Globals slot. The new
   program's slots start with BASE's values. */
bool agc_load_session(const uint8_t *data, size_t len, const agc_program *base, agc_program **program, char *error,
                      size_t error_size, const agc_trace *trace);
bool agc_write(agc_vm *vm, agc_output *out, const agc_string *text, bool newline);
bool agc_output_waiting(const agc_vm *vm, const agc_output *out);
bool agc_drain(agc_vm *vm);
void agc_flush(agc_vm *vm);
/* Queues N bytes from outside the program (a child's stderr) on OUT, on the I/O thread, behind what the stream already
   holds, and starts their write: they never wait on the descriptor, and they take only the room that a waiting print
   does not need, so they never go ahead of it. False when the notice queue holds more than
   AGC_FORWARD_BOUND bytes after them: the caller stops reading, and W is called back once there is room. A failed
   stream drops the bytes and returns true. OUT must be on the loop: see agc_output_on_file. */
bool agc_output_forward(agc_output *out, const uint8_t *data, size_t n, agc_forward_wait *w);
/* True for a stream left on its blocking FILE (agc_output_open did not put it on the loop: the C tests, the fuzzer, a
   descriptor that cannot be reopened). Bytes from outside the program go to it through agc_output_write_file, a
   blocking fwrite under the stream's lock, which the I/O thread must never call: a pool thread does. */
bool agc_output_on_file(const agc_output *out);
void agc_output_write_file(agc_output *out, const uint8_t *data, size_t n);
/* One pool write at a time for a stream on its FILE, on the I/O thread: turn is true when W's chunk may be written now,
   else W waits in line and its RESUME runs when the write before it is done (done, which hands the turn on or frees
   it). So a stuck stderr holds one pool thread, whatever the number of children, and chunks stay whole. */
bool agc_output_file_turn(agc_output *out, agc_forward_wait *w);
void agc_output_file_done(agc_output *out);
/* True once a write of the stream failed (its data is dropped from then on) and text of the program or the VM was lost
   with it (agc_output.own_end): a failure that lost only bytes of a child's stderr does not fail the run. */
bool agc_output_failed(const agc_output *out);
/* True once a write of the stream failed because its reader closed its end (EPIPE). */
bool agc_output_gone(const agc_output *out);
/* The exit status of a run whose standard output lost its reader: 128 + SIGPIPE, what a shell shows for a Unix tool
   that SIGPIPE killed. */
#define AGC_EXIT_READER_GONE 141

uint32_t agc_builtin_struct(agc_vm *vm, const char *name, const char *const *fields, uint32_t count);
/* The builtin Error struct of PROGRAM, by its name, its exact field list (AGC_ERROR_* in value.h) and its field types,
   or UINT32_MAX:
   unlike agc_builtin_struct it never fails, because a program without one still runs with String errors. */
uint32_t agc_error_struct(const agc_program *program);
/* Fills OUT (AGC_TIME_RECORDS entries) with the struct of each Time record of PROGRAM, by name and exact field list, or
   UINT32_MAX. */
void agc_time_structs(const agc_program *program, uint32_t *out);
uint32_t agc_builtin_variant(agc_vm *vm, const char *enum_name, const char *variant_name, uint32_t arity);

#endif
