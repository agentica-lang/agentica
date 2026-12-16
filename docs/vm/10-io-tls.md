### 10.3 TLS

`TLS.connect` and `TLS.listen` run on the VM, on Linux, macOS and Windows, over
the TCP sockets of 10.3.1 (libuv on every system). The release links the
vendored OpenSSL 3.5 LTS statically, and a default source build links the system
OpenSSL 3 (`AGENTICA_OPENSSL`, 10.0). The adapter sets its own minimums and
reads no `openssl.cnf`, so both builds behave the same.

- **Adapter.** `vm/tls.h` declares our own types only, so no OpenSSL type leaves
  the adapter files. A session uses two memory BIOs, and every call returns OK,
  WANT_READ, WANT_WRITE, CLOSED or ERROR. An error carries our code, an `errno`
  for a system error, and a short detail. The adapter drains OpenSSL's error
  queue, and OpenSSL never gets a GC pointer.
- **Error codes** are `agc_tls_error` in `vm/tls.h`.
- **Contexts.** A `TLS.Context` (`AGC_T_TLS_CONTEXT`, `vm/tls_context.c`) holds
  one `agc_tls_config` of one role, which counts its owners: the context and
  each socket and listener made from it. So a dropped context stays valid
  until its last socket closes. A GC finalizer gives the context's count back;
  the collector runs finalizers only on demand, at the start of a scheduler's
  next task (`agc_gc_finalize_pending`), never inside an allocation (§5.3).
  The GC does not see the native size of an `SSL_CTX`, so a program builds a
  context once and reuses it. `TLS.client_context` and
  `TLS.server_context` check the options (a NUL in a path, a `cert_file`
  without a `key_file` or the reverse, a server context without both), then
  one pool job with no deadline reads the CA, certificate and key files off the
  scheduler thread. So a bad file fails the context build, never a connect or
  a listen. Both roles load the chain and key the same way (`use_identity` in
  `vm/tls_openssl.c`). A context of the wrong role (a server context for
  `TLS.connect` or `HttpWire.ClientOptions.tls`, a client one for
  `TLS.listen`) is a program bug: `RUNTIME-TLS-CONTEXT-ROLE` at the context
  argument.
- **Setup.** `TLS.connect` checks the timeout, port and host as `TCP.connect`
  does, and `TLS.listen` as `TCP.listen` does; neither reads a file. The
  connect timeout covers the lookup, connect and handshake.
- **Upgrade.** `TLS.upgrade` (STARTTLS) makes a new TLS socket, whose role is
  the context's; a server context with a host is `RUNTIME-TLS-CONTEXT-ROLE` at
  the host. After the argument checks, the plain socket's resource lets its
  `net` go to the request, so the program sees that socket closed. The
  request's START step on the I/O thread moves the libuv handle to the new
  `net` and closes the plain one, then handshakes as a connect or an accept
  does, under the call's timeout. Bytes the plain `net` read and nobody took,
  a send in flight (its write request lives in the plain `net`), or an ended
  input refuse the move; the plain socket is closed anyway.
- **Minimums.** TLS 1.2 and security level 2 (RSA keys of at least 2048 bits) on
  every context. Renegotiation is off.
- **Trust (security rule).** A non-empty `ca_file` replaces system trust. A
  missing or empty file fails `TLS.client_context` with `BAD_CA`. With an empty
  `ca_file`, the trust is `SSL_CERT_FILE` when set, else the platform's system
  store (`vm/tls_trust.h`). `SSL_CERT_DIR`, when set, adds a directory to
  either; with a `ca_file` it is not read. A source that fails to load is
  skipped, and verification still fails closed.
  - The system store is read once per process (`vm/tls_trust.c`, under
    `CRYPTO_THREAD_run_once`, in the first context pool job that needs it, never
    on the scheduler or I/O thread) and copied into each new context, so a trust
    change while the process runs is not seen. A first load that fails lasts for
    the whole process, and verification then fails closed. This holds on every
    system, Linux included; there is no retry.
  - A certificate the system distrusts is added with an explicit reject of
    `serverAuth` (`X509_add1_reject_object`), before any trusted copy, since the
    store keeps the first copy. OpenSSL's `check_trust` then fails a chain
    through a rejected root or intermediate with `X509_V_ERR_CERT_REJECTED`.
    OpenSSL never looks up the peer's own certificate, so the client's verify
    callback (`agc_tls_trust_verify`) refuses a leaf whose rejected copy is in
    the store. The error is `VERIFY_UNTRUSTED`.
  - Only the certificates are copied. The platform rules beyond them are not
    applied: Apple's date-based distrust and Certificate Transparency policy,
    the constraints trustd puts on system anchors, and the Windows `NotBefore`
    and disallowed-filetime properties.
  - Linux and other POSIX (`tls_trust_posix.c`): the first readable file of the
    CA bundle paths listed there. No other path is read.
  - macOS (`tls_trust_darwin.c`, Security framework): the user and admin trust
    settings (the user domain overrides the admin domain), then the system
    anchors. A setting counts when its policy is absent or TLS. An empty
    settings array or a `TrustRoot` result adds a root; `TrustAsRoot` on an
    intermediate has no effect, because OpenSSL ends a chain only at a
    self-signed certificate (`X509_V_FLAG_PARTIAL_CHAIN` stays off). A `Deny`
    adds the certificate as rejected, so it fails a chain even under a system
    anchor. A grant limited to an application, a host name or a key use is
    ignored. This is stricter than Apple's first-match order and fails closed:
    any matching `Deny` wins, and a `Deny` limited to one host rejects the
    certificate everywhere.
  - Windows (`tls_trust_windows.c`, Crypt32): the current user's `Disallowed`
    store first, every certificate in it added rejected. Then the `ROOT` store,
    each certificate whose valid uses include server authentication, then the
    `CA` store as intermediates, as CPython's `ssl.load_default_certs` does.
    Every view includes the machine's stores. A `CA` certificate is only a chain
    certificate, never an anchor, so a self-signed one, a copy of a self-signed
    anchor already in the store, and one whose EKU extension excludes server
    authentication are left out (`agc_tls_trust_add_intermediate_der`; the
    reasons are in that function's comment). One whose Crypt32 EKU property
    alone excludes server authentication is added rejected, so a server that
    sends it still fails with `VERIFY_UNTRUSTED`. A root that Windows would
    download on demand is not in the store until Windows fetched it;
    `SSL_CERT_FILE` or `ca_file` covers that case.
- **Verification (security rule).** The client always verifies the peer; there
  is no verify-none path. An IP-literal host is checked against IP SANs and
  sends no SNI. Any other host gets SNI and hostname verification, with no
  partial wildcards. The server does not ask for client certificates.
- **ALPN.** The `alpn` field of the options goes into the context in the wire
  form of RFC 7301, checked when the context is built (each name 1 to 255
  bytes, the list at most 65535 bytes). A client context offers it
  (`SSL_CTX_set_alpn_protos`). A server context selects the first of its own
  protocols that the client offers too (`SSL_select_next_proto` in its select
  callback, whose argument is the config, so each accepted connection holds its
  own count on the config), and fails the handshake with the
  `no_application_protocol` alert when there is none; a client that offers no
  ALPN gets none. When the handshake ends, the I/O thread stores the selected
  name in the socket's `net` (an atomic pointer, set once), which `TLS.alpn`
  reads: `""` for none, a plain socket or a closed one. The config also records
  whether its list is none or exactly `http/1.1`: std/http speaks only
  HTTP/1.1, so `HttpWire.connect_context`, `HttpWire.upgrade_context` and
  `HttpWire.server` halt with
  `RUNTIME-TLS-CONTEXT-ALPN` on any other list.
- **CONNECT tunnels (std-only).** std/http reaches an `https://` target through
  a proxy with a TCP socket that a CONNECT made a pipe, and starts TLS on it
  with `TLS.upgrade`'s machinery: `HttpWire.upgrade_context(socket, context,
  host, timeout_ms)` for a client `TLS.Context` (plus the ALPN check above).
- **Data path.** A TLS socket is the TCP socket of 10.3.1 with a session.
  Decrypted bytes go into the socket's input buffer, so `read_line`,
  `recv_bytes`, the 1 MiB limits, the locks and the timeouts are the TCP ones.
  Sends are encrypted in 16 KiB pieces, and each piece waits for the previous
  write. A failed write is sticky.
- **Accept.** A waiting `TCP.accept` on a TLS listener runs the server handshake
  under its own timeout, and returns the socket only when the handshake is done.
  A failed handshake returns `network: TLS accept failed (...)`, and the
  listener stays open. A write error or a failed read during the handshake fails
  it at once with that system error, never as a timeout, and it is reported
  once.
- **EOF (security rule).** A peer that closes without `close_notify` gives a
  plain end of input (`SSL_OP_IGNORE_UNEXPECTED_EOF`). Framing above TLS (lines,
  HTTP lengths) must catch truncation. A TLS error after the handshake is
  `could not read from the stream` with `EPROTO`.
- **Close.** `TCP.close` and a timeout send `close_notify` with one
  `uv_try_write` when the handshake finished and no write is pending, then close
  as TCP does. At the end of the run the same single write goes to each finished
  TLS socket (§10.2.2), and so does the connection of an HTTP call (10.7.1).
- **Messages.** Only the `Result` error kind is fixed. A verify failure's detail
  reads `certificate verify failed: <X.509 text>` (the tests match it); other
  details are OpenSSL's text.
- **Turn costs and fuzzing.** TLS sockets use the TCP builtins, so they charge
  by size (10.2.1). `TLS.connect`, `TLS.listen` and the context builds charge
  nothing. Under `no_files` they end the run with `RUNTIME-INTERNAL`.
- **Tests.** `vm/tests/tls_test.c` runs two in-memory adapters against each
  other on all three systems; the platform trust policies have their own C
  tests; `tests/test_vm_tls.py` covers the rest against the Node and Python
  peers in `tests/fixtures/` (certificates from
  `tests/fixtures/tls/make-certs.sh`).

### 10.3.1 TCP

`vm/tcp.c` holds the `TCP` builtins, on Linux, macOS and Windows;
other systems get none. `vm/stream.c` holds what they share with `vm/process.c`:
the input buffer, the write path, the lock-or-timeout helper and the `network:`
texts.

- **Values.** A `TCP.Socket` is a GC value with a registered state and two lock
  records, `reader` and `writer`. `read_line` and `recv_bytes` take the reader
  lock, and `send` and `send_bytes` the writer lock, both through
  `agc_handle_wait`, so one deadline covers the lock wait and the operation. A
  `TCP.Listener` keeps its bound port, so `TCP.local_port` still answers after
  `close_listener`.
- **Ownership.** The native state is freed when its users (the resource and each
  request) and its callbacks (a DNS lookup, one close callback per link) are all
  done, so no callback sees freed memory. It is registered before any libuv
  work, so the end of the run finds every handle.
- **Connect.** The timeout, port (1..65535) and host (no NUL) are checked. The
  host resolves (`AF_UNSPEC`, `SOCK_STREAM`), and each address is tried in order
  until one connects. One timer covers the lookup and every try. On timeout the
  call returns `network: operation timed out`. `TCP_NODELAY` is set on every
  connected and accepted socket.
- **Listen.** The port (0..65535) and host are checked. The listener binds every
  resolved address with backlog 128. The first address that binds fixes the port
  (read back for port 0), and the others bind to that port. Duplicate addresses
  are skipped, and so are `EADDRNOTAVAIL` and `EAFNOSUPPORT`. Any other failure
  closes every handle and fails the listen. For port 0, if a later address finds
  the chosen port in use, the VM starts again with a new port, up to 8 times.
  With more than one address, IPv6 handles are `UV_TCP_IPV6ONLY`.
- **Accept.** `network: listener is closed` is checked first, then the timeout.
  Waiting accepts form one FIFO for all of a listener's handles, and a
  connection is accepted only into the head waiter's `done` half, so it never
  waits without an owner. If `uv_accept` fails, or libuv reports an accept error
  (only Windows does, once it has stopped listening on that handle), the
  listener is closed: the head accept returns the error, and every other waiting
  accept returns `network: listener is closed`. A timed-out accept leaves the
  listener open.
- **Reads.** `recv_bytes` checks 1..1048576 first, then the timeout, the reader
  lock and the open state. The socket is read only while a reader waits, 4 KiB
  at a time (more when the request asks for more), so the VM reads at most about
  4 KiB past what the program asked. With more than one scheduler a read that
  the buffered input answers takes it on its scheduler with no park (#1197):
  the I/O thread writes the input only while a read waits, stops reading when
  it is answered or cancelled, and a close leaves the buffer to the net's last
  count, which the socket's resource holds under `rt->sync`. A read that needs
  more bytes first calls `recv()` on its scheduler, 4 KiB at
  most as above, with `rt->sync` dropped and the reader lock held without a
  job, under a claim that keeps the descriptor open as the direct send's does,
  and waits on the I/O thread only when the kernel has nothing. A `recv()`
  that finds nothing makes the socket's next 1, 2, 4 ... up to 64 such reads
  wait without one, and one that finds bytes ends that: on request/response
  traffic the next request is rarely in the kernel yet, so a call per read
  would cost more than the waits it saves. `TLS.upgrade` during that call
  returns `network: a read on the socket is in progress` and leaves the socket
  open; during another task's parked read it goes on. Which one an upgrade
  beside a read meets depends on timing. A TLS socket does the same once
  its handshake is over and the I/O thread has stopped reading it: the
  scheduler feeds what `recv()` returns to the session and decrypts it into
  the input. Close_notify and the handshake stay on the I/O thread, and sends
  come from either side (below), so every use of the session after the
  handshake holds a lock of the socket, and what the session has to send after
  a decrypt (an alert) goes to the I/O thread as a step. `recv_bytes` returns
  what is buffered, as soon as there is one byte, and empty `Bytes` at EOF.
  `recv_bytes` without a
  timeout (the catalog form of two arguments) starts its job with no timer and
  waits for the reader lock with the longest deadline (`INT64_MAX` ms), so
  nothing but data, EOF, an error, a close or a cancel ends it. `read_line`
  strips LF or CRLF, returns a final line without a terminator at EOF (a lone CR
  stays), and returns `network: end of input` on an empty EOF. A line over 1 MiB
  returns `network: line exceeds 1048576 bytes` and closes the socket. Invalid
  UTF-8 returns `invalid UTF-8 at byte N` (N counts from the start of the line),
  and the line is consumed. A read error (`ECONNRESET`) returns `could not read
  from the stream`, and later reads return it too. Bytes that arrived before the
  error are still returned.
- **Writes.** `send` writes the UTF-8 bytes of its String with no size limit, as
  the grammar says. `send_bytes` checks the 1 MiB limit first. `send_bytes`,
  `recv_bytes` and the HttpWire byte rows take and give `Bytes`, under the
  catalog key `<name>.bytes`. The bytes go out with `uv_try_write`, the rest
  with one `uv_write`, and the task parks until the callback. With more than one
  scheduler a send first calls `send()` on the scheduler itself, without
  `rt->sync`, and parks with the rest only when the kernel does not take it all
  (the direct send, `vm/tcp.c`): the send holds the writer lock across the call
  (`agc_handle_hold`), so sends keep their order, and a close that comes during
  the call waits for its end before the descriptor is closed. A TLS socket does
  it once its handshake is over, also while a read of it waits on the I/O
  thread (which then feeds and decrypts under the same lock), and when the I/O
  thread has none of the session's bytes on their way: the scheduler encrypts
  the text under the socket's TLS lock, sends the records after the unlock,
  and gives the records that the kernel did not take to the I/O thread as they
  are. A text over 64 KiB goes to the I/O thread, which encrypts 16 KiB at a
  time.
  While such a send or its rest is under way, the I/O thread leaves what the
  session has to send (an alert after a decrypt) in it and sends it after the
  last record, and a close sends no close_notify. The sends of a socket whose
  request head `HttpWire.read_head` let through as a WebSocket upgrade stay on
  the I/O thread: the `std/http` writer joins the frames that queue while a
  send waits. This follows the head, not the answer, so a kept connection whose
  route did not upgrade also sends through the I/O thread for the rest of its
  life, which costs speed only. `ok()` means every byte reached the kernel's
  send buffer. A failed write (`EPIPE`, `ECONNRESET`) returns `could not write
  to the stream` and leaves the socket open.
- **Buffered writes.** `TCP.write` and `write_bytes` (#1188) put on a
  socket what `send` would park with: the bytes that the kernel did not take go
  into the socket's write buffer and the call returns. `unsent`, an atomic of
  the `net`, counts the bytes that a call took and the kernel has not. While it
  is not 0, every write and send on the socket goes into the buffer and none
  calls `send()` itself, so bytes keep their order. A scheduler leaves bytes in
  `pend` under the socket's `out_lock`, the one mutex of a `net`, and posts one
  step for all that gathers before it runs; the I/O thread moves them behind
  the write in flight and sends what waits as one write when that one ends. A
  write waits (a `REQ_FLUSH` request, which holds no lock) only when `unsent`
  is over the limit (`TCP.write_limit`, 65536 by default), until half of it
  is out; `TCP.flush`, and a send that went into the buffer, wait for 0. A
  failed write of the buffer drops what waited and is kept in `out_error`,
  the result of the waiting and of every later write and flush. A close by
  the program (`TCP.close`, the end of the owner or of the run) leaves the net
  open until the buffer is out (`lingers` in `vm/tcp.c`), for at most the
  flush limit of the run, after which it drops and counts the bytes, and the
  end of the run warns on standard error. The end of the run waits for these
  nets (`agc_net_draining`), except after a stop signal, when it drops their
  bytes at once (`agc_net_give_up`). A close for any other reason (a timeout,
  an error) drops the buffer;
  `HttpWire.close_write` waits for its last byte, and `TLS.upgrade` refuses as
  for a send in progress. A TLS socket's buffer holds records (#1713): the
  scheduler encrypts, at most 64 KiB of text per hold of the TLS lock, and
  raises `unsent` under that lock, and while `unsent` is not 0 the I/O thread
  leaves the session's own bytes (an alert) in the session and sends them when
  the buffer is out. The buffer's writes have their own libuv request, so they
  queue behind a write of those bytes in the order of the two. At N = 1 the
  write buffers on the one thread.
- **Timeouts and close** (the user rules are in the network page). A timed-out
  read or write closes the socket; waiting for the lock alone does not. A
  timed-out connect closes the half-open socket. `TCP.close` and
  `TCP.close_listener` are idempotent: they close the link (a pending write
  ends with `ECANCELED`), and wake every waiting request
  with the closed error. Data the program never read makes the kernel answer
  with RST instead of FIN.
- **End of run.** Sockets and listeners are not closed one by one. The exit path
  (10.2.2) ends with `_exit`, so the OS closes them, also while operations are
  parked. A peer sees FIN, or RST when data was left unread. A DNS lookup still
  running in the pool is not waited for.
- **Messages.** The VM's own texts start with `network:`; connect and listen
  failures add `host:` and `port:` lines and the system error. The size
  builtins charge by size (10.2.1).
- **Platforms.** The code is shared; libuv hides the socket types. What it does
  not hide:
  - *Error numbers.* `vm/net_os.h` maps a libuv error to the errno the message
    shows: the negated code on POSIX, the UCRT's errno on Windows. Texts and
    numbers differ per system; the message head does not.
  - *Accept.* On Unix libuv reports one connection and waits for `uv_accept`; on
    Windows several `AcceptEx` requests can complete first, so each link counts
    the connections reported and not taken.
  - *Bind.* libuv sets `SO_REUSEADDR` on Unix listeners and nothing on Windows,
    where that option would let another socket take a bound port, and
    `SO_EXCLUSIVEADDRUSE` would refuse a port with connections in `TIME_WAIT`.
    So on Windows a listener on a specific address can bind a port that another
    program of the same user holds on the wildcard address, where Linux refuses
    it; two listeners on the same address conflict on every system.
  - *Send buffers and refusal.* How many bytes the kernel takes before a send
    parks is the host's (on the Windows CI runner one 32 MiB send to a peer that
    does not read returns `ok()` at once). Windows resends a SYN that a closed
    port refused before it reports `ECONNREFUSED`, so a refused connect takes
    longer there; the connect timeout covers it.
- **Fuzzing.** Under `no_files`, `TCP.connect` and `TCP.listen` end the run with
  `RUNTIME-INTERNAL`, and the other TCP builtins need a handle from these two.

### 10.3.2 UDP

`vm/udp.c` holds the `UDP` builtins (#2316), on Linux, macOS and Windows, on a
libuv `uv_udp_t`. It follows 10.3.1 without its direct paths: every step runs
on the I/O thread, and a `done` half reads only what that thread copied into
the request.

- **Values.** A `UDP.Socket` is a GC value with a registered state, one lock
  record, `reader`, and its bound port. `recvfrom` takes the reader lock, so one
  read waits at a time; sends take no lock, each is one `uv_udp_send`.
- **Ownership.** As TCP: the native state is freed when its users (the
  resource and each request) and its handle's close callback are done. A
  request that libuv still holds (a lookup, a send) is freed by its callback.
- **Bind.** The host resolves (`AF_UNSPEC`, `SOCK_DGRAM`, `AI_PASSIVE`; a
  literal address needs no lookup). Each address gets a fresh handle, since
  libuv keeps the fd of a failed bind; the first that binds is kept, else the
  first failure other than `EADDRNOTAVAIL` or `EAFNOSUPPORT`, or else the
  first failure. An IPv6 socket is bound with `UV_UDP_IPV6ONLY`, so a socket
  has one family on every system. A send resolves within that family.
- **Connect.** `UDP.connect` resolves like a send, then calls
  `uv_udp_connect`, and keeps the peer's text and port. libuv refuses a second
  connect, an addressed send on a connected socket (`UV_EISCONN`) and a send
  without an address on another one (`UV_EDESTADDRREQ`), the same on every
  system; the done half makes these `argument` errors. A datagram from another
  sender that the system queued before the connect, or that the socket kept,
  is dropped when a read meets it, so a read takes only the peer's. The peer
  kept is the one `uv_udp_getpeername` gives, not the text the program gave:
  `"0.0.0.0"` connects to this host on Linux and macOS (Windows refuses it), and
  a zone on `"::1"` goes. A connect cancelled during its lookup stops there,
  since a connect cannot be undone. An addressed send that libuv queued (`EAGAIN`) before a connect may then
  fail with "socket is connected" on macOS and go out on Linux.
- **Receive.** The socket reads only while a `recvfrom` waits, into a 64 KiB
  buffer, and stops with the first datagram, so the receive queue is the
  system's socket buffer, and the system drops what does not fit (the VM keeps
  no count). A datagram over `max_bytes` fails the read with `net.too_large`
  and is gone. A read that its task gave up after it took a datagram gives the
  datagram back to the front of the socket for the next read (14.3).
- **Timeouts.** A timeout leaves the socket open: a datagram is whole or not
  there. A send's timeout covers the lookup of its host. A send that libuv
  queued (the system said `EAGAIN`) stays queued after its timeout, so the
  datagram may still go out.
- **Sender.** A scoped IPv6 sender keeps its zone (`%` and the interface name,
  on Windows its index: what `uv_ip6_addr` reads back), so `send` can answer it.
- **Fuzzing.** Under `no_files`, `UDP.bind`, `UDP.connect` and a `UDP.send`
  with a host end the run with `RUNTIME-INTERNAL`.
