/*
 * PROBE AID, not for master: what the last compiles made (the bytecode and the machine code of a function), and, when
 * compiled code crashes on arm64, the registers, the function and the offset in its code. For the runs on a machine
 * that nobody here can log in to.
 */
#ifndef AGC_PROBE_AID_H
#define AGC_PROBE_AID_H
#include "jit.h"
#include <string.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>
enum { MADE = 8192 };
static struct {
  const agc_function *f;
  const uint8_t *code;
  size_t size;
} made[MADE];
static _Atomic uint32_t made_count;
static agc_jit *_Atomic made_jit;
void agc_probe_dump(const agc_function *f);
void agc_probe_dump(const agc_function *f) {
  uint32_t n = atomic_load(&made_count);
  for (uint32_t k = n; k-- && n - k < MADE;) {
    if (made[k % MADE].f != f) continue;
    fprintf(stderr, "PROBE code of %.*s, %zu bytes\n", (int)f->name->bytes, f->name->data, made[k % MADE].size);
    for (uint32_t pc = 0; pc < f->count && pc < 400; pc++)
      fprintf(stderr, "%u:%s %u %u %u%s", pc, agc_opcode_name((agc_opcode)f->code[pc].op), f->code[pc].a, f->code[pc].b,
              f->code[pc].c, pc % 6 == 5 ? "\n" : " | ");
    for (size_t at = 0; at < made[k % MADE].size && at < 6000; at += 4) {
      uint32_t word;
      memcpy(&word, made[k % MADE].code + at, 4);
      if (at % 64 == 0) fprintf(stderr, "\nPROBE %05zx", at);
      fprintf(stderr, " %08x", word);
    }
    fprintf(stderr, "\n");
    return;
  }
}
#if defined(__aarch64__)
static void crashed(int sig, siginfo_t *info, void *context) {
  const mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
  fprintf(stderr, "PROBE signal %d pc=%llx fault=%p sp=%llx\n", sig, (unsigned long long)m->pc, info->si_addr,
          (unsigned long long)m->sp);
  for (int k = 0; k < 31; k++) fprintf(stderr, "x%d=%llx%s", k, (unsigned long long)m->regs[k], k % 6 == 5 ? "\n" : " ");
  fprintf(stderr, "\n");
  agc_jit *jit = atomic_load(&made_jit);
  uint64_t places[2] = {m->pc, m->regs[30]};
  for (int p = 0; jit && p < 2; p++) {
    uint64_t best = 0;
    uint32_t at = 0;
    for (uint32_t k = 0; k < jit->program->function_count; k++) {
      uint64_t code = (uint64_t)(uintptr_t)atomic_load(&jit->code[k]);
      if (code && code <= places[p] && code > best) {
        best = code;
        at = k;
      }
    }
    if (!best || places[p] - best > ((uint64_t)4 << 20)) continue;
    const agc_function *f = &jit->program->functions[at];
    fprintf(stderr, "PROBE %s in %.*s at offset %llx\n", p ? "x30" : "pc", (int)f->name->bytes, f->name->data,
            (unsigned long long)(places[p] - best));
    agc_probe_dump(f);
  }
  signal(sig, SIG_DFL);
  raise(sig);
}
__attribute__((constructor)) static void watch(void) {
  struct sigaction act = {.sa_sigaction = crashed, .sa_flags = SA_SIGINFO | SA_ONSTACK};
  int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
  for (int k = 0; k < 4; k++) sigaction(signals[k], &act, NULL);
}
#endif
#endif
