/*
 * The vendored libgc as one object: mk/vm.mk compiles this file, which includes bdwgc/extra/gc.c unchanged.
 * libgc's allocation and mark locks spin in GC_pause before they sleep. Up to 8.2.12 that loop holds only a compiler
 * barrier, which clang drops and gcc keeps for a few cycles, so allocating tasks on several schedulers woke each other
 * through futexes (#2175). From bdwgc 27835746 (master, 8.3.0-dev) the loop spins with SPIN_HINT (pause; isb on arm64),
 * the hint this file used to add itself. tests/test_vm_gc_build.py checks the hint is in the binary.
 */
#include "extra/gc.c"
