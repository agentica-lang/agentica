/*
 * What the two ways of starting a VM in the agentica binary (agentica.c) share:
 * the front end's run and `agentica run`. The options of a run, the start of a
 * runtime from a loaded program, and the one way a run ends. Driver header.
 * Design: docs/vm/08-loader-and-cli.md.
 */
#ifndef AGC_LAUNCH_H
#define AGC_LAUNCH_H

#include "port.h"

/* The most schedulers a run may ask for (--schedulers, AGENTICA_SCHEDULERS). */
#define AGC_SCHEDULERS_MAX 1024

/* The options that the VM takes before the program. max_steps, flush_timeout and schedulers are the values after the
 * defaults and the flags; the seen_ flags say what was typed (the environment may still set the flush timeout and the
 * schedulers). chosen_schedulers, set by agc_launch_env, says the count came from the flag or AGENTICA_SCHEDULERS,
 * not from the default. embedded is the word after --embedded, which only `agentica run` takes: the program is one the
 * binary carries, not a file. The deny_ flags are the --deny-* flags after agc_launch_parse applied --sandbox (all of
 * them) and the rule that any of them turns on deny_native. */
typedef struct {
  int64_t max_steps, flush_timeout, driver, schedulers;
  /* The bytes of --max-heap (agc_heap_limit_set), 0 without it. */
  size_t max_heap;
  /* --max-depth, AGC_DEFAULT_DEPTH without it. */
  int64_t max_depth;
  uint32_t seed;
  /* The agc_jit_mode of --jit or AGENTICA_JIT (vm/jit/jit.h), on by default (a host without an emitter interprets). */
  int jit;
  /* AGENTICA_JIT_GENERATOR=asmjit: AsmJit writes the JIT's code (agc_jit.asmjit). */
  bool asmjit;
  agc_style style;
  const char *source_root;
  const char *embedded;
  /* --program-name: System.program_name, the path of the main program as it was given (the front end passes the
     .agc file; `agentica run` takes the .agcb file when the flag is absent). "" by default. */
  const char *program_name;
  /* The .agcb file of `agentica run`, whose folder holds its native libraries (agc_runtime.native_dir); NULL for
     the front end's hand-off, an embedded program and a session. */
  const char *bytecode_file;
  /* The bytes of that file, to which a library of kernels is tied (vm/aot.h); NULL in the same cases. */
  const uint8_t *bytecode;
  size_t bytecode_bytes;
  /* --aot-library, which only the front end's hand-off takes: the library of kernels that it built for the program.
     Without it, `agentica run` looks beside its .agcb file, unless --aot=off. */
  const char *aot_library;
  bool seen_aot, no_aot;
  /* The kernels that a carried program has in place of a library (agc_aot_open_image); NULL without them. */
  const uint8_t *image;
  size_t image_bytes;
  /* The file of --coverage, where the run writes the LCOV of its lines at the end (vm/cover.c); NULL without it. */
  const char *coverage;
  size_t source_root_chars;
  bool seen_flush, seen_schedulers, chosen_schedulers, seen_seed, seen_driver, seen_jit, sandbox, deny_run,
      deny_net, deny_fs, deny_env, deny_native;
  /* --session: the run is the child of a session of std/code (vm/session.c), on one scheduler and without the JIT. */
  bool session;
} agc_launch_options;

typedef enum { AGC_LAUNCH_OK, AGC_LAUNCH_VERSION, AGC_LAUNCH_HELP, AGC_LAUNCH_BAD } agc_launch_status;

/* What the process keeps for all of its runtimes: the trace settings, the pipes it was started with, the std/ sources
 * of the binary (every runtime gets them), whether this process set UV_USE_IO_URING (libuv's setup runs once per
 * process, and a child must not inherit it), whether a runtime opened the perf map (only the first empties it), and
 * whether the front end may have a JIT (agc_launch_front_end_jit). */
typedef struct {
  agc_trace trace;
  agc_file_ids inherited;
  const agc_std_source *std;
  size_t std_count;
  bool io_started, own_uring_env, perf_map_opened, front_end_jit;
} agc_launch;

/* Makes a write to a closed pipe fail with EPIPE instead of ending the process with SIGPIPE. agc_launch_init does it;
 * a caller that answers something before agc_launch_init (agentica --version) calls this first. */
void agc_launch_ignore_sigpipe(void);

/* Starts the process: fills closed standard descriptors, ignores SIGPIPE, starts the allocator and notes the pipes
 * that came with the process. Call it first. */
void agc_launch_init(agc_launch *launch);

/* Puts the standard streams in binary mode, so a "\n" the VM writes stays one byte (Windows would otherwise write
 * "\r\n"). agc_launch_init calls it; a caller that answers something before agc_launch_init (agentica --version,
 * whose answer must not gain a "\r") calls this first. */
void agc_launch_init_streams(void);
bool agc_launch_utf8_args(int *argc, char ***argv);

/* Reads the options at argv[*at] and on, up to a "--" (skipped), the first word that is not an option, or argc.
 * *at is left on the first word that was not read. On AGC_LAUNCH_BAD the message is already on stderr, started
 * with NAME ("agentica run: ..."). AGC_LAUNCH_VERSION and AGC_LAUNCH_HELP stop the read at --version and at --help or -h
 * (as options, not as the value of one, nor after the file or a "--"), which only `agentica run` answers. */
agc_launch_status agc_launch_parse(const char *name, int argc, char **argv, int *at, agc_launch_options *options);

/* The options of a run that has no flags. */
void agc_launch_defaults(agc_launch_options *options);

/* Applies AGENTICA_FLUSH_TIMEOUT_MS unless --flush-timeout was given, AGENTICA_SCHEDULERS unless --schedulers was
 * given, AGENTICA_JIT unless --jit was given, and AGENTICA_JIT_GENERATOR. False, with a message on stderr, when a
 * variable is not valid. */
bool agc_launch_env(const char *name, agc_launch_options *options);

/* The schedulers of a run that does not choose a count: one per logical core, at most AGC_SCHEDULERS_MAX. */
int64_t agc_launch_default_schedulers(void);

/* False, with a message on stderr, when a chosen count above 1 meets something that needs one scheduler (the profile
 * trace, the test-only blocking output); the default count drops to 1 there instead. Call it once the flags and the
 * environment are both applied. */
bool agc_launch_supported(const char *name, agc_launch_options *options);

/* --deny-native (which every --deny-* flag turns on) and the systems without native calls: false, with the diagnostic
 * on stderr in the run's style, when PROGRAM declares extern functions and may not run (agc_ffi_refusal). Call it
 * after the load, before the VM starts: the caller exits with status 2. */
bool agc_launch_native(const agc_program *program, const agc_launch_options *options);

/* --driver-pid: false when the parent process is not the driver that named itself. */
bool agc_launch_bind(int64_t driver);

/* The deadline of the process, for the child of std/code: TEXT milliseconds from now it ends, whatever runs then (the
 * front end, the hand-off, the program). First as SIGTERM ends it, with the programs of its process group; what still
 * runs 3 seconds later is killed. Windows ends it at once. Nothing lifts it, and no program sees it. "0", or a text
 * that the front end refuses, sets none. Call it once, before the first runtime. */
void agc_launch_deadline(const char *text);

const char *agc_launch_self_path(const char *fallback, char *buffer, size_t size);

/* Reads AGENTICA_VM_TRACE and AGENTICA_VM_TRACE_FILE into launch->trace. */
void agc_launch_trace(agc_launch *launch);

/* The arguments of a program as a List[String]: argv[first] and on. */
agc_value agc_launch_args(int argc, char **argv, int first);

/* Reads a whole regular file of at most AGC_MAX_FILE_BYTES from an open descriptor of known size. NULL when it
 * cannot be read in full; the descriptor is closed either way. */
uint8_t *agc_launch_read(int fd, size_t size);
/* The SIZE bytes at OFFSET of the open file, as agc_launch_read. */
uint8_t *agc_launch_read_at(int fd, uint64_t offset, size_t size);
/* Opens the file of the running binary and gives its size; -1 when it cannot be read. PATH is agc_launch_self_path,
 * which Linux does not need: its /proc/self/exe is the file itself, also after it was moved or removed. */
int agc_launch_self_open(const char *path, size_t *size);
uint8_t *agc_launch_file(const char *path, bool driven, size_t *size);

/* Whether standard error is a terminal. */
bool agc_launch_stderr_tty(void);

/* A runtime for PROGRAM, ready to run: output on descriptors 1 and 2, the stop signals watched, the seed and the
 * options applied. A front end (FRONT_END not NULL, the compiler of the single binary) gets that structure in its
 * runtime and neither standard input nor the channel to a parent process; they stay with the user's program, which
 * is the run that has FRONT_END NULL. */
agc_vm *agc_launch_vm(agc_launch *launch, const agc_program *program, const agc_launch_options *options,
                      agc_value args, agc_front_end *front_end);

/* Decides, before the front end starts, whether it may have a JIT: not with AGENTICA_JIT=off (ENVIRONMENT, from
 * agc_launch_env) and not when WORDS, the user's, have `--jit off`. */
void agc_launch_front_end_jit(agc_launch *launch, const agc_launch_options *environment, int count, char **words);

/* Gives back the machine code of VM, a front end whose run is over, before the program that it handed over starts. */
void agc_launch_end_jit(agc_launch *launch, agc_vm *vm);

/* Ends a run: the children are stopped, output and files are flushed, the LCOV of --coverage is written, a diagnostic
 * is printed. It returns the exit status without leaving the process; the hand-off from the front end to the program
 * uses it to retire the front end. *OUTCOME is rewritten when a write of standard output or error, or of the
 * coverage file, failed (and no stop signal ended the run): it becomes AGC_FAILED with RUNTIME-INTERNAL and the
 * message "cannot write to standard output" (or error, or the coverage file), which is printed, and the status is 1.
 * A standard output or error whose reader left (agc_stdio_gone) is no error: the outcome becomes AGC_EXITED with
 * AGC_EXIT_READER_GONE, unless it already failed or exited with another status.
 * A caller that decides from the outcome afterwards must read the rewritten one. */
int agc_launch_settle(agc_vm *vm, agc_outcome *outcome);

/* The last step of a process: raises the stop signal that ended the run, if any, or exits with CODE. */
_Noreturn void agc_launch_exit(int code);

/* Runs the user's program on VM up to the end of the process: agc_vm_run, agc_launch_settle, then agc_launch_exit, the
 * one exit path of docs/vm/14-core-invariants.md, 14.4. A program with a `main def` runs in UI mode: the whole VM on a
 * second thread, and this one, the main thread of the process, serves the main pool. */
_Noreturn void agc_launch_run(agc_vm *vm);

#endif
