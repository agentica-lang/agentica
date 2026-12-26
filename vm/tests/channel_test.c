/*
 * The Channel builtins, called directly with hand-made tasks and no bytecode: ring growth, turn cost, wrap-around,
 * capacity and waiter order, an unbounded channel, a close with a reason, a monitor's notice past the capacity,
 * wait clocks, and addresses (one per channel, a send that waits,
 * closed, another run, a freed channel). All of it again in a shared VM, where the channel and timer locks are real.
 */
#include "../core.h"
#include "builtin_test.h"
#include "test_support.h"

#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

#if defined(__linux__) || defined(__APPLE__)

enum {
  NEW, NEW_UNBOUNDED, SEND, RECV, CLOSE, CLOSE_REASON, CLOSED, EMPTY, ADDRESS, ADDRESS_SEND, WATCH, REPLY, COUNT
};

static agc_vm vm;
static agc_task *main_task;
static const agc_builtin *calls[COUNT];

static agc_value run(agc_task *t, int which, agc_value *args, bool *parked) {
  vm.task = t;
  t->state = AGC_TASK_RUNNING;
  if (t->parked) agc_io_finish(&vm, t);
  t->retry = false;
  agc_value result = calls[which]->fn(&vm, args, 0);
  vm.task = main_task;
  *parked = t->parking;
  if (t->parking) {
    t->parking = false;
    t->state = AGC_TASK_PARKED;
  }
  return result;
}

static agc_value now(agc_task *t, int which, agc_value *args) {
  bool parked;
  agc_value result = run(t, which, args, &parked);
  assert(!parked);
  return result;
}

static void wait(agc_task *t, int which, agc_value *args) {
  bool parked;
  run(t, which, args, &parked);
  assert(parked && t->state == AGC_TASK_PARKED);
}

static agc_value make_channel(int64_t capacity) {
  agc_value args[1] = {agc_int(capacity)};
  return now(main_task, NEW, args);
}

static agc_value send(agc_task *t, agc_value ch, int64_t value, int64_t timeout) {
  agc_value args[3] = {ch, agc_int(value), agc_int(timeout)};
  return now(t, SEND, args);
}

static agc_value recv(agc_task *t, agc_value ch, int64_t timeout) {
  agc_value args[2] = {ch, agc_int(timeout)};
  return now(t, RECV, args);
}

static void wait_send(agc_task *t, agc_value ch, int64_t value, int64_t timeout) {
  agc_value args[3] = {ch, agc_int(value), agc_int(timeout)};
  wait(t, SEND, args);
}

static void wait_recv(agc_task *t, agc_value ch, int64_t timeout) {
  agc_value args[2] = {ch, agc_int(timeout)};
  wait(t, RECV, args);
}

static void close_channel(agc_value ch) {
  agc_value args[1] = {ch};
  now(main_task, CLOSE, args);
}

static void close_with(agc_value ch, agc_value reason) {
  agc_value args[2] = {ch, reason};
  now(main_task, CLOSE_REASON, args);
}

static bool closed(agc_value ch) {
  agc_value args[1] = {ch};
  return agc_as_bool(&vm, now(main_task, CLOSED, args));
}

static bool empty(agc_value ch) {
  agc_value args[1] = {ch};
  return agc_as_bool(&vm, now(main_task, EMPTY, args));
}

static bool got(agc_value result, int64_t value) {
  const agc_result *r = agc_as_result(&vm, result);
  return r->ok && agc_as_int(&vm, r->value) == value;
}

static bool failed(agc_value result, const char *text) {
  const agc_result *r = agc_as_result(&vm, result);
  const agc_string *s = agc_as_string(&vm, r->value);
  return !r->ok && s->bytes == strlen(text) && memcmp(s->data, text, s->bytes) == 0;
}

static bool ended(agc_value result, agc_value reason) {
  const agc_result *r = agc_as_result(&vm, result);
  return !r->ok && agc_is(r->value, AGC_T_STRUCT) && r->value.as.p == reason.as.p;
}

static agc_task *ready_head(void) { return agc_test_ready_head(vm.rt->runq); }

static agc_task *next_ready(void) {
  agc_task *t = agc_runq_pop(vm.rt->runq);
  assert(t);
  return t;
}

static void settle(void) {
  assert(!ready_head());
  vm.task = main_task;
}

static bool sent(agc_value result) {
  const agc_result *r = agc_as_result(&vm, result);
  return r->ok && agc_is(r->value, AGC_T_VOID);
}

static void test_ring(void) {
  agc_value ch = make_channel(20);
  int64_t start = main_task->turn_cost;
  for (int64_t k = 1; k <= 8; k++) assert(sent(send(main_task, ch, k, 0)));
  assert(main_task->turn_cost == start);
  assert(sent(send(main_task, ch, 9, 0)));
  assert(main_task->turn_cost == start + 8);
  for (int64_t k = 1; k <= 6; k++) assert(got(recv(main_task, ch, 0), k));
  for (int64_t k = 10; k <= 26; k++) assert(sent(send(main_task, ch, k, 0)));
  assert(main_task->turn_cost == start + 8 + 16);
  assert(failed(send(main_task, ch, 27, 0), "channel: timed out"));
  for (int64_t k = 7; k <= 26; k++) assert(got(recv(main_task, ch, 0), k));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
  assert(main_task->turn_cost == start + 8 + 16);
  agc_value one = make_channel(1);
  assert(sent(send(main_task, one, 1, 0)));
  assert(failed(send(main_task, one, 2, 0), "channel: timed out"));
  assert(got(recv(main_task, one, 0), 1));
  assert(main_task->turn_cost == start + 8 + 16);
}

/* An unbounded channel: sends with timeout 0 never wait, the ring doubles from 8 slots (each copy charged), grows
   while it is wrapped, and takes a value given back by a cancelled receiver when it is full. */
static void test_unbounded(void) {
  agc_value ch = now(main_task, NEW_UNBOUNDED, NULL);
  int64_t start = main_task->turn_cost;
  for (int64_t k = 1; k <= 1000; k++) assert(sent(send(main_task, ch, k, 0)));
  assert(main_task->turn_cost == start + 8 + 16 + 32 + 64 + 128 + 256 + 512);
  for (int64_t k = 1; k <= 990; k++) assert(got(recv(main_task, ch, 0), k));
  for (int64_t k = 1001; k <= 2100; k++) assert(sent(send(main_task, ch, k, 0)));
  assert(main_task->turn_cost == start + 8 + 16 + 32 + 64 + 128 + 256 + 512 + 1024);
  for (int64_t k = 991; k <= 2100; k++) assert(got(recv(main_task, ch, 0), k));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));

  agc_value full = now(main_task, NEW_UNBOUNDED, NULL);
  agc_task *a = agc_test_task();
  wait_recv(a, full, 5000);
  for (int64_t k = 1; k <= 9; k++) assert(sent(send(main_task, full, k, 0)));
  agc_task_cancel(&vm, a);
  assert(!ready_head());
  for (int64_t k = 1; k <= 9; k++) assert(got(recv(main_task, full, 0), k));
  close_channel(full);
  assert(failed(send(main_task, full, 10, 0), "channel: closed"));
  assert(failed(recv(main_task, full, 0), "channel: closed"));
}

static agc_value text(size_t bytes) { return agc_string_value(agc_new_string(bytes, bytes)); }

/* A big String counts for the window of the task that receives it, buffered or handed over at a wake, and not for its
   sender's or for one whose wait timed out. */
static void test_received_bytes(void) {
  agc_young_window window = {0}, other = {0};
  agc_young receiver = {.window = &window}, sender = {.window = &other};
  agc_young *outer = agc_young_current;
  agc_value ch = make_channel(2), first = text(5000), second = text(3000);
  agc_task *t = agc_test_task();
  agc_young_current = &sender;
  now(main_task, SEND, (agc_value[]){ch, first, agc_int(0)});
  assert(!sender.made);
  agc_young_current = &receiver;
  assert(agc_as_result(&vm, recv(t, ch, 0))->ok && receiver.made == 5000);
  wait_recv(t, ch, 60000);
  now(main_task, SEND, (agc_value[]){ch, second, agc_int(0)});
  assert(receiver.made == 5000 && next_ready() == t);
  assert(agc_as_result(&vm, recv(t, ch, 60000))->ok && receiver.made == 8000);
  assert(!agc_as_result(&vm, recv(t, ch, 0))->ok && receiver.made == 8000);
  settle();
  agc_young_current = outer;
}

static void test_receiver_order(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task(), *b = agc_test_task(), *c = agc_test_task();
  wait_recv(a, ch, 5000);
  wait_recv(b, ch, 5000);
  wait_recv(c, ch, 5000);
  send(main_task, ch, 1, 0);
  send(main_task, ch, 2, 0);
  send(main_task, ch, 3, 0);
  assert(next_ready() == a && next_ready() == b && next_ready() == c);
  settle();
  assert(!closed(ch));
  agc_value args[2] = {ch, agc_int(5000)};
  assert(got(now(c, RECV, args), 3));
  assert(got(now(a, RECV, args), 1));
  assert(got(now(b, RECV, args), 2));
  assert(!a->channel.channel && !a->parked && !b->parked && !c->parked);
  close_channel(ch);
  assert(closed(ch) && empty(ch));
}

static void test_sender_order(void) {
  agc_value ch = make_channel(1);
  agc_task *a = agc_test_task(), *b = agc_test_task(), *c = agc_test_task();
  send(main_task, ch, 10, 0);
  wait_send(a, ch, 11, 5000);
  wait_send(b, ch, 12, 5000);
  wait_send(c, ch, 13, 5000);
  assert(got(recv(main_task, ch, 0), 10));
  assert(next_ready() == a);
  settle();
  agc_value args_a[3] = {ch, agc_int(11), agc_int(5000)};
  assert(sent(now(a, SEND, args_a)));
  assert(got(recv(main_task, ch, 0), 11));
  assert(next_ready() == b);
  settle();
  agc_value args_b[3] = {ch, agc_int(12), agc_int(5000)};
  assert(sent(now(b, SEND, args_b)));
  assert(got(recv(main_task, ch, 0), 12));
  assert(next_ready() == c);
  settle();
  agc_value args_c[3] = {ch, agc_int(13), agc_int(5000)};
  assert(sent(now(c, SEND, args_c)));
  assert(got(recv(main_task, ch, 0), 13));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

static void test_cancelled_receiver(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  wait_recv(a, ch, 5000);
  wait_recv(b, ch, 5000);
  send(main_task, ch, 7, 0);
  assert(ready_head() == a && a->channel.reserved);
  agc_task_cancel(&vm, a);
  assert(a->state == AGC_TASK_DONE && !a->channel.channel && !a->parked);
  assert(next_ready() == b && b->channel.reserved);
  settle();
  assert(!closed(ch));
  agc_value args[2] = {ch, agc_int(5000)};
  assert(got(now(b, RECV, args), 7));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

/* A task cancelled while it runs takes nothing in that last turn (#2170): its receive gives error("task: cancelled")
   and the value stays for the next receiver, also when it was reserved for the task that a send woke. */
static void test_cancelled_task_takes_no_value(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  send(main_task, ch, 7, 0);
  atomic_store(&a->cancelled, true);
  assert(failed(recv(a, ch, 0), "task: cancelled"));
  assert(got(recv(main_task, ch, 0), 7));
  wait_recv(b, ch, 5000);
  send(main_task, ch, 8, 0);
  assert(next_ready() == b && b->channel.reserved);
  atomic_store(&b->cancelled, true);
  agc_value args[2] = {ch, agc_int(5000)};
  assert(failed(now(b, RECV, args), "task: cancelled"));
  assert(!b->channel.channel);
  settle();
  assert(got(recv(main_task, ch, 0), 8));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

static void test_value_back_to_buffer(void) {
  agc_value ch = make_channel(3);
  agc_task *a = agc_test_task();
  wait_recv(a, ch, 5000);
  send(main_task, ch, 1, 0);
  send(main_task, ch, 2, 0);
  assert(ready_head() == a);
  agc_task_cancel(&vm, a);
  assert(!ready_head());
  assert(got(recv(main_task, ch, 0), 1));
  assert(got(recv(main_task, ch, 0), 2));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

static void test_values_back_in_send_order(bool reverse) {
  agc_value ch = make_channel(4);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  wait_recv(a, ch, 5000);
  wait_recv(b, ch, 5000);
  send(main_task, ch, 1, 0);
  send(main_task, ch, 2, 0);
  assert(ready_head() == a && a->next == b);
  agc_task_cancel(&vm, reverse ? b : a);
  agc_task_cancel(&vm, reverse ? a : b);
  assert(!ready_head());
  assert(sent(send(main_task, ch, 3, 0)));
  assert(got(recv(main_task, ch, 0), 1));
  assert(got(recv(main_task, ch, 0), 2));
  assert(got(recv(main_task, ch, 0), 3));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

static void test_value_back_to_full_buffer(void) {
  agc_value ch = make_channel(1);
  agc_task *a = agc_test_task();
  wait_recv(a, ch, 5000);
  send(main_task, ch, 1, 0);
  send(main_task, ch, 2, 0);
  agc_task_cancel(&vm, a);
  assert(got(recv(main_task, ch, 0), 1));
  assert(got(recv(main_task, ch, 0), 2));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
  assert(sent(send(main_task, ch, 3, 0)));
  assert(failed(send(main_task, ch, 4, 0), "channel: timed out"));
}

static void test_values_back_into_wrapped_ring(void) {
  agc_value ch = make_channel(20);
  agc_task *receivers[4];
  for (int64_t k = 0; k < 5; k++) assert(sent(send(main_task, ch, k, 0)));
  for (int64_t k = 0; k < 5; k++) assert(got(recv(main_task, ch, 0), k));
  for (int k = 0; k < 4; k++) {
    receivers[k] = agc_test_task();
    wait_recv(receivers[k], ch, 5000);
  }
  for (int64_t v = 1; v <= 12; v++) assert(sent(send(main_task, ch, v, 0)));
  assert(ready_head() == receivers[0] && receivers[0]->channel.reserved);
  for (int k = 0; k < 4; k++) agc_task_cancel(&vm, receivers[k]);
  assert(!ready_head());
  for (int64_t v = 1; v <= 12; v++) assert(got(recv(main_task, ch, 0), v));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

/* The sender at the head of the run queue was given a slot: it runs again and its send of VALUE goes in. */
static void send_reserved(agc_task *sender, agc_value ch, int64_t value) {
  assert(ready_head() == sender && sender->channel.reserved);
  assert(next_ready() == sender);
  settle();
  agc_value args[3] = {ch, agc_int(value), agc_int(5000)};
  assert(sent(now(sender, SEND, args)));
}

static void test_sender_waits_while_over_capacity(void) {
  agc_value ch = make_channel(2);
  agc_task *receiver = agc_test_task(), *sender = agc_test_task();
  wait_recv(receiver, ch, 5000);
  for (int64_t v = 1; v <= 3; v++) assert(sent(send(main_task, ch, v, 0)));
  wait_send(sender, ch, 4, 5000);
  agc_task_cancel(&vm, receiver);
  assert(!ready_head());
  assert(failed(send(main_task, ch, 9, 0), "channel: timed out"));
  assert(got(recv(main_task, ch, 0), 1));
  assert(!ready_head());
  assert(got(recv(main_task, ch, 0), 2));
  send_reserved(sender, ch, 4);
  assert(got(recv(main_task, ch, 0), 3));
  assert(got(recv(main_task, ch, 0), 4));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

/* A monitor's notice (agc_channel_offer) goes into a full channel past its capacity, after the values already in it and
   before a sender that waits for room, which gets a slot only once the count is below the capacity again; a waiting
   receiver gets the notice at once; a closed channel refuses it. */
static void test_offer_past_capacity(void) {
  agc_value ch = make_channel(1);
  agc_channel *c = agc_as_channel(&vm, ch);
  agc_task *sender = agc_test_task(), *receiver = agc_test_task();
  assert(sent(send(main_task, ch, 1, 0)));
  wait_send(sender, ch, 4, 5000);
  assert(agc_channel_offer(&vm, c, agc_int(2)));
  assert(agc_channel_offer(&vm, c, agc_int(3)));
  assert(failed(send(main_task, ch, 9, 0), "channel: timed out"));
  assert(got(recv(main_task, ch, 0), 1));
  assert(got(recv(main_task, ch, 0), 2));
  assert(!ready_head());
  assert(got(recv(main_task, ch, 0), 3));
  send_reserved(sender, ch, 4);
  assert(got(recv(main_task, ch, 0), 4));
  wait_recv(receiver, ch, 5000);
  assert(agc_channel_offer(&vm, c, agc_int(5)));
  assert(ready_head() == receiver && receiver->channel.reserved && agc_as_int(&vm, receiver->channel.value) == 5);
  assert(next_ready() == receiver);
  settle();
  agc_value wait_args[2] = {ch, agc_int(5000)};
  assert(got(now(receiver, RECV, wait_args), 5));
  close_channel(ch);
  assert(!agc_channel_offer(&vm, c, agc_int(6)));
  assert(empty(ch));
}

static agc_value free_slot_for_senders(agc_task *a, agc_task *b) {
  agc_value ch = make_channel(1);
  send(main_task, ch, 1, 0);
  wait_send(a, ch, 2, 5000);
  wait_send(b, ch, 3, 5000);
  assert(got(recv(main_task, ch, 0), 1));
  return ch;
}

static void test_reserved_sender_to_receiver(void) {
  agc_task *a = agc_test_task(), *b = agc_test_task(), *r = agc_test_task();
  agc_value ch = free_slot_for_senders(a, b);
  assert(next_ready() == a);
  settle();
  wait_recv(r, ch, 5000);
  agc_value args_a[3] = {ch, agc_int(2), agc_int(5000)};
  assert(sent(now(a, SEND, args_a)));
  assert(next_ready() == r && next_ready() == b && b->channel.reserved);
  settle();
  agc_value args_r[2] = {ch, agc_int(5000)};
  assert(got(now(r, RECV, args_r), 2));
  agc_value args_b[3] = {ch, agc_int(3), agc_int(5000)};
  assert(sent(now(b, SEND, args_b)));
  assert(got(recv(main_task, ch, 0), 3));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

static void test_cancelled_sender(void) {
  agc_task *a = agc_test_task(), *b = agc_test_task();
  agc_value ch = free_slot_for_senders(a, b);
  assert(ready_head() == a && a->channel.reserved);
  agc_task_cancel(&vm, a);
  assert(next_ready() == b && b->channel.reserved);
  settle();
  assert(failed(send(main_task, ch, 9, 0), "channel: timed out"));
  agc_value args[3] = {ch, agc_int(3), agc_int(5000)};
  assert(sent(now(b, SEND, args)));
  assert(got(recv(main_task, ch, 0), 3));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

static void test_cancelled_sender_frees_slot(void) {
  agc_value ch = make_channel(1);
  agc_task *a = agc_test_task();
  send(main_task, ch, 1, 0);
  wait_send(a, ch, 2, 5000);
  assert(got(recv(main_task, ch, 0), 1));
  agc_task_cancel(&vm, a);
  assert(!ready_head());
  assert(sent(send(main_task, ch, 3, 0)));
  assert(got(recv(main_task, ch, 0), 3));
  assert(failed(recv(main_task, ch, 0), "channel: timed out"));
}

static void test_close_with_reserved_value(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  wait_recv(a, ch, 5000);
  send(main_task, ch, 5, 0);
  close_channel(ch);
  assert(closed(ch) && !empty(ch));
  assert(next_ready() == a);
  settle();
  agc_value args_b[2] = {ch, agc_int(5000)};
  wait(b, RECV, args_b);
  agc_value args_a[2] = {ch, agc_int(5000)};
  assert(got(now(a, RECV, args_a), 5));
  assert(closed(ch) && empty(ch));
  assert(next_ready() == b);
  settle();
  assert(failed(now(b, RECV, args_b), "channel: closed"));
}

/* closed? is the flag as soon as the channel is closed, with values still buffered; empty? turns true once the last
   one is taken, and only then does a receive report the close. */
static void test_closed_with_buffered_values(void) {
  agc_value ch = make_channel(4);
  assert(!closed(ch) && empty(ch));
  send(main_task, ch, 1, 0);
  send(main_task, ch, 2, 0);
  assert(!closed(ch) && !empty(ch));
  close_channel(ch);
  assert(closed(ch) && !empty(ch));
  assert(failed(send(main_task, ch, 3, 0), "channel: closed"));
  assert(got(recv(main_task, ch, 0), 1));
  assert(closed(ch) && !empty(ch));
  assert(got(recv(main_task, ch, 0), 2));
  assert(closed(ch) && empty(ch));
  assert(failed(recv(main_task, ch, 0), "channel: closed"));
}

static void test_close_cancels_reserved_value(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task();
  wait_recv(a, ch, 5000);
  send(main_task, ch, 5, 0);
  close_channel(ch);
  assert(closed(ch) && !empty(ch));
  agc_task_cancel(&vm, a);
  assert(closed(ch) && !empty(ch));
  assert(got(recv(main_task, ch, 0), 5));
  assert(closed(ch) && empty(ch));
  assert(failed(recv(main_task, ch, 0), "channel: closed"));
}

static void test_close_with_reserved_slot(void) {
  agc_value ch = make_channel(1);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  send(main_task, ch, 1, 0);
  wait_send(a, ch, 2, 5000);
  agc_value args_b[3] = {ch, agc_int(3), agc_int(5000)};
  wait(b, SEND, args_b);
  assert(got(recv(main_task, ch, 0), 1));
  assert(ready_head() == a);
  close_channel(ch);
  assert(next_ready() == a && next_ready() == b);
  settle();
  agc_value args_a[3] = {ch, agc_int(2), agc_int(5000)};
  assert(failed(now(a, SEND, args_a), "channel: closed"));
  assert(failed(now(b, SEND, args_b), "channel: closed"));
  assert(closed(ch) && empty(ch));
  assert(failed(recv(main_task, ch, 0), "channel: closed"));
}

static void test_close_wakes_receivers(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  wait_recv(a, ch, 5000);
  wait_recv(b, ch, 5000);
  close_channel(ch);
  assert(next_ready() == a && next_ready() == b);
  settle();
  agc_value args[2] = {ch, agc_int(5000)};
  assert(failed(now(a, RECV, args), "channel: closed"));
  assert(failed(now(b, RECV, args), "channel: closed"));
}

/* Channel.close(channel, error): a parked sender and a later send get the reason, the value left comes before it, a
   parked receiver gets it, and a second close, with a reason or without, keeps the first. A close without a reason
   gives no reason to a later close. A stand-in Error record: the test program has none. */
static void test_close_with_reason(void) {
  uint32_t found = vm.rt->error_struct;
  vm.rt->error_struct = 7;
  agc_value reason = agc_struct_value(agc_new_struct(7, AGC_ERROR_FIELDS));
  agc_value other = agc_struct_value(agc_new_struct(7, AGC_ERROR_FIELDS));
  agc_value ch = make_channel(1);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  send(main_task, ch, 1, 0);
  wait_send(a, ch, 2, 5000);
  close_with(ch, reason);
  close_with(ch, other);
  close_channel(ch);
  assert(next_ready() == a);
  settle();
  agc_value args_a[3] = {ch, agc_int(2), agc_int(5000)};
  assert(ended(now(a, SEND, args_a), reason));
  assert(ended(send(main_task, ch, 3, 0), reason));
  assert(closed(ch) && !empty(ch));
  assert(got(recv(main_task, ch, 0), 1));
  assert(ended(recv(main_task, ch, 0), reason));
  assert(ended(recv(main_task, ch, 0), reason));

  agc_value waited = make_channel(1);
  wait_recv(b, waited, 5000);
  close_with(waited, reason);
  assert(next_ready() == b);
  settle();
  agc_value args_b[2] = {waited, agc_int(5000)};
  assert(ended(now(b, RECV, args_b), reason));

  agc_value plain = make_channel(1);
  close_channel(plain);
  close_with(plain, reason);
  vm.rt->error_struct = found;
  assert(failed(recv(main_task, plain, 0), "channel: closed"));
  assert(failed(send(main_task, plain, 1, 0), "channel: closed"));
}

static void test_timeout_before_reservation(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task(), *b = agc_test_task();
  wait_recv(a, ch, 20);
  wait_recv(b, ch, 5000);
  struct timespec delay = {0, 80000000L};
  while (nanosleep(&delay, &delay) != 0) {}
  assert(agc_timers_run(&vm));
  assert(ready_head() == a && a->channel.channel);
  send(main_task, ch, 8, 0);
  assert(a->next == b);
  assert(next_ready() == a && next_ready() == b && b->channel.reserved);
  settle();
  agc_value args_a[2] = {ch, agc_int(20)};
  assert(failed(now(a, RECV, args_a), "channel: timed out"));
  assert(!a->channel.channel);
  agc_value args_b[2] = {ch, agc_int(5000)};
  assert(got(now(b, RECV, args_b), 8));
}

static void test_reservation_beats_deadline(void) {
  agc_value ch = make_channel(2);
  agc_task *a = agc_test_task();
  wait_recv(a, ch, 20);
  agc_timers_settle(&vm);
  send(main_task, ch, 4, 0);
  struct timespec delay = {0, 80000000L};
  while (nanosleep(&delay, &delay) != 0) {}
  assert(agc_timers_run(&vm));
  assert(next_ready() == a);
  settle();
  agc_value args[2] = {ch, agc_int(20)};
  assert(got(now(a, RECV, args), 4));
}

/* A wait reads no clock when it parks (agc_task_park_within, #629). A peer that answers before the clock starts, even
   after the timeout has passed (a long turn of the peer), hands over its value and the timer is dropped unfired. A
   wait still parked at the end of the next turn starts its clock there and fires at the deadline, the first moment
   the clock reaches it; the retry then times out without parking again. */
static void test_clock_starts_late(void) {
  agc_value ch = make_channel(1);
  agc_task *a = agc_test_task();
  wait_recv(a, ch, 20);
  assert(a->timer.pending && a->timer.deadline == 20);
  struct timespec delay = {0, 40000000L};
  while (nanosleep(&delay, &delay) != 0) {}
  send(main_task, ch, 5, 0);
  assert(!agc_timers_run(&vm));
  assert(!a->timer.heap && !a->timer.pending && next_ready() == a);
  settle();
  agc_value args[2] = {ch, agc_int(20)};
  assert(got(now(a, RECV, args), 5));
  wait_recv(a, ch, 20);
  assert(!agc_timers_run(&vm) && !a->timer.pending && a->timer.heap == &vm.timers);
  uint64_t deadline = a->timer.deadline;
  while (agc_clock_ms() < deadline) {
    struct timespec tick = {0, 2000000L};
    while (nanosleep(&tick, &tick) != 0) {}
  }
  assert(agc_timers_run(&vm) && next_ready() == a);
  assert(agc_clock_ms() >= deadline);
  settle();
  assert(failed(now(a, RECV, args), "channel: timed out"));
  assert(!a->channel.channel && !a->timer.heap);
}

/* A task cancelled while its wait is pending leaves the slot empty: nothing starts or fires for it later. */
static void test_cancel_pending_wait(void) {
  agc_value ch = make_channel(1);
  agc_task *a = agc_test_task();
  uint64_t armed = atomic_load(&vm.rt->timers_armed);
  wait_recv(a, ch, 5000);
  assert(a->timer.pending && atomic_load(&vm.rt->timers_armed) == armed + 1);
  agc_task_cancel(&vm, a);
  assert(!a->timer.heap && !a->timer.pending && !atomic_load(&vm.timers.pending));
  assert(atomic_load(&vm.rt->timers_armed) == armed);
  agc_timers_settle(&vm);
  (void)agc_timers_run(&vm);
  assert(!a->timer.heap && !ready_head());
}

static agc_value address_of(agc_value ch) {
  agc_value args[1] = {ch};
  return now(main_task, ADDRESS, args);
}

static agc_value send_to(agc_task *t, agc_value address, int64_t value, int64_t timeout) {
  agc_value args[3] = {address, agc_int(value), agc_int(timeout)};
  return now(t, ADDRESS_SEND, args);
}

static void send_from_other_run(agc_value address) {
  agc_runtime *mine = vm.rt;
  agc_runtime other = *mine;
  vm.rt = &other;
  if (AGC_CATCH(vm.fail) == 0) {
    (void)send_to(main_task, address, 1, 0);
    assert(!"the send did not fail");
  }
  vm.rt = mine;
  vm.task = main_task;
  assert(strcmp(vm.outcome->code, "RUNTIME-ADDRESS-CONTEXT") == 0);
}

/* A channel keeps its one address, so == is identity, and the numbers count up per run. A send through an address
   waits as Channel.send does, and its retry after the wake finds the channel again. A closed channel still answers
   "channel: closed", and a send from another run stops. */
static void test_address(void) {
  agc_value ch = make_channel(1);
  agc_value a = address_of(ch);
  assert(agc_as_address(&vm, a) == agc_as_address(&vm, address_of(ch)));
  agc_value b = address_of(make_channel(1));
  assert(agc_address_id(&vm, b) == agc_address_id(&vm, a) + 1);
  assert(sent(send_to(main_task, a, 1, 0)));
  assert(failed(send_to(main_task, a, 2, 0), "channel: timed out"));
  agc_task *t = agc_test_task();
  agc_value args[3] = {a, agc_int(2), agc_int(5000)};
  wait(t, ADDRESS_SEND, args);
  assert(got(recv(main_task, ch, 0), 1));
  assert(next_ready() == t);
  settle();
  assert(sent(now(t, ADDRESS_SEND, args)));
  assert(got(recv(main_task, ch, 0), 2));
  close_channel(ch);
  assert(failed(send_to(main_task, a, 3, 0), "channel: closed"));
  send_from_other_run(b);
}

static void watch_fail(agc_value addr, agc_value reply, const char *code) {
  if (AGC_CATCH(vm.fail) == 0) {
    agc_value args[4] = {addr, agc_int(1), agc_int(5000), reply};
    (void)now(main_task, WATCH, args);
    assert(!"ActorInbox.send did not fail");
  }
  vm.task = main_task;
  assert(strcmp(vm.outcome->code, code) == 0);
}

static void test_actor_inbox_watch(void) {
  agc_value inbox = make_channel(4);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, inbox));
  agc_value addr = address_of(inbox);
  agc_value reply = make_channel(1);
  watch_fail(agc_int(1), reply, "RUNTIME-INTERNAL");
  watch_fail(addr, agc_int(1), "RUNTIME-INTERNAL");
  agc_runtime *mine = vm.rt;
  agc_runtime other = *mine;
  vm.rt = &other;
  watch_fail(addr, reply, "RUNTIME-ADDRESS-CONTEXT");
  vm.rt = mine;

  /* Watching itself, watching twice, or watching a closed channel does not crash or corrupt. */
  agc_value self_args[4] = {addr, agc_int(1), agc_int(0), inbox};
  assert(sent(now(main_task, WATCH, self_args)));
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) == 0);
  agc_value args[4] = {addr, agc_int(2), agc_int(0), reply};
  assert(sent(now(main_task, WATCH, args)));
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) == 1);
  assert(sent(now(main_task, WATCH, args)));
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) == 1);
  close_channel(reply);
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) == 0);
  agc_value closed_reply = make_channel(1);
  close_channel(closed_reply);
  agc_value closed_args[4] = {addr, agc_int(3), agc_int(0), closed_reply};
  assert(sent(now(main_task, WATCH, closed_args)));
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) == 0);
  close_channel(inbox);
  assert(failed(now(main_task, WATCH, args), "channel: closed"));

  /* (a) Parked send that times out leaves no watch and reply stays open when actor ends. */
  agc_value ib_to = make_channel(1);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, ib_to));
  agc_value addr_to = address_of(ib_to);
  assert(sent(send_to(main_task, addr_to, 1, 0)));
  agc_task *t_to = agc_test_task();
  agc_value r_to = make_channel(1);
  agc_value args_to[4] = {addr_to, agc_int(2), agc_int(5000), r_to};
  wait(t_to, WATCH, args_to);
  agc_task_wake(&vm, t_to, "timer");
  assert(next_ready() == t_to);
  settle();
  assert(failed(now(t_to, WATCH, args_to), "channel: timed out"));
  assert(agc_channel_watch_count(agc_as_channel(&vm, ib_to)) == 0);
  agc_channel_close_watched(&vm, agc_as_channel(&vm, ib_to));
  assert(!closed(r_to));

  /* (a) Parked send whose inbox closes before resume leaves no watch and reply stays open. */
  agc_value ib_cl = make_channel(1);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, ib_cl));
  agc_value addr_cl = address_of(ib_cl);
  assert(sent(send_to(main_task, addr_cl, 1, 0)));
  agc_task *t_cl = agc_test_task();
  agc_value r_cl = make_channel(1);
  agc_value args_cl[4] = {addr_cl, agc_int(2), agc_int(5000), r_cl};
  wait(t_cl, WATCH, args_cl);
  close_channel(ib_cl);
  assert(next_ready() == t_cl);
  settle();
  assert(failed(now(t_cl, WATCH, args_cl), "channel: closed"));
  assert(agc_channel_watch_count(agc_as_channel(&vm, ib_cl)) == 0);
  agc_channel_close_watched(&vm, agc_as_channel(&vm, ib_cl));
  assert(!closed(r_cl));

  /* (b) Actor takes a message and ends while sender is parked: resume succeeds and closes reply with actor: gone. */
  agc_value ib_gap = make_channel(1);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, ib_gap));
  agc_value addr_gap = address_of(ib_gap);
  assert(sent(send_to(main_task, addr_gap, 1, 0)));
  agc_task *t_gap = agc_test_task();
  agc_value r_gap = make_channel(1);
  agc_value args_gap[4] = {addr_gap, agc_int(2), agc_int(5000), r_gap};
  wait(t_gap, WATCH, args_gap);
  assert(got(recv(main_task, ib_gap, 0), 1));
  assert(next_ready() == t_gap);
  settle();
  agc_channel_close_watched(&vm, agc_as_channel(&vm, ib_gap));
  assert(sent(now(t_gap, WATCH, args_gap)));
  assert(closed(r_gap));
  assert(failed(recv(main_task, r_gap, 0), "actor: gone"));

  /* (d) Refused wait inside a native callback leaves no watch. */
  agc_value ib_cb = make_channel(1);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, ib_cb));
  agc_value addr_cb = address_of(ib_cb);
  assert(sent(send_to(main_task, addr_cb, 1, 0)));
  agc_value r_cb = make_channel(1);
  main_task->callbacks = 1;
  watch_fail(addr_cb, r_cb, "RUNTIME-NATIVE-CALLBACK");
  main_task->callbacks = 0;
  assert(agc_channel_watch_count(agc_as_channel(&vm, ib_cb)) == 0);
  agc_channel_close_watched(&vm, agc_as_channel(&vm, ib_cb));
  assert(!closed(r_cb));
}

static void test_reply_to_signal_channel(void) {
  vm.rt->signal_found = true;
  vm.rt->signal_variants[AGC_SIGNAL_WINCH] = 1;
  agc_value winch = agc_enum_value(agc_new_enum(1, 0));
  agc_value signals = agc_list_value(agc_list_from_array(&winch, 1));
  const agc_result *r = agc_as_result(&vm, agc_test_call_row(&vm, "System.subscribe", 1, &signals));
  assert(r->ok);
  agc_value args[2] = {r->value, agc_int(42)};
  assert(!agc_as_bool(&vm, now(main_task, REPLY, args)));
  assert(!closed(args[0]) && empty(args[0]));
  close_channel(args[0]);
}

/* ActorInbox.reply accepts the value and closes the channel under one lock, so actor end never stamps actor: gone
   after a reply: covered for both an unparked caller and an already-parked receiver. */
static void test_actor_inbox_reply(void) {
  /* Unparked caller. */
  agc_value inbox = make_channel(4);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, inbox));
  agc_value addr = address_of(inbox);
  agc_value reply = make_channel(1);
  agc_value send_args[4] = {addr, agc_int(1), agc_int(0), reply};
  assert(sent(now(main_task, WATCH, send_args)));
  agc_value reply_args[2] = {reply, agc_int(42)};
  assert(agc_as_bool(&vm, now(main_task, REPLY, reply_args)));
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) == 0);
  assert(closed(reply));
  assert(!agc_as_bool(&vm, now(main_task, REPLY, reply_args)));
  agc_channel_close_watched(&vm, agc_as_channel(&vm, inbox));
  assert(got(recv(main_task, reply, 0), 42));
  assert(failed(recv(main_task, reply, 0), "channel: closed"));

  /* Parked receiver. */
  agc_value inbox2 = make_channel(4);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, inbox2));
  agc_value addr2 = address_of(inbox2);
  agc_value reply2 = make_channel(1);
  agc_value send_args2[4] = {addr2, agc_int(2), agc_int(0), reply2};
  assert(sent(now(main_task, WATCH, send_args2)));
  agc_task *receiver = agc_test_task();
  agc_value recv_args[2] = {reply2, agc_int(5000)};
  wait(receiver, RECV, recv_args);
  agc_value reply_args2[2] = {reply2, agc_int(99)};
  assert(agc_as_bool(&vm, now(main_task, REPLY, reply_args2)));
  assert(next_ready() == receiver);
  settle();
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox2)) == 0);
  assert(closed(reply2));
  agc_channel_close_watched(&vm, agc_as_channel(&vm, inbox2));
  assert(got(now(receiver, RECV, recv_args), 99));
  assert(failed(recv(main_task, reply2, 0), "channel: closed"));
}

#ifndef AGC_NO_GC
/* The address of a channel that nothing else reaches; called through volatile pointers so the compiler cannot inline
   them and leave the channel in this frame. */
static agc_value lost_address(void) { return address_of(make_channel(1)); }

static void scrub_stack(void) {
  volatile char big[65536];
  for (size_t k = 0; k < sizeof big; k++) big[k] = 0;
}

static agc_value (*volatile lost_address_fn)(void) = lost_address;
static void (*volatile scrub_stack_fn)(void) = scrub_stack;

/* The catch buffer of the last failure lives in the static vm and may still hold a pointer in a saved register. */
static void assert_some_address_gone(agc_value *addrs, int count, int msg) {
  memset(&vm.fail, 0, sizeof vm.fail);
  for (int round = 0; round < 5; round++) agc_gc_collect();
  int gone = 0;
  for (int k = 0; k < count; k++) {
    agc_value r = send_to(main_task, addrs[k], msg, 0);
    if (!sent(r)) {
      assert(failed(r, "address: gone"));
      gone++;
    }
  }
  assert(gone > 0);
}

/* Once the collector frees the channel, a send through its address is "address: gone": the address does not keep the
   channel alive. The deterministic form of the case, which a program cannot pin (when a collection runs). The scan is
   conservative, so a stray word on some ABI may keep one channel alive: of several lost channels, at least one must
   go, and each one still alive must still take the send. */
static void test_address_gone(void) {
  enum { LOST = 8 };
  agc_value lost[LOST];
  for (int k = 0; k < LOST; k++) {
    lost[k] = lost_address_fn();
    scrub_stack_fn();
  }
  assert_some_address_gone(lost, LOST, 1);
}

static void clear_values(agc_value *values, int count) {
  for (int k = 0; k < count; k++) values[k] = agc_void();
}

static void (*volatile clear_values_fn)(agc_value *, int) = clear_values;

static void register_watch(agc_value addr, int msg, agc_value reply) {
  agc_value args[4] = {addr, agc_int(msg), agc_int(0), reply};
  assert(sent(now(main_task, WATCH, args)));
}

static void (*volatile register_watch_fn)(agc_value, int, agc_value) = register_watch;

/* (c) watch_scan drops entries whose reply channel was collected. Keep all COUNT replies rooted until the
   initial count is asserted, then drop the roots before collecting. */
static void test_watch_scan_reclaims(void) {
  enum { COUNT = 10, CAP = 20 };
  agc_value inbox = make_channel(CAP);
  agc_channel_mark_actor(&vm, agc_as_channel(&vm, inbox));
  agc_value addr = address_of(inbox);
  agc_value ephemeral[COUNT];
  for (int k = 0; k < COUNT; k++) {
    ephemeral[k] = make_channel(1);
    register_watch_fn(addr, 1, ephemeral[k]);
  }
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) == COUNT);
  clear_values_fn(ephemeral, COUNT);
  scrub_stack_fn();
  memset(&vm.fail, 0, sizeof vm.fail);
  for (int round = 0; round < 5; round++) agc_gc_collect();
  for (int k = 0; k < COUNT; k++) assert(got(recv(main_task, inbox, 0), 1));
  agc_value live[COUNT];
  for (int k = 0; k < COUNT; k++) {
    live[k] = make_channel(1);
    register_watch_fn(addr, 2, live[k]);
  }
  assert(agc_channel_watch_count(agc_as_channel(&vm, inbox)) < CAP);
}

static agc_value plain_request_address(agc_value reply) {
  agc_value ch = make_channel(4);
  agc_value addr = address_of(ch);
  agc_value args[4] = {addr, agc_int(1), agc_int(0), reply};
  assert(sent(now(main_task, WATCH, args)));
  return addr;
}

static agc_value (*volatile plain_request_fn)(agc_value) = plain_request_address;

/* A request sent to an ordinary (non-actor) channel does not keep that channel alive. */
static void test_plain_channel_not_kept_alive(void) {
  enum { LOST = 8 };
  agc_value addrs[LOST];
  agc_value replies[LOST];
  for (int k = 0; k < LOST; k++) {
    replies[k] = make_channel(1);
    addrs[k] = plain_request_fn(replies[k]);
    scrub_stack_fn();
  }
  assert_some_address_gone(addrs, LOST, 2);
}
#endif

static void all(void) {
  test_ring();
  test_unbounded();
  test_received_bytes();
  test_receiver_order();
  test_sender_order();
  test_cancelled_receiver();
  test_cancelled_task_takes_no_value();
  test_value_back_to_buffer();
  test_values_back_in_send_order(false);
  test_values_back_in_send_order(true);
  test_value_back_to_full_buffer();
  test_values_back_into_wrapped_ring();
  test_sender_waits_while_over_capacity();
  test_offer_past_capacity();
  test_reserved_sender_to_receiver();
  test_cancelled_sender();
  test_cancelled_sender_frees_slot();
  test_close_with_reserved_value();
  test_closed_with_buffered_values();
  test_close_cancels_reserved_value();
  test_close_with_reserved_slot();
  test_close_wakes_receivers();
  test_close_with_reason();
  test_timeout_before_reservation();
  test_reservation_beats_deadline();
  test_clock_starts_late();
  test_cancel_pending_wait();
  test_address();
  test_actor_inbox_watch();
  test_actor_inbox_reply();
  test_reply_to_signal_channel();
#ifndef AGC_NO_GC
  test_address_gone();
  test_watch_scan_reclaims();
  test_plain_channel_not_kept_alive();
#endif
}

int main(void) {
  agc_test_deadline(300);
  agc_init();
  agc_io_init();
  agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
  agc_io_watch_stop(&vm, 0);
  main_task = vm.task;
  static const char *names[COUNT] = {"Channel.new",     "Channel.new",       "Channel.send",   "Channel.recv",
                                     "Channel.close",   "Channel.close",     "Channel.closed?", "Channel.empty?",
                                     "Channel.address", "Address.send",      "ActorInbox.send", "ActorInbox.reply"};
  static const uint32_t arities[COUNT] = {1, 0, 3, 2, 1, 2, 1, 1, 1, 3, 4, 2};
  for (int k = 0; k < COUNT; k++) {
    calls[k] = agc_find_builtin((const uint8_t *)names[k], strlen(names[k]), arities[k]);
    assert(calls[k]);
  }
  all();
  /* Again with every lock on, under rt->sync as a close or a cancel holds it: a mutator without its lock aborts. */
  agc_share(&vm);
  agc_sync_take(&vm);
  all();
  agc_sync_drop(&vm);
  assert(agc_io_close(&vm));
  puts("channel tests passed");
  return 0;
}
#else
int main(void) {
  puts("channel tests passed");
  return 0;
}
#endif
