/*
 * vm/udp.c from inside: the text of a scoped IPv6 sender, and the datagram that a read served just before its cancel
 * gives back to the front of the socket.
 */
#include "../udp.c"

#include <assert.h>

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

static void scoped_addresses_keep_their_zone(void) {
  struct sockaddr_in6 a;
  assert(uv_ip6_addr("fe80::1", 4000, &a) == 0);
  text_is(&a, "fe80::1");
  char name[UV_IF_NAMESIZE], expected[PEER_TEXT];
  size_t size = sizeof name;
  a.sin6_scope_id = 1;
  if (uv_if_indextoname(1, name, &size) == 0) {
    snprintf(expected, sizeof expected, "fe80::1%%%s", name);
    text_is(&a, expected);
  }
  a.sin6_scope_id = 999999;
  text_is(&a, "fe80::1%999999");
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

int main(void) {
  scoped_addresses_keep_their_zone();
  a_cancelled_read_gives_its_datagram_back_first();
  return 0;
}
#else
int main(void) { return 0; }
#endif
