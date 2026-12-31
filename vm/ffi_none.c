/*
 * The native calls of a build without libffi (every system but Linux, macOS
 * and Windows x64): nothing can be prepared, so a program
 * with extern functions is refused at load (agc_ffi_refusal). Adapter layer;
 * the other half is ffi_libffi.c.
 */
#ifndef AGC_FFI
#include "ffi_os.h"

#include <stdio.h>

bool agc_ffi_supported(void) { return false; }

agc_ffi_call *agc_ffi_prepare(const char *library, const char *symbol, agc_c_type result, const agc_c_type *params,
                              uint32_t count, uint32_t fixed, agc_c_struct *result_struct,
                              agc_c_struct *const *structs, char *error, size_t size) {
  (void)library;
  (void)symbol;
  (void)result;
  (void)params;
  (void)count;
  (void)fixed;
  (void)result_struct;
  (void)structs;
  snprintf(error, size, "native calls are not supported on this system yet");
  return NULL;
}

bool agc_ffi_layout(agc_c_struct *s) {
  (void)s;
  return false;
}

void *agc_ffi_open(const char *library, char *error, size_t size) {
  (void)library;
  snprintf(error, size, "native calls are not supported on this system yet");
  return NULL;
}

void agc_ffi_release(void *hold) { (void)hold; }

void *agc_ffi_held_symbol(void *hold, const char *library, const char *symbol, char *error, size_t size) {
  (void)hold;
  return agc_ffi_symbol(library, symbol, error, size);
}

bool agc_ffi_has_function(const char *library, const char *symbol) {
  (void)library;
  (void)symbol;
  return false;
}

void *agc_ffi_symbol(const char *library, const char *symbol, char *error, size_t size) {
  (void)library;
  (void)symbol;
  snprintf(error, size, "native calls are not supported on this system yet");
  return NULL;
}

void agc_ffi_discard(agc_ffi_call *call) { (void)call; }

void agc_ffi_invoke(agc_ffi_call *call, void *fn, agc_c_value *args, agc_c_value *result) {
  (void)call;
  (void)fn;
  (void)args;
  (void)result;
}

agc_ffi_closure *agc_ffi_closure_new(agc_c_type result, const agc_c_type *params, uint32_t count,
                                     agc_ffi_handler handler, void *data, char *error, size_t size) {
  (void)result;
  (void)params;
  (void)count;
  (void)handler;
  (void)data;
  snprintf(error, size, "native calls are not supported on this system yet");
  return NULL;
}

void *agc_ffi_closure_code(const agc_ffi_closure *closure) {
  (void)closure;
  return NULL;
}

#endif
