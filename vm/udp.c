/*
 * The UDP builtins (Linux, macOS and Windows): unicast datagrams on a libuv uv_udp_t. Every `udp` belongs to the I/O
 * thread; a builtin parks on a request whose START step runs there, and its done half reads only what that thread
 * copied into the request (the tcp.c pattern, without its direct paths). The socket reads only while a UDP.recvfrom
 * waits, so the receive queue is the system's socket buffer. Service layer. Design: docs/vm/10-io-tls.md §10.3.2.
 */
#include "net.h"
#include "net_os.h"

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

/* Room for any datagram (an IPv4 one carries at most 65507 bytes, an IPv6 one 65527), so none is ever cut. */
#define DATAGRAM_MAX ((size_t)65535)
#define RECEIVE_ROOM (DATAGRAM_MAX + 1)
/* Room for the text of an IPv6 address (INET6_ADDRSTRLEN is 46), its zone ("%" and an interface name) and its NUL. */
#define PEER_TEXT 64
#define REQUEST_OF(ptr, field) ((request *)(void *)((char *)(ptr) - offsetof(request, field)))

typedef enum { REQ_BIND, REQ_SEND, REQ_RECV, REQ_CONNECT } req_kind;

typedef struct udp udp;
typedef struct datagram datagram;
typedef struct request request;

/* A received datagram that no read took: one a cancelled read gives back, kept for the next read. */
struct datagram {
  datagram *next;
  uint8_t *data;
  size_t len;
  char host[PEER_TEXT];
  int64_t port;
};

/* A request is the data of a job. The builtin fills its arguments; its START step (begin_*, on the I/O thread) takes a
   count on the socket and links it; `finish` copies the result into it and readies the job, and from then on the I/O
   thread does not touch it until `drop_request` frees it. libuv owns `dns` while `resolving` and `send` while
   `sending`, so a drop then only marks `dropped`, and the callback frees it (vm/dns.c). */
struct request {
  req_kind kind;
  udp *n;
  agc_io_job *job;
  CC_OWNS char *host;
  int64_t port;
  bool numeric;
  struct sockaddr_storage to;
  uv_getaddrinfo_t dns;
  uv_udp_send_t send;
  uint8_t *data;
  size_t len, max;
  int status;
  bool counted, finished, stopped, resolving, sending, dropped;
  bool closed, found, too_large, went;
  char peer[PEER_TEXT];
};

/* A socket. Every field belongs to the I/O thread; the builtins reach it only through steps posted there. */
struct udp {
  agc_trace trace;
  agc_loop *io;
  /* NULL until a bind succeeds: each address a bind tries gets a fresh handle, since libuv keeps the fd of a failed
     bind. `callbacks` counts the handles not yet closed. */
  uv_udp_t *handle;
  uint64_t id;
  size_t users, callbacks;
  bool closed, reading;
  int family;
  int64_t port;
  /* After UDP.connect: the peer, the one sender whose datagrams a read takes. */
  bool connected;
  char peer[PEER_TEXT];
  int64_t peer_port;
  /* Why the resource let it go: written once, before the one release step is posted. */
  const char *why;
  request *opener, *reader;
  uint8_t *room;
  datagram *kept;
};

static const char socket_closed[] = "network: socket is closed";

static void settle(udp *n) {
  if (n->users || n->callbacks) return;
  while (n->kept) {
    datagram *d = n->kept;
    n->kept = d->next;
    free(d->data);
    free(d);
  }
  free(n->room);
  free(n);
}

static void free_request(CC_FREES request *q) {
  free(q->host);
  free(q->data);
  free(q);
}

/* The request gives its count on the socket back and goes; libuv must hold none of it. I/O thread only. */
static void release_request(CC_FREES request *q) {
  udp *n = q->n;
  bool counted = q->counted;
  free_request(q);
  if (!counted) return;
  n->users--;
  settle(n);
}

static void handle_closed(uv_handle_t *h) {
  udp *n = h->data;
  free(h);
  n->callbacks--;
  settle(n);
}

static void stop_reading(udp *n) {
  if (!n->reading) return;
  n->reading = false;
  (void)uv_udp_recv_stop(n->handle);
}

static void unlink_request(request *q) {
  udp *n = q->n;
  if (n->opener == q) n->opener = NULL;
  if (n->reader == q) {
    n->reader = NULL;
    stop_reading(n);
  }
}

/* The request is over: its result is in it, it leaves its slot, and its job is readied, unless its timer stopped it
   first (the job may be gone then). I/O thread only; once finished the request is the job's. */
static void finish(request *q) {
  if (q->finished || q->stopped) return;
  q->finished = true;
  unlink_request(q);
  q->closed = q->n->closed && !q->went;
  if (q->kind == REQ_BIND && q->status == 0) q->port = q->n->port;
  agc_io_ready(q->job);
}

/* The text and port of a sender's address; false for a family other than IPv4 and IPv6. A scoped IPv6 address (a
   link-local one) keeps its zone as uv_ip6_addr reads it back (the interface's name, on Windows its index), so a send
   back reaches it. */
static bool address_of(const struct sockaddr *a, char *text, int64_t *port) {
  if (a->sa_family == AF_INET) {
    const struct sockaddr_in *v4 = (const struct sockaddr_in *)(const void *)a;
    *port = ntohs(v4->sin_port);
    return uv_ip4_name(v4, text, PEER_TEXT) == 0;
  }
  if (a->sa_family != AF_INET6) return false;
  const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)(const void *)a;
  *port = ntohs(v6->sin6_port);
  if (uv_ip6_name(v6, text, PEER_TEXT)) return false;
  if (!v6->sin6_scope_id) return true;
  char zone[UV_IF_NAMESIZE];
  size_t size = sizeof zone;
  size_t used = strlen(text);
  if (uv_if_indextoiid(v6->sin6_scope_id, zone, &size) == 0)
    snprintf(text + used, PEER_TEXT - used, "%%%s", zone);
  else
    snprintf(text + used, PEER_TEXT - used, "%%%u", (unsigned)v6->sin6_scope_id);
  return true;
}

static void copy_peer(char *to, const char *host) {
  size_t len = strnlen(host, PEER_TEXT - 1);
  memcpy(to, host, len);
  to[len] = '\0';
}

/* The system of a connected socket takes only its peer's datagrams, but one may have come before the connect. */
static bool from_peer(const udp *n, const char *host, int64_t port) {
  return !n->connected || (port == n->peer_port && strcmp(host, n->peer) == 0);
}

/* A datagram of LEN bytes from DATA for the waiting read Q: copied, or only its length when it is over the read's
   max_bytes (the read fails, and the datagram is gone, as a cut one would be). */
static void deliver(request *q, const uint8_t *data, size_t len, const char *host, int64_t port) {
  q->len = len;
  q->too_large = len > q->max;
  if (!q->too_large && len) {
    q->data = malloc(len);
    if (!q->data) agc_out_of_memory();
    memcpy(q->data, data, len);
  }
  copy_peer(q->peer, host);
  q->port = port;
  finish(q);
}

static void keep(udp *n, const uint8_t *data, size_t len, const char *host, int64_t port, bool front) {
  datagram *d = calloc(1, sizeof *d);
  if (!d) agc_out_of_memory();
  if (len) {
    d->data = malloc(len);
    if (!d->data) agc_out_of_memory();
    memcpy(d->data, data, len);
  }
  d->len = len;
  copy_peer(d->host, host);
  d->port = port;
  datagram **at = &n->kept;
  while (!front && *at) at = &(*at)->next;
  d->next = *at;
  *at = d;
}

static void room_for(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
  (void)suggested;
  udp *n = h->data;
  if (!n->room) n->room = malloc(RECEIVE_ROOM);
  if (!n->room) agc_out_of_memory();
  *buf = uv_buf_init((char *)n->room, (unsigned int)RECEIVE_ROOM);
}

/* One datagram, or a receive error, for the waiting read; reading stops with it (finish), so the next datagrams stay
   in the system's buffer. libuv also calls with 0 bytes and no address when the socket has nothing more: that is not
   an empty datagram. UV_UDP_PARTIAL cannot come with a buffer of RECEIVE_ROOM bytes; if it does, the datagram counts as
   over any max_bytes. libuv reads a few datagrams in one go before it sees the stop, so one may come after the read
   that stopped it: it is kept for the next read. */
static void received(uv_udp_t *h, ssize_t got, const uv_buf_t *buf, const struct sockaddr *from, unsigned flags) {
  udp *n = h->data;
  request *q = n->reader;
  if (got == 0 && !from) return;
  if (got < 0) {
    if (!q) return;
    q->status = (int)got;
    finish(q);
    return;
  }
  char host[PEER_TEXT] = "";
  int64_t port = 0;
  if (from && !address_of(from, host, &port)) return;
  if (!from_peer(n, host, port)) return;
  size_t len = flags & UV_UDP_PARTIAL ? RECEIVE_ROOM : (size_t)got;
  if (!q) {
    keep(n, (const uint8_t *)buf->base, len, host, port, false);
    stop_reading(n);
    return;
  }
  deliver(q, (const uint8_t *)buf->base, len, host, port);
}

/* The bound port, and false when the system cannot say. */
static bool read_port(udp *n) {
  struct sockaddr_storage address;
  int len = sizeof address;
  if (uv_udp_getsockname(n->handle, (struct sockaddr *)&address, &len)) return false;
  char text[PEER_TEXT];
  n->family = address.ss_family;
  return address_of((const struct sockaddr *)&address, text, &n->port);
}

/* Binds a fresh handle to ADDRESS, and closes it when that fails. An IPv6 socket takes IPv6 only, so a socket has one
   family on every system. */
static int bind_to(udp *n, const struct sockaddr *address) {
  uv_udp_t *h = malloc(sizeof *h);
  if (!h) agc_out_of_memory();
  int rc = uv_udp_init(agc_loop_uv(n->io), h);
  if (rc) {
    free(h);
    return rc;
  }
  h->data = n;
  n->callbacks++;
  n->handle = h;
  rc = uv_udp_bind(h, address, address->sa_family == AF_INET6 ? UV_UDP_IPV6ONLY : 0);
  if (rc == 0 && !read_port(n)) rc = UV_EINVAL;
  if (rc) {
    n->handle = NULL;
    uv_close((uv_handle_t *)h, handle_closed);
  }
  return rc;
}

/* An address that this host does not have, or a family it lacks, says less than any other failure (in use, denied). */
static bool weak_bind_error(int rc) { return rc == UV_EADDRNOTAVAIL || rc == UV_EAFNOSUPPORT; }

/* A resolved IPv4 or IPv6 address with the request's port in Q->to; false for another family. */
static bool take_address(request *q, const struct addrinfo *a) {
  if (!a->ai_addr || (a->ai_family != AF_INET && a->ai_family != AF_INET6)) return false;
  memset(&q->to, 0, sizeof q->to);
  memcpy(&q->to, a->ai_addr, a->ai_addrlen < sizeof q->to ? a->ai_addrlen : sizeof q->to);
  if (q->to.ss_family == AF_INET) ((struct sockaddr_in *)&q->to)->sin_port = htons((uint16_t)q->port);
  if (q->to.ss_family == AF_INET6) ((struct sockaddr_in6 *)&q->to)->sin6_port = htons((uint16_t)q->port);
  return true;
}

/* A bind keeps the first resolved address that binds, or else the first failure that says the most; a send or a
   connect goes to the first address. */
static void use_resolved(request *q, const struct addrinfo *res) {
  q->status = UV_EAI_NONAME;
  for (const struct addrinfo *a = res; a; a = a->ai_next) {
    if (!take_address(q, a)) continue;
    if (q->kind != REQ_BIND) {
      q->status = 0;
      return;
    }
    int rc = bind_to(q->n, (const struct sockaddr *)&q->to);
    if (rc == 0) {
      q->status = 0;
      return;
    }
    if (q->status == UV_EAI_NONAME || (weak_bind_error(q->status) && !weak_bind_error(rc))) q->status = rc;
  }
}

static void sent(uv_udp_send_t *req, int status) {
  request *q = REQUEST_OF(req, send);
  q->sending = false;
  if (q->dropped) {
    release_request(q);
    return;
  }
  /* Stopped by its timer: nobody reads it. A close does not finish a send that libuv holds; it ends here. */
  if (q->finished || q->stopped) return;
  q->status = status;
  q->went = status == 0;
  finish(q);
}

static void send_to(request *q, const struct sockaddr *to) {
  udp *n = q->n;
  if (n->closed) {
    finish(q);
    return;
  }
  uv_buf_t buf = uv_buf_init((char *)q->data, (unsigned int)q->len);
  int rc = uv_udp_send(&q->send, n->handle, &buf, 1, to, sent);
  if (rc) {
    q->status = rc;
    finish(q);
    return;
  }
  q->sending = true;
}

/* uv_udp_connect asks the system at once; libuv refuses a second connect with UV_EISCONN. The peer is the address the
   system connected to (getpeername), which is what its datagrams come from: "0.0.0.0" becomes this host (Linux and
   macOS), and a zone on "::1" goes. */
static void connect_to(request *q) {
  udp *n = q->n;
  q->status = uv_udp_connect(n->handle, (const struct sockaddr *)&q->to);
  if (q->status == 0) {
    struct sockaddr_storage peer;
    int len = sizeof peer;
    const struct sockaddr *at = (const struct sockaddr *)&peer;
    int rc = uv_udp_getpeername(n->handle, (struct sockaddr *)&peer, &len);
    if (rc) {
      AGC_TRACE(&n->trace, AGC_TRACE_IO, "udp_peer socket=%" PRIu64 " getpeername=%d: the given address", n->id, rc);
      at = (const struct sockaddr *)&q->to;
    }
    n->connected = address_of(at, n->peer, &n->peer_port);
    q->went = true;
  }
  finish(q);
}

/* The host of a bind, a send or a connect resolved; the socket may have closed meanwhile. */
static void resolved(uv_getaddrinfo_t *req, int status, struct addrinfo *res) {
  request *q = REQUEST_OF(req, dns);
  q->resolving = false;
  if (q->dropped) {
    uv_freeaddrinfo(res);
    release_request(q);
    return;
  }
  if (q->finished || q->stopped) {
    uv_freeaddrinfo(res);
    return;
  }
  udp *n = q->n;
  q->found = status == 0;
  q->status = status;
  if (status == 0 && !n->closed) use_resolved(q, res);
  uv_freeaddrinfo(res);
  if (q->kind == REQ_SEND && q->status == 0 && !n->closed)
    send_to(q, (const struct sockaddr *)&q->to);
  else if (q->kind == REQ_CONNECT && q->status == 0 && !n->closed)
    connect_to(q);
  else
    finish(q);
}

/* A send or a connect resolves within the socket's family, so the address it gets is one the socket can send to. */
static void resolve(request *q, int family) {
  struct addrinfo hints;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = family;
  hints.ai_socktype = SOCK_DGRAM;
  if (q->kind == REQ_BIND) hints.ai_flags = AI_PASSIVE;
  int rc = agc_io_getaddrinfo(agc_loop_uv(q->n->io), &q->dns, resolved, q->host, NULL, &hints);
  if (rc) {
    q->status = rc;
    finish(q);
    return;
  }
  q->resolving = true;
}

static void link_request(request *q, agc_io_job *job) {
  q->job = job;
  q->counted = true;
  q->n->users++;
}

static bool begin_bind(void *data, agc_io_job *job) {
  request *q = data;
  udp *n = q->n;
  link_request(q, job);
  n->opener = q;
  if (!q->numeric) {
    resolve(q, AF_UNSPEC);
    return true;
  }
  q->found = true;
  q->status = bind_to(n, (const struct sockaddr *)&q->to);
  finish(q);
  return true;
}

/* A send with no host goes to the peer of a connected socket. */
static bool begin_send(void *data, agc_io_job *job) {
  request *q = data;
  link_request(q, job);
  if (q->n->closed)
    finish(q);
  else if (!q->host)
    send_to(q, NULL);
  else if (q->numeric)
    send_to(q, (const struct sockaddr *)&q->to);
  else
    resolve(q, q->n->family);
  return true;
}

static bool begin_connect(void *data, agc_io_job *job) {
  request *q = data;
  link_request(q, job);
  if (q->n->closed)
    finish(q);
  else if (q->numeric)
    connect_to(q);
  else
    resolve(q, q->n->family);
  return true;
}

/* A read takes a kept datagram first (one from the peer, once connected), else reads until one comes. */
static bool begin_recv(void *data, agc_io_job *job) {
  request *q = data;
  udp *n = q->n;
  link_request(q, job);
  if (n->closed) {
    finish(q);
    return true;
  }
  n->reader = q;
  while (n->kept) {
    datagram *d = n->kept;
    n->kept = d->next;
    bool taken = from_peer(n, d->host, d->port);
    if (taken) deliver(q, d->data, d->len, d->host, d->port);
    free(d->data);
    free(d);
    if (taken) return true;
  }
  int rc = uv_udp_recv_start(n->handle, room_for, received);
  if (rc) {
    q->status = rc;
    finish(q);
    return true;
  }
  n->reading = true;
  return true;
}

static void shut(udp *n, const char *why) {
  if (n->closed) return;
  n->closed = true;
  AGC_TRACE(&n->trace, AGC_TRACE_IO, "udp_close socket=%" PRIu64 " why=%s", n->id, why);
  if (n->opener) {
    if (n->opener->resolving) (void)uv_cancel((uv_req_t *)&n->opener->dns);
    finish(n->opener);
  }
  if (n->reader) finish(n->reader);
  /* Sends that libuv still holds end in their callback, with UV_ECANCELED, before the handle's close callback. */
  if (n->handle) uv_close((uv_handle_t *)n->handle, handle_closed);
  n->handle = NULL;
}

/* The resource gave its count back: the close and the count, on the I/O thread. */
static void release_step(void *data) {
  udp *n = data;
  shut(n, n->why);
  n->users--;
  settle(n);
}

/* A resource lets its socket go once (disown clears it), so one release step is ever posted. */
static void post_release(udp *n, const char *why) {
  n->why = why;
  agc_loop_call(n->io, release_step, n);
}

/* The registry's release: from the end of the run (on the I/O thread) or from the drop of a detached job's result
   (on a scheduler), so it is a step. */
static void release_udp(void *native) { post_release(native, "exit"); }

/* The scheduler's half of a close (the resource, under rt->sync); the socket's half is a step. */
static void disown(agc_vm *vm, agc_resource *r, const char *why) {
  udp *n = r->native;
  if (!n) return;
  r->native = NULL;
  agc_unregister(vm, r);
  post_release(n, why);
}

static void close_udp(agc_vm *vm, agc_resource *r, agc_task *ender) {
  (void)ender;
  disown(vm, r, "owner");
}

/* The end of a request, on the I/O thread: posted by its done half, or the job's drop. */
// cchecker: ignore CC-OWN-LEAK: a request that libuv holds goes to its callback (resolved, sent), which frees it
static void drop_request(CC_FREES void *data) {
  request *q = data;
  if (q->counted) unlink_request(q);
  if (q->resolving || q->sending) {
    q->dropped = true;
    return;
  }
  release_request(q);
}

/* A timed-out wait leaves its slot and stops reading; a lookup still queued leaves the pool. The socket stays open: a
   datagram is whole or not there, so a timeout leaves nothing half read. I/O thread. */
static void stop_request(void *data) {
  request *q = data;
  if (!q->counted || q->stopped) return;
  unlink_request(q);
  if (q->resolving) (void)uv_cancel((uv_req_t *)&q->dns);
  q->stopped = true;
}

static agc_value datagram_value(agc_vm *vm, const request *q) {
  static const char *const fields[] = {"data", "host", "port"};
  agc_struct *s = agc_new_struct(agc_builtin_struct(vm, "UDP.Datagram", fields, 3), 3);
  /* An address is ASCII, so its length in bytes is its length in characters. */
  size_t len = strlen(q->peer);
  s->fields[0] = agc_bytes_value(agc_make_bytes(q->data, q->len));
  s->fields[1] = agc_string_value(agc_make_string(q->peer, len, len));
  s->fields[2] = agc_int(q->port);
  return agc_result_value(true, agc_struct_value(s));
}

static agc_value bound(agc_vm *vm, const request *q, agc_value context) {
  agc_udp_socket *u = agc_as_udp(vm, context);
  if (!q->closed && q->status == 0) {
    u->port = q->port;
    AGC_TRACE(&vm->rt->trace, AGC_TRACE_IO, "udp_bind socket=%" PRIu64 " port=%" PRId64, u->state->id, u->port);
    return agc_result_value(true, context);
  }
  agc_value result = q->closed ? agc_error(vm, AGC_KIND_NET_CLOSED, socket_closed)
                               : agc_host_error(vm, q->found ? "network: bind failed" : "network: host not found",
                                                q->host, q->port, q->status);
  disown(vm, u->state, "failed");
  return result;
}

/* A send or a connect. libuv refuses the form that does not fit the socket (connected or not) the same way on every
   system: the program's error. */
static agc_value addressed(agc_vm *vm, const request *q) {
  if (q->status == 0) return agc_result_value(true, agc_void());
  if (q->status == UV_EISCONN && q->kind == REQ_CONNECT)
    return agc_error(vm, AGC_KIND_ARGUMENT, "network: socket is already connected");
  if (q->status == UV_EISCONN)
    return agc_error(vm, AGC_KIND_ARGUMENT, "network: socket is connected; send without a host and port");
  if (q->status == UV_EDESTADDRREQ)
    return agc_error(vm, AGC_KIND_ARGUMENT, "network: socket is not connected; give a host and port");
  const char *what = q->host && !q->numeric && !q->found ? "network: host not found"
                     : q->kind == REQ_CONNECT            ? "network: connect failed"
                                                         : "network: send failed";
  if (!q->host) return agc_system_error(vm, AGC_FAMILY_NET, what, agc_net_errno(q->status));
  return agc_host_error(vm, what, q->host, q->port, q->status);
}

/* The done half reads the request only (finish filled it), then gives it back to the I/O thread. */
static agc_value request_done(agc_vm *vm, void *data, agc_value context) {
  request *q = data;
  agc_value result;
  if (q->kind == REQ_BIND) {
    result = bound(vm, q, context);
  } else if (q->closed) {
    result = agc_error(vm, AGC_KIND_NET_CLOSED, socket_closed);
  } else if (q->kind != REQ_RECV) {
    agc_charge(vm, q->len);
    result = addressed(vm, q);
  } else if (q->status) {
    result = agc_system_error(vm, AGC_FAMILY_NET, "network: receive failed", agc_net_errno(q->status));
  } else if (q->too_large) {
    result = agc_error(vm, AGC_KIND_NET_TOO_LARGE, "network: datagram exceeds max_bytes");
  } else {
    agc_charge(vm, q->len);
    result = datagram_value(vm, q);
  }
  agc_loop_call(agc_io_loop(vm), drop_request, q);
  return result;
}

static agc_value request_expired(agc_vm *vm, void *data, agc_value context) {
  (void)data;
  (void)context;
  return agc_stream_timed_out(vm, AGC_STREAM_NETWORK);
}

/* On the I/O thread without rt->sync: it touches the request and the socket only. A read that has taken nothing
   leaves its slot at once; one that `finish` served before the cancel reached this thread gives its datagram back to
   the front of the socket, since its task never took it (the job still holds the reader lock, so no other read came
   in between). A connect still in its lookup stops, so it never connects for a task that is gone (a connect cannot be
   undone). A send or a connect past its lookup ends by itself and its result is dropped, unless its deadline passed
   first; a bind has no deadline, so it ends by itself, and the close of its owner lets the socket go. */
static bool request_cancel(agc_vm *vm, void *data, agc_value context, bool deadline) {
  (void)vm;
  (void)context;
  request *q = data;
  if (!q->counted) return false;
  if (q->kind != REQ_RECV && !deadline && !(q->kind == REQ_CONNECT && q->resolving)) return false;
  if (q->kind == REQ_RECV && q->finished && !q->closed && !q->status && !q->too_large)
    keep(q->n, q->data, q->len, q->peer, q->port, true);
  stop_request(q);
  return true;
}

static const agc_io_kind udp_io = {NULL,           request_done, request_expired, drop_request, true, "udp",
                                   request_cancel, true,         stop_request};

/* A request to HOST:PORT (a send or a bind; NULL for a read), on N. A literal IPv4 or IPv6 address needs no lookup.
   Every request parks its task, so the caller checked agc_task_check_wait before it made HOST. */
static request *new_request(udp *n, req_kind kind, CC_OWNS char *host, int64_t port) {
  request *q = calloc(1, sizeof(request));
  if (!q) agc_out_of_memory();
  q->kind = kind;
  q->n = n;
  q->host = host;
  q->port = port;
  q->numeric = q->host && (uv_ip4_addr(q->host, (int)port, (struct sockaddr_in *)&q->to) == 0 ||
                           uv_ip6_addr(q->host, (int)port, (struct sockaddr_in6 *)&q->to) == 0);
  return q;
}

static agc_value net_denied(agc_vm *vm, const agc_string *host, uint32_t span) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-INTERNAL", "network access is off in this run", span);
  if (!vm->rt->deny_net) return agc_void();
  return agc_error_detail(vm, agc_error(vm, AGC_KIND_DENIED_NET, AGC_DENIED_NET), "host", host->data, host->bytes);
}

static udp *live(const agc_udp_socket *u) { return u->state->native; }

/* UDP.bind(host, port). Every check that can raise comes before the copy of the host's name. */
static agc_value builtin_bind(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_string *host = agc_as_string(vm, args[0]);
  agc_value denied = net_denied(vm, host, span);
  if (!agc_is(denied, AGC_T_VOID)) return denied;
  int64_t port = agc_as_int(vm, args[1]);
  if (port < 0 || port > 65535) return agc_error(vm, AGC_KIND_ARGUMENT, "network: port must be 0..65535");
  agc_task_check_wait(vm);
  agc_loop *io = agc_io_loop(vm);
  agc_udp_socket *u = agc_alloc(sizeof *u);
  u->reader = agc_new_lock(vm);
  char *name = agc_cstr(host);
  if (!name) return agc_error(vm, AGC_KIND_ARGUMENT, "network: host cannot contain NUL");
  udp *n = calloc(1, sizeof *n);
  if (!n) agc_out_of_memory();
  n->trace = vm->rt->trace;
  n->io = io;
  /* The resource's count. */
  n->users = 1;
  u->state = agc_register(vm, n, release_udp);
  agc_own(vm, u->state, close_udp);
  n->id = u->state->id;
  request *q = new_request(n, REQ_BIND, name, port);
  (void)agc_io_start_then(vm, &udp_io, q, agc_udp_value(u), -1, begin_bind);
  return agc_void();
}

static agc_value builtin_local_port(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_int(agc_as_udp(vm, args[0])->port);
}

static agc_value builtin_close(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  disown(vm, agc_as_udp(vm, args[0])->state, "close");
  return agc_void();
}

/* A send of LEN bytes or a connect, to HOST:PORT, or with HOST NULL to the peer of a connected socket. Its timeout
   covers the lookup of the host. Every check that can raise comes before the copies. */
static agc_value start_addressed(agc_vm *vm, const agc_value *args, req_kind kind, const agc_string *host, int64_t port,
                                 int64_t timeout, uint32_t span) {
  agc_udp_socket *u = agc_as_udp(vm, args[0]);
  size_t len = 0;
  const uint8_t *bytes = kind == REQ_SEND ? agc_bytes_data(vm, args[1], &len) : NULL;
  if (host) {
    agc_value denied = net_denied(vm, host, span);
    if (!agc_is(denied, AGC_T_VOID)) return denied;
  }
  if (timeout <= 0) return agc_stream_bad_timeout(vm, AGC_STREAM_NETWORK);
  if (host && (port < 1 || port > 65535)) return agc_error(vm, AGC_KIND_ARGUMENT, "network: port must be 1..65535");
  if (len > DATAGRAM_MAX) return agc_error(vm, AGC_KIND_ARGUMENT, "network: a datagram is at most 65535 bytes");
  udp *n = live(u);
  if (!n) return agc_error(vm, AGC_KIND_NET_CLOSED, socket_closed);
  agc_task_check_wait(vm);
  char *name = host ? agc_cstr(host) : NULL;
  if (host && !name) return agc_error(vm, AGC_KIND_ARGUMENT, "network: host cannot contain NUL");
  request *q = new_request(n, kind, name, port);
  if (len) {
    q->data = malloc(len);
    if (!q->data) agc_out_of_memory();
    memcpy(q->data, bytes, len);
  }
  q->len = len;
  (void)agc_io_start_then(vm, &udp_io, q, agc_void(), timeout, kind == REQ_SEND ? begin_send : begin_connect);
  return agc_void();
}

/* UDP.send(socket, bytes, host, port, timeout_ms): one datagram. */
static agc_value builtin_send(agc_vm *vm, agc_value *args, uint32_t span) {
  return start_addressed(vm, args, REQ_SEND, agc_as_string(vm, args[2]), agc_as_int(vm, args[3]),
                         agc_as_int(vm, args[4]), span);
}

/* UDP.send(socket, bytes, timeout_ms): one datagram to the peer of a connected socket. */
static agc_value builtin_send_connected(agc_vm *vm, agc_value *args, uint32_t span) {
  return start_addressed(vm, args, REQ_SEND, NULL, 0, agc_as_int(vm, args[2]), span);
}

/* UDP.connect(socket, host, port, timeout_ms): the socket's one peer. */
static agc_value builtin_connect(agc_vm *vm, agc_value *args, uint32_t span) {
  return start_addressed(vm, args, REQ_CONNECT, agc_as_string(vm, args[1]), agc_as_int(vm, args[2]),
                         agc_as_int(vm, args[3]), span);
}

/* UDP.recvfrom(socket, max_bytes, timeout_ms): one datagram at most max_bytes long, with its sender. The reader lock
   keeps one read at a time, in the FIFO order of the callers. */
static agc_value builtin_recvfrom(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_udp_socket *u = agc_as_udp(vm, args[0]);
  int64_t max = agc_as_int(vm, args[1]);
  int64_t timeout = agc_as_int(vm, args[2]);
  if (max < 1 || (uint64_t)max > DATAGRAM_MAX)
    return agc_error(vm, AGC_KIND_ARGUMENT, "network: max_bytes must be 1..65535");
  agc_value result;
  if (!agc_stream_lock(vm, u->reader, AGC_STREAM_NETWORK, &timeout, &result)) return result;
  udp *n = live(u);
  if (!n) return agc_error(vm, AGC_KIND_NET_CLOSED, socket_closed);
  if (agc_read_cancelled(vm, &result)) return result;
  agc_task_check_wait(vm);
  request *q = new_request(n, REQ_RECV, NULL, 0);
  q->max = (size_t)max;
  (void)agc_io_start_then(vm, &udp_io, q, agc_handle_value(u->reader), timeout, begin_recv);
  return agc_void();
}

const agc_builtin agc_udp_builtins[] = {
  {"UDP.bind", 2, builtin_bind, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"UDP.local_port", 1, builtin_local_port, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"UDP.send", 5, builtin_send, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, true},
  {"UDP.send", 3, builtin_send_connected, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, true},
  {"UDP.connect", 4, builtin_connect, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"UDP.recvfrom", 3, builtin_recvfrom, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, true},
  {"UDP.close", 1, builtin_close, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
};

const size_t agc_udp_builtin_count = sizeof agc_udp_builtins / sizeof agc_udp_builtins[0];
#else
const agc_builtin agc_udp_builtins[] = {{"", 0, NULL, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false}};

const size_t agc_udp_builtin_count = 0;
#endif
