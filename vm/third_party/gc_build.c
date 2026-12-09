/*
 * The vendored libgc as one object (mk/vm.mk compiles this file instead of bdwgc/extra/gc.c, which it includes).
 * libgc's allocation and mark locks spin in GC_pause, a loop of AO_compiler_barrier() calls, before they sleep. That
 * barrier emits no instruction, so clang (the release's zig cc, macOS) drops the loop and gcc keeps only a few cycles:
 * a contended lock sleeps on a futex at once, and allocating tasks on several schedulers spend their time waking each
 * other (#2175). Here the barrier is a CPU spin hint (pause; isb on arm64, as Rust's spin_loop), so the spin lasts.
 * GC_noop6 uses the same barrier: one hint per collection. tests/test_vm_gc_build.py checks the hint is in the binary.
 */
#define GC_SINGLE_OBJ_BUILD
#define GC_INNER STATIC
#define GC_EXTERN GC_INNER
#include "private/gc_priv.h"

#if defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
#undef AO_compiler_barrier
#define AO_compiler_barrier() __asm__ __volatile__("pause" : : : "memory")
#elif defined(__GNUC__) && defined(__aarch64__)
#undef AO_compiler_barrier
#define AO_compiler_barrier() __asm__ __volatile__("isb" : : : "memory")
#endif

#include "extra/gc.c"
