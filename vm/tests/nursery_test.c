/*
 * The young check mode (AGENTICA_GC_YOUNG=check, vm/nursery.c): after an evacuation a root and an escaped value read
 * as before, and a read through a pointer that was neither faults with a report that names the owner task. A build
 * or a system without the mode (ASan, Windows) skips.
 */
#include "../value.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include "test_child.h"
#endif

#define OWNER 7

#ifndef _WIN32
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
#ifndef _WIN32
  agc_young_mode mode = AGC_YOUNG_OFF;
  assert(agc_young_setting("check", &mode) && mode == AGC_YOUNG_CHECK);
  agc_young_setup("check");
  agc_young young = {.owner = OWNER};
  (void)agc_young_enter(&young);
  for (int k = 0; k < 64; k++) (void)agc_alloc_young(1000);
  /* Chunks start with a turn. */
  (void)agc_young_enter(&young);
  (void)agc_alloc_young(16);
  if (young.regions) {
    agc_value rooted = record("rooted"), missed = record("missed"), sent = record("sent");
    agc_value escaped = agc_escape(sent);
    assert(!agc_young_outside(sent.as.p) && agc_young_outside(escaped.as.p));
    /* A struct too big for a chunk is a part of the window too, so an evacuation follows its fields. */
    agc_struct *big = agc_new_struct(0, 1000);
    big->fields[999] = record("big");
    assert(!agc_young_outside(big));
    agc_value wide = agc_struct_value(big);
    agc_evac e;
    agc_evac_begin(&e, &young);
    agc_evac_value(&e, &rooted);
    agc_evac_value(&e, &wide);
    agc_evac_end(&e);
    assert(!young.regions && reads(rooted, "rooted") && reads(escaped, "sent"));
    assert(reads(((const agc_struct *)wide.as.p)->fields[999], "big"));
    faults(missed, "a missed root");
    agc_young_leave(NULL);
    faults(missed, "a missed escape");
    faults(sent, "a missed escape");
    puts("nursery tests passed");
    return 0;
  }
#endif
  puts("nursery tests skipped: no check mode in this build");
  return 0;
}
