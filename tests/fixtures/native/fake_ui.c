/*
 * A native module that stands for a UI toolkit (tests/test_vm_main_thread.py): each function says which thread it runs
 * on, asked of the operating system and not of the VM, and the main functions can be held at a gate. It has no run
 * loop: a main function that waits at the gate stands for one.
 */
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "../../../vm/agentica_native.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#else
#include <pthread.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif

#define SEEN_MAX 64

/* The gate of the held functions: ENTERED counts the calls that came to it, OPEN lets them go. INSIDE counts the main
   functions that run now and MOST_INSIDE the most at once; SEEN lists the numbers that `mark` got, in order.
   TELLS_FREE: a window that is freed says so on stderr. */
static atomic_int entered, inside, most_inside, freed;
static atomic_bool gate_is_open, tells_free;
static atomic_llong seen[SEEN_MAX];
static atomic_int seen_count;

/* Whether this is the thread that started the process: on Windows, which has no call for it, the oldest one. */
#ifdef _WIN32
static ULONGLONG thread_born(DWORD id) {
  FILETIME made, ended, kernel, user;
  HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
  if (!thread) return ~(ULONGLONG)0;
  BOOL ok = GetThreadTimes(thread, &made, &ended, &kernel, &user);
  CloseHandle(thread);
  return ok ? ((ULONGLONG)made.dwHighDateTime << 32) | made.dwLowDateTime : ~(ULONGLONG)0;
}

static bool first_thread(void) {
  HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (all == INVALID_HANDLE_VALUE) return false;
  THREADENTRY32 entry = {.dwSize = sizeof entry};
  DWORD oldest = 0;
  ULONGLONG born = ~(ULONGLONG)0;
  for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
    if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
    ULONGLONG at = thread_born(entry.th32ThreadID);
    if (at >= born) continue;
    born = at;
    oldest = entry.th32ThreadID;
  }
  CloseHandle(all);
  return oldest == GetCurrentThreadId();
}
#elif defined(__APPLE__)
static bool first_thread(void) { return pthread_main_np() != 0; }
#else
static bool first_thread(void) { return syscall(SYS_gettid) == (long)getpid(); }
#endif

static void short_sleep(void) {
#ifdef _WIN32
  Sleep(1);
#else
  nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
#endif
}

/* Until the gate opens. The 600 seconds are longer than any limit of a test, so an exit that waits for the call fails,
   and only end a process that a broken test left behind. */
static void wait_for_gate(void) {
  atomic_fetch_add(&entered, 1);
  time_t start = time(NULL);
  while (!atomic_load(&gate_is_open) && time(NULL) - start < 600) short_sleep();
}

static void enter(void) {
  int now = atomic_fetch_add(&inside, 1) + 1;
  if (now > atomic_load(&most_inside)) atomic_store(&most_inside, now);
}

static void leave(void) { atomic_fetch_sub(&inside, 1); }

static an_term on_first_thread(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_bool(env, first_thread());
}

/* Notes its number, stays long enough for another main function to overlap if one could, and gives it back. */
static an_term mark(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  int64_t n = 0;
  an_get_int(env, argv[0], &n);
  enter();
  int at = atomic_fetch_add(&seen_count, 1);
  if (at < SEEN_MAX) atomic_store(&seen[at], n);
  short_sleep();
  leave();
  return an_int(env, n);
}

static an_term marks(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  int n = atomic_load(&seen_count);
  an_list_builder b;
  an_list_begin(env, &b, (size_t)n);
  for (int k = 0; k < n && k < SEEN_MAX; k++) an_list_push(env, &b, an_int(env, atomic_load(&seen[k])));
  return an_list_end(env, &b);
}

/* The item of ITEMS at INDEX, read in place after the gate, with the thread it ran on: "one@main". */
static an_term held_item(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  enter();
  wait_for_gate();
  int64_t index = 0;
  an_list_cursor c;
  size_t len = 0;
  an_term item = an_void(env);
  an_get_int(env, argv[1], &index);
  an_list_cursor_begin(env, argv[0], &c, &len);
  for (int64_t k = 0; k <= index; k++) an_list_next(env, &c, &item);
  const char *text = "";
  size_t size = 0;
  an_get_string(env, item, &text, &size);
  char out[256];
  if (size > sizeof out - 8) size = sizeof out - 8;
  memcpy(out, text, size);
  memcpy(out + size, first_thread() ? "@main" : "@pool", 5);
  leave();
  return an_string(env, out, size + 5);
}

static void window_free(void *state) {
  (void)state;
  atomic_fetch_add(&freed, 1);
  if (atomic_load(&tells_free))
    fputs(atomic_load(&inside) ? "freed during the call\n" : "freed after the call\n", stderr);
}

/* Holds its window for a while and then returns by itself, with no gate: the run may end meanwhile. */
static an_term use_window(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  int64_t *state = NULL;
  if (!an_get_resource(env, argv[0], 0, (void **)&state)) return an_badarg(env, 0);
  atomic_store(&tells_free, true);
  enter();
  atomic_fetch_add(&entered, 1);
  for (int k = 0; k < 500; k++) short_sleep();
  leave();
  return an_void(env);
}

static an_term window_new(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  int64_t id = 0;
  an_get_int(env, argv[0], &id);
  enter();
  wait_for_gate();
  an_term out;
  int64_t *state = an_resource_new(env, 0, &out);
  if (state) *state = id;
  leave();
  return out;
}

static an_term window_id(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  int64_t *state = NULL;
  if (!an_get_resource(env, argv[0], 0, (void **)&state)) return an_badarg(env, 0);
  return an_int(env, *state);
}

static an_term gate(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  bool on = false;
  an_get_bool(env, argv[0], &on);
  atomic_store(&gate_is_open, on);
  return an_void(env);
}

#define COUNTER(NAME, WHAT)                                             \
  static an_term NAME(an_env *env, int argc, const an_term *argv) {     \
    (void)argc;                                                         \
    (void)argv;                                                         \
    return an_int(env, atomic_load(&(WHAT)));                           \
  }
COUNTER(waiting, entered)
COUNTER(most_at_once, most_inside)
COUNTER(windows_freed, freed)

static const an_function functions[] = {
  {"main_here?", "() -> Bool", on_first_thread, AN_MAIN},
  {"pool_here?", "() -> Bool", on_first_thread, AN_DIRTY},
  {"short_here?", "() -> Bool", on_first_thread, AN_SHORT},
  {"mark", "(Int) -> Int", mark, AN_MAIN},
  {"marks", "() -> List[Int]", marks, AN_SHORT},
  {"held_item", "(List[String], Int) -> String", held_item, AN_MAIN},
  {"window", "(Int) -> Window", window_new, AN_MAIN | AN_FRESH},
  {"window_id", "(Window) -> Int", window_id, AN_MAIN},
  {"use_window", "(Window) -> Void", use_window, AN_MAIN},
  {"windows_freed", "() -> Int", windows_freed, AN_SHORT},
  {"gate", "(Bool) -> Void", gate, AN_SHORT},
  {"waiting", "() -> Int", waiting, AN_SHORT},
  {"most_at_once", "() -> Int", most_at_once, AN_SHORT},
};

static const an_resource_type resources[] = {{"Window", sizeof(int64_t), window_free}};

AN_MODULE_TABLES("fake_ui", functions, AN_COUNT(functions), NULL, 0, resources, AN_COUNT(resources), NULL)
