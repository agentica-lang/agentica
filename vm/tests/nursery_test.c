/*
 * The young check mode (AGENTICA_GC_YOUNG=check, vm/nursery.c): after an evacuation a root and an escaped value read
 * as before, and a read through a pointer that was neither faults with a report that names the owner task. A build
 * or a system without the mode (ASan, Windows) skips.
 */
#if defined(__SANITIZE_ADDRESS__) || defined(_WIN32)
#define NO_CHECK 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NO_CHECK 1
#endif
#endif
#include "../value.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifndef NO_CHECK
#include <signal.h>

#include "test_child.h"
#endif

#define OWNER 7

#ifndef NO_CHECK
/* A struct in the task's chunks whose field is a string in them. */
static agc_value record(const char *text) {
  agc_struct *s = agc_new_struct(0, 1);
  s->fields[0] = agc_string_value(agc_make_string(text, strlen(text), strlen(text)));
  return agc_struct_value(s);
}

static bool reads(agc_value v, const char *text) {
  const agc_string *s = ((const agc_struct *)v.as.p)->fields[0].as.p;
  return s->bytes == strlen(text) && memcmp(s->data, text, s->bytes) == 0;
}

static void read_it(void *arg) { _exit(reads(*(const agc_value *)arg, "missed") ? 0 : 1); }

/* A child reads V, which no evacuation saw: it must die of the fault, after a line with OWNER and REASON. */
static void faults(agc_value v, const char *reason) {
  char text[4096];
  int status = agc_test_child(read_it, &v, text, sizeof text);
  assert(WIFSIGNALED(status) && (WTERMSIG(status) == SIGSEGV || WTERMSIG(status) == SIGBUS));
  char owner[64];
  (void)snprintf(owner, sizeof owner, "a chunk that task %d let go", OWNER);
  assert(strncmp(text, "agentica: young check: ", 23) == 0 && strstr(text, owner) && strstr(text, reason));
}
#endif

int main(void) {
  agc_init();
#ifdef NO_CHECK
  puts("nursery tests skipped: no check mode in this build");
#else
  agc_young_mode mode = AGC_YOUNG_OFF;
  assert(agc_young_setting("check", &mode) && mode == AGC_YOUNG_CHECK);
  agc_young_setup("check");
  /* The bytes of the chunks the task holds are in the sum of its runtime, and leave it with them. */
  _Atomic size_t sum = 0;
  agc_young young = {.owner = OWNER, .sum = &sum};
  (void)agc_young_enter(&young);
  for (int k = 0; k < 64; k++) (void)agc_alloc_young(1000);
  /* Chunks start with a turn. */
  (void)agc_young_enter(&young);
  (void)agc_alloc_young(16);
  assert(young.regions && sum && sum == young.window->taken);
  {
    agc_value rooted = record("rooted"), missed = record("missed"), sent = record("sent");
    agc_value escaped = agc_escape(sent), again = sent;
    assert(!agc_young_outside(sent.as.p) && agc_young_outside(escaped.as.p));
    /* One copy for a value, however often it leaves the window. */
    assert(agc_escape(sent).as.p == escaped.as.p && young.window->used == 2);
    /* A struct too big for a chunk is a part of the window too, so an evacuation follows its fields. */
    agc_struct *big = agc_new_struct(0, 1000);
    big->fields[999] = record("big");
    assert(!agc_young_outside(big));
    agc_value wide = agc_struct_value(big);
    agc_evac e;
    agc_evac_begin(&e, &young);
    agc_evac_value(&e, &rooted);
    agc_evac_value(&e, &wide);
    agc_evac_value(&e, &again);
    agc_evac_end(&e);
    assert(!young.regions && reads(rooted, "rooted") && reads(escaped, "sent") && again.as.p == escaped.as.p);
    assert(!sum);
    assert(reads(((const agc_struct *)wide.as.p)->fields[999], "big"));
    faults(missed, "a missed root");
    /* Chunk after chunk, each filled to its last byte: the window that a job may still read (agc_young_hold) stays
       whole past the evacuation, until the task has taken the job's result. */
    agc_value first = record("first");
    while (young.regions < 4 || young.scanned.next != young.scanned.end) (void)agc_alloc_young(16);
    agc_value last = record("last");
    agc_young_hold(&young);
    agc_evac_begin(&e, &young);
    agc_evac_end(&e);
    assert(young.window->held_n >= 5 && reads(first, "first") && reads(last, "last") && !sum);
    agc_young_release(&young);
    assert(!young.window->held_n);
    faults(first, "a missed root");
    faults(last, "a missed root");
    /* A parked task that kept chunks is out of the sum until it runs; giving them back, or the end of the task,
       takes out what is in. */
    (void)agc_alloc_young(16);
    size_t taken = young.window->taken;
    assert(taken && sum == taken);
    agc_young_parked(&young);
    assert(!sum && young.window->taken == taken);
    agc_young_resumed(&young);
    assert(sum == taken);
    agc_evac_begin(&e, &young);
    agc_evac_end(&e);
    agc_young_idle(&young);
    assert(!sum && !young.regions && !agc_young_park_due(&young, 0) && !agc_young_share_due(&young, 1 << 20, 0));
    (void)agc_alloc_young(16);
    assert(sum);
#ifndef AGC_GC_STRESS
    /* A park is due from 64 KiB bumped, or from the registers' bytes when they are more, or with 256 KiB in chunks;
       over the budget, a task with its share is due. */
    assert(!agc_young_park_due(&young, 0) && !agc_young_crowded(&young));
    for (int k = 0; k < 70; k++) (void)agc_alloc_young(1000);
    assert(agc_young_park_due(&young, 0) && !agc_young_park_due(&young, (size_t)16 << 20));
    taken = young.window->taken;
    assert(sum == taken && taken < ((size_t)1 << 20) && !agc_young_share_due(&young, 2, 0));
    sum = (size_t)32 << 20;
    assert(agc_young_crowded(&young) && agc_young_share_due(&young, 1024, 0) && !agc_young_share_due(&young, 16, 0));
    /* The registers' bytes are a floor of the share. */
    assert(!agc_young_share_due(&young, 1024, (size_t)1 << 20));
    young.sum = NULL;
    assert(!agc_young_crowded(&young));
    young.sum = &sum;
    sum = taken;
    young.window->taken = (size_t)4 << 20;
    assert(agc_young_park_due(&young, (size_t)1 << 20) && !agc_young_park_due(&young, (size_t)2 << 20));
    young.window->taken = taken;
#endif

    agc_young_parked(&young);
    agc_young_drop(&young);
    assert(!sum);
    young = (agc_young){.owner = OWNER, .sum = &sum, .chunks = true};
    (void)agc_alloc_young(16);
    assert(sum);
    agc_young_drop(&young);
    assert(!sum);
    agc_young_leave(NULL);
    faults(missed, "a missed escape");
    faults(sent, "a missed escape");
    puts("nursery tests passed");
  }
#endif
  return 0;
}
