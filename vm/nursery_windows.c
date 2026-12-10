/*
 * The Windows side of the young check mode (vm/nursery.c; docs/vm/05-values-execution-builtins.md §5.3): there is
 * none, so AGENTICA_GC_YOUNG=check is a start error there and nothing maps a chunk. The Linux and macOS side is
 * vm/nursery_posix.c. Core layer.
 */
#ifdef _WIN32
#include "core.h"

bool agc_young_check_exists(void) { return false; }

bool agc_young_check_setup(void) { return false; }

char *agc_young_map(size_t size, bool scanned) {
  (void)size;
  (void)scanned;
  return NULL;
}

void agc_young_let_go(char *start, char *end, uint64_t owner) {
  (void)start;
  (void)end;
  (void)owner;
}

void agc_young_stale(const void *p, uint64_t task) {
  (void)p;
  (void)task;
}
#endif
