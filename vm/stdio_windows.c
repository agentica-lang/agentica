/*
 * The Windows side of the standard output and error streams. vm/output.c owns the ring, the queue of writers and the
 * notices; this file decides how a handle is written (a file or a console by a pool thread, a pipe by a libuv stream),
 * whether two descriptors are one target, does the writes, makes the in-memory stream of a notice, reads stdin on a
 * thread of its own, at the exit shuts down the sending side of a socket, and ends the process (agc_exit_now). The
 * Linux and macOS side is vm/stdio_posix.c. Core layer. Design: docs/vm/10-io-scheduler.md §10.2.2.
 */
#ifdef _WIN32
#include "core.h"
#include "sys.h"

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include <windows.h>
#include <winternl.h>

/* The most that one WriteConsoleW call takes, in UTF-16 units, as libuv's own console writer uses (older Windows fails
   for a larger one). A byte of UTF-8 makes at most one unit, so a slice of that many bytes always fits. */
#define CONSOLE_UNITS 8192
/* How many times a cancel or the close of the stdin reader tries to cancel a blocking call that has not ended. The
   tries are agc_sys_sleep_ms(1) apart, which is Sleep(1): about one timer tick (some 15.6 ms), so they wait at most
   150 ms. */
#define CANCEL_TRIES 10

/* The flush of one standard C stream on a thread of its own (agc_stdio_flush): THREAD while it may still run, LOCKED,
   an event the thread sets once it holds the stream's lock, and RESULT, an agc_stdio_flush_result, once it ended, with
   ERR, the thread's errno of a failed flush, which flusher_end hands to the caller's errno, as POSIX keeps it. Only
   the main thread starts one, at the end of the run, and it closes both handles once the thread has ended. */
typedef struct {
  FILE *stream;
  HANDLE thread, locked;
  atomic_int result, err;
} stdio_flusher;

/* A pipe that libuv writes, one request at a time. libuv writes a pipe that was not opened for overlapped I/O on a
   Windows worker thread and an overlapped one with I/O completion ports; no write waits for a reader on the loop. */
typedef struct {
  union {
    uv_handle_t handle;
    uv_stream_t stream;
    uv_pipe_t pipe;
  } io;
  uv_write_t req;
  void (*done)(void *data, int status);
  void *data;
} pipe_stream;

typedef BOOL(WINAPI *compare_handles_fn)(HANDLE first, HANDLE second);

/* The console modes before the first Terminal.raw, kept for the whole process: the input console's, and the output
   console's when stdout is one. `kept` is set (release) once, after the modes are written, and they never change
   again; `on` says raw mode is on, which the exit's agc_tty_restore and the console reader read. Only Terminal.raw
   writes them, under rt->sync. */
typedef struct {
  HANDLE in, out;
  DWORD in_mode, out_mode;
  atomic_bool kept, on;
} tty_state;

struct agc_stdio {
  pipe_stream *stream;
  bool socket;
};

/* Windows has no open_memstream: a thread reads the other end of a pipe into memory as it is written. */
struct agc_memstream {
  HANDLE read;
  agc_sys_thread thread;
  char *text;
  size_t len, cap;
  bool lost;
};

/* How the stdin reader's thread is in a read, which says how a cancel stops it (agc_stdin_cancel). */
enum { NOT_READING, READING_LINE, READING_KEYS, READING_HANDLE };

/* The stdin reader. The loop side (the async handle, `job`, `buf` and the start) is used on the I/O thread; the thread
   waits for `want`, reads into `buf` with `lock` released (`reading` says how while it is in a read), and wakes the
   loop unless `closed`. A cancel (agc_stdin_cancel) sets `cancelled` and `stop` (and `enter_put` when it put an Enter
   key in), which the loop side clears when the job ends. `buf` grows to the largest read asked for and is kept for the
   whole run; the done half of a read takes it while the thread waits for the next `want`. The thread and the loop side
   each hold a reference: the thread may stay in a read after the close, until input or EOF comes. A handle that is not
   overlapped serializes its I/O, so while the thread is in a read of a socket that is also stdout (inetd), the writes
   of stdout wait for that read.
   A console is read as UTF-16 (ReadConsoleW) into `units` and handed on as UTF-8: `high` keeps a high surrogate whose
   low half is still in the console, and `spill` the UTF-8 bytes of a console read that did not fit the room asked for.
   Only the thread uses them. */
struct agc_stdin_reader {
  uv_async_t wake;
  agc_sys_mutex lock;
  agc_sys_cond asked;
  agc_sys_thread thread;
  int fd;
  bool started, want, cancelled, enter_put, closed;
  int reading;
  HANDLE handle, stop;
  agc_loop *loop;
  agc_io_job *job;
  size_t room, cap;
  int64_t got;
  uint8_t *buf;
  wchar_t high, *units;
  size_t units_cap;
  uint8_t *spill;
  size_t spill_at, spill_len, spill_cap;
  atomic_int refs;
};

/* How many of the N bytes at DATA end at a character boundary: a UTF-8 sequence cut by the end is left out. */
static size_t whole_characters(const uint8_t *data, size_t n) {
  for (size_t back = 1; back <= 3 && back <= n; back++) {
    uint8_t byte = data[n - back];
    if ((byte & 0xC0) == 0x80) continue;
    size_t need = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
    return need > back ? n - back : n;
  }
  return n;
}

/* A console takes UTF-16 whatever its code page is, so WriteConsoleW writes it and the pool thread converts. The bytes
   of a character that DATA cuts off wait in CUT for the next write; the call counts them as written. Returns N, or -1
   with errno. */
static ssize_t console_write(HANDLE console, const uint8_t *data, size_t n, agc_utf8_cut *cut) {
  size_t total = cut->length + n;
  uint8_t *joined = malloc(total ? total : 1);
  if (!joined) {
    errno = ENOMEM;
    return -1;
  }
  memcpy(joined, cut->bytes, cut->length);
  memcpy(joined + cut->length, data, n);
  size_t whole = whole_characters(joined, total);
  bool failed = false;
  wchar_t units[CONSOLE_UNITS];
  for (size_t at = 0; at < whole && !failed;) {
    size_t take = whole - at < CONSOLE_UNITS ? whole - at : CONSOLE_UNITS;
    while (take > 1 && at + take < whole && (joined[at + take] & 0xC0) == 0x80) take--;
    int count = MultiByteToWideChar(CP_UTF8, 0, (const char *)joined + at, (int)take, units, CONSOLE_UNITS);
    for (int sent = 0; sent < count && !failed;) {
      DWORD done = 0;
      if (!WriteConsoleW(console, units + sent, (DWORD)(count - sent), &done, NULL) || done == 0)
        failed = true;
      else
        sent += (int)done;
    }
    at += take;
  }
  cut->length = total - whole;
  memcpy(cut->bytes, joined + whole, cut->length);
  free(joined);
  if (failed) errno = EIO;
  return failed ? -1 : (ssize_t)n;
}

/* The UCRT's _write and fflush map ERROR_NO_DATA (a pipe whose reader closed) to EINVAL, so a failure of one of them
   whose system error is ERROR_NO_DATA or ERROR_BROKEN_PIPE gets EPIPE, on the thread of the call, which keeps
   _doserrno. */
static void pipe_errno(void) {
  if (_doserrno == ERROR_NO_DATA || _doserrno == ERROR_BROKEN_PIPE) errno = EPIPE;
}

static ssize_t crt_write(int fd, const uint8_t *data, size_t n) {
  int done = _write(fd, data, (unsigned)n);
  if (done < 0) pipe_errno();
  return done;
}

ssize_t agc_stdio_write(int fd, const uint8_t *data, size_t n, agc_utf8_cut *cut) {
  DWORD mode;
  HANDLE handle = (HANDLE)_get_osfhandle(fd);
  if (handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode)) return console_write(handle, data, n, cut);
  return crt_write(fd, data, n);
}

/* EPIPE from crt_write, agc_stdio_failed or the flush thread; UV_EPIPE from pipe_written. */
bool agc_stdio_gone(int err) { return err == EPIPE || err == UV_EPIPE; }

void agc_stdio_failed(void) {
  if (errno == EINVAL) pipe_errno();
}

static void pipe_closed(uv_handle_t *handle) { free(handle->data); }

/* libuv's write completion maps ERROR_NO_DATA (the reader closed) to UV_EAGAIN and ERROR_BROKEN_PIPE to UV_EOF; a write
   gets neither for any other reason, so both are UV_EPIPE. */
static void pipe_written(uv_write_t *req, int status) {
  pipe_stream *w = (pipe_stream *)((char *)req - offsetof(pipe_stream, req));
  if (status == UV_EAGAIN || status == UV_EOF) status = UV_EPIPE;
  if (w->done) w->done(w->data, status);
}

/* libuv closes a descriptor above 2 when its handle closes, and copies one of 0 to 2. The handle gets a private copy
   either way, so the process's own stream and the descriptors of its tests stay open. NULL when libuv does not take
   the handle (a socket, a pipe nobody can write to). */
static pipe_stream *pipe_open(agc_vm *vm, int fd) {
  int own = _dup(fd);
  if (own < 0) return NULL;
  /* _dup makes an inheritable handle, and a child process must not keep our copy of the pipe open. */
  SetHandleInformation((HANDLE)_get_osfhandle(own), HANDLE_FLAG_INHERIT, 0);
  pipe_stream *w = calloc(1, sizeof *w);
  if (!w) agc_out_of_memory();
  if (uv_pipe_init(agc_io_uv(vm), &w->io.pipe, 0) != 0) {
    free(w);
    _close(own);
    return NULL;
  }
  w->io.handle.data = w;
  if (uv_pipe_open(&w->io.pipe, own) != 0) {
    uv_close(&w->io.handle, pipe_closed);
    _close(own);
    return NULL;
  }
  if (own <= 2) _close(own);
  if (!uv_is_writable(&w->io.stream)) {
    uv_close(&w->io.handle, pipe_closed);
    return NULL;
  }
  return w;
}

/* Cancels a request in flight and forgets its callback: the owner may free what the request pointed to. Closing the
   handle does not cancel the request while another handle to the same pipe stays open (the process's own stdout does),
   so it is cancelled by name, and the close finishes when libuv has seen the request end. The ring that the request
   reads is not freed meanwhile: output.c keeps it while a request is held (close_stream). */
static void pipe_close(pipe_stream *w) {
  uv_os_fd_t os = INVALID_HANDLE_VALUE;
  w->done = NULL;
  w->data = NULL;
  if (uv_fileno(&w->io.handle, &os) == 0) CancelIoEx((HANDLE)os, NULL);
  uv_close(&w->io.handle, pipe_closed);
}

/* Asked when the stream opens, while no write of ours is in flight: on a handle that is not overlapped, a query waits
   for a write that is. libuv has started Winsock with the loop. */
static bool is_socket(int fd) {
  int type = 0, length = (int)sizeof type;
  return getsockopt((SOCKET)_get_osfhandle(fd), SOL_SOCKET, SO_TYPE, (char *)&type, &length) == 0;
}

bool agc_stdio_open(agc_vm *vm, agc_output *out, int fd) {
  pipe_stream *stream = NULL;
  bool on_socket = false;
  agc_write_mode mode;
  switch (agc_sys_guess_handle(fd)) {
    case AGC_SYS_HANDLE_FILE: mode = AGC_WRITE_DISK; break;
    /* A console is written by a pool thread, not by uv_tty_t: libuv's console write runs on the loop thread, and a
       console that is paused (a selection, Ctrl+S) would stop every task and the stop signals. */
    case AGC_SYS_HANDLE_TTY: mode = AGC_WRITE_THREAD; break;
    case AGC_SYS_HANDLE_PIPE:
      stream = pipe_open(vm, fd);
      /* A handle that libuv refuses is still written off the loop, by a pool thread that may wait for the reader. */
      mode = stream ? AGC_WRITE_STREAM : AGC_WRITE_THREAD;
      on_socket = !stream && is_socket(fd);
      break;
    default: return false;
  }
  agc_stdio *io = calloc(1, sizeof *io);
  if (!io) agc_out_of_memory();
  io->stream = stream;
  io->socket = on_socket;
  out->fd = fd;
  out->io = io;
  out->mode = mode;
  return true;
}

/* stdout and stderr given as one pipe, file or console (2>&1) are two handles to one kernel object, which is what
   CompareObjectHandles asks (Windows 10 and later). Two separate opens of one file are two objects, so unlike Unix
   (device and inode) they count as two targets; without the function every pair does. */
static bool same_object(HANDLE a, HANDLE b) {
  if (a == INVALID_HANDLE_VALUE || b == INVALID_HANDLE_VALUE) return false;
  if (a == b) return true;
  /* NULL is no handle, and -2 is the CRT's mark of a descriptor that has none. */
  if (!a || !b || a == (HANDLE)-2 || b == (HANDLE)-2) return false;
  HMODULE base = GetModuleHandleW(L"kernelbase.dll");
  FARPROC found = base ? GetProcAddress(base, "CompareObjectHandles") : NULL;
  if (!found) return false;
  compare_handles_fn compare = (compare_handles_fn)(void (*)(void))found;
  return compare(a, b) != FALSE;
}

bool agc_stdio_same(const agc_output *first, int fd) {
  return same_object((HANDLE)_get_osfhandle(first->fd), (HANDLE)_get_osfhandle(fd));
}

/* The standard handle of FD 0, 1 or 2, from the process (not the CRT, whose lookup of a closed descriptor calls the
   invalid parameter handler). */
static HANDLE std_handle(int fd) {
  return GetStdHandle(fd == 0 ? STD_INPUT_HANDLE : fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
}

static tty_state *tty_status(void) {
  static tty_state state;
  return &state;
}

bool agc_tty_is(int fd) {
  HANDLE handle = std_handle(fd);
  DWORD mode;
  return handle && handle != INVALID_HANDLE_VALUE && GetConsoleMode(handle, &mode);
}

static void tty_set(const tty_state *tty) {
  SetConsoleMode(tty->in, tty->in_mode);
  if (tty->out) SetConsoleMode(tty->out, tty->out_mode);
}

/* The errno of a failed console call. */
static int tty_errno(void) {
  switch (GetLastError()) {
    case ERROR_INVALID_HANDLE: return EBADF;
    case ERROR_ACCESS_DENIED: return EACCES;
    case ERROR_INVALID_PARAMETER: return EINVAL;
    default: return EIO;
  }
}

/* Raw: VT sequences in, no line editing, no echo and no Ctrl+C event (ENABLE_PROCESSED_INPUT off, so Ctrl+C is the
   byte 3), and VT sequences out. A failed output step puts the input mode back. */
int agc_tty_raw(bool on) {
  tty_state *tty = tty_status();
  if (!on) {
    if (!atomic_load_explicit(&tty->on, memory_order_acquire)) return 0;
    tty_set(tty);
    atomic_store_explicit(&tty->on, false, memory_order_release);
    return 0;
  }
  HANDLE in = std_handle(0), out = std_handle(1);
  DWORD in_mode, out_mode;
  if (!in || in == INVALID_HANDLE_VALUE || !GetConsoleMode(in, &in_mode)) return ENOTTY;
  if (!out || out == INVALID_HANDLE_VALUE || !GetConsoleMode(out, &out_mode)) out = NULL;
  if (!atomic_load_explicit(&tty->kept, memory_order_acquire)) {
    tty->in = in;
    tty->out = out;
    tty->in_mode = in_mode;
    tty->out_mode = out_mode;
    atomic_store_explicit(&tty->kept, true, memory_order_release);
  }
  DWORD raw_in = (in_mode & ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT)) |
                 ENABLE_VIRTUAL_TERMINAL_INPUT;
  /* On before the calls, so an exit while they run still gives the kept modes back. */
  bool was_on = atomic_exchange_explicit(&tty->on, true, memory_order_acq_rel);
  int err = 0;
  if (!SetConsoleMode(in, raw_in)) {
    err = tty_errno();
  } else if (out && !SetConsoleMode(out, out_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
    err = tty_errno();
    SetConsoleMode(in, in_mode);
  }
  if (err && !was_on) atomic_store_explicit(&tty->on, false, memory_order_release);
  return err;
}

void agc_tty_restore(void) {
  tty_state *tty = tty_status();
  if (atomic_load_explicit(&tty->on, memory_order_acquire)) tty_set(tty);
}

static bool tty_raw_on(void) { return atomic_load_explicit(&tty_status()->on, memory_order_acquire); }

/* Standard output's console, else standard error's: the rows and columns of its window, as Ruby's IO#winsize. */
int agc_tty_size(int64_t *rows, int64_t *cols) {
  for (int fd = 1; fd <= 2; fd++) {
    CONSOLE_SCREEN_BUFFER_INFO info;
    HANDLE handle = std_handle(fd);
    if (!handle || handle == INVALID_HANDLE_VALUE || !GetConsoleScreenBufferInfo(handle, &info)) continue;
    *rows = info.srWindow.Bottom - info.srWindow.Top + 1;
    *cols = info.srWindow.Right - info.srWindow.Left + 1;
    return 0;
  }
  return ENOTTY;
}

/* Windows resets a socket whose last handle closes with the process, and its reader loses what it has not read yet.
   After shutdown the bytes already sent stay readable and then the reader sees the end; shutdown does not wait for the
   reader. A socket that another process still holds (a parent, a child, a second writer) is left open for it: it is
   shut down only when this process's stdin, stdout and stderr handles are all the handles to it. Two of them are
   counted as one socket through CompareObjectHandles, which Windows 10 before 1607 lacks: there a socket given as two
   standard streams is left open (and reset). A socket that is also stdin (inetd) is shut down only while the stdin
   reader is not in a read of it, under the reader's lock: on a handle that is not overlapped, shutdown would wait for
   that read. */
void agc_stdio_end(agc_output *out, agc_input *in) {
  if (!out->io->socket) return;
  HANDLE handle = (HANDLE)_get_osfhandle(out->fd);
  ULONG ours = 1;
  bool is_stdin = false;
  for (int fd = 0; fd <= 2; fd++) {
    if (fd == out->fd) continue;
    HANDLE other = std_handle(fd);
    if (!same_object(handle, other)) continue;
    if (other != handle) ours++;
    if (fd == 0) is_stdin = true;
  }
  PUBLIC_OBJECT_BASIC_INFORMATION info;
  if (NtQueryObject(handle, ObjectBasicInformation, &info, sizeof info, NULL) != 0 || info.HandleCount > ours) return;
  agc_stdin_reader *r = is_stdin ? in->reader : NULL;
  if (r) agc_sys_mutex_lock(&r->lock);
  if (!r || r->reading == NOT_READING) (void)shutdown((SOCKET)handle, SD_SEND);
  if (r) agc_sys_mutex_unlock(&r->lock);
}

bool agc_stdio_try_first(const agc_output *s) {
  (void)s;
  return false;
}

ssize_t agc_stdio_try(agc_output *s, const uint8_t *data, size_t n) { return crt_write(s->fd, data, n); }

/* Writes the bytes of two ranges (a ring that wrapped) as one request. They must stay unchanged until done runs, with
   the status of libuv: 0 when all went out. done also runs at once when libuv refuses the request. */
void agc_stdio_start(agc_output *s, const uint8_t *first, size_t first_len, const uint8_t *second, size_t second_len,
                     void (*done)(void *data, int status), void *data) {
  pipe_stream *w = s->io->stream;
  uv_buf_t bufs[2];
  unsigned count = 0;
  if (first_len) bufs[count++] = uv_buf_init((char *)(uintptr_t)first, (unsigned)first_len);
  if (second_len) bufs[count++] = uv_buf_init((char *)(uintptr_t)second, (unsigned)second_len);
  w->done = done;
  w->data = data;
  int rc = uv_write(&w->req, &w->io.stream, bufs, count, pipe_written);
  if (rc != 0) done(data, rc);
}

void agc_stdio_close(agc_stdio *io) {
  if (io->stream) pipe_close(io->stream);
  free(io);
}

static void memstream_collect(void *data) {
  agc_memstream *c = data;
  char sink[4096];
  for (;;) {
    DWORD got = 0;
    if (!c->lost && c->len == c->cap) {
      size_t cap = c->cap ? c->cap * 2 : 4096;
      char *grown = realloc(c->text, cap);
      if (grown) {
        c->text = grown;
        c->cap = cap;
      } else {
        c->lost = true;
      }
    }
    char *into = c->lost ? sink : c->text + c->len;
    DWORD room = c->lost ? (DWORD)sizeof sink : (DWORD)(c->cap - c->len);
    if (!ReadFile(c->read, into, room, &got, NULL) || got == 0) return;
    if (!c->lost) c->len += got;
  }
}

FILE *agc_memstream_open(agc_memstream **ms) {
  agc_memstream *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  HANDLE write;
  if (!CreatePipe(&c->read, &write, NULL, 0)) {
    free(c);
    return NULL;
  }
  int fd = _open_osfhandle((intptr_t)write, _O_WRONLY | _O_BINARY | _O_NOINHERIT);
  FILE *file = fd < 0 ? NULL : _fdopen(fd, "wb");
  if (!file || agc_sys_thread_start(&c->thread, 0, memstream_collect, c) != 0) {
    if (file) {
      fclose(file);
    } else if (fd >= 0) {
      _close(fd);
    } else {
      CloseHandle(write);
    }
    CloseHandle(c->read);
    free(c);
    return NULL;
  }
  *ms = c;
  return file;
}

bool agc_memstream_take(FILE *file, agc_memstream *c, char **text, size_t *len) {
  bool ok = fclose(file) == 0;
  agc_sys_thread_join(&c->thread);
  CloseHandle(c->read);
  *text = c->text;
  *len = c->len;
  ok = ok && !c->lost;
  free(c);
  return ok;
}

agc_stdin_reader *agc_stdin_new(int fd) {
  agc_stdin_reader *r = calloc(1, sizeof *r);
  if (!r) agc_out_of_memory();
  if (agc_sys_mutex_init(&r->lock) != 0 || agc_sys_cond_init(&r->asked) != 0)
    agc_internal_abort("cannot make the stdin lock");
  r->fd = fd;
  r->handle = (HANDLE)_get_osfhandle(fd);
  r->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!r->stop) agc_internal_abort("cannot make the stdin stop");
  atomic_init(&r->refs, 1);
  return r;
}

static void reader_unref(agc_stdin_reader *r) {
  if (atomic_fetch_sub(&r->refs, 1) != 1) return;
  if (r->started) CloseHandle(r->thread);
  CloseHandle(r->stop);
  agc_sys_cond_destroy(&r->asked);
  agc_sys_mutex_destroy(&r->lock);
  free(r->buf);
  free(r->units);
  free(r->spill);
  free(r);
}

/* DATA, of *CAP items of SIZE bytes, grown to at least N items (*CAP then says how many); NULL when memory is out,
   with DATA left as it was. */
static void *grow(void *data, size_t *cap, size_t n, size_t size) {
  if (*cap >= n) return data;
  void *grown = realloc(data, n * size);
  if (grown) *cap = n;
  return grown;
}

/* Under the lock, the thread goes into a read of kind HOW, unless a cancel or the close came first (false). */
static bool enter_read(agc_stdin_reader *r, int how) {
  agc_sys_mutex_lock(&r->lock);
  bool go = !r->cancelled && !r->closed;
  if (go) r->reading = how;
  agc_sys_mutex_unlock(&r->lock);
  return go;
}

/* The thread left its read: true when a cancel came meanwhile, with *ENTER (when not NULL) true when that cancel put
   an Enter key in. */
static bool leave_read(agc_stdin_reader *r, bool *enter) {
  agc_sys_mutex_lock(&r->lock);
  r->reading = NOT_READING;
  bool cancelled = r->cancelled;
  if (enter) *enter = r->enter_put;
  agc_sys_mutex_unlock(&r->lock);
  return cancelled;
}

/* A key that ReadConsoleW turns into a character: a press, or the release of Alt that ends an Alt+numpad code. */
static bool is_character(const INPUT_RECORD *event) {
  const KEY_EVENT_RECORD *key = &event->Event.KeyEvent;
  return event->EventType == KEY_EVENT && key->uChar.UnicodeChar != 0 &&
         (key->bKeyDown || key->wVirtualKeyCode == VK_MENU);
}

/* Without line input ReadConsoleW returns once a character is in, but it waits past the other events (a key release,
   the focus, the mouse, a resize). So the thread waits for the console or `stop`, and drops those events itself until
   a character is there: false when `stop` came first. */
static bool wait_character(agc_stdin_reader *r) {
  HANDLE both[2] = {r->stop, r->handle};
  for (;;) {
    DWORD woke = WaitForMultipleObjects(2, both, FALSE, INFINITE);
    if (woke == WAIT_OBJECT_0) return false;
    INPUT_RECORD events[16];
    DWORD n = 0;
    if (woke != WAIT_OBJECT_0 + 1 || !PeekConsoleInputW(r->handle, events, 16, &n) || n == 0) return true;
    for (DWORD i = 0; i < n; i++)
      if (is_character(&events[i])) return true;
    if (!ReadConsoleInputW(r->handle, events, n, &n)) return true;
  }
}

/* One ReadConsoleW of up to ROOM units at UNITS, in *GOT; -1 with errno, or AGC_STDIN_CANCELLED when a cancel
   stopped it with nothing typed. A line read is stopped with an Enter key (agc_stdin_cancel), which is taken off again
   here: the part of the line typed before the cancel is kept, and what is typed after it stays in the console. */
static int console_call(agc_stdin_reader *r, wchar_t *units, size_t room, DWORD *got) {
  DWORD mode = 0;
  bool line = GetConsoleMode(r->handle, &mode) && (mode & ENABLE_LINE_INPUT);
  if ((!line && !wait_character(r)) || !enter_read(r, line ? READING_LINE : READING_KEYS)) return AGC_STDIN_CANCELLED;
  BOOL ok = ReadConsoleW(r->handle, units, (DWORD)room, got, NULL);
  bool enter = false;
  bool cancelled = leave_read(r, &enter);
  if (enter && ok && *got && units[*got - 1] == L'\n') --*got;
  if (enter && ok && *got && units[*got - 1] == L'\r') --*got;
  if (cancelled && (!ok || *got == 0)) return AGC_STDIN_CANCELLED;
  if (ok) return 0;
  errno = EIO;
  return -1;
}

/* One read of a console: the text typed, in UTF-8 whatever the console's code page is. It asks for ROOM units, as
   _read asked for ROOM bytes: a console in line mode keeps no more of a line than the read asks for (the rest of what
   is typed is dropped), so asking for less would cut long lines. What does not fit ROOM waits in `spill` for the next
   read. As ReadFile does on a console, a read that gives nothing (Ctrl+C) and one that starts with Ctrl+Z are the end
   of input (0). Returns the bytes put in `buf`, -1 with errno, or AGC_STDIN_CANCELLED. */
static int console_read(agc_stdin_reader *r, size_t room) {
  while (r->spill_len == 0) {
    wchar_t *units = grow(r->units, &r->units_cap, room + 1, sizeof(wchar_t));
    if (!units) {
      errno = ENOMEM;
      return -1;
    }
    r->units = units;
    DWORD start = r->high ? 1 : 0, got = 0;
    units[0] = r->high;
    int rc = console_call(r, units + start, room, &got);
    if (rc != 0) return rc;
    /* Accepted edge: after a held high surrogate, a 0-unit read drops it, and a Ctrl+Z is text, not the end. In raw
       mode (Terminal.raw) a Ctrl+Z is the byte 26, as on a POSIX terminal. */
    if (got == 0 || (!start && units[0] == 0x1A && !tty_raw_on())) {
      r->high = 0;
      return 0;
    }
    DWORD total = start + got;
    r->high = IS_HIGH_SURROGATE(units[total - 1]) ? units[--total] : 0;
    if (total == 0) continue;
    int need = WideCharToMultiByte(CP_UTF8, 0, units, (int)total, NULL, 0, NULL, NULL);
    if (need <= 0) {
      errno = EIO;
      return -1;
    }
    uint8_t *spill = grow(r->spill, &r->spill_cap, (size_t)need, 1);
    if (!spill) {
      errno = ENOMEM;
      return -1;
    }
    r->spill = spill;
    r->spill_len = (size_t)WideCharToMultiByte(CP_UTF8, 0, units, (int)total, (char *)r->spill, need, NULL, NULL);
    r->spill_at = 0;
  }
  size_t take = r->spill_len < room ? r->spill_len : room;
  memcpy(r->buf, r->spill + r->spill_at, take);
  r->spill_at += take;
  r->spill_len -= take;
  return (int)take;
}

/* A read of anything but a console (a pipe, a file, NUL), with _read in binary mode, as it comes. */
static int handle_read(agc_stdin_reader *r, size_t room) {
  if (!enter_read(r, READING_HANDLE)) return AGC_STDIN_CANCELLED;
  int n = _read(r->fd, r->buf, (unsigned)room);
  int err = errno;
  bool cancelled = leave_read(r, NULL);
  errno = err;
  return n < 0 && cancelled ? AGC_STDIN_CANCELLED : n;
}

/* The thread: one blocking read per request. A console is read as text (console_read). */
static void reader_main(void *data) {
  agc_stdin_reader *r = data;
  DWORD mode;
  bool console = r->handle != INVALID_HANDLE_VALUE && GetConsoleMode(r->handle, &mode);
  agc_sys_mutex_lock(&r->lock);
  for (;;) {
    while (!r->want && !r->closed) agc_sys_cond_wait(&r->asked, &r->lock);
    if (r->closed) break;
    size_t room = r->room;
    agc_sys_mutex_unlock(&r->lock);
    int n;
    do {
      n = console ? console_read(r, room) : handle_read(r, room);
    } while (n == -1 && errno == EINTR);
    agc_sys_mutex_lock(&r->lock);
    r->want = false;
    r->got = n;
    /* The close sets `closed` under the lock before it closes the handle, so a send here never reaches a closed one. */
    if (!r->closed) uv_async_send(&r->wake);
  }
  agc_sys_mutex_unlock(&r->lock);
  reader_unref(r);
}

/* On the I/O thread: the read is in, so its job ends. The handle keeps the loop alive only while a read is out. */
static void reader_woken(uv_async_t *wake) {
  agc_stdin_reader *r = wake->data;
  agc_sys_mutex_lock(&r->lock);
  agc_io_job *job = r->want ? NULL : r->job;
  if (job) {
    r->job = NULL;
    r->cancelled = r->enter_put = false;
    ResetEvent(r->stop);
  }
  agc_sys_mutex_unlock(&r->lock);
  if (!job) return;
  uv_unref((uv_handle_t *)&r->wake);
  agc_io_ready(job);
}

/* On the I/O thread, posted after the job's start, so the wake that ends the job always comes after that start. The
   thread and its wake are made at the first read; like the lock (agc_stdin_new), they are needed, so a failure to make
   them ends the process. The buffer grows here, while the thread waits. */
static void reader_go(void *data) {
  agc_stdin_reader *r = data;
  if (!r->started) {
    r->wake.data = r;
    if (uv_async_init(agc_loop_uv(r->loop), &r->wake, reader_woken) != 0)
      agc_internal_abort("cannot make the stdin wake");
    uv_unref((uv_handle_t *)&r->wake);
    atomic_fetch_add(&r->refs, 1);
    if (agc_sys_thread_start(&r->thread, 0, reader_main, r) != 0) agc_internal_abort("cannot start the stdin reader");
    r->started = true;
  }
  agc_sys_mutex_lock(&r->lock);
  if (r->cap < r->room) {
    uint8_t *grown = realloc(r->buf, r->room);
    if (!grown) agc_out_of_memory();
    r->buf = grown;
    r->cap = r->room;
  }
  r->want = true;
  agc_sys_cond_signal(&r->asked);
  agc_sys_mutex_unlock(&r->lock);
  uv_ref((uv_handle_t *)&r->wake);
}

void agc_stdin_read(agc_vm *vm, agc_stdin_reader *r, agc_io_job *job, size_t room) {
  agc_sys_mutex_lock(&r->lock);
  r->loop = agc_io_loop(vm);
  r->job = job;
  r->room = room;
  agc_sys_mutex_unlock(&r->lock);
  agc_io_call(vm, reader_go, r);
}

int64_t agc_stdin_take(agc_stdin_reader *r, const uint8_t **data) {
  agc_sys_mutex_lock(&r->lock);
  int64_t got = r->got;
  *data = r->buf;
  agc_sys_mutex_unlock(&r->lock);
  return got;
}

static void reader_closed(uv_handle_t *handle) { reader_unref(handle->data); }

/* Cancels the blocking call the thread is in while `reading` is not NOT_READING (and not READING_LINE unless LINE).
   A CancelSynchronousIo that comes after the thread set `reading` but before it entered the call does nothing, so it is
   tried a few times, about a timer tick apart, until one cancels something or the thread left the read. */
static void cancel_call(agc_stdin_reader *r, bool line) {
  for (int attempt = 0; attempt < CANCEL_TRIES; attempt++) {
    agc_sys_mutex_lock(&r->lock);
    bool reading = r->reading != NOT_READING && (line || r->reading != READING_LINE);
    agc_sys_mutex_unlock(&r->lock);
    if (!reading || CancelSynchronousIo(r->thread)) break;
    agc_sys_sleep_ms(1);
  }
}

/* On the I/O thread, the cancel half of the job: the read in flight ends without taking what comes later. A line read
   of a console ends with an Enter key put in its input, as libuv stops one, since Windows cannot cancel it; the thread
   takes that key off again (console_call). A wait for a key ends on `stop`, and a _read of a pipe or a socket is
   cancelled. A read that ended already keeps what it read (no `job` is left then); one that the user's own Enter ended
   just before leaves the key put in to the next reader, as the end of its line. Accepted edges: with echo on, the key
   shows as a new line; when the key cannot be put in, or a raw ReadConsoleW does not cancel, the tries of cancel_call
   hold the I/O thread for up to CANCEL_TRIES ticks. */
void agc_stdin_cancel(agc_stdin_reader *r) {
  agc_sys_mutex_lock(&r->lock);
  if (!r->job) {
    agc_sys_mutex_unlock(&r->lock);
    return;
  }
  r->cancelled = true;
  SetEvent(r->stop);
  bool line = false;
  if (r->reading == READING_LINE) {
    INPUT_RECORD enter = {.EventType = KEY_EVENT};
    enter.Event.KeyEvent.bKeyDown = TRUE;
    enter.Event.KeyEvent.wRepeatCount = 1;
    enter.Event.KeyEvent.wVirtualKeyCode = VK_RETURN;
    enter.Event.KeyEvent.wVirtualScanCode = (WORD)MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC);
    enter.Event.KeyEvent.uChar.UnicodeChar = L'\r';
    DWORD written;
    r->enter_put = WriteConsoleInputW(r->handle, &enter, 1, &written);
    line = !r->enter_put;
  }
  agc_sys_mutex_unlock(&r->lock);
  if (r->started) cancel_call(r, line);
}

/* The thread is told to end, and a read it is in is cancelled where Windows can (a pipe, a wait for a key).
   What is left: a read that Windows cannot cancel (a console line read on some versions), or a thread that has not
   entered _read after the tries, stays in _read until input or EOF comes and takes that input; no later runtime in the
   process may read the descriptor. Such a thread touches nothing of the closed loop and frees the reader when it
   leaves. */
void agc_stdin_close(agc_stdin_reader *r) {
  agc_sys_mutex_lock(&r->lock);
  r->closed = true;
  r->job = NULL;
  SetEvent(r->stop);
  agc_sys_cond_signal(&r->asked);
  agc_sys_mutex_unlock(&r->lock);
  if (!r->started) {
    reader_unref(r);
    return;
  }
  cancel_call(r, true);
  uv_close((uv_handle_t *)&r->wake, reader_closed);
}

static stdio_flusher flushers[2];

/* The UCRT's fflush skips the lock of a stream that has no buffer yet, so the thread takes the lock itself: the event
   then says that the stream is the thread's, whatever its buffer. The lock is recursive, so fflush takes it again. */
static unsigned __stdcall flush_stream(void *arg) {
  stdio_flusher *f = arg;
  int result = AGC_STDIO_FLUSHED;
  _lock_file(f->stream);
  SetEvent(f->locked);
  while (fflush(f->stream) != 0) {
    if (errno != EINTR) {
      result = AGC_STDIO_FAILED;
      pipe_errno();
      atomic_store(&f->err, errno);
      break;
    }
    clearerr(f->stream);
  }
  _unlock_file(f->stream);
  atomic_store(&f->result, result);
  return 0;
}

/* The result of F's thread, which has ended, and its handles closed. */
static agc_stdio_flush_result flusher_end(stdio_flusher *f) {
  CloseHandle(f->thread);
  CloseHandle(f->locked);
  f->thread = f->locked = NULL;
  agc_stdio_flush_result result = (agc_stdio_flush_result)atomic_load(&f->result);
  if (result == AGC_STDIO_FAILED) errno = atomic_load(&f->err);
  return result;
}

agc_stdio_flush_result agc_stdio_flush(FILE *stream) {
  stdio_flusher *f = &flushers[stream == stderr];
  /* A thread that an earlier call left still waits for the lock or writes. Once it has ended, its result counts: a
     write that failed after its caller stopped waiting still fails the run. */
  if (f->thread) {
    if (WaitForSingleObject(f->thread, 0) == WAIT_TIMEOUT) return AGC_STDIO_BUSY;
    if (flusher_end(f) == AGC_STDIO_FAILED) return AGC_STDIO_FAILED;
  }
  f->stream = stream;
  atomic_store(&f->result, AGC_STDIO_FAILED);
  /* The UCRT has no try-lock for a FILE, so a thread of its own waits for the lock, and the run waits at most
     AGC_STDIO_FLUSH_WAIT_MS for it to get it; then, as ftrylockfile and fflush do on POSIX, for the write. A thread
     that cannot start leaves the stream unflushed, as a held lock does. */
  f->locked = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!f->locked) return AGC_STDIO_BUSY;
  f->thread = (HANDLE)_beginthreadex(NULL, 0, flush_stream, f, 0, NULL);
  if (!f->thread) {
    CloseHandle(f->locked);
    f->locked = NULL;
    return AGC_STDIO_BUSY;
  }
  if (WaitForSingleObject(f->locked, AGC_STDIO_FLUSH_WAIT_MS) != WAIT_OBJECT_0) return AGC_STDIO_BUSY;
  WaitForSingleObject(f->thread, INFINITE);
  return flusher_end(f);
}

void agc_exit_now(unsigned code) {
  agc_tty_restore();
  TerminateProcess(GetCurrentProcess(), code);
  ExitProcess(code);
}
#endif
