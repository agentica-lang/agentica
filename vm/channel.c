/*
 * The Channel builtins: a GC ring of values, with FIFOs of the receivers and
 * senders that wait for it. A call that must wait parks its task on the
 * scheduler. Also the signal channels of System.subscribe and their delivery.
 * Core layer. Design: docs/vm/10-io-scheduler.md §10.2.2 (Channel waits, Stop
 * signals); the locks: docs/vm/16-architecture.md §16.9.
 */
#include "core.h"

#define FIRST_SLOTS 8
/* The capacity of Channel.new with no capacity: no count reaches it, so a send never waits. */
#define UNBOUNDED SIZE_MAX

_Static_assert(AGC_CHANNEL_LOCKS == 64, "lock_of keeps 6 bits");

/* How a send or a receive ended while it held the channel's lock; the caller builds the value, parks or refuses after
   it drops the lock, so nothing raises under it. */
typedef enum { DONE, CLOSED, TIMED_OUT, READ_ONLY, WAIT, REFUSED, CANCELLED } status;

typedef struct {
  agc_value value;
  uint64_t seq;
} entry;

typedef enum { ACTOR_NONE, ACTOR_RUNNING, ACTOR_ENDED } actor_state;

typedef struct agc_watch agc_watch;

/* A watched reply channel on an actor's inbox (ActorInbox.send): weak so an unawaited caller that ends does not keep
   its reply channel alive, and doubly linked so shut() unlinks it in O(1). All fields stay under rt->sync. */
struct agc_watch {
  agc_weak *reply;
  agc_channel *inbox;
  agc_watch *prev, *next;
};

/* An Address[M] (channel.address): the number it prints, the run that made it, and its channel, held weakly so that an
   address in a table or a message does not keep a dead actor's inbox and the values in it alive. Never written after
   it is made, so any scheduler reads it without a lock. */
typedef struct {
  uint64_t id;
  const agc_runtime *rt;
  agc_weak *channel;
} address;

/* Under the channel's lock (lock_of): the ring, the counts, the reservations, the flags, both FIFOs and the `channel`
   wait of each task queued on them. `state`, `address`, `signals` and `signal_next` stay under rt->sync, and
   `read_only` never changes. A path that holds rt->sync takes the channel's lock after it; no path holds two channel
   locks, and nothing takes rt->sync or a timer heap's lock under one. */
struct agc_channel {
  entry *ring;
  size_t slots, head, count, capacity;
  size_t reserved_values, reserved_slots;
  uint64_t sent;
  bool closed, read_only;
  /* The Error of Channel.close(channel, error), void for a plain close: what senders and, once the values are taken,
     receivers get in place of the closed error. Set once, with `closed`. */
  agc_value reason;
  agc_resource *state;
  agc_task *receivers, *receivers_tail, *senders, *senders_tail;
  /* The channel's one address, made by its first channel.address; NULL before. */
  const address *address;
  /* A signal channel (System.subscribe): the AGC_SIGNAL_* bits it wants, 0 for a plain channel, and the next one of
     rt->signal_channels. Cleared by the close, so a closed channel is on no list. Under rt->sync. */
  unsigned signals;
  agc_channel *signal_next;
  /* Reply channels registered with this inbox (watches, scan), whether this channel is an actor's inbox and if its
     actor ended (actor), and this reply channel's own entry (watch), all under rt->sync. */
  agc_watch *watches, *watch_scan, *watch;
  actor_state actor;
};

static agc_value ok_void(void) { return agc_result_value(true, agc_void()); }

/* A send through an address whose channel the collector has freed: no task can reach that channel any more. */
static agc_value gone_error(agc_vm *vm) { return agc_error(vm, AGC_KIND_CHANNEL_GONE, "address: gone"); }

/* std/http matches on this text (CHANNEL_CLOSED in stdlib/http.agc). */
static agc_value closed_error(agc_vm *vm) { return agc_error(vm, AGC_KIND_CHANNEL_CLOSED, "channel: closed"); }

/* The error of a closed channel: its reason (read under its lock), else the closed error. */
static agc_value closed_result(agc_vm *vm, agc_value reason) {
  return agc_is(reason, AGC_T_VOID) ? closed_error(vm) : agc_result_value(false, reason);
}

static agc_value timed_out_error(agc_vm *vm) { return agc_error(vm, AGC_KIND_CHANNEL_TIMEOUT, "channel: timed out"); }

/* The values of a signal channel come only from the signals it wants. */
static agc_value read_only_error(agc_vm *vm) { return agc_error(vm, AGC_KIND_ARGUMENT, "signal: channel is read only"); }

static agc_lock *lock_of(const agc_vm *vm, const agc_channel *c) {
  return vm->rt->channel_locks[(((uint64_t)(uintptr_t)c >> 4) * UINT64_C(0x9E3779B97F4A7C15)) >> 58];
}

static void lock(agc_vm *vm, const agc_channel *c) {
  if (__builtin_expect(vm->rt->shared, 0)) agc_lock_take_shared(lock_of(vm, c));
}

static void unlock(agc_vm *vm, const agc_channel *c) {
  if (__builtin_expect(vm->rt->shared, 0)) agc_lock_drop_shared(lock_of(vm, c));
}

static void assert_locked(const agc_vm *vm, const agc_channel *c) {
  if (__builtin_expect(vm->rt->shared, 0) && !agc_lock_held(lock_of(vm, c)))
    agc_internal_abort("a channel changed without its lock");
}

/* Doubles the ring, up to the capacity, under the channel's lock: the copy is charged, and the doubling copies a value
   of an unbounded channel about once on average. */
static void grow(agc_vm *vm, agc_channel *c) {
  size_t slots = agc_size_mul(c->slots, 2);
  if (slots > c->capacity && c->slots < c->capacity) slots = c->capacity;
  entry *ring = agc_alloc(agc_size_mul(slots, sizeof(entry)));
  for (size_t k = 0; k < c->count; k++) ring[k] = c->ring[(c->head + k) % c->slots];
  agc_charge(vm, c->count);
  c->ring = ring;
  c->slots = slots;
  c->head = 0;
}

static void push_back(agc_vm *vm, agc_channel *c, agc_value v, uint64_t seq) {
  if (c->count == c->slots) grow(vm, c);
  c->ring[(c->head + c->count++) % c->slots] = (entry){v, seq};
}

static void give_back(agc_vm *vm, agc_channel *c, agc_value v, uint64_t seq) {
  if (c->count == c->slots) grow(vm, c);
  c->head = (c->head + c->slots - 1) % c->slots;
  c->ring[c->head] = (entry){v, seq};
  c->count++;
  for (size_t k = 0; k + 1 < c->count; k++) {
    entry *a = &c->ring[(c->head + k) % c->slots];
    entry *b = &c->ring[(c->head + k + 1) % c->slots];
    if (a->seq < b->seq) break;
    entry swap = *a;
    *a = *b;
    *b = swap;
  }
}

static agc_value pop_front(agc_channel *c) {
  agc_value v = c->ring[c->head].value;
  c->ring[c->head] = (entry){agc_void(), 0};
  c->head = (c->head + 1) % c->slots;
  c->count--;
  return v;
}

static agc_task *pop_live(agc_vm *vm, agc_channel *c, agc_task **head, agc_task **tail) {
  assert_locked(vm, c);
  while (*head) {
    agc_task *t = *head;
    agc_task_remove(head, tail, t);
    if (agc_task_waiting(t)) return t;
  }
  return NULL;
}

/* The waker holds the channel's lock across the wake, so the woken task's retry, which takes it, comes after. */
static void wake_all(agc_vm *vm, agc_task **head, agc_task **tail) {
  agc_task *t = *head;
  *head = *tail = NULL;
  while (t) {
    agc_task *next = t->wait_next;
    t->wait_next = NULL;
    agc_task_wake(vm, t, "channel");
    t = next;
  }
}

static bool reserve_value(agc_vm *vm, agc_channel *c, agc_value v, uint64_t seq) {
  agc_task *t = pop_live(vm, c, &c->receivers, &c->receivers_tail);
  if (!t) return false;
  t->channel.value = v;
  t->channel.seq = seq;
  t->channel.reserved = true;
  agc_task_wake(vm, t, "channel");
  return true;
}

static bool reserve_slot(agc_vm *vm, agc_channel *c) {
  agc_task *t = pop_live(vm, c, &c->senders, &c->senders_tail);
  if (!t) return false;
  t->channel.reserved = true;
  agc_task_wake(vm, t, "channel");
  return true;
}

static void offer_slot(agc_vm *vm, agc_channel *c) {
  if (c->count + c->reserved_slots < c->capacity && reserve_slot(vm, c)) c->reserved_slots++;
}

static bool deliver(agc_vm *vm, agc_channel *c, agc_value v, bool has_slot) {
  uint64_t seq = c->sent;
  if (reserve_value(vm, c, v, seq)) {
    c->reserved_values++;
  } else {
    if (!has_slot && c->count + c->reserved_slots >= c->capacity) return false;
    push_back(vm, c, v, seq);
  }
  c->sent++;
  return true;
}

static agc_value take(agc_vm *vm, agc_channel *c) {
  agc_value v = pop_front(c);
  offer_slot(vm, c);
  return v;
}

static void drained(agc_vm *vm, agc_channel *c) {
  if (c->closed && c->count == 0 && c->reserved_values == 0) wake_all(vm, &c->receivers, &c->receivers_tail);
}

static void leave_queue(agc_vm *vm, agc_channel *c, agc_task *t) {
  assert_locked(vm, c);
  if (t->channel.reserved) return;
  if (t->channel.sending)
    agc_task_remove(&c->senders, &c->senders_tail, t);
  else
    agc_task_remove(&c->receivers, &c->receivers_tail, t);
}

static void stop_waiting(agc_task *t) { t->channel = (agc_channel_wait){0}; }

static bool resumed(const agc_task *t, const agc_channel *c) { return t->channel.channel == c; }

static void check_timeout(agc_vm *vm, int64_t timeout, uint32_t span) {
  if (timeout < 0) agc_fail(vm, "RUNTIME-INVALID-DURATION", AGC_CHANNEL_BAD_TIMEOUT, span);
}

/* With the channel's lock held. A waiter is woken with a reservation, by a close, or by its timer. The first two never
   get here, so a resumed waiter's timer fired: it timed out. */
static status wait(agc_vm *vm, agc_channel *c, agc_task *t, int64_t timeout, bool sending) {
  if (timeout == 0 || resumed(t, c)) {
    stop_waiting(t);
    return TIMED_OUT;
  }
  if (t->callbacks) return REFUSED;
  agc_task_parking(vm);
  t->channel.channel = c;
  t->channel.sending = sending;
  t->channel.reserved = false;
  if (sending)
    agc_task_enqueue(&c->senders, &c->senders_tail, t);
  else
    agc_task_enqueue(&c->receivers, &c->receivers_tail, t);
  return WAIT;
}

/* After the lock is dropped: a wake that comes before the park finds the task PARKING. */
static void park(agc_vm *vm, status s, int64_t timeout) {
  if (s == REFUSED) agc_task_refuse_wait(vm);
  if (s == WAIT) agc_task_park_within(vm, agc_timeout_length(vm, timeout));
}

static agc_value new_channel(size_t capacity) {
  agc_channel *c = agc_alloc(sizeof(agc_channel));
  c->capacity = capacity;
  c->slots = c->capacity < FIRST_SLOTS ? c->capacity : FIRST_SLOTS;
  c->ring = agc_alloc(agc_size_mul(c->slots, sizeof(entry)));
  return agc_channel_value(c);
}

static agc_value builtin_new(agc_vm *vm, agc_value *args, uint32_t span) {
  int64_t capacity = agc_as_int(vm, args[0]);
  if (capacity < 1 || capacity > AGC_MAX_LIST_COUNT)
    agc_fail(vm, "RUNTIME-INVALID-COUNT", "channel capacity must be between 1 and 1048576", span + 1);
  return new_channel((size_t)capacity);
}

/* Channel.new with no capacity: a send never waits, and the ring doubles as values arrive. */
static agc_value builtin_new_unbounded(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)args;
  (void)span;
  return new_channel(UNBOUNDED);
}

static status send_locked(agc_vm *vm, agc_channel *c, agc_value v, int64_t timeout) {
  agc_task *t = vm->task;
  if (c->read_only && !c->closed) return READ_ONLY;
  if (resumed(t, c)) {
    leave_queue(vm, c, t);
    if (!c->closed && t->channel.reserved) {
      stop_waiting(t);
      c->reserved_slots--;
      deliver(vm, c, v, true);
      offer_slot(vm, c);
      return DONE;
    }
  }
  if (c->closed) {
    stop_waiting(t);
    return CLOSED;
  }
  if (deliver(vm, c, v, false)) {
    stop_waiting(t);
    return DONE;
  }
  return wait(vm, c, t, timeout, true);
}

/* The send of Channel.send and Address.send, after the timeout is checked. */
static agc_value send_value(agc_vm *vm, agc_channel *c, agc_value v, int64_t timeout) {
  v = agc_escape(v);
  lock(vm, c);
  status s = send_locked(vm, c, v, timeout);
  agc_value reason = c->reason;
  unlock(vm, c);
  switch (s) {
    case DONE: return ok_void();
    case CLOSED: return closed_result(vm, reason);
    case TIMED_OUT: return timed_out_error(vm);
    case READ_ONLY: return read_only_error(vm);
    case WAIT:
    case REFUSED:
    case CANCELLED: break;
  }
  park(vm, s, timeout);
  return agc_void();
}

static agc_value builtin_send(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_channel *c = agc_as_channel(vm, args[0]);
  int64_t timeout = agc_as_int(vm, args[2]);
  check_timeout(vm, timeout, span + 3);
  return send_value(vm, c, args[1], timeout);
}

/* channel.address: made at the first call and kept, so every address of a channel is one object and == compares
   identity. The row is shared, so two schedulers never make two. */
static agc_value builtin_address(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_sync_assert(vm);
  agc_channel *c = agc_as_channel(vm, args[0]);
  if (!c->address) {
    address *a = agc_alloc(sizeof *a);
    a->id = ++vm->rt->addresses;
    a->rt = vm->rt;
    a->channel = agc_weak_new(c);
    c->address = a;
  }
  return agc_address_value(c->address);
}

/* Address.send: Channel.send on the address's channel while it lives. A parked sender holds its channel
   (agc_task.channel), so the retry after its wake finds it again. */
static agc_value builtin_address_send(agc_vm *vm, agc_value *args, uint32_t span) {
  const address *a = agc_as_address(vm, args[0]);
  if (a->rt != vm->rt) agc_fail(vm, "RUNTIME-ADDRESS-CONTEXT", "the address belongs to another run", span + 1);
  int64_t timeout = agc_as_int(vm, args[2]);
  check_timeout(vm, timeout, span + 3);
  agc_channel *c = agc_weak_get(a->channel);
  if (!c) return gone_error(vm);
  return send_value(vm, c, args[1], timeout);
}

/* The number an address prints with (<Address 1>), counted per run from 1. */
uint64_t agc_address_id(agc_vm *vm, agc_value v) { return ((const address *)agc_as_address(vm, v))->id; }

/* T leaves its wait on C: a value reserved for it goes to the next receiver or back to the front of the channel, and a
   slot reserved for it to the next sender. With the channel's lock held. */
static void leave(agc_vm *vm, agc_channel *c, agc_task *t) {
  const agc_channel_wait w = t->channel;
  leave_queue(vm, c, t);
  stop_waiting(t);
  if (w.reserved && w.sending) {
    if (!c->closed && !reserve_slot(vm, c)) c->reserved_slots--;
  } else if (w.reserved && !reserve_value(vm, c, w.value, w.seq)) {
    give_back(vm, c, w.value, w.seq);
    c->reserved_values--;
  }
}

/* A cancelled task takes nothing (#2170): it leaves the wait it was woken from, and the value stays in the channel. */
static status receive_locked(agc_vm *vm, agc_channel *c, int64_t timeout, agc_value *out) {
  agc_task *t = vm->task;
  bool parked = resumed(t, c);
  if (atomic_load_explicit(&t->cancelled, memory_order_acquire)) {
    if (parked) leave(vm, c, t);
    return CANCELLED;
  }
  if (parked) {
    leave_queue(vm, c, t);
    if (t->channel.reserved) {
      *out = t->channel.value;
      stop_waiting(t);
      c->reserved_values--;
      drained(vm, c);
      return DONE;
    }
  }
  if (c->count > 0) {
    stop_waiting(t);
    *out = take(vm, c);
    return DONE;
  }
  if (c->closed && c->reserved_values == 0) {
    stop_waiting(t);
    return CLOSED;
  }
  return wait(vm, c, t, timeout, false);
}

/* The receive of Channel.recv and of a Lazy over a channel (port.h). A close with a reason is AGC_RECV_FAILED, with
   the reason's failed Result in *out. */
agc_recv_status agc_channel_receive(agc_vm *vm, agc_channel *c, int64_t timeout, agc_value *out) {
  lock(vm, c);
  status s = receive_locked(vm, c, timeout, out);
  agc_value reason = c->reason;
  unlock(vm, c);
  switch (s) {
    case DONE:
      if (agc_is(*out, AGC_T_STRING) || agc_is(*out, AGC_T_BYTES)) agc_young_received(*out);
      return AGC_RECV_VALUE;
    case CLOSED:
      if (agc_is(reason, AGC_T_VOID)) return AGC_RECV_CLOSED;
      *out = agc_result_value(false, reason);
      return AGC_RECV_FAILED;
    case TIMED_OUT: return AGC_RECV_TIMED_OUT;
    case CANCELLED:
      *out = agc_error(vm, AGC_KIND_TASK_CANCELLED, "task: cancelled");
      return AGC_RECV_FAILED;
    default: break;
  }
  park(vm, s, timeout);
  return AGC_RECV_WAIT;
}

static agc_value builtin_recv(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_channel *c = agc_as_channel(vm, args[0]);
  int64_t timeout = agc_as_int(vm, args[1]);
  check_timeout(vm, timeout, span + 2);
  agc_value v = agc_void();
  switch (agc_channel_receive(vm, c, timeout, &v)) {
    case AGC_RECV_VALUE: return agc_result_value(true, v);
    case AGC_RECV_CLOSED: return closed_error(vm);
    case AGC_RECV_FAILED: return v;
    case AGC_RECV_TIMED_OUT: return timed_out_error(vm);
    case AGC_RECV_WAIT: break;
  }
  return agc_void();
}

/* The subscribed signals of the run: the union of the masks of its signal channels. */
static unsigned subscribed(const agc_vm *vm) {
  unsigned mask = 0;
  for (const agc_channel *c = vm->rt->signal_channels; c; c = c->signal_next) mask |= c->signals;
  return mask;
}

/* The end of a subscription: off the list, then the process mask without it, so a signal that only this channel
   wanted takes the stop path again. */
static void unsubscribe(agc_vm *vm, agc_channel *c) {
  agc_channel **at = &vm->rt->signal_channels;
  while (*at && *at != c) at = &(*at)->signal_next;
  if (*at) *at = c->signal_next;
  c->signal_next = NULL;
  c->signals = 0;
  agc_io_signals_set(vm, subscribed(vm));
}

static void unlink_watch(agc_channel *inbox, agc_watch *w) {
  if (!inbox) return;
  if (inbox->watch_scan == w) inbox->watch_scan = w->next;
  if (w->prev)
    w->prev->next = w->next;
  else
    inbox->watches = w->next;
  if (w->next) w->next->prev = w->prev;
  w->inbox = NULL;
  w->prev = NULL;
  w->next = NULL;
}

static void shut_locked(agc_vm *vm, agc_channel *c, agc_value reason, agc_watch **w_out) {
  c->closed = true;
  c->reason = reason;
  c->reserved_slots = 0;
  *w_out = c->watch;
  c->watch = NULL;
  wake_all(vm, &c->senders, &c->senders_tail);
  drained(vm, c);
}

static void shut_finish(agc_vm *vm, agc_channel *c, agc_watch *w) {
  if (w) {
    agc_weak_clear(w->reply);
    unlink_watch(w->inbox, w);
  }
  if (c->signals) unsubscribe(vm, c);
  if (c->state) {
    agc_unregister(vm, c->state);
    c->state = NULL;
  }
}

/* With rt->sync held, as the registry entry and the signal list need. REASON is an Error, or void for a plain close;
   a second close keeps the first one's. */
static void shut(agc_vm *vm, agc_channel *c, agc_value reason) {
  reason = agc_escape(reason);
  agc_sync_assert(vm);
  agc_watch *w = NULL;
  lock(vm, c);
  bool was_closed = c->closed;
  if (!was_closed) shut_locked(vm, c, reason, &w);
  unlock(vm, c);
  if (!was_closed) shut_finish(vm, c, w);
}

static void close_owned(agc_vm *vm, agc_resource *r, agc_task *ender) {
  (void)ender;
  shut(vm, agc_as_channel(vm, r->context), agc_void());
}

static agc_value builtin_close(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  shut(vm, agc_as_channel(vm, args[0]), agc_void());
  return agc_void();
}

/* Channel.close(channel, error): the reason must be the program's Error record, which a hostile file may not pass. */
static agc_value builtin_close_reason(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_channel *c = agc_as_channel(vm, args[0]);
  if (!agc_is_error(vm, args[1])) agc_wrong_tag(vm);
  shut(vm, c, args[1]);
  return agc_void();
}

/* The close flag, as Ruby's Queue#closed?, whatever is still buffered: a producer reads it between sends to learn
   that the reader has gone before its next send fails. */
static agc_value builtin_closed(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_channel *c = agc_as_channel(vm, args[0]);
  lock(vm, c);
  bool closed = c->closed;
  unlock(vm, c);
  return agc_bool(closed);
}

/* No value is left to receive: none in the ring and none handed to a woken receiver that has not taken it yet (it may
   leave and give the value back, agc_channel_leave). Once a channel is closed no value arrives and this count only
   falls, so `closed?` then `empty?`, in that order, is the closed-and-drained state, and it stays true. */
static agc_value builtin_empty(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  const agc_channel *c = agc_as_channel(vm, args[0]);
  lock(vm, c);
  bool empty = c->count == 0 && c->reserved_values == 0;
  unlock(vm, c);
  return agc_bool(empty);
}

agc_resource *agc_channel_claim(agc_vm *vm, agc_channel *c) {
  if (c->closed) return NULL;
  if (!c->state) {
    c->state = agc_register(vm, NULL, NULL);
    c->state->close = close_owned;
    c->state->context = agc_channel_value(c);
  }
  return !c->state->owner || c->state->owner == vm->task ? c->state : NULL;
}

/* A send that never waits, for the notice of a monitor (vm/task.c): the value goes to a waiting receiver, else into the
   ring, past the capacity when the channel is full, so an open channel never loses a notice. Senders still wait until
   the count is below the capacity, so the ring holds at most one value more than the capacity per monitor of the
   channel. False, and nothing sent, when the channel is closed or a signal channel (System.subscribe). */
bool agc_channel_offer(agc_vm *vm, agc_channel *c, agc_value v) {
  v = agc_escape(v);
  lock(vm, c);
  bool sent = !c->closed && !c->read_only && deliver(vm, c, v, true);
  unlock(vm, c);
  return sent;
}

/* The variant ids of System.Signal, by AGC_SIGNAL_* index, found by name the first time (under rt->sync, as every
   signal row is shared): a forged program without the enum fails here with RUNTIME-INTERNAL. */
static const uint32_t *signal_variants(agc_vm *vm) {
  static const char *const names[AGC_SIGNAL_COUNT] = {"Term", "Int", "Hup", "Usr1", "Usr2", "Winch", "Quit", "Kill"};
  agc_runtime *rt = vm->rt;
  if (!rt->signal_found) {
    for (unsigned k = 0; k < AGC_SIGNAL_COUNT; k++)
      rt->signal_variants[k] = agc_builtin_variant(vm, "System.Signal", names[k], 0);
    rt->signal_found = true;
  }
  return rt->signal_variants;
}

/* The AGC_SIGNAL_* index of a System.Signal value. */
static unsigned signal_index(agc_vm *vm, agc_value v) {
  const uint32_t *ids = signal_variants(vm);
  uint32_t variant = agc_as_enum(vm, v)->variant;
  for (unsigned k = 0; k < AGC_SIGNAL_COUNT; k++)
    if (ids[k] == variant) return k;
  agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: not a System.Signal value", 0);
}

int agc_signal_number_of(agc_vm *vm, agc_value signal) { return agc_io_signal_number(signal_index(vm, signal)); }

/* System.subscribe(signals): a new channel that receives each listed signal, owned by the calling task like a handle,
   so its end (any end) or Channel.close ends the subscription. Its capacity is the number of signals, one pending
   value each (agc_signals_deliver). Quit (the VM's force stop) and Kill cannot be caught. */
static agc_value builtin_subscribe(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_list *list = agc_as_list(vm, args[0]);
  size_t n = agc_list_len(list);
  agc_charge(vm, n);
  unsigned mask = 0;
  for (size_t k = 0; k < n; k++) {
    unsigned index = signal_index(vm, agc_list_get(list, k));
    if (index >= AGC_SIGNAL_DELIVERED)
      agc_fail(vm, "RUNTIME-INVALID-SIGNAL", "System.Signal.Quit and System.Signal.Kill cannot be subscribed to",
               span + 1);
    mask |= 1u << index;
  }
  if (!mask) return agc_error(vm, AGC_KIND_ARGUMENT, "signal: no signals");
  if (mask & ~agc_io_signals_supported())
    return agc_error(vm, AGC_KIND_SYSTEM_SIGNAL, "signal: not supported on this system");
  /* A signal ignored at start stays ignored; the call fails only when nothing is left to subscribe to (#1533). */
  mask &= ~agc_io_signals_ignored();
  if (!mask) return agc_error(vm, AGC_KIND_SYSTEM_SIGNAL, "signal: ignored when the program started");
  size_t capacity = 0;
  for (unsigned k = 0; k < AGC_SIGNAL_DELIVERED; k++) capacity += (mask >> k) & 1u;
  agc_channel *c = agc_alloc(sizeof(agc_channel));
  c->capacity = c->slots = capacity;
  c->ring = agc_alloc(agc_size_mul(c->slots, sizeof(entry)));
  c->signals = mask;
  c->read_only = true;
  agc_own(vm, agc_channel_claim(vm, c), close_owned);
  c->signal_next = vm->rt->signal_channels;
  vm->rt->signal_channels = c;
  agc_io_signals_set(vm, subscribed(vm));
  return agc_result_value(true, agc_channel_value(c));
}

/* System.signal_number(signal): the OS number, so 128 + it is the exit code of a process that the signal ended. */
static agc_value builtin_signal_number(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int(agc_signal_number_of(vm, args[0]));
}

/* Whether a value of the signal VARIANT waits in the ring: a signal is queued only when it has no pending value, so a
   burst gives one value per signal and the ring never fills. */
static bool queued(agc_vm *vm, const agc_channel *c, uint32_t variant) {
  for (size_t k = 0; k < c->count; k++)
    if (agc_as_enum(vm, c->ring[(c->head + k) % c->slots].value)->variant == variant) return true;
  return false;
}

/* Between turns (check_stop in vm/task.c): each signal the handler recorded goes to every channel that wants it, as
   one value at most, without waiting. A signal that no channel wants any more (its last subscription ended after the
   handler saw it) takes the stop path instead. */
bool agc_signals_deliver(agc_vm *vm) {
  unsigned pending = agc_io_signals_take();
  if (!pending) return false;
  bool delivered = false;
  agc_runtime *rt = vm->rt;
  agc_sync_take(vm);
  for (unsigned k = 0; k < AGC_SIGNAL_DELIVERED; k++) {
    if (!(pending & (1u << k))) continue;
    bool wanted = false;
    for (agc_channel *c = rt->signal_channels; c; c = c->signal_next) {
      if (!(c->signals & (1u << k))) continue;
      wanted = true;
      uint32_t variant = rt->signal_variants[k];
      lock(vm, c);
      if (!queued(vm, c, variant))
        delivered |= deliver(vm, c, agc_enum_value(rt->program->variants[variant].shared), false);
      unlock(vm, c);
    }
    if (!wanted) agc_io_signals_stop(k);
  }
  agc_sync_drop(vm);
  return delivered;
}

void agc_channel_leave(agc_vm *vm, agc_task *t) {
  agc_sync_assert(vm);
  agc_channel *c = t->channel.channel;
  lock(vm, c);
  leave(vm, c, t);
  unlock(vm, c);
}

/* ActorInbox.send(address, message, timeout_ms, reply): send `message` first, then register `reply` on an actor inbox
   only when the send succeeds (so parked timeouts, closes, and refused native callbacks leave no watch, and plain
   channels are not kept alive). If the actor ended while the sender was parked, close `reply` at once with actor: gone.
   Advances `watch_scan` by two entries to drop GC'd callers. */
static agc_value builtin_inbox_send(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_sync_assert(vm);
  const address *a = agc_as_address(vm, args[0]);
  if (a->rt != vm->rt) agc_fail(vm, "RUNTIME-ADDRESS-CONTEXT", "the address belongs to another run", span + 1);
  int64_t timeout = agc_as_int(vm, args[2]);
  check_timeout(vm, timeout, span + 3);
  agc_channel *reply = agc_as_channel(vm, args[3]);
  agc_channel *inbox = agc_weak_get(a->channel);
  if (!inbox) return gone_error(vm);
  agc_value res = send_value(vm, inbox, args[1], timeout);
  if (vm->task->parking) return agc_void();
  if (!agc_as_result(vm, res)->ok || inbox->actor == ACTOR_NONE) return res;
  if (inbox->actor == ACTOR_ENDED) {
    if (inbox != reply) {
      agc_value gone = agc_escape(agc_as_result(vm, agc_error(vm, AGC_KIND_ACTOR_GONE, "actor: gone"))->value);
      shut(vm, reply, gone);
    }
    return res;
  }
  if (inbox != reply && !reply->closed && reply->watch == NULL) {
    for (int k = 0; k < 2 && inbox->watches; k++) {
      agc_watch *cur = inbox->watch_scan ? inbox->watch_scan : inbox->watches;
      agc_watch *next = cur->next;
      if (!agc_weak_get(cur->reply)) {
        agc_weak_clear(cur->reply);
        unlink_watch(inbox, cur);
      } else {
        inbox->watch_scan = next;
      }
    }
    agc_watch *w = agc_alloc(sizeof *w);
    w->reply = agc_weak_new(reply);
    w->inbox = inbox;
    w->next = inbox->watches;
    if (inbox->watches) inbox->watches->prev = w;
    inbox->watches = w;
    reply->watch = w;
  }
  return res;
}

/* ActorInbox.reply(reply, value): deliver `value` and close `reply` under one lock so actor shutdown never races
   between send and close to stamp an answered request `actor: gone`. Never waits; returns whether `value` was
   accepted. */
static agc_value builtin_inbox_reply(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_sync_assert(vm);
  agc_channel *c = agc_as_channel(vm, args[0]);
  agc_value v = agc_escape(args[1]);
  agc_watch *w = NULL;
  lock(vm, c);
  if (c->closed || c->read_only) {
    unlock(vm, c);
    return agc_bool(false);
  }
  bool accepted = deliver(vm, c, v, false);
  shut_locked(vm, c, agc_void(), &w);
  unlock(vm, c);
  shut_finish(vm, c, w);
  return agc_bool(accepted);
}

void agc_channel_mark_actor(agc_vm *vm, agc_channel *inbox) {
  agc_sync_assert(vm);
  inbox->actor = ACTOR_RUNNING;
}

void agc_channel_close_watched(agc_vm *vm, agc_channel *inbox) {
  agc_sync_assert(vm);
  inbox->actor = ACTOR_ENDED;
  if (!inbox->watches) return;
  agc_value gone = agc_escape(agc_as_result(vm, agc_error(vm, AGC_KIND_ACTOR_GONE, "actor: gone"))->value);
  while (inbox->watches) {
    agc_watch *w = inbox->watches;
    unlink_watch(inbox, w);
    agc_channel *reply = agc_weak_get(w->reply);
    agc_weak_clear(w->reply);
    if (reply) shut(vm, reply, gone);
  }
}

size_t agc_channel_watch_count(const agc_channel *c) {
  size_t n = 0;
  for (const agc_watch *w = c->watches; w; w = w->next) n++;
  return n;
}

const agc_builtin agc_channel_builtins[] = {
  {"Channel.new", 0, builtin_new_unbounded, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Channel.new", 1, builtin_new, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Channel.send", 3, builtin_send, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, true},
  {"Channel.recv", 2, builtin_recv, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, true},
  {"Channel.close", 1, builtin_close, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Channel.close", 2, builtin_close_reason, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Channel.closed?", 1, builtin_closed, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Channel.empty?", 1, builtin_empty, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Channel.address", 1, builtin_address, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Address.send", 3, builtin_address_send, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, true},
  {"System.subscribe", 1, builtin_subscribe, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"System.signal_number", 1, builtin_signal_number, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"ActorInbox.send", 4, builtin_inbox_send, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"ActorInbox.reply", 2, builtin_inbox_reply, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
};

const size_t agc_channel_builtin_count = sizeof agc_channel_builtins / sizeof agc_channel_builtins[0];
