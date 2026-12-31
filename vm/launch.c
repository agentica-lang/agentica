/*
 * What the two ways of starting a VM in the agentica binary share: the option
 * parser, the entropy for seeds, the trace setup, the runtime set-up from a
 * loaded program and the one exit path. Driver, not a layer. The choices
 * that differ (a run of the front end, `agentica run`) stay in agentica.c.
 * Design: docs/vm/08-loader-and-cli.md and docs/vm/14-core-invariants.md, 14.4.
 */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#ifdef _WIN32
#define _CRT_RAND_S
#endif
#include "launch.h"

#include "aot.h"
#include "core.h"
#include "services.h"
#include "file_io.h"
#include "jit/jit.h"
#include "sys.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef __linux__
#include <sys/prctl.h>
#include <sys/random.h>
#endif

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#include <shellapi.h>

#define TRACE_OPEN (_O_WRONLY | _O_APPEND | _O_CREAT | _O_NOINHERIT | _O_BINARY)
#define TRACE_MODE (_S_IREAD | _S_IWRITE)
#else
#include <unistd.h>

#define TRACE_OPEN (O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)
#define TRACE_MODE 0600
#endif

/* make coverage (AGC_COVERAGE): the counters are written by an exit handler, which the _exit of agc_launch_exit skips,
   so the end of a run writes them first. */
#if defined(AGC_COVERAGE) && defined(__clang__)
int __llvm_profile_write_file(void);
#define COVERAGE_WRITE() ((void)__llvm_profile_write_file())
#elif defined(AGC_COVERAGE)
void __gcov_dump(void);
#define COVERAGE_WRITE() __gcov_dump()
#else
#define COVERAGE_WRITE() ((void)0)
#endif

/* Steps between two samples of the folded profile: a sample walks the stack, so one every 1000 steps keeps its cost to
   a few percent of a profiled run, and a run of a million steps still gets a thousand samples. */
#define PROFILE_SAMPLE 1000
#define PROFILE_SAMPLE_MAX 1000000000

/* The file of --coverage while the LCOV goes to it (agc_cover_lcov): the pieces gather in `data`, which is written
   when it is full and at the end, and `failed` says that a write did not take all of it. */
typedef struct {
  int fd;
  bool failed;
  size_t used;
  char data[65536];
} cover_file;

/* What run_beside_main hands to the VM thread. */
typedef struct {
  agc_vm *vm;
  agc_sys_mutex lock;
  agc_sys_cond wake;
  bool scanned;
#if !defined(_WIN32)
  sigset_t signals;
#endif
  agc_sys_thread self;
} vm_start;

#define VM_THREAD_FIX "free memory"

/* The stack of a thread that only waits (start_aside). */
#define ASIDE_STACK ((size_t)256 << 10)

/* The deadline of a process (agc_launch_deadline): how long its clean end may take before it is killed, longer than
   the end of its children (agc_processes_stop). */
#define DEADLINE_GRACE_MS 3000
/* As many digits as the front end takes after --guest. */
#define DEADLINE_MS_MAX INT64_C(999999999999)

#ifndef _WIN32
static bool urandom_entropy(uint8_t *out, size_t len) {
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  size_t done = 0;
  while (done < len) {
    ssize_t n = read(fd, out + done, len - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    done += (size_t)n;
  }
  close(fd);
  return done == len;
}
#endif

#ifdef __linux__
static bool os_entropy(uint8_t *out, size_t len) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = getrandom(out + done, len - done, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return urandom_entropy(out, len);
    done += (size_t)n;
  }
  return true;
}
#elif defined(_WIN32)
static bool os_entropy(uint8_t *out, size_t len) {
  for (size_t k = 0; k < len; k++) {
    unsigned int x;
    if (rand_s(&x) != 0) return false;
    out[k] = (uint8_t)x;
  }
  return true;
}
#else
static bool os_entropy(uint8_t *out, size_t len) { return urandom_entropy(out, len); }
#endif

/* The largest seed --seed takes. A seed drawn from the system is kept in the same range, so the number that
   Random.seed gives can be passed back with --seed to get the same random numbers. */
#define SEED_MAX UINT64_C(2147483647)

static uint64_t entropy_seed(void) {
  uint8_t bytes[8];
  if (!os_entropy(bytes, sizeof bytes)) {
    struct timespec ts = {0};
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) return 0;
    return ((uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec) & SEED_MAX;
  }
  uint64_t seed = 0;
  for (unsigned k = 0; k < 8; k++) seed |= (uint64_t)bytes[k] << (8 * k);
  return seed & SEED_MAX;
}

static void seed_map_hash(agc_vm *vm) {
  uint8_t key[16];
  if (!os_entropy(key, sizeof key)) return;
  uint64_t k0 = 0, k1 = 0;
  for (unsigned k = 0; k < 8; k++) {
    k0 |= (uint64_t)key[k] << (8 * k);
    k1 |= (uint64_t)key[8 + k] << (8 * k);
  }
  vm->rt->hash_key[0] = k0;
  vm->rt->hash_key[1] = k1;
}

#ifdef __linux__
bool agc_launch_bind(int64_t driver) {
  signal(SIGTERM, SIG_DFL);
  if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) return false;
  return (int64_t)getppid() == driver;
}
#elif defined(__APPLE__)
bool agc_launch_bind(int64_t driver) { return (int64_t)getppid() == driver; }
#else
bool agc_launch_bind(int64_t driver) {
  int64_t parent = agc_sys_getppid();
  return parent > 0 && parent == driver;
}
#endif

const char *agc_launch_self_path(const char *fallback, char *buffer, size_t size) {
  size_t len = size;
  if (!size || agc_sys_exepath(buffer, &len) != 0 || len + 1 >= size) return fallback;
  buffer[len] = '\0';
  return buffer;
}

#ifdef __linux__
int agc_launch_self_open(const char *path, size_t *size) {
  (void)path;
  return agc_fs_bytecode_open("/proc/self/exe", false, SIZE_MAX, size);
}
#else
int agc_launch_self_open(const char *path, size_t *size) { return agc_fs_bytecode_open(path, false, SIZE_MAX, size); }
#endif

/* A failure of the file flush or of the native frees: the run's outcome is kept, and one line says what may be lost. */
static void flush_failed(agc_vm *vm, bool natives) {
  agc_sync_reset(vm);
  const agc_outcome *o = &vm->rt->outcome;
  agc_notice notice;
  agc_print_flush_failed(agc_notice_begin(&vm->rt->err, &notice), o->code, o->message, o->message_len, natives,
                         vm->rt->style);
  agc_notice_end(vm, &notice, AGC_NOTICE_FINAL);
}

static void flush_files(agc_vm *vm) {
  if (AGC_CATCH(vm->fail) == 0) {
    agc_io_flush_files(vm);
    return;
  }
  flush_failed(vm, false);
}

/* What native code still owns, freed after the files (agc_ffi_end); false when the flush limit ran out first. After a
   stop signal, also one that comes during the wait, the frees do not wait for running compute calls: what they hold is
   not freed. A failure (the loop cannot start) frees nothing more and says so; it is not a timeout. */
static bool free_natives(agc_vm *vm) {
  if (AGC_CATCH(vm->fail) == 0) return agc_ffi_end(vm, agc_io_stop_signal);
  flush_failed(vm, true);
  return true;
}

static void quit_loop(agc_vm *vm) {
  if (AGC_CATCH(vm->fail) == 0)
    agc_io_quit_main(vm);
  else
    flush_failed(vm, true);
}

static void print_outcome(agc_vm *vm, const agc_outcome *outcome, agc_notice_mode mode) {
  agc_notice notice;
  agc_print_diagnostic(agc_notice_begin(&vm->rt->err, &notice), vm->rt->program, outcome, vm->rt->style, false);
  agc_notice_end(vm, &notice, mode);
}

static void announce_outcome(agc_vm *vm, const agc_outcome *outcome) {
  if (AGC_CATCH(vm->fail) == 0) print_outcome(vm, outcome, AGC_NOTICE_KEPT);
}

static void cover_flush(cover_file *file) {
  size_t done = 0;
  while (!file->failed && done < file->used) {
    int64_t wrote = agc_fs_write(file->fd, file->data + done, file->used - done);
    if (wrote <= 0) file->failed = true;
    else done += (size_t)wrote;
  }
  file->used = 0;
}

static void cover_put(void *context, const char *text, size_t size) {
  cover_file *file = context;
  while (size > 0) {
    if (file->used == sizeof file->data) cover_flush(file);
    size_t room = sizeof file->data - file->used;
    size_t part = size < room ? size : room;
    memcpy(file->data + file->used, text, part);
    file->used += part;
    text += part;
    size -= part;
  }
}

/* The mode the report gets: the target's, made first when it is missing, so a new one has 0666 less the umask, as
   File.write_text makes a file. False when the target cannot be made or is not a regular file. */
static bool cover_mode(const char *path, int *mode) {
  int fd = agc_fs_open(path, AGC_FS_WRITE | AGC_FS_CREATE);
  if (fd < 0) return false;
  agc_fs_info info;
  bool ok = agc_fs_fstat(fd, &info) == 0 && AGC_FS_ISREG(info.mode);
  ok = agc_fs_close(fd) == 0 && ok;
  *mode = (int)(info.mode & 0777);
  return ok;
}

/* Writes the LCOV of --coverage to a new file beside its target, then puts it in the target's place, so a reader never
   sees half a report; false when it cannot be written. The fsync before the rename keeps a power loss from leaving an
   empty file there (as File.write_text, vm/files.c). It runs after the schedulers are joined, so the counts are
   final. */
static bool write_coverage(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  if (!rt->cover) return true;
  int mode = 0;
  if (!cover_mode(rt->cover_path, &mode)) return false;
  cover_file *file = malloc(sizeof *file);
  char *fresh = NULL;
  int fd = file ? agc_fs_open_beside(rt->cover_path, &fresh) : -1;
  bool ok = fd >= 0;
  if (ok) {
    file->fd = fd;
    file->failed = false;
    file->used = 0;
    agc_cover_lcov(rt->cover, rt->program, cover_put, file);
    cover_flush(file);
    ok = !file->failed && agc_fs_fchmod(fd, mode) == 0 && agc_fs_fsync(fd) == 0;
    ok = agc_fs_close(fd) == 0 && ok;
    ok = ok && agc_fs_replace(fresh, rt->cover_path) == 0;
    if (ok)
      (void)agc_fs_sync_folder(rt->cover_path);
    else
      agc_fs_unlink(fresh);
  }
  free(fresh);
  free(file);
  return ok;
}

/* The notice of a run that failed, or was stopped, and could not write its coverage file either: the failure is the
   run's own, so this one is a line of its own. */
static void coverage_notice(agc_vm *vm) {
  agc_notice notice;
  FILE *err = agc_notice_begin(&vm->rt->err, &notice);
  if (vm->rt->style == AGC_STYLE_JSON)
    fputs("{\"warning\":\"cannot write the coverage file\"}\n", err);
  else
    fputs("agentica: cannot write the coverage file\n", err);
  agc_notice_end(vm, &notice, AGC_NOTICE_FINAL);
}

/* agc_io_goodbye runs requests left in the inbox, and one may fail (sweep's "a job was freed while held"). vm->fail
   still points at the run's setjmp, whose frame has returned, so goodbye gets its own target. A failure becomes the
   outcome of a run that did not fail, else it is printed beside the run's own. */
static bool nets_drained(agc_vm *vm, void *arg) {
  (void)vm;
  (void)arg;
  return !agc_net_draining() || agc_io_stop_signal();
}

static void say_goodbye(agc_vm *vm, agc_outcome *outcome) {
  if (AGC_CATCH(vm->fail) == 0) {
    agc_io_goodbye(vm);
    /* A socket closed with bytes in its write buffer (TCP.write) sends them first, at most for the flush limit; its
       own timer ends the wait and counts what it dropped, so this wait is a little longer. After a stop signal, also
       one that comes during the wait, the exit does not wait for a peer: the bytes are dropped at once. */
    if (vm->rt->loop && agc_net_draining()) {
      if (!agc_io_stop_signal())
        (void)agc_io_wait_for(vm, nets_drained, NULL, agc_clock_ms() + (uint64_t)vm->rt->flush_timeout + 1000);
      if (agc_io_stop_signal()) agc_net_give_up(vm);
    }
    if (agc_net_dropped()) {
      agc_notice notice;
      fprintf(agc_notice_begin(&vm->rt->err, &notice),
              "agentica: warning: closed sockets dropped %" PRIu64 " unsent bytes that the peer did not read in time\n",
              agc_net_dropped());
      agc_notice_end(vm, &notice, AGC_NOTICE_KEPT);
    }
    return;
  }
  agc_sync_reset(vm);
  if (outcome->kind == AGC_FAILED)
    announce_outcome(vm, vm->outcome);
  else
    *outcome = *vm->outcome;
}

/* The one exit path (docs/vm/14-core-invariants.md, 14.4): the queued compute calls are dropped, then the children,
   then the loop of a UI toolkit on the main thread is asked to return, then standard output (a C stream whose lock a
   compute call holds is skipped: agc_stdio_flush) and the files, then what native code still owns, then the exit.
   Nothing else is drained: the sockets are closed in goodbye (agc_io_goodbye), and the OS frees the other descriptors
   and the memory. */
int agc_launch_settle(agc_vm *vm, agc_outcome *outcome) {
  /* With several schedulers agc_run_over has set it already; at one, nothing has. From here no queued compute job
     starts (run_compute in vm/loop.c). */
  atomic_store_explicit(&vm->rt->over, true, memory_order_release);
  /* No task reads a signal channel any more: from here a subscribed signal takes the stop path, as without a
     subscription (a second one ends a stuck flush). */
  agc_io_signals_end(vm);
  agc_ffi_stop_queued(vm);
  agc_processes_stop(vm);
  agc_io_children_stopped();
  /* After the children: a second stop signal ends the wait for a hook that blocks, and the process with it. */
  quit_loop(vm);
  /* Before the diagnostic of the outcome, which a reader of --json takes from the last line of stderr. */
  const char *missing;
  for (size_t k = 0; (missing = agc_ffi_missing(vm, k)); k++) {
    agc_notice notice;
    agc_print_native_missing(agc_notice_begin(&vm->rt->err, &notice), missing, vm->rt->native_dir, vm->rt->style);
    agc_notice_end(vm, &notice, AGC_NOTICE_FINAL);
  }
  say_goodbye(vm, outcome);
  bool stdout_ok = agc_stdio_flush(stdout) != AGC_STDIO_FAILED;
  bool stdout_gone = !stdout_ok && agc_stdio_gone(errno);
  agc_stdio_flush(stderr);
  if (outcome->kind == AGC_FAILED) announce_outcome(vm, outcome);
  flush_files(vm);
  agc_files_close(vm);
  bool covered = write_coverage(vm);
  bool freed = free_natives(vm);
  stdout_ok = stdout_ok && !agc_output_failed(&vm->rt->out);
  stdout_gone = stdout_gone || agc_output_gone(&vm->rt->out);
  if (vm->rt->flush_expired || !freed) {
    agc_notice notice;
    agc_print_flush_timeout(agc_notice_begin(&vm->rt->err, &notice), vm->rt->flush_timeout, vm->rt->flush_expired,
                            !freed, vm->rt->style);
    agc_notice_end(vm, &notice, AGC_NOTICE_FINAL);
  }
  const char *write_error = NULL;
  if (outcome->kind != AGC_FAILED && !agc_io_stop_signal()) {
    if (stdout_ok && agc_stdio_flush(stdout) == AGC_STDIO_FAILED) {
      stdout_ok = false;
      stdout_gone = agc_stdio_gone(errno);
    }
    bool stderr_ok = !agc_output_failed(&vm->rt->err), stderr_gone = agc_output_gone(&vm->rt->err);
    if (!stdout_ok && !stdout_gone) {
      write_error = "cannot write to standard output";
    } else if (!stderr_ok && !stderr_gone) {
      write_error = "cannot write to standard error";
    } else if (stdout_gone || stderr_gone) {
      /* The reader of standard output or error left (`prog | head`): a quiet end, as fail_write in vm/output.c. */
      if (outcome->kind != AGC_EXITED || outcome->exit_code == 0) {
        outcome->kind = AGC_EXITED;
        outcome->exit_code = AGC_EXIT_READER_GONE;
      }
    } else if (!covered) {
      write_error = "cannot write the coverage file";
    }
  } else if (!covered) {
    coverage_notice(vm);
  }
  if (write_error) {
    outcome->kind = AGC_FAILED;
    outcome->code = "RUNTIME-INTERNAL";
    outcome->message = write_error;
    outcome->message_len = strlen(outcome->message);
    outcome->span = 0;
    outcome->stack.shown = false;
    print_outcome(vm, outcome, AGC_NOTICE_FINAL);
  }
  int code = 0;
  if (outcome->kind == AGC_FAILED) {
    code = 1;
  } else if (outcome->kind == AGC_EXITED && outcome->exit_code >= 1 && outcome->exit_code <= 255) {
    code = (int)outcome->exit_code;
  }
  AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "end code=%d signal=%d", code, agc_io_stop_signal());
  agc_stdio_flush(stdout);
  agc_stdio_flush(stderr);
  return code;
}

void agc_launch_exit(int code) {
  agc_tty_restore();
#if defined(__linux__) || defined(__APPLE__)
  sigset_t saved;
  COVERAGE_WRITE();
  agc_io_block_stop(&saved);
  int sig = agc_io_stop_signal();
  /* The stop signals stay blocked from here, so no handler runs after the state was read; agc_io_die_by unblocks
     SIG alone before it raises it. */
  if (sig) agc_io_die_by(sig);
  _exit(code);
#elif defined(_WIN32)
  /* Not exit(): it runs the atexit handlers and flushes every C stream while a compute thread may hold a stream's
     lock, and ExitProcess (the end of exit and _exit) kills that thread, then runs the DLLs' detach code, which may
     wait for the lock forever. agc_launch_settle has flushed stdout, stderr and the files. */
  agc_exit_now((unsigned)code);
#else
  exit(code);
#endif
}

/* The last answer of the session child (vm/session.c), sent within the flush limit (at least a second), as the other
   writes at the end of a run, and caught like theirs. A failure that went to the front end of the session is not shown
   again here; the run still ends with 1. */
static void session_ended(agc_vm *vm, agc_outcome *outcome) {
  if (AGC_CATCH(vm->fail) == 0) {
    uint64_t limit = vm->rt->flush_timeout > 1000 ? (uint64_t)vm->rt->flush_timeout : 1000;
    if (agc_session_ended(vm, outcome, agc_clock_ms() + limit, agc_io_stop_signal))
      *outcome = (agc_outcome){.kind = AGC_EXITED, .exit_code = 1};
    return;
  }
  /* As in say_goodbye: a failure on the way is the run's outcome, shown once by agc_launch_settle, unless the run had
     failed already, whose failure stays. */
  agc_sync_reset(vm);
  if (outcome->kind != AGC_FAILED) *outcome = *vm->outcome;
}

static _Noreturn void run_to_end(agc_vm *vm) {
  agc_outcome outcome = agc_vm_run(vm);
  if (vm->rt->session) session_ended(vm, &outcome);
  int code = agc_launch_settle(vm, &outcome);
  agc_output_end(vm);
  agc_launch_exit(code);
}

/* A thread that the collector does not know, for the rest of the process. It keeps every signal blocked: the loop's
   thread handles them. */
static void start_aside(const char *what, void (*fn)(void *arg), void *arg) {
  agc_sys_thread thread;
#ifdef _WIN32
  int err = agc_sys_thread_start(&thread, ASIDE_STACK, fn, arg);
#else
  sigset_t all, saved;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &saved);
  int err = agc_sys_thread_start(&thread, ASIDE_STACK, fn, arg);
  pthread_sigmask(SIG_SETMASK, &saved, NULL);
#endif
  if (err) agc_thread_start_failed(what, err, VM_THREAD_FIX);
  (void)agc_sys_thread_detach(&thread);
}

#if defined(__APPLE__)
static void start_relay(vm_start *start) {
  start->self = agc_sys_thread_self();
  start_aside("the signal thread", agc_io_relay_stop, &start->self);
}
#else
static void start_relay(vm_start *start) { (void)start; }
#endif

/* The VM thread of UI mode owns the run, up to the exit of the process. The stop signals, blocked in the thread that
   started it, are its own again (`signals`). The collector scans this stack once `scanned` is set. */
static void vm_thread(void *arg) {
  vm_start *start = arg;
#if !defined(_WIN32)
  pthread_sigmask(SIG_SETMASK, &start->signals, NULL);
#endif
  start_relay(start);
  if (!agc_gc_thread_enter()) agc_thread_start_failed("the VM thread", 0, VM_THREAD_FIX);
  agc_vm *vm = start->vm;
  agc_sys_mutex_lock(&start->lock);
  start->scanned = true;
  agc_sys_cond_signal(&start->wake);
  agc_sys_mutex_unlock(&start->lock);
  run_to_end(vm);
}

/* UI mode (docs/vm/16-architecture.md §16.9, "The main thread"). `start` stays on this stack, which outlives the VM
   thread's use of it: this thread never returns. It blocks the stop signals before the other thread exists, so none of
   them is handled here, and leaves the collector for good only once the VM thread keeps `vm` alive. */
static _Noreturn void run_beside_main(agc_vm *vm) {
  vm_start start = {.vm = vm};
  void *thread = agc_threads_new(1);
  agc_compute *pool = agc_io_open_main(vm);
  if (!pool) {
    fputs("agentica: cannot make the pool of the main thread: the system refused an event loop or a lock (ulimit -n)\n",
          stderr);
    agc_launch_exit(70);
  }
  if (agc_sys_mutex_init(&start.lock) != 0 || agc_sys_cond_init(&start.wake) != 0)
    agc_thread_start_failed("the VM thread", 0, VM_THREAD_FIX);
#if !defined(_WIN32)
  agc_io_block_stop(&start.signals);
#endif
  agc_gc_allow_threads();
  int err = agc_thread_start(thread, 0, vm_thread, &start);
  if (err) agc_thread_start_failed("the VM thread", err, VM_THREAD_FIX);
  agc_sys_mutex_lock(&start.lock);
  while (!start.scanned) agc_sys_cond_wait(&start.wake, &start.lock);
  agc_sys_mutex_unlock(&start.lock);
  agc_gc_thread_leave();
  agc_compute_serve(pool);
  agc_internal_abort("the main pool closed before the end of the process");
}

static bool ui_mode(const agc_program *program) {
  /* Test-only: AGENTICA_VM_TEST_MAIN_THREAD=1 runs any program in UI mode. */
  const char *forced = getenv("AGENTICA_VM_TEST_MAIN_THREAD");
  return program->native_main || (forced && strcmp(forced, "1") == 0);
}

void agc_launch_run(agc_vm *vm) {
  if (ui_mode(vm->rt->program)) run_beside_main(vm);
  run_to_end(vm);
}

#ifdef _WIN32
static int private_trace_fd(int fd) { return fd; }
#else
static int private_trace_fd(int fd) {
  struct stat info;
  if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()) {
    close(fd);
    return -1;
  }
  if (fd > 2) return fd;
  int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
  close(fd);
  return moved;
}
#endif

#if defined(__linux__) || defined(__APPLE__)
static void fill_standard_fds(void) {
  for (int fd = 0; fd <= 2; fd++) {
    if (fcntl(fd, F_GETFD) != -1 || errno != EBADF) continue;
    int opened = open("/dev/null", fd == 0 ? O_WRONLY : O_RDONLY);
    if (opened < 0 || opened == fd) continue;
    dup2(opened, fd);
    close(opened);
  }
}
#endif

void agc_launch_ignore_sigpipe(void) {
#ifdef SIGPIPE
  signal(SIGPIPE, SIG_IGN);
#endif
}

void agc_launch_init_streams(void) {
#ifdef _WIN32
  for (int fd = 0; fd <= 2; fd++)
    if (agc_sys_guess_handle(fd) != AGC_SYS_HANDLE_UNKNOWN) _setmode(fd, _O_BINARY);
  setvbuf(stdout, NULL, _IONBF, 0);
#endif
}

void agc_launch_init(agc_launch *launch) {
#if defined(__linux__) || defined(__APPLE__)
  fill_standard_fds();
#endif
  agc_launch_ignore_sigpipe();
  agc_launch_init_streams();
  /* Before agc_init, which starts the collector's threads: the registration is cheap only while this is the one. */
  agc_jit_mem_sync_register();
  agc_init();
  memset(launch, 0, sizeof *launch);
  launch->inherited = agc_files_inherited();
}

bool agc_launch_utf8_args(int *argc, char ***argv) {
#ifdef _WIN32
  int count = 0;
  wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &count);
  if (!wide) return false;
  char **words = agc_alloc(agc_size_mul(agc_size_add((size_t)count, 1), sizeof(char *)));
  for (int k = 0; k < count; k++) {
    int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[k], -1, NULL, 0, NULL, NULL);
    if (!len) { LocalFree(wide); return false; }
    words[k] = agc_alloc_atomic((size_t)len);
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[k], -1, words[k], len, NULL, NULL)) {
      LocalFree(wide);
      return false;
    }
  }
  words[count] = NULL;
  LocalFree(wide);
  *argc = count;
  *argv = words;
#else
  (void)argc;
  (void)argv;
#endif
  return true;
}

static bool parse_count(const char *text, int64_t *count) {
  if (!*text) return false;
  int64_t value = 0;
  bool clamped = false;
  for (const char *c = text; *c; c++) {
    if (*c < '0' || *c > '9') return false;
    if (!clamped && (__builtin_mul_overflow(value, 10, &value) || __builtin_add_overflow(value, *c - '0', &value)))
      clamped = true;
  }
  if (clamped) value = INT64_MAX;
  *count = value;
  return true;
}

#ifdef _WIN32
/* No other thread can raise a stop signal here; the job object ends the children with this process. */
static _Noreturn void end_late(void) { agc_exit_now(128 + SIGTERM); }
#else
/* SIG for this process, and for the programs it started when it leads its process group, as std/code starts it. */
static void signal_all(int sig) { (void)kill(getpgrp() == getpid() ? 0 : getpid(), sig); }

static _Noreturn void end_late(void) {
  signal_all(SIGTERM);
  agc_sys_sleep_ms(DEADLINE_GRACE_MS);
  signal_all(SIGKILL);
  _exit(128 + SIGKILL);
}
#endif

/* It takes no lock, no turn and no GC memory, and the collector does not know it, so nothing that the program does
   holds it up. */
static void deadline_thread(void *arg) {
  uint64_t by = *(const uint64_t *)arg;
  for (uint64_t now; (now = agc_sys_hrtime_ns()) < by;) agc_sys_sleep_ms((unsigned)agc_sys_wait_ms(by - now));
  end_late();
}

void agc_launch_deadline(const char *text) {
  static uint64_t by;
  int64_t ms = 0;
  if (!parse_count(text, &ms) || ms == 0 || ms > DEADLINE_MS_MAX) return;
  by = agc_sys_hrtime_ns() + (uint64_t)ms * 1000000u;
  start_aside("the deadline thread", deadline_thread, &by);
}

/* The sampling period of the folded profile output (AGENTICA_PROFILE_FORMAT=folded), in steps: AGENTICA_PROFILE_SAMPLE
   or PROFILE_SAMPLE. 0 keeps the report. A value that is not understood is said on the trace output and changes
   nothing. */
static uint64_t profile_every(int fd) {
  const char *format = getenv("AGENTICA_PROFILE_FORMAT");
  if (!format || !*format || strcmp(format, "report") == 0) return 0;
  if (strcmp(format, "folded") != 0) {
    agc_trace_message(fd, "unknown profile format", format, strlen(format), true);
    return 0;
  }
  const char *sample = getenv("AGENTICA_PROFILE_SAMPLE");
  int64_t every = PROFILE_SAMPLE;
  if (sample && *sample && (!parse_count(sample, &every) || every < 1 || every > PROFILE_SAMPLE_MAX)) {
    agc_trace_message(fd, "AGENTICA_PROFILE_SAMPLE needs 1 to 1000000000 steps, not", sample, strlen(sample), true);
    every = PROFILE_SAMPLE;
  }
  return (uint64_t)every;
}

/* The window of the gc_survival trace, AGENTICA_GC_SURVIVAL_WINDOW in bytes with an optional K, M or G, and its
   sample, AGENTICA_GC_SURVIVAL_SAMPLE: one window in that many is measured. A value that is not understood is said on
   the trace output and keeps the default. */
static void survival_settings(agc_trace *trace, int fd) {
  if (!AGC_TRACE_ON(trace, AGC_TRACE_GC_SURVIVAL)) return;
  const char *window = getenv("AGENTICA_GC_SURVIVAL_WINDOW");
  size_t bytes = 0;
  if (window && *window && agc_gc_heap_parse(window, &bytes) && bytes > 0)
    trace->survival_window = bytes;
  else if (window && *window)
    agc_trace_message(fd, "AGENTICA_GC_SURVIVAL_WINDOW needs a positive size such as 1M, not", window,
                      strlen(window), true);
  const char *sample = getenv("AGENTICA_GC_SURVIVAL_SAMPLE");
  int64_t every = 0;
  if (sample && *sample && parse_count(sample, &every) && every >= 1 && every <= UINT32_MAX)
    trace->survival_sample = (uint32_t)every;
  else if (sample && *sample)
    agc_trace_message(fd, "AGENTICA_GC_SURVIVAL_SAMPLE needs a count of windows such as 10, not", sample,
                      strlen(sample), true);
}

/* The trace file name with every "{pid}" replaced by this process's id: the children of a test run (the front end, the
   runner, each scenario child) share one environment, so a pattern gives each its own file. False when the name does
   not fit in `cap` bytes. */
static bool trace_file_name(const char *path, char *out, size_t cap) {
  char pid[24];
  snprintf(pid, sizeof pid, "%lu", (unsigned long)agc_sys_getpid());
  size_t used = 0, pid_size = strlen(pid);
  for (const char *at = path; *at;) {
    const char *piece = at;
    size_t size = 1;
    if (strncmp(at, "{pid}", 5) == 0) {
      piece = pid;
      size = pid_size;
      at += 5;
    } else {
      at++;
    }
    if (used + size >= cap) return false;
    memcpy(out + used, piece, size);
    used += size;
  }
  out[used] = '\0';
  return true;
}

void agc_launch_trace(agc_launch *launch) {
  const char *names = getenv("AGENTICA_VM_TRACE");
  const char *path = getenv("AGENTICA_VM_TRACE_FILE");
  int fd = 2;
  if (AGC_TRACE_BUILD && names && *names && path && *path) {
    char expanded[4096];
    bool fits = trace_file_name(path, expanded, sizeof expanded);
    fd = fits ? open(expanded, TRACE_OPEN, TRACE_MODE) : -1;
    if (fd >= 0) fd = private_trace_fd(fd);
    if (fd < 0) {
      const char *shown = fits ? expanded : path;
      agc_trace_message(2, "cannot open", shown, strlen(shown), false);
      names = NULL;
      fd = 2;
    }
  }
  agc_trace_parse(&launch->trace, names, fd);
  survival_settings(&launch->trace, fd);
  if (!AGC_TRACE_ON(&launch->trace, AGC_TRACE_PROFILE)) return;
  launch->trace.profile_every = profile_every(fd);
  /* Test-only: a small limit of folded stacks, so a test reaches it with a short program. */
  const char *stacks = getenv("AGENTICA_VM_TEST_PROFILE_STACKS");
  int64_t limit = 0;
  if (stacks && parse_count(stacks, &limit) && limit > 0 && limit <= UINT32_MAX)
    launch->trace.profile_stacks = (uint32_t)limit;
}

agc_value agc_launch_args(int argc, char **argv, int first) {
  size_t n = first < argc ? (size_t)(argc - first) : 0;
  agc_list_builder b;
  agc_list_builder_sized(&b, n);
  for (size_t k = 0; k < n; k++) {
    const char *arg = argv[(size_t)first + k];
    agc_list_builder_push(&b, agc_string_value(agc_utf8_decode((const uint8_t *)arg, strlen(arg), "?")));
  }
  return agc_list_value(agc_list_builder_finish(&b));
}

uint8_t *agc_launch_read(int fd, size_t size) {
  if (size > AGC_MAX_FILE_BYTES) { agc_fs_close(fd); return NULL; }
  uint8_t *data = agc_alloc_atomic(size);
  size_t done = 0;
  while (done < size) {
    int64_t n = agc_fs_read(fd, data + done, size - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    done += (size_t)n;
  }
  agc_fs_close(fd);
  return done == size ? data : NULL;
}

uint8_t *agc_launch_read_at(int fd, uint64_t offset, size_t size) {
  if (offset > INT64_MAX || agc_fs_seek(fd, (int64_t)offset) != 0) {
    agc_fs_close(fd);
    return NULL;
  }
  return agc_launch_read(fd, size);
}

bool agc_launch_stderr_tty(void) { return agc_sys_guess_handle(2) == AGC_SYS_HANDLE_TTY; }

uint8_t *agc_launch_file(const char *path, bool driven, size_t *size) {
  int fd = agc_fs_bytecode_open(path, driven, AGC_MAX_FILE_BYTES, size);
  return fd < 0 ? NULL : agc_launch_read(fd, *size);
}

static bool once(const char *name, bool *seen, const char *option) {
  if (*seen) {
    fprintf(stderr, "%s: the %s option can only be specified once\n", name, option);
    return false;
  }
  *seen = true;
  return true;
}

static bool parse_flush(const char *text, int64_t *ms) {
  return parse_count(text, ms) && *ms <= AGC_FLUSH_TIMEOUT_MAX_MS;
}

static bool parse_schedulers(const char *text, int64_t *count) {
  return parse_count(text, count) && *count >= 1 && *count <= AGC_SCHEDULERS_MAX;
}

/* One scheduler per logical core (agc_sys_parallelism, which counts the CPUs this process may run on), at most
   AGC_SCHEDULERS_MAX. */
int64_t agc_launch_default_schedulers(void) {
  unsigned int cores = agc_sys_parallelism();
  if (cores < 1) return 1;
  return cores > AGC_SCHEDULERS_MAX ? AGC_SCHEDULERS_MAX : (int64_t)cores;
}

static bool parse_steps(const char *text, int64_t *steps) { return parse_count(text, steps) && *steps > 0; }

static bool parse_depth(const char *text, int64_t *depth) {
  return parse_count(text, depth) && *depth >= 1 && *depth <= AGC_DEPTH_LIMIT;
}

static bool parse_seed(const char *text, uint32_t *seed) {
  if (!*text) return false;
  uint64_t value = 0;
  for (const char *c = text; *c; c++) {
    if (*c < '0' || *c > '9') return false;
    value = value * 10 + (uint64_t)(*c - '0');
    if (value > SEED_MAX) return false;
  }
  *seed = (uint32_t)value;
  return true;
}

void agc_launch_defaults(agc_launch_options *options) {
  memset(options, 0, sizeof *options);
  options->max_steps = INT64_MAX;
  options->max_depth = AGC_DEFAULT_DEPTH;
  options->flush_timeout = AGC_FLUSH_TIMEOUT_MS;
  options->schedulers = agc_launch_default_schedulers();
  options->style = AGC_STYLE_PLAIN;
  options->jit = AGC_JIT_ON;
  options->source_root = "";
  options->program_name = "";
}

bool agc_launch_env(const char *name, agc_launch_options *options) {
  const char *flush = getenv("AGENTICA_FLUSH_TIMEOUT_MS");
  int64_t ms = 0;
  if (flush && !parse_flush(flush, &ms)) {
    fprintf(stderr, "%s: AGENTICA_FLUSH_TIMEOUT_MS needs an integer from 0 to 86400000\n", name);
    return false;
  }
  if (flush && !options->seen_flush) options->flush_timeout = ms;
  /* A bad variable is an error even when the flag is given, as the flush limit's is: the flag wins over a valid value
     only. */
  const char *schedulers = getenv("AGENTICA_SCHEDULERS");
  /* An empty value is unset, so `export AGENTICA_SCHEDULERS=` gives back the default count. */
  if (schedulers && !*schedulers) schedulers = NULL;
  int64_t count = 0;
  if (schedulers && !parse_schedulers(schedulers, &count)) {
    fprintf(stderr, "%s: AGENTICA_SCHEDULERS needs an integer from 1 to %d\n", name, AGC_SCHEDULERS_MAX);
    return false;
  }
  if (schedulers && !options->seen_schedulers) options->schedulers = count;
  options->chosen_schedulers = options->seen_schedulers || schedulers;
  const char *jit = getenv("AGENTICA_JIT");
  agc_jit_mode mode = AGC_JIT_OFF;
  if (jit && *jit && !agc_jit_mode_parse(jit, &mode)) {
    fprintf(stderr, "%s: AGENTICA_JIT needs off, on or always\n", name);
    return false;
  }
  if (jit && *jit && !options->seen_jit) options->jit = (int)mode;
  /* Which code generator the JIT uses: its own unless this names AsmJit, never the other one in silence. */
  const char *generator = getenv("AGENTICA_JIT_GENERATOR");
  if (generator && *generator && strcmp(generator, "asmjit") != 0) {
    fprintf(stderr, "%s: AGENTICA_JIT_GENERATOR needs asmjit, or nothing for the default generator\n", name);
    return false;
  }
  options->asmjit = generator && *generator;
  if (options->asmjit && !AGC_JIT_ASMJIT) {
    fprintf(stderr, "%s: AGENTICA_JIT_GENERATOR=asmjit: this binary was built without AsmJit (AGENTICA_ASMJIT of the "
            "Makefile, Linux on x86-64 and arm64 only)\n", name);
    return false;
  }
  agc_young_mode young;
  if (!agc_young_setting(getenv("AGENTICA_GC_YOUNG"), &young)) {
    const char *values = agc_young_check_exists() ? "off, all or check" : "off or all";
    fprintf(stderr, "%s: AGENTICA_GC_YOUNG needs %s\n", name, values);
    return false;
  }
  /* agc_init has read it already and kept the default for a bad value; this says so before anything runs. */
  if (!agc_gc_unmap_parse(getenv("AGENTICA_GC_UNMAP"))) {
    fprintf(stderr, "%s: AGENTICA_GC_UNMAP needs off or a count from 0 to 65534\n", name);
    return false;
  }
  const char *heap = getenv("AGENTICA_GC_HEAP");
  size_t bytes = 0;
  if (heap && *heap && !agc_gc_heap_parse(heap, &bytes)) {
    fprintf(stderr, "%s: AGENTICA_GC_HEAP needs a size in bytes, such as 33554432 or 32M (K, M or G), up to 1024G\n",
            name);
    return false;
  }
  return true;
}

/* The profile trace counts on one scheduler, and the test-only blocking output holds a stream lock across a write,
   which the end of a run with scheduler threads cannot wait for. NULL when neither is on, else what to name in the
   refusal. */
static const char *one_scheduler_reason(void) {
  if (agc_trace_mask(getenv("AGENTICA_VM_TRACE")) & AGC_TRACE_PROFILE) return "the profile trace";
  const char *blocking = getenv("AGENTICA_VM_TEST_BLOCKING_OUTPUT");
  return blocking && strcmp(blocking, "1") == 0 ? "AGENTICA_VM_TEST_BLOCKING_OUTPUT" : NULL;
}

/* A count chosen above 1 (the flag or AGENTICA_SCHEDULERS) is refused next to something that needs one scheduler;
   the default count gives way to one scheduler instead, so a profile needs no extra flag. */
bool agc_launch_supported(const char *name, agc_launch_options *options) {
  if (options->schedulers <= 1) return true;
  const char *reason = one_scheduler_reason();
  if (!reason) return true;
  if (!options->chosen_schedulers) {
    options->schedulers = 1;
    return true;
  }
  fprintf(stderr, "%s: %s needs one scheduler\n", name, reason);
  return false;
}

/* The flag that a --deny-* word or --sandbox sets, or NULL. */
static bool *deny_flag(agc_launch_options *options, const char *arg) {
  if (strcmp(arg, "--deny-run") == 0) return &options->deny_run;
  if (strcmp(arg, "--deny-net") == 0) return &options->deny_net;
  if (strcmp(arg, "--deny-fs") == 0) return &options->deny_fs;
  if (strcmp(arg, "--deny-env") == 0) return &options->deny_env;
  if (strcmp(arg, "--deny-native") == 0) return &options->deny_native;
  if (strcmp(arg, "--sandbox") == 0) return &options->sandbox;
  return NULL;
}

#define DIGITS(x) #x
#define DIGITS_OF(x) DIGITS(x)

static agc_launch_status refuse(const char *name, const char *message) {
  fprintf(stderr, "%s: %s\n", name, message);
  return AGC_LAUNCH_BAD;
}

agc_launch_status agc_launch_parse(const char *name, int argc, char **argv, int *at, agc_launch_options *options) {
  agc_launch_defaults(options);
  bool seen_steps = false, seen_heap = false, seen_depth = false, seen_ai = false, seen_json = false;
  bool seen_root = false, seen_name = false;
  bool *deny = NULL;
  int i = *at;
  while (i < argc) {
    const char *arg = argv[i];
    const char *value = i + 1 < argc ? argv[i + 1] : NULL;
    if (strcmp(arg, "--") == 0) {
      i++;
      break;
    }
    if (strcmp(arg, "--version") == 0) {
      *at = i;
      return AGC_LAUNCH_VERSION;
    }
    if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
      *at = i;
      return AGC_LAUNCH_HELP;
    }
    if (strcmp(arg, "--ai") == 0 || strcmp(arg, "--json") == 0) {
      bool json = arg[2] == 'j';
      if (!once(name, json ? &seen_json : &seen_ai, arg)) return AGC_LAUNCH_BAD;
      options->style = json ? AGC_STYLE_JSON : AGC_STYLE_AI;
      i++;
    } else if ((deny = deny_flag(options, arg)) != NULL) {
      if (!once(name, deny, arg)) return AGC_LAUNCH_BAD;
      i++;
    } else if (strcmp(arg, "--max-steps") == 0) {
      if (!once(name, &seen_steps, arg)) return AGC_LAUNCH_BAD;
      if (!value || !parse_steps(value, &options->max_steps))
        return refuse(name, "--max-steps needs a positive integer");
      i += 2;
    } else if (strcmp(arg, "--max-heap") == 0) {
      if (!once(name, &seen_heap, arg)) return AGC_LAUNCH_BAD;
      if (!value || !agc_gc_heap_parse(value, &options->max_heap) || options->max_heap == 0)
        return refuse(name, "--max-heap needs a size in bytes, such as 268435456 or 256M (K, M or G), up to 1024G");
      i += 2;
    } else if (strcmp(arg, "--max-depth") == 0) {
      if (!once(name, &seen_depth, arg)) return AGC_LAUNCH_BAD;
      if (!value || !parse_depth(value, &options->max_depth))
        return refuse(name, "--max-depth needs an integer from 1 to " DIGITS_OF(AGC_DEPTH_LIMIT));
      i += 2;
    } else if (strcmp(arg, "--seed") == 0) {
      if (!once(name, &options->seen_seed, arg)) return AGC_LAUNCH_BAD;
      if (!value || !parse_seed(value, &options->seed))
        return refuse(name, "--seed needs an integer from 0 to 2147483647");
      i += 2;
    } else if (strcmp(arg, "--flush-timeout") == 0) {
      if (!once(name, &options->seen_flush, arg)) return AGC_LAUNCH_BAD;
      if (!value || !parse_flush(value, &options->flush_timeout))
        return refuse(name, "--flush-timeout needs an integer from 0 to 86400000");
      i += 2;
    } else if (strcmp(arg, "--schedulers") == 0) {
      if (!once(name, &options->seen_schedulers, arg)) return AGC_LAUNCH_BAD;
      if (!value || !parse_schedulers(value, &options->schedulers))
        return refuse(name, "--schedulers needs an integer from 1 to 1024");
      i += 2;
    } else if (strcmp(arg, "--jit") == 0) {
      if (!once(name, &options->seen_jit, arg)) return AGC_LAUNCH_BAD;
      agc_jit_mode mode = AGC_JIT_OFF;
      if (!value || !agc_jit_mode_parse(value, &mode)) return refuse(name, "--jit needs off, on or always");
      options->jit = (int)mode;
      i += 2;
    } else if (strncmp(arg, "--aot=", 6) == 0 || strcmp(arg, "--aot") == 0) {
      if (!once(name, &options->seen_aot, "--aot")) return AGC_LAUNCH_BAD;
      if (strcmp(arg, "--aot=off") != 0 && strcmp(arg, "--aot=on") != 0)
        return refuse(name, "--aot is written --aot=off or --aot=on");
      options->no_aot = arg[7] == 'f';
      i++;
    } else if (strcmp(arg, "--aot-library") == 0) {
      bool seen = options->aot_library != NULL;
      if (!once(name, &seen, arg)) return AGC_LAUNCH_BAD;
      if (!value) return refuse(name, "--aot-library needs a file");
      options->aot_library = value;
      i += 2;
    } else if (strcmp(arg, "--source-root") == 0) {
      if (!once(name, &seen_root, arg)) return AGC_LAUNCH_BAD;
      if (!value || strcmp(value, "--") == 0 ||
          !agc_utf8_chars((const uint8_t *)value, strlen(value), &options->source_root_chars))
        return refuse(name, "--source-root needs a folder name in UTF-8");
      options->source_root = value;
      i += 2;
    } else if (strcmp(arg, "--program-name") == 0) {
      if (!once(name, &seen_name, arg)) return AGC_LAUNCH_BAD;
      if (!value) return refuse(name, "--program-name needs a path");
      options->program_name = value;
      i += 2;
    } else if (strcmp(arg, "--coverage") == 0) {
      bool seen = options->coverage != NULL;
      if (!once(name, &seen, arg)) return AGC_LAUNCH_BAD;
      if (!value || !*value || strcmp(value, "--") == 0) return refuse(name, "--coverage needs a file name");
      /* The counts come through the profile's hook, which a build without trace points (make TRACE=0) leaves out. */
      if (!AGC_TRACE_BUILD) return refuse(name, "--coverage needs a build with trace points");
      options->coverage = value;
      i += 2;
    } else if (strcmp(arg, "--embedded") == 0) {
      bool seen = options->embedded != NULL;
      if (!once(name, &seen, arg)) return AGC_LAUNCH_BAD;
      if (!value || strcmp(value, "--") == 0) return refuse(name, "--embedded needs a program name");
      options->embedded = value;
      i += 2;
    } else if (strcmp(arg, "--session") == 0) {
      if (!once(name, &options->session, arg)) return AGC_LAUNCH_BAD;
      i++;
    } else if (strcmp(arg, "--driver-pid") == 0) {
      if (!once(name, &options->seen_driver, arg)) return AGC_LAUNCH_BAD;
      if (!value || !parse_steps(value, &options->driver))
        return refuse(name, "--driver-pid needs a positive integer");
      i += 2;
    } else if (arg[0] == '-' && arg[1] != '\0') {
      fprintf(stderr, "%s: unknown option %s\n", name, arg);
      return AGC_LAUNCH_BAD;
    } else {
      break;
    }
  }
  /* --sandbox is every --deny-* flag. Native code can call libc and do what any of them turns off, so each one turns
     on --deny-native. */
  if (options->sandbox) options->deny_run = options->deny_net = options->deny_fs = options->deny_env = true;
  if (options->deny_run || options->deny_net || options->deny_fs || options->deny_env) options->deny_native = true;
  *at = i;
  return AGC_LAUNCH_OK;
}

/* The folder of FILE, by FILE's real path (as $ORIGIN of a shared object), so a link to the .agcb finds the folder of
   the file it names. NULL when the path cannot be resolved: the stored paths are used as they are. */
static char *native_dir_of(const char *file) {
  char *real = agc_fs_realpath(file);
  if (!real) return NULL;
  char *cut = strrchr(real, '/');
  if (!cut) {
    free(real);
    return NULL;
  }
  /* A file at a root keeps the separator: its folder is "/" or a drive root, not "" or the drive's current folder. */
  cut[cut == real || cut[-1] == ':' ? 1 : 0] = '\0';
  return real;
}

bool agc_launch_native(const agc_program *program, const agc_launch_options *options) {
  const char *message = NULL;
  uint32_t span = 0;
  const char *code = agc_ffi_refusal(program, options->deny_native, &message, &span);
  if (!code) return true;
  agc_outcome outcome;
  memset(&outcome, 0, sizeof outcome);
  outcome.kind = AGC_FAILED;
  outcome.code = code;
  outcome.message = message;
  outcome.message_len = strlen(message);
  outcome.span = span;
  agc_print_diagnostic(stderr, program, &outcome, options->style, false);
  fflush(stderr);
  return false;
}

/* What a kernel may use of the C stack, and as much as the VM has below it in a turn. */
#define AOT_STACK_NEEDED (AGC_AOT_STACK + (AGC_AOT_STACK >> 3))

/* The kernels in the library at PATH, or without a path in the image that the program carries, for the run of PROGRAM.
   NULL with the reason in WHY: without them the program runs as bytecode. Native code is what --deny-native turns off,
   also when the C is the compiler's own. */
static agc_aot *open_kernels(const agc_program *program, const agc_launch_options *options, const agc_trace *trace,
                             const char *path, char *why) {
  if (options->deny_native) {
    snprintf(why, AGC_AOT_WHY, "native code is denied");
    return NULL;
  }
  if (options->schedulers == 1 && !ui_mode(program) && agc_sys_main_stack() < AOT_STACK_NEEDED) {
    snprintf(why, AGC_AOT_WHY, "the stack of the main thread is too small (ulimit -s)");
    return NULL;
  }
  if (!path)
    return agc_aot_open_image(program, options->bytecode, options->bytecode_bytes, options->image,
                              options->image_bytes, trace, why);
  return agc_aot_open(program, options->bytecode, options->bytecode_bytes, path, trace, why);
}

/* The end of the name of the library of kernels of FILE.agcb, which `compile -o` puts beside it
   (compiler/app/kernels.agc). */
#ifdef _WIN32
#define AOT_SUFFIX ".aot.dll"
#elif defined(__APPLE__)
#define AOT_SUFFIX ".aot.dylib"
#else
#define AOT_SUFFIX ".aot.so"
#endif

/* The library beside FILE (by FILE's real path, as native_dir), malloc'd, NULL when there is none. *REFUSED says why
   one there is not loaded: only a regular file, not followed when it is a link, and of the owner of FILE, since others
   can write a folder such as /tmp. Windows gives no owner, so only the kind is checked there. */
static char *kernels_beside(const char *file, const char **refused) {
  char *real = agc_fs_realpath(file);
  if (!real) return NULL;
  size_t size = strlen(real) + sizeof AOT_SUFFIX;
  char *path = malloc(size);
  if (!path) agc_out_of_memory();
  snprintf(path, size, "%s%s", real, AOT_SUFFIX);
  agc_fs_info program, library;
  bool found = agc_fs_stat(path, &library, false) == 0;
  if (found && !AGC_FS_ISREG(library.mode))
    *refused = "it is not a regular file";
  else if (found && (agc_fs_stat(real, &program, true) != 0 || program.uid != library.uid))
    *refused = "it is of another user than the program";
  free(real);
  if (found) return path;
  free(path);
  return NULL;
}

/* The kernels of the run: the library that the front end names or `agentica run` finds beside its .agcb, or the image
   that a carried program has. A process with more rights than its user takes none. Test-only:
   AGENTICA_VM_TEST_AOT_STOPS=N makes each kernel ask for steps at every loop head and give up at question 0 to N - 1 in
   turn (0: at none). */
static void take_kernels(agc_runtime *rt, const agc_launch_options *options) {
  if (!options->bytecode || agc_sys_privileged()) return;
  char *beside = NULL;
  const char *refused = NULL;
  if (!options->aot_library && !options->no_aot && options->bytecode_file)
    beside = kernels_beside(options->bytecode_file, &refused);
  const char *path = beside ? beside : options->aot_library;
  bool image = !path && options->image && !options->no_aot;
  if (!path && !image) return;
  const char *kind = image ? "image" : "library";
  char why[AGC_AOT_WHY];
  if (refused) snprintf(why, sizeof why, "%s", refused);
  agc_aot *aot = refused ? NULL : open_kernels(rt->program, options, &rt->trace, path, why);
  free(beside);
  if (!aot) {
    AGC_TRACE(&rt->trace, AGC_TRACE_AOT, "%s refused why=%s", kind, why);
    return;
  }
  AGC_TRACE(&rt->trace, AGC_TRACE_AOT, "%s taken", kind);
  const char *stops = getenv("AGENTICA_VM_TEST_AOT_STOPS");
  aot->testing = stops && parse_count(stops, &aot->stops);
  agc_aot_use(rt, aot);
}

/* The front end reads the options after it has started, so this looks for the pair on its own. The words after the file
   are the program's, and a `--jit off` there only makes the compile slower. */
void agc_launch_front_end_jit(agc_launch *launch, const agc_launch_options *environment, int count, char **words) {
  launch->front_end_jit = (agc_jit_mode)environment->jit != AGC_JIT_OFF;
  for (int k = 0; k + 1 < count; k++)
    if (strcmp(words[k], "--jit") == 0 && strcmp(words[k + 1], "off") == 0) launch->front_end_jit = false;
}

void agc_launch_end_jit(agc_launch *launch, agc_vm *vm) {
  agc_jit *jit = vm->rt->jit;
  if (jit && jit->perf_map >= 0) agc_fs_close(jit->perf_map);
  agc_jit_end(jit);
  vm->rt->jit = NULL;
  /* The next runtime may get the same addresses: its perf map starts empty. */
  launch->perf_map_opened = false;
}

/* The turns that the front end runs in the interpreter before it gets a JIT. The JIT's start costs it some 20 ms (to
   look at every function of the front end, then to compile the hot ones), which a compile of a small program does not
   win back: a check of 100 ms was 20% slower with it from the first turn. After these turns, about 32 million steps or
   0.5 s, that cost is within 3% of what the run took. */
#define FRONT_END_JIT_TURNS 16000

/* The turns that the front end waits for its JIT, or 0 for a *MODE from the first turn. It gets `on` for `on` and
   `always` alike, as `always` is for tests of the user's program, and none with a perf map (PERF): a recording is of
   the user's program, whose code may get the addresses that the front end gave back. Test-only:
   AGENTICA_VM_TEST_FRONT_END_JIT=on|always gives the front end that mode from its first turn whatever else is set, for
   make vm-jit-self-compile; a number is the turns to wait, and any other value is off. */
static int64_t front_end_jit(const agc_launch *launch, bool perf, agc_jit_mode *mode) {
  const char *test = getenv("AGENTICA_VM_TEST_FRONT_END_JIT");
  if (test && agc_jit_mode_parse(test, mode)) return 0;
  *mode = AGC_JIT_OFF;
  int64_t turns = FRONT_END_JIT_TURNS;
  if (!launch->front_end_jit || perf || (test && !parse_count(test, &turns))) return 0;
  return turns;
}

agc_vm *agc_launch_vm(agc_launch *launch, const agc_program *program, const agc_launch_options *options,
                      agc_value args, agc_front_end *front_end) {
  if (!launch->io_started) {
    launch->own_uring_env = agc_io_init();
    launch->io_started = true;
  }
  agc_vm *vm = agc_alloc(sizeof(agc_vm));
  agc_vm_init(vm, program, stdout, stderr, options->max_steps);
  if (options->max_heap) agc_heap_limit_set(options->max_heap, options->style == AGC_STYLE_JSON);
  agc_runtime *rt = vm->rt;
  rt->max_depth = (uint32_t)options->max_depth;
  rt->budget_settable = options->max_steps == INT64_MAX;
  rt->trace = launch->trace;
  rt->style = options->style;
  rt->flush_timeout = options->flush_timeout;
  rt->deny_run = options->deny_run;
  rt->deny_net = options->deny_net;
  rt->deny_fs = options->deny_fs;
  rt->deny_env = options->deny_env;
  rt->drop_uring_env = launch->own_uring_env;
  rt->inherited = launch->inherited;
  rt->front_end = front_end;
  rt->std = launch->std;
  rt->std_count = launch->std_count;
  rt->schedulers = front_end || options->session ? 1 : options->schedulers;
  if (options->bytecode_file && !front_end) rt->native_dir = native_dir_of(options->bytecode_file);
  /* A session loads a longer program over the running one (agc_load_session) between its entries: the JIT, the
     profile and the coverage size their tables by the first program's functions, and a session never has them. */
  if (options->session) rt->session = agc_session_new(options->deny_native);
  /* Nor young chunks: the session keeps the answer of an entry across a wait, where no evacuation follows it. */
  if (options->session) agc_young_setup("off");
  /* AGENTICA_PERF_MAP=1 names each compiled function in /tmp/perf-PID.map, so `perf report` shows the names. */
  const char *perf_map = getenv("AGENTICA_PERF_MAP");
  bool perf = perf_map && strcmp(perf_map, "1") == 0;
  agc_jit_mode mode = (agc_jit_mode)options->jit;
  int64_t wait = front_end ? front_end_jit(launch, perf, &mode) : 0;
  if (options->session) mode = AGC_JIT_OFF;
  /* --coverage counts the interpreter's STEPs through the profile (agc_profile.cover), which compiled code does not
     run: the program runs in the interpreter. It is the user's program only, never the front end's run. A report of
     an earlier run is removed now, so a run that ends without writing one leaves none. */
  if (options->coverage && !front_end) {
    rt->cover = agc_cover_new(program);
    rt->cover_path = options->coverage;
    mode = AGC_JIT_OFF;
    agc_fs_unlink(options->coverage);
  }
  rt->jit = wait ? agc_jit_waiting(program, (uint64_t)wait, &rt->trace) : agc_jit_new(program, mode, &rt->trace);
  if (rt->jit) rt->jit->max_depth = rt->max_depth;
  rt->jit_unwinds = AGC_JIT_UNWINDS;
  /* Test-only: AGENTICA_VM_TEST_JIT_BUDGET=N gives the JIT a compile budget of N units instead of AGC_JIT_BUDGET, so a
     test can spend it with a small program. parse_count, not strtoull: a new libc import moves the whole text, and so
     the turn loops' layout. */
  const char *budget = getenv("AGENTICA_VM_TEST_JIT_BUDGET");
  int64_t units = 0;
  if (rt->jit && budget && parse_count(budget, &units)) rt->jit->budget = (uint64_t)units;
  take_kernels(rt, options);
  /* The front end has options of its own (run_stage), so its test-only mode reads the variable here; a wrong value is
     refused when the options of the program are read. */
  const char *generator = front_end ? getenv("AGENTICA_JIT_GENERATOR") : NULL;
  if (rt->jit) rt->jit->asmjit = options->asmjit || (AGC_JIT_ASMJIT && generator && strcmp(generator, "asmjit") == 0);
  if (rt->jit && perf) {
    rt->jit->perf_map = agc_jit_mem_perf_open(!launch->perf_map_opened);
    launch->perf_map_opened = true;
  }
  seed_map_hash(vm);
  agc_files_init(vm);
  const char *no_turn_cost = getenv("AGENTICA_VM_TEST_NO_TURN_COST");
  rt->no_turn_cost = no_turn_cost && strcmp(no_turn_cost, "1") == 0;
  /* Test-only: run on one scheduler with every lock on (agc_share), so the whole suite goes through the locking code
     of the shared state until the scheduler threads exist. */
  const char *shared = getenv("AGENTICA_VM_TEST_SHARED");
  if (shared && strcmp(shared, "1") == 0 && !front_end) agc_share(vm);
  rt->seed = options->seen_seed ? options->seed : entropy_seed();
  agc_random_seed(&vm->rt->main->random, rt->seed);
  rt->args = args;
  const char *program_name = options->program_name;
  rt->program_name =
      agc_string_value(agc_utf8_decode((const uint8_t *)program_name, strlen(program_name), "?"));
  if (!front_end) {
    agc_parent_take(vm);
    agc_input_open(vm, 0, isatty(1));
  }
  const char *blocking_output = getenv("AGENTICA_VM_TEST_BLOCKING_OUTPUT");
  if (!blocking_output || strcmp(blocking_output, "1") != 0) {
    agc_output_open(vm, &rt->out, 1);
    agc_output_open(vm, &rt->err, 2);
  }
  agc_io_watch_stop(vm, options->seen_driver ? options->driver : 0);
  return vm;
}
