/*
 * vm/udp.c from inside: the text of a scoped IPv6 sender, and the datagram that a read served just before its cancel
 * gives back to the front of the socket.
 */
/* finish() readies the job; here there is none, so the test counts the calls. */
#define agc_io_ready test_io_ready
#include "../udp.c"

#include <assert.h>

static int readied;

void test_io_ready(agc_io_job *j) {
  (void)j;
  readied++;
}

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
static void text_is(const struct sockaddr_in6 *a, const char *expected) {
  char text[PEER_TEXT];
  int64_t port = 0;
  assert(address_of((const struct sockaddr *)a, text, &port));
  if (strcmp(text, expected) != 0) {
    fprintf(stderr, "address: got \"%s\", expected \"%s\"\n", text, expected);
    assert(0);
  }
  assert(port == 4000);
}

/* The text of a scoped sender reads back, through uv_ip6_addr as UDP.send reads its host, to the same scope. */
static void scoped_addresses_keep_their_zone(void) {
  struct sockaddr_in6 a;
  assert(uv_ip6_addr("fe80::1", 4000, &a) == 0);
  text_is(&a, "fe80::1");
  int named = 0;
  for (unsigned scope = 1; scope <= 16; scope++) {
    char iid[UV_IF_NAMESIZE], expected[PEER_TEXT];
    size_t size = sizeof iid;
    if (uv_if_indextoiid(scope, iid, &size)) continue;
    a.sin6_scope_id = scope;
    snprintf(expected, sizeof expected, "fe80::1%%%s", iid);
    text_is(&a, expected);
    struct sockaddr_in6 back;
    assert(uv_ip6_addr(expected, 4000, &back) == 0 && back.sin6_scope_id == scope);
    named++;
  }
  assert(named > 0);
#ifndef _WIN32
  a.sin6_scope_id = 999999;
  text_is(&a, "fe80::1%999999");
#endif
}

static request *served_read(udp *n, const char *data, bool too_large) {
  request *q = calloc(1, sizeof *q);
  assert(q);
  q->kind = REQ_RECV;
  q->n = n;
  q->counted = true;
  q->finished = true;
  q->too_large = too_large;
  q->len = strlen(data);
  q->data = malloc(q->len);
  assert(q->data);
  memcpy(q->data, data, q->len);
  snprintf(q->peer, sizeof q->peer, "127.0.0.1");
  q->port = 9;
  return q;
}

static void a_cancelled_read_gives_its_datagram_back_first(void) {
  udp *n = calloc(1, sizeof *n);
  assert(n);
  keep(n, (const uint8_t *)"next", 4, "127.0.0.1", 9, false);
  request *served = served_read(n, "late", false);
  assert(udp_io.cancel(NULL, served, agc_void(), false));
  assert(served->stopped);
  assert(n->kept && n->kept->len == 4 && memcmp(n->kept->data, "late", 4) == 0);
  assert(strcmp(n->kept->host, "127.0.0.1") == 0 && n->kept->port == 9);
  assert(n->kept->next && memcmp(n->kept->next->data, "next", 4) == 0 && !n->kept->next->next);

  request *over = served_read(n, "too long", true);
  assert(udp_io.cancel(NULL, over, agc_void(), false));
  request *waiting = served_read(n, "none", false);
  waiting->finished = false;
  n->reader = waiting;
  assert(udp_io.cancel(NULL, waiting, agc_void(), false));
  assert(n->reader == NULL);
  assert(memcmp(n->kept->data, "late", 4) == 0 && n->kept->next->next == NULL);

  free_request(served);
  free_request(over);
  free_request(waiting);
  settle(n);
}

/* A send that libuv completed before a close of the socket is sent, not closed. */
static void a_send_done_before_a_close_is_sent(void) {
  udp *n = calloc(1, sizeof *n);
  assert(n);
  n->closed = true;
  request *q = calloc(1, sizeof *q);
  assert(q);
  q->kind = REQ_SEND;
  q->n = n;
  q->sending = true;
  readied = 0;
  sent(&q->send, 0);
  assert(readied == 1 && q->finished && !q->closed && q->status == 0);
  request *late = calloc(1, sizeof *late);
  assert(late);
  late->kind = REQ_SEND;
  late->n = n;
  late->sending = true;
  sent(&late->send, UV_ECANCELED);
  assert(readied == 2 && late->closed);
  free_request(q);
  free_request(late);
  settle(n);
}

/* Once connected, a read skips a kept datagram of another sender and takes the peer's. */
static void a_connected_read_takes_only_the_peers_kept_datagram(void) {
  udp *n = calloc(1, sizeof *n);
  assert(n);
  n->connected = true;
  snprintf(n->peer, sizeof n->peer, "127.0.0.1");
  n->peer_port = 9;
  keep(n, (const uint8_t *)"stranger", 8, "127.0.0.1", 10, false);
  keep(n, (const uint8_t *)"peer", 4, "127.0.0.1", 9, false);
  request *q = calloc(1, sizeof *q);
  assert(q);
  q->kind = REQ_RECV;
  q->n = n;
  q->max = 100;
  readied = 0;
  assert(begin_recv(q, NULL));
  assert(readied == 1 && q->finished && q->len == 4 && memcmp(q->data, "peer", 4) == 0 && q->port == 9);
  assert(!n->kept);
  release_request(q);
}

int main(void) {
  a_connected_read_takes_only_the_peers_kept_datagram();
  scoped_addresses_keep_their_zone();
  a_send_done_before_a_close_is_sent();
  a_cancelled_read_gives_its_datagram_back_first();
  return 0;
}
#else
int main(void) { return 0; }
#endif
