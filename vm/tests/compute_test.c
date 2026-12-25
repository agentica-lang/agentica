/*
 * The compute pool (vm/compute.c): the order, the growth to its size, the ends on the loop's thread or, for direct
 * items, on the pool's, a close with items queued and running, and the spin of an idle thread. An external pool runs
 * its items on the thread that serves it, and on no other, also those that a toolkit's loop in one of them drains.
 */
#include "../core.h"
#include "test_support.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <uv.h>

#define ITEMS 200
#define SIZE 3

static uv_thread_t loop_thread;
static int order[ITEMS], numbers[ITEMS];
static _Atomic int next_slot, inside, most_inside, ran;
static int finished;
static uv_sem_t gate;

static void on_loop_thread(void) {
  uv_thread_t self = uv_thread_self();
  assert(uv_thread_equal(&self, &loop_thread));
}

static void count_finished(void *item) {
  (void)item;
  on_loop_thread();
  finished++;
}

static void record(void *item) {
  order[atomic_fetch_add(&next_slot, 1)] = *(int *)item;
}

static void held(void *item) {
  (void)item;
  int now = atomic_fetch_add(&inside, 1) + 1;
  for (int seen = atomic_load(&most_inside); now > seen && !atomic_compare_exchange_weak(&most_inside, &seen, now);) {
  }
  uv_sem_wait(&gate);
  atomic_fetch_sub(&inside, 1);
  atomic_fetch_add(&ran, 1);
}

static void close_pool(uv_loop_t *loop, agc_compute *pool) {
  agc_compute_close(pool);
  assert(uv_run(loop, UV_RUN_DEFAULT) == 0);
  assert(uv_loop_close(loop) == 0);
}

/* A loop, a closed gate for `held` and a pool of `size` threads. */
static agc_compute *open_gated(uv_loop_t *loop, uint32_t size) {
  assert(uv_loop_init(loop) == 0);
  assert(uv_sem_init(&gate, 0) == 0);
  agc_compute *pool = agc_compute_open(loop, size, count_finished, NULL);
  assert(pool);
  return pool;
}

static void close_gated(uv_loop_t *loop, agc_compute *pool) {
  close_pool(loop, pool);
  uv_sem_destroy(&gate);
  finished = 0;
  atomic_store(&ran, 0);
}

/* One thread takes the items in the order they came. The loop runs until the last end is back, and then ends by itself:
   an idle pool keeps nothing alive. */
static void test_one_thread_keeps_the_order(void) {
  uv_loop_t loop;
  assert(uv_loop_init(&loop) == 0);
  agc_compute *pool = agc_compute_open(&loop, 1, count_finished, NULL);
  assert(pool);
  for (int k = 0; k < ITEMS; k++) {
    numbers[k] = k;
    assert(agc_compute_submit(pool, record, &numbers[k]));
  }
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  assert(finished == ITEMS && atomic_load(&next_slot) == ITEMS);
  for (int k = 0; k < ITEMS; k++) assert(order[k] == k);
  close_pool(&loop, pool);
  finished = 0;
}

/* SIZE items that wait hold every thread; one more waits in the queue until a thread is free. */
static void test_the_pool_grows_to_its_size(void) {
  uv_loop_t loop;
  agc_compute *pool = open_gated(&loop, SIZE);
  for (int k = 0; k <= SIZE; k++) assert(agc_compute_submit(pool, held, NULL));
  while (atomic_load(&inside) < SIZE) agc_test_yield();
  uv_sleep(50);
  assert(atomic_load(&inside) == SIZE && atomic_load(&ran) == 0);
  for (int k = 0; k <= SIZE; k++) uv_sem_post(&gate);
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  assert(finished == SIZE + 1 && atomic_load(&ran) == SIZE + 1 && atomic_load(&most_inside) == SIZE);
  close_gated(&loop, pool);
}

/* A burst behind one idle thread: a woken thread leaves `idle` only once it has the lock, so the items that come before
   then must still start threads, and SIZE items run at once. */
static void test_a_burst_starts_threads(void) {
  uv_loop_t loop;
  agc_compute *pool = open_gated(&loop, SIZE);
  numbers[0] = 0;
  atomic_store(&next_slot, 0);
  assert(agc_compute_submit(pool, record, &numbers[0]));
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  for (int k = 0; k < SIZE; k++) assert(agc_compute_submit(pool, held, NULL));
  while (atomic_load(&inside) < SIZE) agc_test_yield();
  for (int k = 0; k < SIZE; k++) uv_sem_post(&gate);
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  assert(finished == SIZE + 1 && atomic_load(&ran) == SIZE);
  close_gated(&loop, pool);
}

/* A close does not wait for an item inside its work: the item is never finished, the one behind it never runs, and the
   loop closes. The held thread is detached and stays blocked until the process ends. */
static void test_close_leaves_a_running_item(void) {
  uv_loop_t loop;
  agc_compute *pool = open_gated(&loop, 1);
  assert(agc_compute_submit(pool, held, NULL));
  assert(agc_compute_submit(pool, held, NULL));
  while (atomic_load(&inside) < 1) agc_test_yield();
  close_pool(&loop, pool);
  assert(finished == 0 && atomic_load(&ran) == 0 && atomic_load(&inside) == 1);
}

#define SUBMITTERS 4
#define DIRECT_EACH 500

static _Atomic int ended_direct;

static void not_on_loop_thread(void) {
  uv_thread_t self = uv_thread_self();
  assert(!uv_thread_equal(&self, &loop_thread));
}

static void direct_work(void *item) {
  (void)item;
  atomic_fetch_add(&ran, 1);
}

/* Under the pool's lock, on the pool thread, after the work. */
static void direct_ended(void *item) {
  (void)item;
  not_on_loop_thread();
  atomic_fetch_add(&ended_direct, 1);
}

static void submit_many(void *arg) {
  agc_compute *pool = arg;
  for (int k = 0; k < DIRECT_EACH; k++) assert(agc_compute_submit_direct(pool, direct_work, &numbers[k % ITEMS]));
}

/* Threads that are not the loop's submit at once: every item runs and ends on the pool, none comes back through the
   loop, which has nothing alive, and the pool is busy until the last end. A pool with no `ended` refuses them. */
static void test_direct_items_end_on_the_pool(void) {
  uv_loop_t loop;
  assert(uv_loop_init(&loop) == 0);
  agc_compute *plain = agc_compute_open(&loop, 1, count_finished, NULL);
  assert(plain && !agc_compute_submit_direct(plain, direct_work, &numbers[0]) && !agc_compute_direct_busy(plain));
  agc_compute_close(plain);
  agc_compute *pool = agc_compute_open(&loop, SIZE, count_finished, direct_ended);
  assert(pool);
  uv_thread_t threads[SUBMITTERS];
  for (int k = 0; k < SUBMITTERS; k++) assert(uv_thread_create(&threads[k], submit_many, pool) == 0);
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  for (int k = 0; k < SUBMITTERS; k++) assert(uv_thread_join(&threads[k]) == 0);
  while (agc_compute_direct_busy(pool)) agc_test_yield();
  assert(atomic_load(&ended_direct) == SUBMITTERS * DIRECT_EACH && atomic_load(&ran) == SUBMITTERS * DIRECT_EACH);
  assert(finished == 0);
  close_pool(&loop, pool);
  atomic_store(&ran, 0);
}

#define SPACED 300

/* One item at a time, each after a pause from 0 to 300 µs since the last end: across the spin of 10 to 160 µs, so
   items come while the thread spins, as it gives up and once it waits. Every one runs and ends. A close right after the
   last end, while the thread spins, joins it. */
static void test_items_across_the_spin(void) {
  uv_loop_t loop;
  assert(uv_loop_init(&loop) == 0);
  agc_compute *pool = agc_compute_open(&loop, 1, count_finished, NULL);
  assert(pool);
  for (int k = 0; k < SPACED; k++) {
    assert(agc_compute_submit(pool, direct_work, NULL));
    assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
    assert(finished == k + 1);
    uint64_t until = uv_hrtime() + (uint64_t)(k * 7919 % 301) * 1000;
    while (uv_hrtime() < until) {
    }
  }
  close_pool(&loop, pool);
  assert(atomic_load(&ran) == SPACED);
  finished = 0;
  atomic_store(&ran, 0);
}

/* Its own gate and count: test_close_leaves_a_running_item leaves `gate` and `inside` to a thread that never ends. */
static uv_sem_t gate2;
static _Atomic int inside2;

static void held2(void *item) {
  (void)item;
  atomic_fetch_add(&inside2, 1);
  uv_sem_wait(&gate2);
  atomic_fetch_sub(&inside2, 1);
}

/* Two threads, one spinning (spin_max 1) and one asleep: two items that come during the spin run at once, so the
   second submit wakes the sleeper instead of leaving it to the spinner. */
static void test_items_beyond_the_spinners_wake_a_thread(void) {
  uv_loop_t loop;
  assert(uv_loop_init(&loop) == 0);
  assert(uv_sem_init(&gate2, 0) == 0);
  agc_compute *pool = agc_compute_open(&loop, 2, count_finished, NULL);
  assert(pool);
  for (int k = 0; k < 2; k++) assert(agc_compute_submit(pool, held2, NULL));
  while (atomic_load(&inside2) < 2) agc_test_yield();
  for (int k = 0; k < 2; k++) uv_sem_post(&gate2);
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  for (int k = 0; k < 50; k++) {
    assert(agc_compute_submit(pool, direct_work, NULL));
    assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  }
  for (int k = 0; k < 2; k++) assert(agc_compute_submit(pool, held2, NULL));
  uint64_t until = uv_hrtime() + 1000000000u;
  while (atomic_load(&inside2) < 2 && uv_hrtime() < until) agc_test_yield();
  bool both = atomic_load(&inside2) == 2;
  for (int k = 0; k < 2; k++) uv_sem_post(&gate2);
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  assert(both);
  close_pool(&loop, pool);
  uv_sem_destroy(&gate2);
  finished = 0;
  atomic_store(&ran, 0);
}

static uv_thread_t worker_thread;

static void serve_external(void *pool) {
  worker_thread = uv_thread_self();
  agc_compute_serve(pool);
}

static void record_on_worker(void *item) {
  uv_thread_t self = uv_thread_self();
  assert(uv_thread_equal(&self, &worker_thread));
  record(item);
}

/* Items that come before the worker wait for it, a submit and a direct one alike, and run in order on its thread. A
   close does not wait for the item that the worker runs; the worker comes back after it, and the last one out frees
   the pool. */
static void test_an_external_worker_runs_every_item(void) {
  uv_loop_t loop;
  uv_thread_t worker;
  assert(uv_loop_init(&loop) == 0);
  assert(uv_sem_init(&gate2, 0) == 0);
  atomic_store(&next_slot, 0);
  atomic_store(&ended_direct, 0);
  agc_compute *pool = agc_compute_open_external(&loop, count_finished, direct_ended);
  assert(pool);
  for (int k = 0; k < SIZE; k++) numbers[k] = k;
  assert(agc_compute_submit(pool, record_on_worker, &numbers[0]));
  assert(agc_compute_submit_direct(pool, record_on_worker, &numbers[1]));
  assert(agc_compute_submit(pool, record_on_worker, &numbers[2]));
  uv_sleep(20);
  assert(atomic_load(&next_slot) == 0 && agc_compute_direct_busy(pool));
  assert(uv_thread_create(&worker, serve_external, pool) == 0);
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  while (agc_compute_direct_busy(pool)) agc_test_yield();
  assert(finished == 2 && atomic_load(&ended_direct) == 1 && atomic_load(&next_slot) == SIZE);
  for (int k = 0; k < SIZE; k++) assert(order[k] == k);
  assert(agc_compute_submit(pool, held2, NULL));
  while (atomic_load(&inside2) == 0) agc_test_yield();
  agc_compute_close(pool);
  assert(uv_run(&loop, UV_RUN_DEFAULT) == 0);
  assert(uv_loop_close(&loop) == 0);
  assert(finished == 2);
  uv_sem_post(&gate2);
  assert(uv_thread_join(&worker) == 0);
  assert(atomic_load(&inside2) == 0);
  uv_sem_destroy(&gate2);
}

/* A toolkit: `bell` counts the wakes that its loop has not taken, `wakes` all of them. */
static agc_compute *looping;
static uv_sem_t bell;
static _Atomic int wakes, quits;
static _Atomic bool may_attach = true, stop_loop, in_loop, slow_hook, left_loop, hook_over;

static void ring(void *ctx) {
  assert(ctx == &bell);
  atomic_fetch_add(&wakes, 1);
  if (atomic_load(&slow_hook)) {
    while (!atomic_load(&left_loop)) agc_test_yield();
    for (int k = 0; k < 2000; k++) agc_test_yield();
    atomic_store(&hook_over, true);
  }
  uv_sem_post(&bell);
}

static void quit_ring(void *ctx) {
  atomic_fetch_add(&quits, 1);
  atomic_store(&stop_loop, true);
  uv_sem_post(ctx);
}

static void run_loop(void *item) {
  (void)item;
  while (!atomic_load(&may_attach)) agc_test_yield();
  assert(agc_compute_serving(looping));
  assert(agc_compute_attach(looping, ring, quit_ring, &bell) == AGC_ATTACH_OK);
  assert(agc_compute_attach(looping, ring, quit_ring, &bell) == AGC_ATTACH_TAKEN);
  atomic_store(&in_loop, true);
  for (;;) {
    uv_sem_wait(&bell);
    if (atomic_load(&stop_loop)) break;
    assert(agc_compute_drain(looping));
  }
  atomic_store(&in_loop, false);
}

/* Attached, and gone without one drain, once it was woken. */
static void run_deaf_loop(void *item) {
  (void)item;
  assert(agc_compute_attach(looping, ring, quit_ring, &bell) == AGC_ATTACH_OK);
  atomic_store(&in_loop, true);
  while (atomic_load(&wakes) == 0) agc_test_yield();
  atomic_store(&in_loop, false);
  atomic_store(&left_loop, true);
}

static void after_the_hook(void *item) {
  if (item == &left_loop) assert(atomic_load(&hook_over));
  direct_ended(item);
}

static void drain_inside(void *item) {
  record_on_worker(item);
  assert(agc_compute_attached(looping) && agc_compute_drain(looping));
  record_on_worker(item);
}

static void refused(void *item) {
  (void)item;
  assert(!agc_compute_drain(looping));
  assert(agc_compute_attach(looping, ring, quit_ring, &bell) == AGC_ATTACH_ENDING);
  atomic_fetch_add(&ran, 1);
}

static void open_looping(uv_loop_t *loop, uv_thread_t *worker) {
  assert(uv_loop_init(loop) == 0);
  assert(uv_sem_init(&bell, 0) == 0);
  atomic_store(&next_slot, 0);
  atomic_store(&ended_direct, 0);
  atomic_store(&wakes, 0);
  atomic_store(&ran, 0);
  atomic_store(&stop_loop, false);
  for (int k = 0; k < ITEMS; k++) numbers[k] = k;
  looping = agc_compute_open_external(loop, count_finished, after_the_hook);
  assert(looping && uv_thread_create(worker, serve_external, looping) == 0);
}

static void close_looping(uv_loop_t *loop, uv_thread_t *worker) {
  close_pool(loop, looping);
  assert(uv_thread_join(worker) == 0);
  uv_sem_destroy(&bell);
  finished = 0;
}

/* What came before the attach wakes the loop. Items that come while it is busy wake it once. A drain wakes it again
   before the first of several, for an inner loop, and an item that drains inside itself runs the ones behind it. A quit
   runs its hook once, and then no loop attaches. */
static void test_a_loop_drains_the_pool(void) {
  uv_loop_t loop;
  uv_thread_t worker;
  open_looping(&loop, &worker);
  atomic_store(&may_attach, false);
  assert(agc_compute_submit_direct(looping, run_loop, NULL));
  assert(agc_compute_submit_direct(looping, record_on_worker, &numbers[0]));
  atomic_store(&may_attach, true);
  while (atomic_load(&ended_direct) == 0) agc_test_yield();
  assert(atomic_load(&wakes) == 1);
  atomic_store(&wakes, 0);
  atomic_store(&next_slot, 0);
  atomic_store(&ended_direct, 0);
  assert(uv_sem_init(&gate2, 0) == 0);
  atomic_store(&inside2, 0);
  assert(agc_compute_submit_direct(looping, held2, NULL));
  while (atomic_load(&inside2) == 0) agc_test_yield();
  assert(atomic_load(&wakes) == 1);
  assert(agc_compute_submit_direct(looping, drain_inside, &numbers[0]));
  for (int k = 1; k < SIZE; k++) assert(agc_compute_submit_direct(looping, record_on_worker, &numbers[k]));
  assert(atomic_load(&wakes) == 2);
  uv_sem_post(&gate2);
  while (atomic_load(&ended_direct) < SIZE + 1) agc_test_yield();
  assert(atomic_load(&wakes) == 4 && atomic_load(&next_slot) == SIZE + 1);
  for (int k = 0; k < SIZE; k++) assert(order[k] == k);
  assert(order[SIZE] == 0);
  agc_compute_quit(looping);
  agc_compute_quit(looping);
  while (agc_compute_direct_busy(looping)) agc_test_yield();
  assert(atomic_load(&quits) == 1 && !agc_compute_attached(looping));
  assert(agc_compute_submit_direct(looping, refused, NULL));
  while (agc_compute_direct_busy(looping)) agc_test_yield();
  assert(atomic_load(&ran) == 1);
  close_looping(&loop, &worker);
  uv_sem_destroy(&gate2);
}

/* The item that attached ends only after a hook that still runs, since then what the hook uses may go; what came just
   before the detach, and was never drained, runs after it. */
static void test_a_detach_waits_for_the_hooks(void) {
  uv_loop_t loop;
  uv_thread_t worker;
  open_looping(&loop, &worker);
  atomic_store(&slow_hook, true);
  assert(agc_compute_submit_direct(looping, run_deaf_loop, &left_loop));
  while (!atomic_load(&in_loop)) agc_test_yield();
  for (int k = 0; k < SIZE; k++) assert(agc_compute_submit_direct(looping, record_on_worker, &numbers[k]));
  while (agc_compute_direct_busy(looping)) agc_test_yield();
  assert(atomic_load(&next_slot) == SIZE && atomic_load(&wakes) == 1);
  for (int k = 0; k < SIZE; k++) assert(order[k] == k);
  atomic_store(&slow_hook, false);
  close_looping(&loop, &worker);
}

static void end_loop(void *item) {
  (void)item;
  atomic_store(&stop_loop, true);
  uv_sem_post(&bell);
}

/* Loops that start and end while other threads submit: every item runs, whether a drain or the pool comes to it. */
static void test_items_across_the_attach(void) {
  uv_loop_t loop;
  uv_thread_t worker, threads[SUBMITTERS];
  open_looping(&loop, &worker);
  for (int k = 0; k < SUBMITTERS; k++) assert(uv_thread_create(&threads[k], submit_many, looping) == 0);
  for (int k = 0; k < 100; k++) {
    atomic_store(&stop_loop, false);
    assert(agc_compute_submit_direct(looping, run_loop, NULL));
    while (!atomic_load(&in_loop)) agc_test_yield();
    assert(agc_compute_submit_direct(looping, end_loop, NULL));
    while (atomic_load(&in_loop)) agc_test_yield();
  }
  for (int k = 0; k < SUBMITTERS; k++) assert(uv_thread_join(&threads[k]) == 0);
  while (agc_compute_direct_busy(looping)) agc_test_yield();
  assert(atomic_load(&ran) == SUBMITTERS * DIRECT_EACH);
  close_looping(&loop, &worker);
}

int main(void) {
  agc_test_deadline(60);
  loop_thread = uv_thread_self();
  test_one_thread_keeps_the_order();
  test_the_pool_grows_to_its_size();
  test_a_burst_starts_threads();
  test_close_leaves_a_running_item();
  test_direct_items_end_on_the_pool();
  test_items_across_the_spin();
  test_items_beyond_the_spinners_wake_a_thread();
  test_an_external_worker_runs_every_item();
  test_a_loop_drains_the_pool();
  test_a_detach_waits_for_the_hooks();
  test_items_across_the_attach();
  printf("compute: ok\n");
  return 0;
}
