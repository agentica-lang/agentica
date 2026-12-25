/*
 * The main run loop of macOS as a UI toolkit's loop (tests/test_macos_run_loop.py), with CoreFoundation alone and no
 * window. The hooks signal a version 0 source in the common modes, whose callback drains, also in the loop of a dialog
 * that an earlier drain opened.
 */
#include "../../../vm/agentica_native.h"

#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#include <stdatomic.h>

static CFRunLoopSourceRef source;
static atomic_bool stopping;
static atomic_int loops, dialogs;
/* The main thread's: the env of the attached call, or NULL with none, and the end of the dialog. */
static an_env *attached;
static bool dialog_over;

static void signal_loop(void *ctx) {
  (void)ctx;
  CFRunLoopSourceSignal(source);
  CFRunLoopWakeUp(CFRunLoopGetMain());
}

static void ask_to_stop(void *ctx) {
  atomic_store(&stopping, true);
  signal_loop(ctx);
}

static void perform(void *info) {
  (void)info;
  if (atomic_load(&stopping))
    CFRunLoopStop(CFRunLoopGetMain());
  else if (attached)
    an_main_drain(attached);
}

static an_term run(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  if (!source) {
    CFRunLoopSourceContext context = {.perform = perform};
    source = CFRunLoopSourceCreate(NULL, 0, &context);
    CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
  }
  if (!an_main_attach(env, signal_loop, ask_to_stop, NULL)) return an_void(env);
  attached = env;
  atomic_fetch_add(&loops, 1);
  while (!atomic_load(&stopping)) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 60, false);
  attached = NULL;
  return an_void(env);
}

static an_term dialog(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  dialog_over = false;
  atomic_fetch_add(&dialogs, 1);
  while (!dialog_over && !atomic_load(&stopping)) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 60, false);
  /* The stop ended this loop, so the one around it is told here. */
  if (atomic_load(&stopping)) CFRunLoopStop(CFRunLoopGetMain());
  return an_void(env);
}

static an_term end_dialog(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  dialog_over = true;
  CFRunLoopStop(CFRunLoopGetMain());
  return an_void(env);
}

static an_term stop_loop(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  ask_to_stop(NULL);
  return an_void(env);
}

static an_term main_here(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_bool(env, pthread_main_np() != 0);
}

static an_term loops_begun(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_int(env, atomic_load(&loops));
}

static an_term dialogs_begun(an_env *env, int argc, const an_term *argv) {
  (void)argc;
  (void)argv;
  return an_int(env, atomic_load(&dialogs));
}

static const an_function functions[] = {
  {"run", "() -> Void", run, AN_MAIN},
  {"dialog", "() -> Void", dialog, AN_MAIN},
  {"end_dialog", "() -> Void", end_dialog, AN_MAIN},
  {"stop_loop", "() -> Void", stop_loop, AN_SHORT},
  {"main_here?", "() -> Bool", main_here, AN_MAIN},
  {"loops_begun", "() -> Int", loops_begun, AN_SHORT},
  {"dialogs_begun", "() -> Int", dialogs_begun, AN_SHORT},
};

AN_MODULE("cf_loop", functions, NULL)
