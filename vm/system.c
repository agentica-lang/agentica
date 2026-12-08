/*
 * System environment, host name and process identity, independent of child processes.
 * Native UTF-8 environment access comes from sys.h (libuv on Windows).
 * Service layer; the VM's private channel marker stays hidden.
 */
#include "net_os.h"
#include "services.h"
#include "sys.h"
#include "system_os.h"

#include <stdlib.h>
#include <string.h>

static bool same_name(const agc_string *name, const char *expected) {
  if (name->bytes != strlen(expected)) return false;
  for (size_t k = 0; k < name->bytes; k++) {
    unsigned char a = (unsigned char)name->data[k], b = (unsigned char)expected[k];
#ifdef _WIN32
    if (a >= 'a' && a <= 'z') a -= 'a' - 'A';
    if (b >= 'a' && b <= 'z') b -= 'a' - 'A';
#endif
    if (a != b) return false;
  }
  return true;
}

char *agc_system_env(const char *name) {
  size_t size = 256;
  char *value = NULL;
  int rc;
  do {
    free(value);
    value = malloc(size);
    if (!value) agc_out_of_memory();
    rc = agc_sys_getenv(name, value, &size);
  } while (rc == AGC_SYS_ENOBUFS);
  if (rc == 0) return value;
  free(value);
  return NULL;
}

static agc_value builtin_env(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  if (vm->rt->deny_env) return agc_error(vm, AGC_KIND_DENIED_ENV, AGC_DENIED_ENV);
  const agc_string *name = agc_as_string(vm, args[0]);
  if (!name->bytes || memchr(name->data, 0, name->bytes) || memchr(name->data, '=', name->bytes))
    return agc_error(vm, AGC_KIND_ARGUMENT,
                     "system: environment variable name must be nonempty and cannot contain = or NUL");
  if (same_name(name, AGC_CHANNEL_ENV) || (vm->rt->drop_uring_env && same_name(name, "UV_USE_IO_URING")))
    return agc_error(vm, AGC_KIND_SYSTEM_ENV, "system: environment variable is not set");
  char *key = agc_cstr(name);
  char *value = agc_system_env(key);
  free(key);
  if (!value) return agc_error(vm, AGC_KIND_SYSTEM_ENV, "system: environment variable is not set");
  agc_string *text = agc_utf8_decode((const uint8_t *)value, strlen(value), "\xEF\xBF\xBD");
  free(value);
  return agc_result_value(true, agc_string_value(text));
}

static agc_value builtin_pid(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)args;
  (void)span;
  return agc_int(agc_sys_getpid());
}

/* The name System.os gives for `sysname`: linux, macos or windows for Linux, Darwin or Windows_NT, else the lowercase
   sysname when it is 1 to size-1 printable ASCII bytes (so its length in characters is its length in bytes), else
   "unknown". `out` has `size` bytes. */
void agc_system_os_name(const char *sysname, char *out, size_t size) {
  const char *known[][2] = {{"Linux", "linux"}, {"Darwin", "macos"}, {"Windows_NT", "windows"}};
  for (size_t k = 0; sysname && k < sizeof known / sizeof known[0]; k++) {
    if (strcmp(sysname, known[k][0]) == 0) {
      strcpy(out, known[k][1]);
      return;
    }
  }
  size_t n = sysname ? strlen(sysname) : 0;
  bool printable = n > 0 && n < size;
  for (size_t k = 0; printable && k < n; k++) printable = sysname[k] >= 0x20 && sysname[k] <= 0x7e;
  if (!printable) {
    strcpy(out, "unknown");
    return;
  }
  for (size_t k = 0; k <= n; k++) {
    char c = sysname[k];
    out[k] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
  }
}

static agc_value builtin_os(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)args;
  (void)span;
  char sysname[AGC_OS_NAME_MAX], name[AGC_OS_NAME_MAX];
  agc_system_os_name(agc_system_sysname(sysname, sizeof sysname) ? sysname : NULL, name, sizeof name);
  return agc_string_value(agc_make_string(name, strlen(name), strlen(name)));
}

static agc_value builtin_hostname(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  size_t size = 256;
  char *name = NULL;
  int rc;
  do {
    free(name);
    name = malloc(size);
    if (!name) agc_out_of_memory();
    rc = agc_sys_hostname(name, &size);
  } while (rc == AGC_SYS_ENOBUFS);
  if (rc != 0) {
    free(name);
    return agc_system_error(vm, AGC_FAMILY_IO, "system: cannot read the host name", agc_net_errno(rc));
  }
  agc_string *text = agc_utf8_decode((const uint8_t *)name, strlen(name), "\xEF\xBF\xBD");
  free(name);
  return agc_result_value(true, agc_string_value(text));
}

/* The binary's path as main resolved it at start, so a binary replaced during the run (Linux shows it as
   "... (deleted)") keeps its first path; NULL in a VM that main did not start. */
static const char *executable_path; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

void agc_system_set_executable(const char *path) {
  char *copy = strdup(path);
  if (!copy) agc_out_of_memory();
  executable_path = copy;
}

static agc_value builtin_executable(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)args;
  (void)span;
  enum { MAX = 32768 };
  const char *path = executable_path;
  size_t len = path ? strlen(path) : 0;
  char *found = NULL;
  if (!path) {
    found = malloc(MAX);
    if (!found) agc_out_of_memory();
    len = MAX;
    /* A path that fills the buffer may have been cut short: it is not given. */
    if (agc_sys_exepath(found, &len) != 0 || len + 1 >= MAX) len = 0;
    path = found;
  }
  agc_value result = agc_string_value(agc_utf8_decode((const uint8_t *)path, len, "\xEF\xBF\xBD"));
  free(found);
  return result;
}

const agc_builtin agc_system_builtins[] = {
  {"System.env", 1, builtin_env, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"System.executable", 0, builtin_executable, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"System.hostname", 0, builtin_hostname, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"System.os", 0, builtin_os, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"System.pid", 0, builtin_pid, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
};

const size_t agc_system_builtin_count = sizeof agc_system_builtins / sizeof agc_system_builtins[0];
