/*
 * The C API of native modules (#1149): a shared library that exports agentica_native_init and calls the VM only
 * through the table of function pointers (an_api) that every call's env carries, so it links nothing from the
 * agentica binary. Values are opaque terms, read through checked getters. Version 1.7: short and dirty calls of
 * scalars, String, Bytes, List, Map, Optional, Result, the program's structs and enums (1.1), the module's resources
 * (1.2), an_blocking, for C libraries that switch stacks (1.3), errors with a kind and details (1.4), functions
 * whose resources do not come from their arguments, AN_FRESH (1.5), List[Float32] read and made as C floats, with
 * no term per item (1.6), and functions that run on the process's main thread, AN_MAIN (1.7), also inside a UI
 * toolkit's loop, and an_waker (1.7), which resumes a waiting task from any thread. The VM half is vm/native_module.c; this header is the contract, and it includes nothing of the VM.
 */
#ifndef AGENTICA_NATIVE_H
#define AGENTICA_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The API this header describes. The VM loads a module of the same major version and a minor version up to its own:
   an_api and an_module only grow at their end, which is a minor bump. */
#define AN_API_MAJOR 1
#define AN_API_MINOR 7

#if defined(_WIN32)
#define AN_EXPORT __declspec(dllexport)
#else
#define AN_EXPORT __attribute__((visibility("default")))
#endif

/* A value. Its layout is not part of the contract: read it only through the getters. A term is valid until the
   function that got or made it returns: keep it in C locals (the collector scans the C stack), never in static data,
   malloc memory or a resource. */
typedef struct {
  uint64_t opaque[2];
} an_term;

/* One call: the VM, the task and the failure of the call. Valid only during the call. */
typedef struct an_env an_env;

/* What a program makes with Native.waker() and a task waits on (API 1.7). A module knows it only by the functions
   below, and `ops` is theirs. */
typedef struct an_waker an_waker;
typedef struct {
  void (*retain)(an_waker *w);
  void (*release)(an_waker *w);
  void (*wake)(an_waker *w);
} an_waker_ops;
struct an_waker {
  const an_waker_ops *ops;
};

/* A List built one item at a time (an_list_begin, an_list_push, an_list_end), and a walk over a List or a Map. All
   three are opaque, live on the C stack and hold terms, so the rule of an_term applies to them. */
typedef struct {
  uint64_t opaque[8];
} an_list_builder;
typedef struct {
  uint64_t opaque[8];
} an_list_cursor;
typedef struct {
  uint64_t opaque[8];
} an_map_cursor;

/* A function of a module. ARGC is the arity of its signature and ARGV the arguments, each of the declared type at its
   top level (nested values are checked by the getters). Its result is the call's value, unless an_raise, an_badarg or
   a constructor failed during the call: then the call fails with RUNTIME-NATIVE-ERROR, whatever it returns. */
typedef an_term (*an_fn)(an_env *env, int argc, const an_term *argv);

/* The mode of a function (an_function.flags). A short function runs on the calling scheduler, at the same time as
   the calls of other schedulers, so it must be thread-safe; it may allocate and build large results, but never block,
   sleep, wait on I/O, call back into Agentica (a callback of an extern block that it starts runs nothing and gives
   zero) or run longer than about 100 microseconds. A dirty function (a compute def) runs on the compute pool while its
   task waits, and may block. Its arguments are the caller's values, read in place. An Int, Float, Bool or Void that it
   makes, none, and a variant without a payload are values at once and the getters read them; any other term that its
   constructors make (a String, Bytes, List, Map, some, ok, error, struct, variant with a payload or resource) is kept
   apart and becomes a value once it returns, so a getter gives false for it. Keep the C data of a resource that the
   call makes in its state, which an_resource_new gives. A task cancelled during a dirty call does not stop it: it runs
   to its end and its result is dropped. AN_FRESH, or'd with any mode (API 1.5), says that the resources a call makes
   do not come from its resource arguments, as a tensor that owns its data: a Native.arena that keeps one then keeps it
   alone, not every argument that led to it. With AN_FRESH, the module promises that each resource the function makes
   owns all its memory and never points into an argument's state: the arguments may be freed while the result lives,
   even during a call on the result. Without it a resource made by a call keeps the call's resource arguments alive in
   an arena. A running call holds its arguments either way. A main function (AN_MAIN, a main def, API 1.7) is a dirty
   one that runs on the main thread of the process, the thread that a UI toolkit wants: one call at a time, in the order
   the tasks made them, so a call that blocks holds up the next ones, and no other task; one that runs a toolkit's loop
   serves them meanwhile (an_main_attach). The VM blocks the stop signals (SIGTERM, SIGINT and the like) on that thread,
   and a child process that C starts there inherits the mask: reset it in the child. */
enum { AN_SHORT = 0, AN_DIRTY = 1, AN_FRESH = 2, AN_MAIN = 4 };

/* A row of the module's function table. NAME is the Agentica name (`autocommit?` included), SIGNATURE its canonical
   Agentica type, "(Int, String) -> List[Int]": parameters in parentheses separated by ", ", then " -> " and the
   result; Map[K, V] has ", " too. The VM binds a call only when the program declares the same name, the same
   signature, byte for byte, and the same mode. */
typedef struct {
  const char *name;
  const char *signature;
  an_fn fn;
  unsigned flags;
} an_function;

/* The kind of a type of a module (an_type.kind). */
enum { AN_STRUCT = 0, AN_ENUM = 1 };

/* A struct or enum of the program that the module's functions take or return (API 1.1). NAME is its bare name and
   SHAPE its fields or variants in declared order, with their canonical types: "id: Int, tags: List[String]" for a
   struct, "Null | Int(Int) | Pair(Int, Point)" for an enum. The VM binds a function only when the program declares
   every user type of its signature (nested ones too) with the same name, kind and shape, byte for byte. The index of
   the row in the module's table is the TYPE that an_struct, an_get_field, an_enum, an_get_variant and an_get_payload
   take; fields, variants and payloads count from 0 in declared order. Two rows of one name refuse the module
   (RUNTIME-NATIVE-LOAD). */
typedef struct {
  const char *name;
  int kind;
  const char *shape;
} an_type;

/* A resource of the module (API 1.2), a `resource NAME` line of the block: STATE is SIZE bytes of zeroed C memory that
   an_resource_new gives (SIZE 0 gives a valid pointer to no bytes) and that FREE (or NULL) frees, once: at
   Native.close, at the end of the task that owns it, at the end of the last call that holds it when it was closed
   meanwhile, or at the end of the run. FREE gets only the state (no env, no values), on a thread of the VM, and the
   VM frees the memory after it. FREE may run at the same time as calls of the module on other threads (never one
   that holds this resource), so what it shares with them must be thread-safe. The index of the row is the TYPE of
   an_resource_new and an_get_resource. Two rows of one name refuse the module (RUNTIME-NATIVE-LOAD). The state holds C
   data only, never a term: a per-connection cache of prepared statements lives there, and FREE of the connection
   finalizes them.
   The FREE of a resource that a main function made runs on the main thread, as a main call does: before any main call
   made once it is closed and no call holds it, and inside the an_main_drain of an attached loop. The resource
   arguments that it was made from are not freed before it, unless the row is AN_FRESH. The end of the run waits for
   these frees up to the flush limit (--flush-timeout), and after a stop signal not behind a main call that has no loop
   attached; a FREE that the main thread has not come to by then does not run, and nor does that of what its resource
   was made from. */
typedef struct {
  const char *name;
  size_t size;
  void (*free)(void *state);
} an_resource_type;

/* What agentica_native_init returns, in static memory. MAJOR, MINOR and SIZE are the API the module was built for
   (AN_API_MAJOR, AN_API_MINOR, sizeof(an_module)): fields are only ever added at the end, so SIZE tells the VM which
   ones a module has (a 1.0 module ends at function_count, a 1.1 one at type_count). LOAD runs once, right after
   agentica_native_init, and returns NULL, or a message that refuses the module (RUNTIME-NATIVE-LOAD). */
typedef struct an_module {
  uint32_t major, minor, size;
  const char *name;
  const char *(*load)(void);
  const an_function *functions;
  uint32_t function_count;
  const an_type *types;
  uint32_t type_count;
  const an_resource_type *resources;
  uint32_t resource_count;
} an_module;

/* The table of the VM's functions; each wrapper below calls one. Fields are only ever added at its end. */
typedef struct an_api {
  uint32_t major, minor, size;
  an_term (*make_int)(an_env *env, int64_t n);
  bool (*get_int)(an_env *env, an_term t, int64_t *n);
  an_term (*make_float)(an_env *env, double x);
  bool (*get_float)(an_env *env, an_term t, double *x);
  an_term (*make_bool)(an_env *env, bool b);
  bool (*get_bool)(an_env *env, an_term t, bool *b);
  an_term (*make_void)(an_env *env);
  an_term (*make_string)(an_env *env, const char *data, size_t len);
  bool (*get_string)(an_env *env, an_term t, const char **data, size_t *len);
  an_term (*make_bytes)(an_env *env, const void *data, size_t len);
  an_term (*bytes_fill)(an_env *env, size_t len, uint8_t **data);
  bool (*get_bytes)(an_env *env, an_term t, const uint8_t **data, size_t *len);
  an_term (*make_list)(an_env *env, const an_term *items, size_t n);
  void (*list_begin)(an_env *env, an_list_builder *b, size_t hint);
  void (*list_push)(an_env *env, an_list_builder *b, an_term item);
  an_term (*list_end)(an_env *env, an_list_builder *b);
  bool (*list_cursor)(an_env *env, an_term list, an_list_cursor *c, size_t *len);
  bool (*list_next)(an_env *env, an_list_cursor *c, an_term *item);
  an_term (*map_from)(an_env *env, const an_term *keys, const an_term *values, size_t n);
  an_term (*map_put)(an_env *env, an_term map, an_term key, an_term value);
  bool (*map_get)(an_env *env, an_term map, an_term key, an_term *value);
  bool (*map_cursor)(an_env *env, an_term map, an_map_cursor *c, size_t *len);
  bool (*map_next)(an_env *env, an_map_cursor *c, an_term *key, an_term *value);
  an_term (*make_none)(an_env *env);
  an_term (*make_some)(an_env *env, an_term value);
  bool (*get_optional)(an_env *env, an_term t, bool *some, an_term *value);
  an_term (*make_ok)(an_env *env, an_term value);
  an_term (*make_error)(an_env *env, const char *message, size_t len);
  bool (*get_result)(an_env *env, an_term t, bool *ok, an_term *value);
  an_term (*raise)(an_env *env, const char *message);
  an_term (*badarg)(an_env *env, int index);
  an_term (*make_struct)(an_env *env, uint32_t type, const an_term *fields);
  bool (*get_field)(an_env *env, an_term t, uint32_t type, uint32_t field, an_term *out);
  an_term (*make_enum)(an_env *env, uint32_t type, uint32_t variant, const an_term *payload);
  bool (*get_variant)(an_env *env, an_term t, uint32_t type, uint32_t *variant);
  bool (*get_payload)(an_env *env, an_term t, uint32_t type, uint32_t k, an_term *out);
  void *(*resource_new)(an_env *env, uint32_t type, an_term *out);
  bool (*get_resource)(an_env *env, an_term t, uint32_t type, void **state);
  void (*blocking)(an_env *env, void (*fn)(void *arg), void *arg);
  an_term (*make_error_kind)(an_env *env, const char *kind, const char *message, size_t len, const char *const *keys,
                             const char *const *values, size_t details);
  bool (*get_error)(an_env *env, an_term t, an_term *kind, an_term *message, an_term *details);
  int (*float32_run)(an_env *env, an_list_cursor *c, const float **data, size_t *n);
  an_term (*make_float32s)(an_env *env, const float *data, size_t n);
  bool (*main_attach)(an_env *env, void (*wake)(void *ctx), void (*quit)(void *ctx), void *ctx);
  bool (*main_drain)(an_env *env);
  bool (*get_waker)(an_env *env, an_term t, an_waker **w);
} an_api;

/* The one export of a module: the VM calls it once per run (a process runs one program), at the first call, with the
   table it will pass in every env (API->minor says which fields it has). */
typedef const an_module *(*an_init)(const an_api *api);

/* The number of rows of a table that is an array. */
#define AN_COUNT(TABLE) ((uint32_t)(sizeof(TABLE) / sizeof((TABLE)[0])))

/* Defines agentica_native_init for a module NAME with the function table FUNCTIONS and LOAD (or NULL); AN_MODULE_TYPES
   adds the type table TYPES; AN_MODULE_TABLES takes each table with its count (NULL, 0 for one the module does not
   have). AN_MODULE and AN_MODULE_TYPES count their tables with AN_COUNT, so each must be an array, not a pointer. */
#define AN_MODULE(NAME, FUNCTIONS, LOAD) AN_MODULE_TABLES(NAME, FUNCTIONS, AN_COUNT(FUNCTIONS), NULL, 0, NULL, 0, LOAD)
#define AN_MODULE_TYPES(NAME, FUNCTIONS, TYPES, LOAD) \
  AN_MODULE_TABLES(NAME, FUNCTIONS, AN_COUNT(FUNCTIONS), TYPES, AN_COUNT(TYPES), NULL, 0, LOAD)
#define AN_MODULE_TABLES(NAME, FUNCTIONS, FUNCTION_COUNT, TYPES, TYPE_COUNT, RESOURCES, RESOURCE_COUNT, LOAD) \
  AN_EXPORT const an_module *agentica_native_init(const an_api *api);                                       \
  AN_EXPORT const an_module *agentica_native_init(const an_api *api) {                                      \
    static const an_module an_module_value = {AN_API_MAJOR,   AN_API_MINOR, sizeof(an_module), NAME,        \
                                              LOAD,           FUNCTIONS,    FUNCTION_COUNT,    TYPES,       \
                                              TYPE_COUNT,     RESOURCES,    RESOURCE_COUNT};                \
    (void)api;                                                                                              \
    return &an_module_value;                                                                                \
  }

/* The table of the call: the VM's env starts with a pointer to it. */
static inline const an_api *an_api_of(an_env *env) { return *(const an_api *const *)(const void *)env; }

/* Scalars. Each getter returns false, and leaves its output alone, when the term is of another type. */
static inline an_term an_int(an_env *env, int64_t n) { return an_api_of(env)->make_int(env, n); }
static inline bool an_get_int(an_env *env, an_term t, int64_t *n) { return an_api_of(env)->get_int(env, t, n); }
static inline an_term an_float(an_env *env, double x) { return an_api_of(env)->make_float(env, x); }
static inline bool an_get_float(an_env *env, an_term t, double *x) { return an_api_of(env)->get_float(env, t, x); }
static inline an_term an_bool(an_env *env, bool b) { return an_api_of(env)->make_bool(env, b); }
static inline bool an_get_bool(an_env *env, an_term t, bool *b) { return an_api_of(env)->get_bool(env, t, b); }
static inline an_term an_void(an_env *env) { return an_api_of(env)->make_void(env); }

/* String: the data is UTF-8 (an_string fails the call on bad UTF-8) and has no NUL at its end. What an_get_string
   gives is borrowed, read-only, and lasts for the call: copy it to keep it. */
static inline an_term an_string(an_env *env, const char *data, size_t len) {
  return an_api_of(env)->make_string(env, data, len);
}
static inline bool an_get_string(an_env *env, an_term t, const char **data, size_t *len) {
  return an_api_of(env)->get_string(env, t, data, len);
}

/* Bytes. an_bytes_fill makes LEN zeroed bytes and gives where they are: write them before the function returns. */
static inline an_term an_bytes(an_env *env, const void *data, size_t len) {
  return an_api_of(env)->make_bytes(env, data, len);
}
static inline an_term an_bytes_fill(an_env *env, size_t len, uint8_t **data) {
  return an_api_of(env)->bytes_fill(env, len, data);
}
static inline bool an_get_bytes(an_env *env, an_term t, const uint8_t **data, size_t *len) {
  return an_api_of(env)->get_bytes(env, t, data, len);
}

/* List: an_list copies N items; a builder takes any number of pushes (HINT is the expected count); a cursor walks a
   List in order, and an_list_next returns false at its end. */
static inline an_term an_list(an_env *env, const an_term *items, size_t n) {
  return an_api_of(env)->make_list(env, items, n);
}
static inline void an_list_begin(an_env *env, an_list_builder *b, size_t hint) {
  an_api_of(env)->list_begin(env, b, hint);
}
static inline void an_list_push(an_env *env, an_list_builder *b, an_term item) {
  an_api_of(env)->list_push(env, b, item);
}
static inline an_term an_list_end(an_env *env, an_list_builder *b) { return an_api_of(env)->list_end(env, b); }
static inline bool an_list_cursor_begin(an_env *env, an_term list, an_list_cursor *c, size_t *len) {
  return an_api_of(env)->list_cursor(env, list, c, len);
}
static inline bool an_list_next(an_env *env, an_list_cursor *c, an_term *item) {
  return an_api_of(env)->list_next(env, c, item);
}

/* List[Float32] (API 1.6, an_api_of(env)->minor >= 6). A List[Float32] holds 4 bytes per item, so a function that
   takes or makes one reads and writes C floats, not a term per item. an_float32_run gives the next run of the items
   of a cursor that an_list_cursor_begin started over a List[Float32]: *DATA points at the *N next items, inside the
   list itself and in order, 4-byte aligned, read-only, valid until the function returns (copy them to keep them). A
   list is a chain of runs, which the VM joins when they lie one after the other, so one run is not always the whole
   list. It gives 1 for a run, 0 at the end of the list (an empty list included), and -1, leaving the cursor and the
   outputs alone, for a list that is not a List[Float32]. A run starts at the cursor, so it follows an_list_next.
   an_float32s makes a List[Float32] of the N items at DATA (NULL when N is 0; NULL for another N fails the call), which
   it copies and does not keep. The items are bit-exact binary32, NaN and Inf included. */
static inline int an_float32_run(an_env *env, an_list_cursor *c, const float **data, size_t *n) {
  return an_api_of(env)->float32_run(env, c, data, n);
}
static inline an_term an_float32s(an_env *env, const float *data, size_t n) {
  return an_api_of(env)->make_float32s(env, data, n);
}

/* Map: persistent, so an_map_put returns a new Map. A key is an Int, a String or a Bytes; another key fails the
   call. an_map_from builds one in a single pass (a row); a cursor walks the pairs in insertion order. */
static inline an_term an_map_from(an_env *env, const an_term *keys, const an_term *values, size_t n) {
  return an_api_of(env)->map_from(env, keys, values, n);
}
static inline an_term an_map_put(an_env *env, an_term map, an_term key, an_term value) {
  return an_api_of(env)->map_put(env, map, key, value);
}
static inline bool an_map_get(an_env *env, an_term map, an_term key, an_term *value) {
  return an_api_of(env)->map_get(env, map, key, value);
}
static inline bool an_map_cursor_begin(an_env *env, an_term map, an_map_cursor *c, size_t *len) {
  return an_api_of(env)->map_cursor(env, map, c, len);
}
static inline bool an_map_next(an_env *env, an_map_cursor *c, an_term *key, an_term *value) {
  return an_api_of(env)->map_next(env, c, key, value);
}

/* Optional and Result. an_error makes an Error of kind "error" with MESSAGE; an_get_result gives the message of an
   error as a String, so a module of API 1.3 or before reads errors as it always did. */
static inline an_term an_none(an_env *env) { return an_api_of(env)->make_none(env); }
static inline an_term an_some(an_env *env, an_term value) { return an_api_of(env)->make_some(env, value); }
static inline bool an_get_optional(an_env *env, an_term t, bool *some, an_term *value) {
  return an_api_of(env)->get_optional(env, t, some, value);
}
static inline an_term an_ok(an_env *env, an_term value) { return an_api_of(env)->make_ok(env, value); }
static inline an_term an_error(an_env *env, const char *message, size_t len) {
  return an_api_of(env)->make_error(env, message, len);
}
static inline bool an_get_result(an_env *env, an_term t, bool *ok, an_term *value) {
  return an_api_of(env)->get_result(env, t, ok, value);
}

/* Errors with a kind (API 1.4). an_error_kind makes error(MESSAGE, kind: KIND, details: {KEYS[k]: VALUES[k]}) with
   DETAILS pairs (KEYS and VALUES may be NULL when DETAILS is 0); a later key replaces an earlier one. KIND is a dotted
   name: segments of a-z, 0-9 and _, each starting with a letter, joined by single dots ("db", "db.constraint").
   KIND, every key and value are NUL terminated; MESSAGE is LEN bytes. A KIND that is not a dotted name, a NULL that
   is not allowed, or text that is not UTF-8 fails the call. an_get_error gives the kind, message (Strings) and
   details (a Map[String, String]) of a Result that is an error, each output may be NULL; false for another term,
   ok(...) included. It allocates nothing. */
static inline an_term an_error_kind(an_env *env, const char *kind, const char *message, size_t len,
                                    const char *const *keys, const char *const *values, size_t details) {
  return an_api_of(env)->make_error_kind(env, kind, message, len, keys, values, details);
}
static inline bool an_get_error(an_env *env, an_term t, an_term *kind, an_term *message, an_term *details) {
  return an_api_of(env)->get_error(env, t, kind, message, details);
}

/* Structs and enums of the module's type table (an_type). an_struct takes one term per field, in declared order;
   an_enum takes the variant's payload (NULL for a variant without one). A TYPE that is not a row of the table, or
   whose type the function's signature does not reach, a field or variant out of range, or a missing payload fails the
   call. The getters return false for a term of another type, or a field or payload out of range: an_get_variant gives
   the variant, an_get_payload its payload K. They allocate nothing. */
static inline an_term an_struct(an_env *env, uint32_t type, const an_term *fields) {
  return an_api_of(env)->make_struct(env, type, fields);
}
static inline bool an_get_field(an_env *env, an_term t, uint32_t type, uint32_t field, an_term *out) {
  return an_api_of(env)->get_field(env, t, type, field, out);
}
static inline an_term an_enum(an_env *env, uint32_t type, uint32_t variant, const an_term *payload) {
  return an_api_of(env)->make_enum(env, type, variant, payload);
}
static inline bool an_get_variant(an_env *env, an_term t, uint32_t type, uint32_t *variant) {
  return an_api_of(env)->get_variant(env, t, type, variant);
}
static inline bool an_get_payload(an_env *env, an_term t, uint32_t type, uint32_t k, an_term *out) {
  return an_api_of(env)->get_payload(env, t, type, k, out);
}

/* Resources of the module's resource table (an_resource_type), which the function's signature reaches.
   an_resource_new makes one of row TYPE, owned by the calling task, sets *OUT to it and gives its zeroed state; it
   gives NULL, sets *OUT to Void and fails the call for a type that the signature does not reach, and gives NULL and
   fails the call when OUT is NULL. an_get_resource gives the state of a
   resource of row TYPE that is an argument of the call (the VM holds each one open for the call, so it is never freed
   while C runs; a close meanwhile frees it after the call); false for another term, a resource that the call made
   included (its state is the pointer that an_resource_new gave). */
static inline void *an_resource_new(an_env *env, uint32_t type, an_term *out) {
  return an_api_of(env)->resource_new(env, type, out);
}
static inline bool an_get_resource(an_env *env, an_term t, uint32_t type, void **state) {
  return an_api_of(env)->get_resource(env, t, type, state);
}

/* Runs FN(ARG) out of the collector's way (API 1.3, an_api_of(env)->minor >= 3), in a short or a dirty call alike:
   for a C library that switches to a stack of its own (a coroutine, as MariaDB Connector/C's non-blocking calls run),
   where the collector must not stop the thread. FN may use the module's own memory, the state of a resource that
   an_get_resource or an_resource_new gave in this call (C memory the call holds), and read the bytes that
   an_get_string and an_get_bytes gave for arguments of this call before an_blocking (the VM keeps those arguments
   alive until the call returns, no longer: data that a C library keeps across calls, such as the query of a _start
   that a later _cont finishes, is copied into the resource state or other malloc memory). Nothing else of the VM: FN
   must not write GC memory, hold or make a term, or call any function of this API (an_blocking and an_raise
   included); doing so is undefined. It runs on the calling thread, so in a short call it stalls that scheduler as
   long as it runs: keep it as short as the call, and make a function that waits a compute def. */
static inline void an_blocking(an_env *env, void (*fn)(void *arg), void *arg) {
  an_api_of(env)->blocking(env, fn, arg);
}

/* The loop of a UI toolkit (API 1.7), inside one main function that blocks in it. Call an_main_attach before the loop,
   with both hooks; when it gives false, return without running the loop. The loop is attached until the function
   returns, with a failure too, and serves the other main calls and the frees of the main thread. A later main call may
   attach again. The hooks:
   - WAKE(CTX) posts to the loop, whose callback calls an_main_drain soon, on the main thread. One wake stands for all
     the work that comes before the next drain, so it must not be lost, and a drain may find nothing to do. WAKE never
     drains itself, which would run the calls out of order and inside each other.
   - QUIT(CTX) posts to the loop too, and that callback stops every loop that is open on the main thread, the modal
     ones too: it sets a flag and stops the innermost, and each function that ran a modal loop stops the next one when
     the flag is set. After it, open no other modal loop. The VM calls it once, when the run ends with the loop
     attached, but not when the run ends for lack of memory (--max-heap). The end waits for the function to return only
     when it holds a resource or frees wait for the main thread, up to the flush limit. A toolkit whose loop cannot be
     made to return may do nothing in QUIT: its function then holds no resource, and its windows stay inside the
     module.
   How to post and to stop on each system is on the page of native modules. A wake must also work inside a modal loop
   that a drain runs: on macOS signal a CFRunLoopSource, since the main dispatch queue does not nest.
   WAKE runs on any thread of the VM, also the main one inside an_main_attach and an_main_drain, so hold no lock that
   it takes while you call either, nor while C calls back into Agentica. QUIT runs on another thread. Both return at
   once, never wait for the main thread and call nothing of this API. A hook may run before an_main_attach returns and
   until the call has ended, and what it posted may run even later, in the next loop. So CTX, the event source and the
   loop object live in static memory or in the state of a resource argument that a main function made, never in a
   local, and the function does not release them. The FREE of that resource first removes what was posted.
   an_main_drain runs what waits, in order. Call it promptly: tasks wait for these calls, and a cancelled one keeps its
   resources until a drain comes to it. A main call that runs a modal loop gets a wake for the work behind it and
   drains inside itself, with its own env or that of the attached function; past 32 drains inside each other the work
   waits for an outer one. A posted wake may come after the loop: keep the env behind CTX, set it to NULL before the
   function returns, and skip the drain when it is NULL. A drain with no loop attached gives false.
   Outside a main function both fail the call; so does an attach with a NULL hook, a second one at a time, or one while
   the run ends. With the env of a main call on another thread they give false alone.
   The toolkit must never call exit(): the VM would not end the run ([NSApp terminate:] does; see the page). */
static inline bool an_main_attach(an_env *env, void (*wake)(void *ctx), void (*quit)(void *ctx), void *ctx) {
  return an_api_of(env)->main_attach(env, wake, quit, ctx);
}
static inline bool an_main_drain(an_env *env) { return an_api_of(env)->main_drain(env); }

/* Wakers (API 1.7): how C tells tasks that something happened. The module keeps its events in a queue of its own; the
   task calls waker.wait(timeout_ms), and then a short function that takes all of them. an_get_waker gives the waker
   of an argument, for the call: false for another term. To keep it, call an_waker_retain in the call, and
   an_waker_release once when done.
   These three need no env and run on any thread, a thread of the module included, also while the run ends and after:
   then a wake does nothing. an_waker_wake ends every wait there is now with ok; with none, it is kept and ends the next
   one, and many kept wakes count as one, so put the event in the queue first and then wake. A wait may also end with
   nothing new in the queue. None of them waits for the program, but they may take a short lock and allocate, so not
   from a signal handler or a real-time audio thread. */
static inline bool an_get_waker(an_env *env, an_term t, an_waker **w) { return an_api_of(env)->get_waker(env, t, w); }
static inline void an_waker_retain(an_waker *w) { w->ops->retain(w); }
static inline void an_waker_release(an_waker *w) { w->ops->release(w); }
static inline void an_waker_wake(an_waker *w) { w->ops->wake(w); }

/* Failures: the call fails with RUNTIME-NATIVE-ERROR once the function returns, with MESSAGE (copied now; NUL
   terminated) or "argument INDEX + 1 is not valid". The first failure of a call wins. Both return Void, so a function
   can `return an_raise(env, "...")`. */
static inline an_term an_raise(an_env *env, const char *message) { return an_api_of(env)->raise(env, message); }
static inline an_term an_badarg(an_env *env, int index) { return an_api_of(env)->badarg(env, index); }

#ifdef __cplusplus
}
#endif

#endif
