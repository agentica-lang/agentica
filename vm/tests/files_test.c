/* File builtins on native paths: binary round trips and rejected writes leave data intact. */
#include "builtin_test.h"
#include "test_support.h"
#include "scratch_dir.h"
#include "../services.h"
#include "../file_io.h"

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <string.h>
#include <uv.h>
#ifndef _WIN32
#include <fcntl.h>
#endif
/* mallinfo2 is glibc 2.33; the release build links against glibc 2.28 (release.yml), where the count is
   skipped. */
#if defined(__GLIBC__) && !defined(AGC_NO_GC) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 33)
#include <malloc.h>
#define MALLOC_COUNT 1
#endif

static agc_vm vm;
static agc_task *task;

/* The SHA-256 digests File.sha256 must return: the empty and "abc" vectors, the padding (55, 56) and block (64)
   boundaries, the 64 KiB chunk boundary, a multi-chunk input and one over the 1 MiB whole-text limit (checked with
   Python's hashlib). */
static const unsigned char sha256_empty[32] = {0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14, 0x9a, 0xfb, 0xf4,
  0xc8, 0x99, 0x6f, 0xb9, 0x24, 0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c, 0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52,
  0xb8, 0x55};
static const unsigned char sha256_abc[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
  0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00,
  0x15, 0xad};
static const unsigned char sha256_a55[32] = {0x9f, 0x43, 0x90, 0xf8, 0xd3, 0x0c, 0x2d, 0xd9, 0x2e, 0xc9, 0xf0,
  0x95, 0xb6, 0x5e, 0x2b, 0x9a, 0xe9, 0xb0, 0xa9, 0x25, 0xa5, 0x25, 0x8e, 0x24, 0x1c, 0x9f, 0x1e, 0x91, 0x0f, 0x73,
  0x43, 0x18};
static const unsigned char sha256_a56[32] = {0xb3, 0x54, 0x39, 0xa4, 0xac, 0x6f, 0x09, 0x48, 0xb6, 0xd6, 0xf9,
  0xe3, 0xc6, 0xaf, 0x0f, 0x5f, 0x59, 0x0c, 0xe2, 0x0f, 0x1b, 0xde, 0x70, 0x90, 0xef, 0x79, 0x70, 0x68, 0x6e, 0xc6,
  0x73, 0x8a};
static const unsigned char sha256_a64[32] = {0xff, 0xe0, 0x54, 0xfe, 0x7a, 0xe0, 0xcb, 0x6d, 0xc6, 0x5c, 0x3a,
  0xf9, 0xb6, 0x1d, 0x52, 0x09, 0xf4, 0x39, 0x85, 0x1d, 0xb4, 0x3d, 0x0b, 0xa5, 0x99, 0x73, 0x37, 0xdf, 0x15, 0x46,
  0x68, 0xeb};
static const unsigned char sha256_a65[32] = {0x63, 0x53, 0x61, 0xc4, 0x8b, 0xb9, 0xea, 0xb1, 0x41, 0x98, 0xe7,
  0x6e, 0xa8, 0xab, 0x7f, 0x1a, 0x41, 0x68, 0x5d, 0x6a, 0xd6, 0x2a, 0xa9, 0x14, 0x6d, 0x30, 0x1d, 0x4f, 0x17, 0xeb,
  0x0a, 0xe0};
static const unsigned char sha256_zeros64k[32] = {0xde, 0x2f, 0x25, 0x60, 0x64, 0xa0, 0xaf, 0x79, 0x77, 0x47,
  0xc2, 0xb9, 0x75, 0x05, 0xdc, 0x0b, 0x9f, 0x3d, 0xf0, 0xde, 0x4f, 0x48, 0x9e, 0xac, 0x73, 0x1c, 0x23, 0xae, 0x9c,
  0xa9, 0xcc, 0x31};
static const unsigned char sha256_zeros64k1[32] = {0x32, 0x66, 0x30, 0x4f, 0x31, 0xbe, 0x27, 0x8d, 0x06, 0xc3,
  0xbd, 0x3e, 0xb9, 0xaa, 0x3e, 0x00, 0xc5, 0x9b, 0xed, 0xec, 0x0a, 0x89, 0x0d, 0xe4, 0x66, 0x56, 0x8b, 0x0b, 0x90,
  0xb0, 0xe0, 0x1f};
static const unsigned char sha256_pattern200k[32] = {0xe2, 0x4b, 0xc6, 0x23, 0x81, 0xf1, 0x22, 0x4f, 0xbb,
  0xb7, 0x46, 0x88, 0x66, 0x3f, 0x8f, 0x97, 0x43, 0xb9, 0x68, 0x0b, 0x19, 0x3e, 0xdd, 0x66, 0x68, 0x35, 0xe9, 0x7b,
  0x06, 0xe7, 0x30, 0xeb};
static const unsigned char sha256_pattern2m13[32] = {0xd4, 0xb8, 0x4f, 0x16, 0x5a, 0x59, 0x2a, 0xcd, 0x5d,
  0x38, 0xc4, 0xd1, 0x43, 0x10, 0x4d, 0x24, 0xf5, 0xe5, 0x92, 0x8d, 0xd8, 0x1b, 0x13, 0xb3, 0x8c, 0x64, 0xa5, 0x3a,
  0x6c, 0x0c, 0x01, 0xf9};

static agc_value string(const char *text) {
  return agc_string_value(agc_make_string(text, strlen(text), 0));
}

static const agc_builtin *find(const char *name) {
  const agc_builtin *builtin = NULL;
  for (size_t k = 0; k < agc_file_builtin_count; k++)
    if (strcmp(agc_file_builtins[k].name, name) == 0) builtin = &agc_file_builtins[k];
  for (size_t k = 0; k < agc_zlib_builtin_count; k++)
    if (strcmp(agc_zlib_builtins[k].name, name) == 0) builtin = &agc_zlib_builtins[k];
  return builtin;
}

static agc_value call(const char *name, agc_value *args) { return agc_test_call(&vm, task, find(name), args); }

static agc_value ok(agc_value result) {
  const agc_result *r = agc_as_result(&vm, result);
  assert(r->ok);
  return r->value;
}

static void check_text(agc_value path, const char *text) {
  agc_value args[] = {path, agc_int(5000)};
  const agc_string *got = agc_as_string(&vm, ok(call("File.read_text", args)));
  assert(got->bytes == strlen(text) && memcmp(got->data, text, got->bytes) == 0);
}

#ifdef _WIN32
/* A value no errno uses: the translation has to overwrite it on every path. */
#define SENTINEL_ERRNO 9999

static void check_error(int from, bool win32, int expected_errno) {
  errno = SENTINEL_ERRNO;
  agc_fs_set_error(win32 ? uv_translate_sys_error(from) : from);
  assert(errno == expected_errno);
}

static void test_error_mapping(void) {
  const struct { int uv_error, expected_errno; } cases[] = {
    {UV_EACCES, EACCES}, {UV_EAGAIN, EAGAIN}, {UV_EBADF, EBADF},
    {UV_EBUSY, EBUSY}, {UV_ECANCELED, ECANCELED}, {UV_ECHARSET, EILSEQ},
    {UV_EEXIST, EEXIST}, {UV_EFAULT, EFAULT}, {UV_EINTR, EINTR},
    {UV_EINVAL, EINVAL}, {UV_EIO, EIO}, {UV_EISDIR, EISDIR}, {UV_ELOOP, ELOOP},
    {UV_EMFILE, EMFILE}, {UV_ENAMETOOLONG, ENAMETOOLONG}, {UV_ENOENT, ENOENT},
    {UV_ENOMEM, ENOMEM}, {UV_ENOSPC, ENOSPC}, {UV_ENOTDIR, ENOTDIR},
    {UV_ENOTEMPTY, ENOTEMPTY}, {UV_ENOTSUP, ENOTSUP}, {UV_EPERM, EPERM},
    {UV_EPIPE, EPIPE}, {UV_EROFS, EROFS}, {UV_ETIMEDOUT, ETIMEDOUT},
    {UV_EXDEV, EXDEV},
    {UV_UNKNOWN, EIO}, {UV_EFTYPE, EIO}, {-1234567, EIO}
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
    check_error(cases[i].uv_error, false, cases[i].expected_errno);
}

/* What a failed CreateSymbolicLinkW becomes: the privilege is ENOTSUP, a folder at the link (access denied) is
   EEXIST, and any other code takes the libuv translation. */
static void test_symlink_errno(void) {
  assert(agc_fs_symlink_errno(ERROR_PRIVILEGE_NOT_HELD, false) == ENOTSUP);
  assert(agc_fs_symlink_errno(ERROR_PRIVILEGE_NOT_HELD, true) == ENOTSUP);
  assert(agc_fs_symlink_errno(ERROR_ACCESS_DENIED, true) == EEXIST);
  assert(agc_fs_symlink_errno(ERROR_ACCESS_DENIED, false) == EPERM);
  assert(agc_fs_symlink_errno(ERROR_ALREADY_EXISTS, false) == EEXIST);
  assert(agc_fs_symlink_errno(ERROR_PATH_NOT_FOUND, false) == ENOENT);
}

/* The whole chain a native call walks: GetLastError(), libuv, then errno. */
static void test_win32_error_chain(void) {
  const struct { int win_error, expected_errno; } cases[] = {
    {ERROR_SHARING_VIOLATION, EBUSY},
    {ERROR_LOCK_VIOLATION, EBUSY},
    {ERROR_ACCESS_DENIED, EPERM},
    {ERROR_NOT_SAME_DEVICE, EXDEV},
    {ERROR_NOT_SUPPORTED, ENOTSUP},
    {ERROR_OPERATION_ABORTED, ECANCELED},
    {ERROR_DIR_NOT_EMPTY, ENOTEMPTY},
    {ERROR_SEM_TIMEOUT, ETIMEDOUT},
    {ERROR_DIRECTORY, ENOENT},
    {ERROR_FILE_NOT_FOUND, ENOENT},
    {ERROR_PATH_NOT_FOUND, ENOENT},
    {ERROR_FILENAME_EXCED_RANGE, ENAMETOOLONG},
    {ERROR_NO_UNICODE_TRANSLATION, EILSEQ},
    {ERROR_WRITE_PROTECT, EROFS},
    {ERROR_DISK_FULL, ENOSPC},
    {ERROR_TOO_MANY_OPEN_FILES, EMFILE},
    {ERROR_BAD_PIPE, EPIPE},
    {ERROR_INVALID_PARAMETER, EINVAL},
    {ERROR_CANT_RESOLVE_FILENAME, ELOOP},
    {ERROR_INVALID_FUNCTION, EISDIR}
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
    check_error(cases[i].win_error, true, cases[i].expected_errno);
  /* A Win32 code the vendored libuv does not list keeps the reported I/O error.
     54321 is above every code the table has; the assert below fails loudly if a
     libuv update ever starts listing it. */
  assert(uv_translate_sys_error(54321) == UV_UNKNOWN);
  check_error(54321, true, EIO);
}
#endif

static void write_test_file(const char *path, const uint8_t *data, size_t len) {
  FILE *out = fopen(path, "wb");
  assert(out);
  if (len) assert(fwrite(data, 1, len, out) == len);
  assert(fclose(out) == 0);
}

/* File.sha256 gives the digest as a Bytes. */
static void check_sha256(agc_value path, const unsigned char expected[32]) {
  agc_value args[] = {path, agc_int(5000)};
  size_t len;
  const uint8_t *bytes = agc_bytes_data(&vm, ok(call("File.sha256.bytes", args)), &len);
  assert(len == 32 && memcmp(bytes, expected, 32) == 0);
}

/* Calls of NAME in a callback of native code, each RUNTIME-NATIVE-CALLBACK. The refusal comes before the call's op is
   allocated, or frees it (#1060): with glibc's count of the bytes malloc has out (values live on the GC heap, which is
   not malloc's), a thousand refusals grow it by less than a byte each, where an op is a few hundred. */
static void refused_in_callback(const char *name, agc_value *args) {
  const agc_builtin *builtin = find(name);
  agc_test_fails(&vm, name, builtin, args, "RUNTIME-NATIVE-CALLBACK");
#if MALLOC_COUNT
  size_t before = mallinfo2().uordblks;
  for (int k = 0; k < 1000; k++) agc_test_fails(&vm, name, builtin, args, "RUNTIME-NATIVE-CALLBACK");
  assert(mallinfo2().uordblks < before + 1000);
#endif
}

/* A file call that must wait, in a callback of native code: a call on a path, an open, a read of a regular file and,
   on POSIX, a read of a FIFO with a writer and no data, whose non-blocking try comes first. */
static void test_callback_refusals(const char *directory) {
  char path[4300];
  assert(snprintf(path, sizeof path, "%s/callback.txt", directory) > 0);
  write_test_file(path, (const uint8_t *)"line\n", 5);
  agc_value open_args[] = {string(path), string("read"), agc_int(5000)};
  agc_value handle = ok(call("File.open", open_args));
#ifndef _WIN32
  char fifo[4300];
  assert(snprintf(fifo, sizeof fifo, "%s/callback-fifo", directory) > 0);
  assert(mkfifo(fifo, 0600) == 0);
  agc_value fifo_args[] = {string(fifo), string("read"), agc_int(5000)};
  agc_value fifo_handle = ok(call("File.open", fifo_args));
  int writer = open(fifo, O_WRONLY | O_NONBLOCK);
  assert(writer >= 0);
#endif
  /* agc_test_fails catches the failure at vm.fail, where a failure outside a turn goes. */
  vm.in_turn = false;
  vm.task = task;
  task->callbacks = 1;
  agc_value path_args[] = {open_args[0], agc_int(5000)};
  refused_in_callback("File.read_text", path_args);
  refused_in_callback("File.open", open_args);
  agc_value read_args[] = {handle, agc_int(5000)};
  refused_in_callback("File.read_line", read_args);
#ifndef _WIN32
  read_args[0] = fifo_handle;
  refused_in_callback("File.read_line", read_args);
#endif
  task->callbacks = 0;
  vm.in_turn = true;
  read_args[0] = handle;
  ok(call("File.close", read_args));
  assert(agc_fs_unlink(path) == 0);
#ifndef _WIN32
  read_args[0] = fifo_handle;
  ok(call("File.close", read_args));
  assert(close(writer) == 0);
  assert(agc_fs_unlink(fifo) == 0);
#endif
}

static bool cancelled_error(agc_value result) {
  const agc_result *r = agc_as_result(&vm, result);
  if (r->ok) return false;
  const agc_string *message = agc_as_string(&vm, r->value);
  return message->bytes == strlen("task: cancelled") && memcmp(message->data, "task: cancelled", message->bytes) == 0;
}

static void check_line(agc_value handle, const char *line) {
  agc_value args[] = {handle, agc_int(5000)};
  const agc_string *got = agc_as_string(&vm, ok(call("File.read_line", args)));
  assert(got->bytes == strlen(line) && memcmp(got->data, line, got->bytes) == 0);
}

/* A read in a cancelled task takes nothing from a handle that tasks share (#2197): neither a line the buffer already
   holds nor one a job would read, and the next reader gets it. */
static void test_a_cancelled_task_takes_no_line(const char *directory) {
  char path[4300];
  assert(snprintf(path, sizeof path, "%s/cancelled.txt", directory) > 0);
  write_test_file(path, (const uint8_t *)"one\ntwo\n", 8);
  agc_value open_args[] = {string(path), string("read"), agc_int(5000)};
  agc_value handle = ok(call("File.open", open_args));
  agc_value line_args[] = {handle, agc_int(5000)};
  agc_value bytes_args[] = {handle, agc_int(3), agc_int(5000)};
  for (int round = 0; round < 3; round++) {
    atomic_store(&task->cancelled, true);
    assert(cancelled_error(call("File.read_line", line_args)));
    assert(cancelled_error(call("File.read_bytes.bytes", bytes_args)));
    atomic_store(&task->cancelled, false);
    if (round == 0) check_line(handle, "one");
    if (round == 1) check_line(handle, "two");
  }
  assert(!agc_as_result(&vm, call("File.read_line", line_args))->ok);
  ok(call("File.close", line_args));
  atomic_store(&task->cancelled, true);
  assert(!cancelled_error(call("File.read_line", line_args)));
  atomic_store(&task->cancelled, false);
  open_args[1] = string("write");
  line_args[0] = ok(call("File.open", open_args));
  atomic_store(&task->cancelled, true);
  agc_value refused = call("File.read_line", line_args);
  atomic_store(&task->cancelled, false);
  const agc_string *message = agc_as_string(&vm, agc_as_result(&vm, refused)->value);
  const char *want = "filesystem: file handle is not open for reading";
  assert(!agc_as_result(&vm, refused)->ok && message->bytes == strlen(want) &&
         memcmp(message->data, want, message->bytes) == 0);
  ok(call("File.close", line_args));
  assert(agc_fs_unlink(path) == 0);
}

/* A read of NAME that parks, whose task is cancelled: BUSY detaches it while its work or wait is under way, else once
   the pool or the FIFO has served it. WRITER (or -1) is a FIFO's writer, which sends SENT after the park. The job
   ends with its result dropped, through the drain, once it has handed the handle on. */
static void cancel_read(const char *name, agc_value *args, bool busy, int writer, const char *sent) {
  task->state = AGC_TASK_RUNNING;
  task->parking = false;
  vm.task = task;
  (void)find(name)->fn(&vm, args, 0);
  assert(task->parking);
  task->parking = false;
  if (busy) agc_io_detach(&vm, task);
#ifndef _WIN32
  if (writer >= 0) assert(write(writer, sent, strlen(sent)) == (ssize_t)strlen(sent));
#else
  (void)writer;
  (void)sent;
#endif
  if (!busy) {
    task->state = AGC_TASK_PARKED;
    while (task->state == AGC_TASK_PARKED) assert(agc_io_poll(&vm, true));
    while (agc_runq_pop(vm.rt->runq)) {}
    task->state = AGC_TASK_RUNNING;
    agc_io_detach(&vm, task);
  }
  const agc_resource *held = agc_as_handle(&vm, args[0]);
  while (held->holder) (void)agc_io_poll(&vm, false);
}

static void serve_then_cancel(const char *name, agc_value *args, int writer, const char *sent) {
  cancel_read(name, args, false, writer, sent);
}

static void check_bytes(agc_value handle, int64_t count, const char *want) {
  agc_value args[] = {handle, agc_int(count), agc_int(5000)};
  size_t len;
  const uint8_t *got = agc_bytes_data(&vm, ok(call("File.read_bytes.bytes", args)), &len);
  assert(len == strlen(want) && memcmp(got, want, len) == 0);
}

/* A read that the pool served before its task was cancelled gives what it took back to the handle (#2205): a line
   with its ending, a last line with none, and bytes from the buffer or from the file, so the next reader gets them. */
static void test_a_served_read_of_a_cancelled_task_gives_it_back(const char *directory) {
  char path[4300];
  assert(snprintf(path, sizeof path, "%s/served.txt", directory) > 0);
  write_test_file(path, (const uint8_t *)"one\r\ntwo\nend", 12);
  agc_value open_args[] = {string(path), string("read"), agc_int(5000)};
  agc_value line_args[] = {ok(call("File.open", open_args)), agc_int(5000)};
  serve_then_cancel("File.read_line", line_args, -1, NULL);
  check_line(line_args[0], "one");
  agc_value bytes_args[] = {line_args[0], agc_int(3), agc_int(5000)};
  serve_then_cancel("File.read_bytes.bytes", bytes_args, -1, NULL);
  check_line(line_args[0], "two");
  cancel_read("File.read_line", line_args, true, -1, NULL);
  check_line(line_args[0], "end");
  ok(call("File.close", line_args));
  bytes_args[0] = ok(call("File.open", open_args));
  serve_then_cancel("File.read_bytes.bytes", bytes_args, -1, NULL);
  check_bytes(bytes_args[0], 5, "one\r\n");
  line_args[0] = bytes_args[0];
  ok(call("File.close", line_args));
  assert(agc_fs_unlink(path) == 0);
#ifndef _WIN32
  char fifo[4300];
  assert(snprintf(fifo, sizeof fifo, "%s/served-fifo", directory) > 0);
  assert(mkfifo(fifo, 0600) == 0);
  agc_value fifo_args[] = {string(fifo), string("read"), agc_int(5000)};
  line_args[0] = ok(call("File.open", fifo_args));
  int writer = open(fifo, O_WRONLY | O_NONBLOCK);
  assert(writer >= 0);
  serve_then_cancel("File.read_line", line_args, writer, "one\ntwo\n");
  check_line(line_args[0], "one");
  check_line(line_args[0], "two");
  bytes_args[0] = line_args[0];
  serve_then_cancel("File.read_bytes.bytes", bytes_args, writer, "abc");
  check_bytes(line_args[0], 3, "abc");
  cancel_read("File.read_line", line_args, true, writer, "late\n");
  check_line(line_args[0], "late");
  ok(call("File.close", line_args));
  assert(close(writer) == 0);
  assert(agc_fs_unlink(fifo) == 0);
#endif
}

/* File.write_bytes and File.read_bytes on Bytes: a file reads back the same, chunk by chunk, and a write over 1 MiB
   is refused before anything is buffered. */
static void test_byte_keys(const char *directory) {
  char path[4300];
  assert(snprintf(path, sizeof path, "%s/byte-keys.bin", directory) > 0);
  uint8_t data[300];
  for (size_t k = 0; k < sizeof data; k++) data[k] = (uint8_t)(255 - k % 256);
  agc_value file = string(path);
  agc_value args[] = {file, string("write"), agc_int(5000)};
  agc_value handle = ok(call("File.open", args));
  agc_bytes *big = agc_new_bytes(1048577);
  memset(big->data, 0, big->len);
  agc_value put[] = {handle, agc_bytes_value(big), agc_int(5000)};
  assert(!agc_as_result(&vm, call("File.write_bytes.bytes", put))->ok);
  put[1] = agc_bytes_value(agc_make_bytes(data, sizeof data));
  ok(call("File.write_bytes.bytes", put));
  agc_value done[] = {handle, agc_int(5000)};
  ok(call("File.close", done));
  args[1] = string("read");
  agc_value read_handle = ok(call("File.open", args));
  for (size_t at = 0; at <= sizeof data; at += 128) {
    agc_value read[] = {read_handle, agc_int(128), agc_int(5000)};
    size_t len;
    const uint8_t *bytes = agc_bytes_data(&vm, ok(call("File.read_bytes.bytes", read)), &len);
    size_t want = sizeof data - at < 128 ? sizeof data - at : 128;
    assert(len == want && (want == 0 || memcmp(bytes, data + at, want) == 0));
  }
  done[0] = read_handle;
  ok(call("File.close", done));
  assert(agc_fs_unlink(path) == 0);
}

static bool exists(const char *path) {
  agc_fs_info info;
  return agc_fs_stat(path, &info, false) == 0;
}

/* A "temp" handle makes its path like create_private and removes it when the handle closes, unless the path no longer
   names that file: it was moved over another one first (Path.replace), or another file took the name. */
static void test_temp_files(const char *directory) {
  char temp[4300], final[4300], taken[4300];
  assert(snprintf(temp, sizeof temp, "%s/temp.part", directory) > 0);
  assert(snprintf(final, sizeof final, "%s/temp-final.bin", directory) > 0);
  assert(snprintf(taken, sizeof taken, "%s/temp-taken.bin", directory) > 0);
  agc_value open_args[] = {string(temp), string("temp"), agc_int(5000)};
  agc_value put[] = {agc_void(), string("abc"), agc_int(5000)};
  agc_value done[] = {agc_void(), agc_int(5000)};

  agc_value handle = ok(call("File.open", open_args));
  assert(exists(temp));
  put[0] = done[0] = handle;
  ok(call("File.write", put));
  ok(call("File.close", done));
  assert(!exists(temp));

  handle = ok(call("File.open", open_args));
  put[0] = done[0] = handle;
  ok(call("File.write", put));
  ok(call("File.flush", done));
  agc_value move[] = {string(temp), string(final), agc_int(5000)};
  ok(call("Path.replace", move));
  ok(call("File.close", done));
  assert(!exists(temp));
  check_text(string(final), "abc");
  assert(agc_fs_unlink(final) == 0);

  /* An existing path is refused, and what is there stays. */
  write_test_file(taken, (const uint8_t *)"keep", 4);
  open_args[0] = string(taken);
  assert(!agc_as_result(&vm, call("File.open", open_args))->ok);
  check_text(string(taken), "keep");
  assert(agc_fs_unlink(taken) == 0);
  /* Another file at the path is not removed: only the file the handle made is. */
  open_args[0] = string(temp);
  done[0] = ok(call("File.open", open_args));
  assert(agc_fs_unlink(temp) == 0);
  write_test_file(temp, (const uint8_t *)"other", 5);
  ok(call("File.close", done));
  check_text(string(temp), "other");
  assert(agc_fs_unlink(temp) == 0);
}

/* File.sha256 streams a whole regular file in fixed chunks with O(chunk) memory: the digests around the padding
   (55, 56), block (64) and chunk (64 KiB) boundaries, a multi-chunk input and one over the 1 MiB whole-text limit,
   then the rejections (a missing path, a directory, a FIFO or device that can wait, a bad timeout or path). A FIFO
   is refused at once: the open is non-blocking and the fstat of the descriptor decides, so the call never waits. */
static void test_sha256(const char *directory) {
  char path[4300], other[4300];
  assert(snprintf(path, sizeof path, "%s/sha256-empty.bin", directory) > 0);
  write_test_file(path, NULL, 0);
  check_sha256(string(path), sha256_empty);
  assert(agc_fs_unlink(path) == 0);
  assert(snprintf(path, sizeof path, "%s/sha256-abc.bin", directory) > 0);
  write_test_file(path, (const uint8_t *)"abc", 3);
  check_sha256(string(path), sha256_abc);
  assert(agc_fs_unlink(path) == 0);
  static const struct {
    const char *name;
    size_t len;
    uint8_t fill;
    const unsigned char *digest;
  } bounds[] = {
    {"sha256-a55.bin", 55, 'a', sha256_a55}, {"sha256-a56.bin", 56, 'a', sha256_a56},
    {"sha256-a64.bin", 64, 'a', sha256_a64}, {"sha256-a65.bin", 65, 'a', sha256_a65},
    {"sha256-zeros64k.bin", 65536, 0, sha256_zeros64k},
    {"sha256-zeros64k1.bin", 65537, 0, sha256_zeros64k1},
  };
  uint8_t fill[65537];
  for (size_t k = 0; k < sizeof bounds / sizeof bounds[0]; k++) {
    memset(fill, bounds[k].fill, bounds[k].len);
    assert(snprintf(path, sizeof path, "%s/%s", directory, bounds[k].name) > 0);
    write_test_file(path, fill, bounds[k].len);
    check_sha256(string(path), bounds[k].digest);
    assert(agc_fs_unlink(path) == 0);
  }
  size_t multi = 200000;
  uint8_t *pattern = malloc(multi);
  assert(pattern);
  for (size_t k = 0; k < multi; k++) pattern[k] = (uint8_t)(k % 251);
  assert(snprintf(path, sizeof path, "%s/sha256-multi.bin", directory) > 0);
  write_test_file(path, pattern, multi);
  free(pattern);
  check_sha256(string(path), sha256_pattern200k);
  assert(agc_fs_unlink(path) == 0);
  size_t huge = 2 * 1048576 + 13;
  uint8_t *big = malloc(huge);
  assert(big);
  for (size_t k = 0; k < huge; k++) big[k] = (uint8_t)(k % 251);
  assert(snprintf(other, sizeof other, "%s/sha256-huge with spaces.bin", directory) > 0);
  write_test_file(other, big, huge);
  free(big);
  /* A path with spaces hashes the same bytes; there is no 1 MiB cap on the input. */
  check_sha256(string(other), sha256_pattern2m13);
#ifndef _WIN32
  /* A symlink to a regular file follows it, like File.read_text. */
  assert(snprintf(path, sizeof path, "%s/sha256-link.bin", directory) > 0);
  assert(symlink(other, path) == 0);
  check_sha256(string(path), sha256_pattern2m13);
  assert(agc_fs_unlink(path) == 0);
  /* A FIFO and a device are refused without waiting; a directory too. */
  assert(snprintf(path, sizeof path, "%s/sha256-fifo", directory) > 0);
  assert(mkfifo(path, 0600) == 0);
  agc_value fifo[] = {string(path), agc_int(5000)};
  assert(!agc_as_result(&vm, call("File.sha256.bytes", fifo))->ok);
  assert(agc_fs_unlink(path) == 0);
  agc_value device[] = {string("/dev/null"), agc_int(5000)};
  assert(!agc_as_result(&vm, call("File.sha256.bytes", device))->ok);
#endif
  agc_value missing[] = {string("missing.bin"), agc_int(5000)};
  assert(!agc_as_result(&vm, call("File.sha256.bytes", missing))->ok);
  agc_value is_dir[] = {string(directory), agc_int(5000)};
  assert(!agc_as_result(&vm, call("File.sha256.bytes", is_dir))->ok);
  agc_value no_path[] = {string(""), agc_int(5000)};
  assert(!agc_as_result(&vm, call("File.sha256.bytes", no_path))->ok);
  agc_value nul[] = {agc_string_value(agc_make_string(other, strlen(other) + 1, 0)), agc_int(5000)};
  assert(!agc_as_result(&vm, call("File.sha256.bytes", nul))->ok);
  agc_value bad_timeout[] = {string(other), agc_int(0)};
  assert(!agc_as_result(&vm, call("File.sha256.bytes", bad_timeout))->ok);
  assert(agc_fs_unlink(other) == 0);
}

int main(void) {
#ifdef _WIN32
  test_error_mapping();
  test_win32_error_chain();
  test_symlink_errno();
#endif
  agc_init();
  agc_io_init();
  agc_vm_init(&vm, NULL, stdout, stderr, INT64_MAX);
  task = agc_alloc(sizeof(agc_task));
  vm.in_turn = true;
  char directory[4300];
  uv_fs_t req;
  agc_test_scratch(directory, &req, "files");
  char path[4300];
  assert(snprintf(path, sizeof path, "%s/space name-\xC3\xB1-\xF0\x9F\x99\x82.bin", directory) > 0);
  agc_value file = string(path);
  const char *text = "one\r\ntwo\n\xC3\xB1\xF0\x9F\x99\x82";
  agc_value args[] = {file, string(""), agc_int(5000)};
  ok(call("File.write_text", args));
  check_text(file, "");
  args[1] = string(text);
  ok(call("File.write_text", args));
  check_text(file, text);
  args[1] = string("\nend");
  ok(call("File.append_text", args));
  char appended[128];
  assert(snprintf(appended, sizeof appended, "%s\nend", text) > 0);
  text = appended;
  check_text(file, text);
  unsigned invalid_flags[] = {
    AGC_FS_TRUNCATE, AGC_FS_WRITE | AGC_FS_APPEND | AGC_FS_TRUNCATE,
    AGC_FS_WRITE | AGC_FS_EXCLUSIVE, 1u << 30, AGC_FS_WRITE | AGC_FS_CREATE | AGC_FS_PRIVATE,
    AGC_FS_WRITE | AGC_FS_CREATE | AGC_FS_EXCLUSIVE | AGC_FS_SHARED
  };
  for (size_t k = 0; k < sizeof invalid_flags / sizeof invalid_flags[0]; k++) {
    assert(agc_fs_open(path, invalid_flags[k]) == -1 && errno == EINVAL);
    check_text(file, text);
  }
  assert(agc_fs_open(NULL, AGC_FS_WRITE) == -1 && errno == EINVAL);
  assert(agc_fs_open("", AGC_FS_WRITE) == -1 && errno == EINVAL);
  assert(agc_fs_mkdir(NULL, false) == -1 && errno == EINVAL);
  assert(agc_fs_mkdir("", false) == -1 && errno == EINVAL);
  assert(agc_fs_unlink(NULL) == -1 && errno == EINVAL);
  assert(agc_fs_unlink("") == -1 && errno == EINVAL);
  check_text(file, text);
  char child[4300];
  assert(snprintf(child, sizeof child, "%s/child", directory) > 0);
  agc_value dir_args[] = {string(child), agc_int(5000)};
  ok(call("Dir.mkdir", dir_args));
  agc_fs_info child_info;
  assert(agc_fs_stat(child, &child_info, true) == 0 && AGC_FS_ISDIR(child_info.mode));
  agc_value list_args[] = {string(directory), agc_int(5000)};
  const agc_list *names = agc_as_list(&vm, ok(call("Dir.list", list_args)));
  assert(agc_list_len(names) == 2);
  bool found_child = false;
  for (size_t k = 0; k < agc_list_len(names); k++) {
    const agc_string *name = agc_as_string(&vm, agc_list_get(names, k));
    if (name->bytes == 5 && memcmp(name->data, "child", 5) == 0) found_child = true;
  }
  assert(found_child);
  assert(uv_fs_rmdir(NULL, &req, child, NULL) == 0);
  uv_fs_req_cleanup(&req);
  agc_value bad_paths[] = {string(""), agc_string_value(agc_make_string(path, strlen(path) + 1, 0))};
  for (size_t k = 0; k < sizeof bad_paths / sizeof bad_paths[0]; k++) {
    args[0] = bad_paths[k];
    assert(!agc_as_result(&vm, call("File.write_text", args))->ok);
    check_text(file, text);
  }
  args[0] = file;
  args[2] = agc_int(0);
  assert(!agc_as_result(&vm, call("File.write_text", args))->ok);
  check_text(file, text);
  args[1] = string("invalid-mode");
  args[2] = agc_int(5000);
  assert(!agc_as_result(&vm, call("File.open", args))->ok);
  check_text(file, text);
  args[1] = string("write");
  agc_value handle = ok(call("File.open", args));
  uint8_t all[256];
  for (int k = 0; k < 256; k++) all[k] = (uint8_t)k;
  args[0] = handle;
  args[1] = agc_bytes_value(agc_make_bytes(all, sizeof all));
  ok(call("File.write_bytes.bytes", args));
  args[1] = agc_int(5000);
  ok(call("File.flush", args));
  ok(call("File.close", args));
  args[0] = file;
  args[1] = string("read");
  handle = ok(call("File.open", args));
  args[0] = handle;
  args[1] = string("must not write");
  assert(!agc_as_result(&vm, call("File.write", args))->ok);
  uint8_t back[256];
  for (size_t at = 0; at < 256;) {
    size_t count = 256 - at < 17 ? 256 - at : 17;
    args[1] = agc_int((int64_t)count);
    size_t len;
    const uint8_t *read = agc_bytes_data(&vm, ok(call("File.read_bytes.bytes", args)), &len);
    assert(len == count && memcmp(read, all + at, count) == 0);
    memcpy(back + at, read, count);
    at += count;
  }
  args[1] = agc_int(1);
  assert(agc_as_bytes(&vm, ok(call("File.read_bytes.bytes", args)))->len == 0);
  agc_value original = agc_bytes_value(agc_make_bytes(back, sizeof back));
  args[1] = agc_int(5000);
  ok(call("File.close", args));
  args[0] = file;
  args[1] = string("write");
  handle = ok(call("File.open", args));
  args[0] = handle;
  args[1] = original;
  ok(call("File.write_bytes.bytes", args));
  args[1] = agc_int(5000);
  ok(call("File.close", args));
  agc_fs_info info;
  assert(agc_fs_stat(path, &info, true) == 0 && AGC_FS_ISREG(info.mode) && info.size == 256);
  agc_value path_arg[] = {file};
  const agc_string *resolved = agc_as_string(&vm, ok(call("Path.real", path_arg)));
  assert(resolved->bytes > 0 && memchr(resolved->data, '\\', resolved->bytes) == NULL);
  agc_value lock_open[] = {file, string("read"), agc_int(5000)};
  agc_value first = ok(call("File.open", lock_open));
  agc_value second = ok(call("File.open", lock_open));
  agc_value lock_args[] = {first, agc_int(5000)};
  assert(agc_as_bool(&vm, ok(call("File.try_lock", lock_args))));
  assert(agc_as_bool(&vm, ok(call("File.try_lock", lock_args))));
  lock_args[0] = second;
  assert(!agc_as_bool(&vm, ok(call("File.try_lock", lock_args))));
  lock_args[0] = first;
  ok(call("File.close", lock_args));
  lock_args[0] = second;
  assert(agc_as_bool(&vm, ok(call("File.try_lock", lock_args))));
  ok(call("File.close", lock_args));
#ifdef _WIN32
  assert(agc_fs_try_lock(-1) == -1 && errno == EBADF);
  /* A real handle whose LockFileEx fails for another reason must not read as contention: Windows does not lock a
     directory handle, and answers an invalid-handle or access error instead. The live descriptor keeps the early
     invalid-argument return from standing in for the call. */
  int directory_fd = agc_fs_open(directory, AGC_FS_READ);
  assert(directory_fd >= 0 && (intptr_t)_get_osfhandle(directory_fd) != -1);
  assert(agc_fs_try_lock(directory_fd) == -1 && errno != EAGAIN);
  assert(agc_fs_close(directory_fd) == 0);
  int first_lock = agc_fs_open(path, AGC_FS_WRITE);
  int second_lock = agc_fs_open(path, AGC_FS_WRITE);
  assert(first_lock >= 0 && second_lock >= 0);
  assert(agc_fs_try_lock(first_lock) == 0);
  assert(agc_fs_try_lock(second_lock) == -1 && errno == EAGAIN);
  int locked_reader = agc_fs_open(path, AGC_FS_READ);
  uint8_t locked_byte;
  assert(locked_reader >= 0 && agc_fs_read(locked_reader, &locked_byte, 1) == -1);
  assert(agc_fs_close(first_lock) == 0);
  assert(agc_fs_read(locked_reader, &locked_byte, 1) == 1 && locked_byte == 0);
  assert(agc_fs_close(locked_reader) == 0);
  assert(agc_fs_try_lock(second_lock) == 0);
  assert(agc_fs_close(second_lock) == 0);
  const char *given[] = {"C:\\one\\..\\two", "\\\\server\\share\\dir\\..\\file"};
  const char *expected[] = {"C:/two", "//server/share/file"};
  for (size_t k = 0; k < 2; k++) {
    path_arg[0] = string(given[k]);
    const agc_string *full = agc_as_string(&vm, ok(call("Path.resolve", path_arg)));
    assert(full->bytes == strlen(expected[k]) && memcmp(full->data, expected[k], full->bytes) == 0);
  }
#endif
  test_sha256(directory);
  test_byte_keys(directory);
  test_temp_files(directory);
  test_callback_refusals(directory);
  test_a_cancelled_task_takes_no_line(directory);
  test_a_served_read_of_a_cancelled_task_gives_it_back(directory);
  int fd = agc_fs_open(path, AGC_FS_READ);
  uint8_t data[257];
  assert(fd >= 0 && agc_fs_read(fd, data, sizeof data) == 256);
  for (int k = 0; k < 256; k++) assert(data[k] == k);
  assert(agc_fs_close(fd) == 0);
  args[0] = file;
  args[1] = string("append");
  handle = ok(call("File.open", args));
  args[0] = handle;
  args[1] = string("tail");
  ok(call("File.write", args));
  agc_close_owned(&vm, task);
  while (task->closing) agc_io_poll(&vm, true);
  fd = agc_fs_open(path, AGC_FS_READ);
  uint8_t final[260];
  assert(fd >= 0 && agc_fs_read(fd, final, sizeof final) == 260);
  assert(memcmp(final + 256, "tail", 4) == 0);
  assert(agc_fs_close(fd) == 0);
  size_t file_size = 0;
  fd = agc_fs_bytecode_open(path, false, sizeof final, &file_size);
  assert(fd >= 0 && file_size == sizeof final);
  assert(agc_fs_close(fd) == 0);
  assert(agc_fs_bytecode_open(path, false, sizeof final - 1, &file_size) == -1);
  assert(agc_fs_bytecode_open(directory, false, sizeof final, &file_size) == -1);
  assert(agc_fs_bytecode_open(NULL, false, sizeof final, &file_size) == -1);
  assert(agc_fs_bytecode_open("", false, sizeof final, &file_size) == -1);
  assert(agc_fs_bytecode_open(path, false, sizeof final, NULL) == -1);
  assert(agc_fs_stat(path, &info, true) == 0 && info.size == sizeof final);
  assert(agc_fs_unlink(path) == 0);
  assert(uv_fs_rmdir(NULL, &req, directory, NULL) == 0);
  uv_fs_req_cleanup(&req);
  assert(agc_io_close(&vm));
  puts("files tests passed");
  return 0;
}
