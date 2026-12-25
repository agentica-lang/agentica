/*
 * A native module that stands for a UI toolkit (tests/test_vm_main_thread.py): each function says which thread it runs
 * on, asked of the operating system and not of the VM, and the main functions can be held at a gate. Its run loop waits
 * on a condition variable for the wake and the quit of the VM.
 */
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "../../../vm/agentica_native.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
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

/* The lock and the condition variable of the loop. */
#ifdef _WIN32
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE changed = CONDITION_VARIABLE_INIT;
static void lock_loop(void) { AcquireSRWLockExclusive(&lock); }
static void unlock_loop(void) { ReleaseSRWLockExclusive(&lock); }
static void wait_change(void) { SleepConditionVariableSRW(&changed, &lock, INFINITE, 0); }
static void tell_change(void) { WakeAllConditionVariable(&changed); }
#else
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static void lock_loop(void) { pthread_mutex_lock(&lock); }
static void unlock_loop(void) { pthread_mutex_unlock(&lock); }
static void wait_change(void) { pthread_cond_wait(&changed, &lock); }
static void tell_change(void) { pthread_cond_broadcast(&changed); }
#endif

/* The gate of the held functions: ENTERED counts the calls that came to it, OPEN lets them go. INSIDE counts the main
   functions that run now and MOST_INSIDE the most at once; SEEN lists the numbers that `mark` got, in order.
   TELLS: what happens to the loop and the windows goes to stderr. FREED counts the windows that were freed and
   FREED_RIGHT those freed on the first thread, before the image they show. */
static atomic_int entered, inside, most_inside, freed, freed_right, images_gone;
static atomic_bool gate_is_open, tells;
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

static void log_line(const char *line) {
  if (atomic_load(&tells)) fputs(line, stderr);
}

typedef struct {
  int64_t id;
  /* The image that the window shows, or NULL: its number is 0 once it is freed. */
  atomic_llong *shows;
  /* Its free takes a while before it looks at the image. */
  bool slow;
} window;

/* PATIENT: the loop returns once the free of an image runs, which waits for that of a window to begin, and that one
   goes on once the image is freed (IMAGE_GONE). */
static atomic_bool patient, image_going, window_going, image_gone;

static void window_free(void *state) {
  const window *w = state;
  atomic_store(&window_going, true);
  for (int k = 0; atomic_load(&patient) && !atomic_load(&image_gone) && k < 2000; k++) short_sleep();
  for (int k = 0; (w->slow || atomic_load(&patient)) && k < 20; k++) short_sleep();
  if (w->shows && !atomic_load(w->shows)) log_line("image gone first\n");
  if (first_thread() && (!w->shows || atomic_load(w->shows))) atomic_fetch_add(&freed_right, 1);
  atomic_fetch_add(&freed, 1);
  log_line(!first_thread() ? "freed elsewhere\n" : atomic_load(&inside) ? "freed during a call\n" : "freed\n");
}

/* The images live in static memory, so a window that is freed too late still reads its own. */
static atomic_llong images[SEEN_MAX];

static void image_free(void *state) {
  atomic_store(&image_going, true);
  while (atomic_load(&patient) && !atomic_load(&window_going)) short_sleep();
  atomic_store(*(atomic_llong **)state, 0);
  atomic_fetch_add(&images_gone, 1);
  log_line("image freed\n");
  atomic_store(&image_gone, true);
}

static an_term image_new(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  int64_t id = 0;
  an_get_int(env, argv[0], &id);
  an_term out;
  atomic_llong **state = an_resource_new(env, 1, &out);
  if (!state) return out;
  *state = &images[id % SEEN_MAX];
  atomic_store(*state, 1);
  return out;
}

/* A window that shows an image, so it must be freed first. */
static an_term window_of(an_env *env, int argc, const an_term *argv) {
  atomic_llong **image = NULL;
  if (!an_get_resource(env, argv[0], 1, (void **)&image)) return an_badarg(env, 0);
  an_term out;
  window *w = an_resource_new(env, 0, &out);
  if (w) *w = (window){.shows = *image, .slow = argc > 1};
  return out;
}

/* The loop: WOKEN by the VM, STOP to return, MODAL_OVER to end an inner loop; all under its lock. LOOPS and MODALS count
   the loops that began, LOOP_ENV is the env of the one that is attached. */
static struct {
  bool woken, stop, modal_over;
} loop;
static atomic_int loops, modals, wakes, quits, holding;
static atomic_bool deaf, stuck, late;
static an_env *_Atomic loop_env;

static void on_wake(void *ctx) {
  (void)ctx;
  atomic_fetch_add(&wakes, 1);
  lock_loop();
  loop.woken = true;
  tell_change();
  unlock_loop();
}

static void set_flag(bool *flag) {
  lock_loop();
  *flag = true;
  tell_change();
  unlock_loop();
}

static void on_quit(void *ctx) {
  (void)ctx;
  atomic_fetch_add(&quits, 1);
  log_line("quit\n");
  if (atomic_load(&stuck)) wait_for_gate();
  if (!atomic_load(&deaf)) set_flag(&loop.stop);
  if (atomic_load(&late)) wait_for_gate();
}

/* An image made under the lock that the wake takes, once a wake has begun. */
static an_term image_under_lock(an_env *env, int argc, const an_term *argv) {
  lock_loop();
  int before = atomic_load(&wakes);
  atomic_fetch_add(&holding, 1);
  while (atomic_load(&wakes) == before) short_sleep();
  an_term out = image_new(env, argc, argv);
  unlock_loop();
  return out;
}

/* Runs until OVER or the stop of every loop, with a drain for each wake unless it is SLEEPY. */
static void pump(an_env *env, const bool *over, bool sleepy) {
  lock_loop();
  while (!*over && !loop.stop) {
    if (sleepy || !loop.woken) {
      wait_change();
      continue;
    }
    loop.woken = false;
    unlock_loop();
    an_main_drain(env);
    lock_loop();
  }
  unlock_loop();
}

/* The function that blocks in the loop. HOW: "loop"; "sleepy" never drains, nor does "patient"; "deaf" ignores the quit
   and "stuck" blocks in it, or "late", once the loop is told; "twice" attaches twice; "raise" and "badarg" fail once
   the loop is over. */
static an_term run_how(an_env *env, an_term how_term) {
  const char *text = "";
  size_t len = 0;
  char how[16] = "";
  an_get_string(env, how_term, &text, &len);
  memcpy(how, text, len < sizeof how ? len : sizeof how - 1);
  lock_loop();
  loop.stop = false;
  unlock_loop();
  atomic_store(&deaf, strcmp(how, "deaf") == 0);
  atomic_store(&stuck, strcmp(how, "stuck") == 0);
  atomic_store(&late, strcmp(how, "late") == 0);
  bool waits = strcmp(how, "patient") == 0;
  atomic_store(&window_going, false);
  atomic_store(&image_gone, false);
  atomic_store(&patient, waits);
  if (!an_main_attach(env, on_wake, on_quit, &loop)) return an_void(env);
  if (strcmp(how, "twice") == 0) an_main_attach(env, on_wake, on_quit, &loop);
  atomic_store(&loop_env, env);
  atomic_fetch_add(&loops, 1);
  pump(env, &loop.stop, waits || strcmp(how, "sleepy") == 0);
  while (waits && !atomic_load(&image_going)) short_sleep();
  atomic_store(&loop_env, NULL);
  log_line("returned\n");
  if (strcmp(how, "raise") == 0) return an_raise(env, "the loop failed");
  if (strcmp(how, "badarg") == 0) return an_badarg(env, 0);
  return an_void(env);
}

static an_term run(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  return run_how(env, argv[0]);
}

static an_term run_in(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  return run_how(env, argv[1]);
}

/* The loop, whose hooks may use the image as long as they run. */
static an_term run_over(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  return run_how(env, argv[1]);
}

/* The loop, and then a window of the image, whose free is slow. */
static an_term run_shows(an_env *env, int argc, const an_term *argv) {
  run_how(env, argv[1]);
  return window_of(env, argc, argv);
}

/* The open modal loops and the most at once, on the main thread; ALL_OVER ends them and the later ones. */
static int depth;
static atomic_int deepest;
static bool all_over;

/* A loop inside a call, as a modal dialog has, until `end_modal`, a main function too, or `end_modals`. */
static an_term modal(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  lock_loop();
  loop.modal_over = all_over;
  unlock_loop();
  if (++depth > atomic_load(&deepest)) atomic_store(&deepest, depth);
  atomic_fetch_add(&modals, 1);
  pump(env, &loop.modal_over, false);
  depth--;
  return an_void(env);
}

static an_term end_modal(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  set_flag(&loop.modal_over);
  return an_void(env);
}

static an_term end_modals(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  set_flag(&all_over);
  set_flag(&loop.modal_over);
  return an_void(env);
}

static an_term stop_loop(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  set_flag(&loop.stop);
  return an_void(env);
}

static an_term attach(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_bool(env, an_main_attach(env, on_wake, on_quit, &loop));
}

static an_term attach_none(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_bool(env, an_main_attach(env, on_wake, NULL, &loop));
}

static an_term drain(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_bool(env, an_main_drain(env));
}

/* The env of the attached call, used on another thread. */
static an_term drain_elsewhere(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  an_env *other = atomic_load(&loop_env);
  return an_bool(env, an_main_drain(other) || an_main_attach(other, on_wake, on_quit, &loop));
}

static an_term tell_all(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  atomic_store(&tells, true);
  return an_void(env);
}

/* Holds its window until the gate opens. */
static an_term hold_window(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  window *w = NULL;
  if (!an_get_resource(env, argv[0], 0, (void **)&w)) return an_badarg(env, 0);
  enter();
  wait_for_gate();
  leave();
  return an_int(env, w->id);
}

/* Holds its window for a while and then returns by itself, with no gate: the run may end meanwhile. */
static an_term use_window(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  window *w = NULL;
  if (!an_get_resource(env, argv[0], 0, (void **)&w)) return an_badarg(env, 0);
  atomic_store(&tells, true);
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
  window *w = an_resource_new(env, 0, &out);
  if (w) w->id = id;
  leave();
  return out;
}

static an_term window_id(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  window *w = NULL;
  if (!an_get_resource(env, argv[0], 0, (void **)&w)) return an_badarg(env, 0);
  return an_int(env, w->id);
}

static an_term gate(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  bool on = false;
  an_get_bool(env, argv[0], &on);
  atomic_store(&gate_is_open, on);
  return an_void(env);
}

/* The waker that the module keeps, and its queue of events: a count. */
static _Atomic(an_waker *) kept;
static atomic_llong events, sightings;

static void drop_kept(void) {
  an_waker *old = atomic_exchange(&kept, NULL);
  if (old) an_waker_release(old);
}

static an_term keep_waker(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  an_waker *w = NULL;
  if (an_get_waker(env, argv[1], &w) || !an_get_waker(env, argv[0], &w)) return an_badarg(env, 0);
  an_waker_retain(w);
  drop_kept();
  atomic_store(&kept, w);
  return an_void(env);
}

static an_term notify(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  atomic_fetch_add(&events, 1);
  an_waker_wake(atomic_load(&kept));
  return an_void(env);
}

static an_term take_events(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_int(env, atomic_exchange(&events, 0));
}

/* The task goes on after its wait. */
static an_term see(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  atomic_fetch_add(&sightings, 1);
  return an_void(env);
}

/* A thread of the module: TIMES events (0: until the process ends), after a pause of 1 ms when it is SLOW. */
typedef struct {
  an_waker *w;
  int64_t times;
  bool slow;
} notifier;

static void notify_all(notifier *n) {
  if (n->slow) short_sleep();
  for (int64_t k = 0; n->times == 0 || k < n->times; k++) {
    atomic_fetch_add(&events, 1);
    an_waker_wake(n->w);
  }
  an_waker_release(n->w);
  free(n);
}

#ifdef _WIN32
static DWORD WINAPI notifier_main(void *n) { return notify_all(n), 0; }
static void start_notifier(notifier *n) { CloseHandle(CreateThread(NULL, 0, notifier_main, n, 0, NULL)); }
#else
static void *notifier_main(void *n) { return notify_all(n), NULL; }
static void start_notifier(notifier *n) {
  pthread_t thread;
  pthread_create(&thread, NULL, notifier_main, n);
  pthread_detach(thread);
}
#endif

static an_term notify_from_thread(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  notifier *n = malloc(sizeof *n);
  *n = (notifier){.w = atomic_load(&kept)};
  an_get_int(env, argv[0], &n->times);
  an_get_bool(env, argv[1], &n->slow);
  an_waker_retain(n->w);
  start_notifier(n);
  return an_void(env);
}

static an_term drop_waker(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  drop_kept();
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
COUNTER(windows_freed_right, freed_right)
COUNTER(images_freed, images_gone)
COUNTER(loops_begun, loops)
COUNTER(modals_begun, modals)
COUNTER(times_woken, wakes)
COUNTER(times_quit, quits)
COUNTER(locks_held, holding)
COUNTER(deepest_modal, deepest)
COUNTER(times_seen, sightings)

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
  {"image", "(Int) -> Image", image_new, AN_DIRTY},
  {"window_of", "(Image) -> Window", window_of, AN_MAIN},
  {"hold_window", "(Window) -> Int", hold_window, AN_MAIN},
  {"run", "(String) -> Void", run, AN_MAIN},
  {"run_in", "(Window, String) -> Void", run_in, AN_MAIN},
  {"run_over", "(Image, String) -> Void", run_over, AN_MAIN},
  {"run_shows", "(Image, String) -> Window", run_shows, AN_MAIN},
  {"image_under_lock", "(Int) -> Image", image_under_lock, AN_SHORT},
  {"locks_held", "() -> Int", locks_held, AN_SHORT},
  {"modal", "() -> Void", modal, AN_MAIN},
  {"end_modal", "() -> Void", end_modal, AN_MAIN},
  {"end_modals", "() -> Void", end_modals, AN_SHORT},
  {"deepest_modal", "() -> Int", deepest_modal, AN_SHORT},
  {"stop_loop", "() -> Void", stop_loop, AN_SHORT},
  {"attach", "() -> Bool", attach, AN_MAIN},
  {"attach_none", "() -> Bool", attach_none, AN_MAIN},
  {"attach_pool", "() -> Bool", attach, AN_DIRTY},
  {"attach_short", "() -> Bool", attach, AN_SHORT},
  {"drain", "() -> Bool", drain, AN_MAIN},
  {"drain_elsewhere", "() -> Bool", drain_elsewhere, AN_DIRTY},
  {"tell_all", "() -> Void", tell_all, AN_SHORT},
  {"windows_freed_right", "() -> Int", windows_freed_right, AN_SHORT},
  {"images_freed", "() -> Int", images_freed, AN_SHORT},
  {"loops_begun", "() -> Int", loops_begun, AN_SHORT},
  {"modals_begun", "() -> Int", modals_begun, AN_SHORT},
  {"times_woken", "() -> Int", times_woken, AN_SHORT},
  {"times_quit", "() -> Int", times_quit, AN_SHORT},
  {"keep_waker", "(Native.Waker, Int) -> Void", keep_waker, AN_SHORT},
  {"keep_waker_there", "(Native.Waker, Int) -> Void", keep_waker, AN_MAIN},
  {"drop_waker", "() -> Void", drop_waker, AN_SHORT},
  {"notify", "() -> Void", notify, AN_SHORT},
  {"notify_there", "() -> Void", notify, AN_MAIN},
  {"notify_from_thread", "(Int, Bool) -> Void", notify_from_thread, AN_SHORT},
  {"take_events", "() -> Int", take_events, AN_SHORT},
  {"see", "() -> Void", see, AN_SHORT},
  {"times_seen", "() -> Int", times_seen, AN_SHORT},
};

static const an_resource_type resources[] = {
  {"Window", sizeof(window), window_free},
  {"Image", sizeof(atomic_llong *), image_free},
};

AN_MODULE_TABLES("fake_ui", functions, AN_COUNT(functions), NULL, 0, resources, AN_COUNT(resources), NULL)
