/*
 * The value API that every layer uses: the tagged value type, the program
 * tables, agc_opcode, the memory functions and the Json value API. Layer
 * header: the core, the services and the adapters all include it. Design:
 * docs/vm/15-layers.md §15.4.
 */
#ifndef AGC_VALUE_H
#define AGC_VALUE_H

#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "cchecker.h"
#include "error_kinds.h"
#include "trace.h"

/* The first four bytes of every .agcb file. */
#define AGC_MAGIC "AGCB"
#define AGC_FORMAT_VERSION 6
#define AGC_MAX_FILE_BYTES ((size_t)256 * 1024 * 1024)
/* The calls that nest in a task: without --max-depth, and the most it takes. A frame is 32 bytes and 16 for each of its
   registers, and the arrays grow by copying, so the most peaks near 200 MB for a small function. One of more than 16
   registers meets AGC_MAX_REGISTERS first. */
#define AGC_DEFAULT_DEPTH 10000
#define AGC_DEPTH_LIMIT 1000000
#define AGC_MAX_REGISTERS ((size_t)1 << 24)
#define AGC_MAX_MAP_CHUNK 255u
#define AGC_MAX_TYPES 65535u
#define AGC_MAX_GLOBALS 65535u
#define AGC_MAX_TYPE_DEPTH 1024u
#define AGC_SCALAR_TEXT 48
_Static_assert(AGC_SCALAR_TEXT >= 44, "range text needs 44 bytes");
#define AGC_MAX_READ_BYTES ((int64_t)1024 * 1024)
#define AGC_MAX_LIST_COUNT ((int64_t)1024 * 1024)
#define AGC_LIST_WIDTH 32
#define AGC_TURN_STEPS 2000
#define AGC_COST_BYTES 64

/* The payload of a Void Globals slot that a crashed init function of a session did not set (vm/session.c): a read of
   it fails that task with RUNTIME-NO-VALUE (vm/task.c), not with the fatal RUNTIME-INTERNAL of a slot never set. */
#define AGC_GLOBAL_FAILED 1

typedef enum {
  AGC_T_VOID = 0, AGC_T_NIL, AGC_T_BOOL, AGC_T_INT, AGC_T_FLOAT, AGC_T_STRING, AGC_T_LIST, AGC_T_MAP, AGC_T_STRUCT, AGC_T_ENUM, AGC_T_RESULT, AGC_T_FN, AGC_T_RANGE, AGC_T_JSON, AGC_T_HANDLE, AGC_T_TASK, AGC_T_PROCESS, AGC_T_SOCKET, AGC_T_LISTENER, AGC_T_TEST, AGC_T_HTTP_SERVER, AGC_T_CHANNEL, AGC_T_SET, AGC_T_LAZY, AGC_T_C_POINTER, AGC_T_C_RESOURCE, AGC_T_ATS, AGC_T_BYTES, AGC_T_TLS_CONTEXT, AGC_T_MUTEX, AGC_T_ADDRESS, AGC_T_BUILDER, AGC_T_REF, AGC_T_UINT64, AGC_T_FLOAT32, AGC_T_PKEY, AGC_T_UDP, AGC_T_WAKER
} agc_tag;

typedef struct {
  uint32_t tag;
  union { bool b; int64_t i; double f; void *p; } as;
} agc_value;

static inline uint64_t agc_value_word(agc_value v) {
  uint64_t word;
  memcpy(&word, &v.as, sizeof word);
  return word;
}

_Static_assert(sizeof(agc_value) == 16 && offsetof(agc_value, as) == 8 && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
               "agc_word_value builds a value from its two 8-byte words");

static inline agc_value agc_word_value(uint32_t tag, uint64_t word) {
  const uint64_t image[2] = {tag, word};
  agc_value v;
  memcpy(&v, image, sizeof v);
  return v;
}

typedef struct {
  size_t bytes, chars;
  char data[];
} agc_string;

/* A Bytes value: an immutable byte string, one atomic block (no pointers for the collector to scan). Nothing writes
   data after the value is returned; the empty one is agc_empty_bytes. */
typedef struct {
  size_t len;
  uint8_t data[];
} agc_bytes;

typedef struct agc_list agc_list;

/* `evacuated` counts the items an evacuation has already seen (agc_list_builder_evac). */
typedef struct {
  agc_list *out;
  char *next, *stop, *after;
  size_t n, leaf, evacuated;
  uint32_t kind;
} agc_list_builder;

typedef struct {
  const agc_list *list;
  size_t index, start, end;
  const char *chunk;
  uint32_t kind;
} agc_list_cursor;

typedef struct agc_hamt agc_hamt;

/* A cell of a map's key list. seq is the insertion number of the key and hash
   its hash: the cell is dead once its seq is in the map's dropped list. */
typedef struct agc_keys {
  agc_value key;
  struct agc_keys *next;
  uint64_t seq, hash;
} agc_keys;

/* A seq of a deleted key, in a map's list of them. */
typedef struct agc_seqs {
  uint64_t seq;
  struct agc_seqs *next;
} agc_seqs;

/* A Map. A Set is the same struct under AGC_T_SET with every value nil, so it
   shares the HAMT, the first-insertion order and the persistence of map.c.
   reversed holds size live cells and dead cells of deleted keys; dropped holds
   the seqs of the dead cells (dead of them, never more than size); next_seq
   numbers the next new key. */
typedef struct {
  size_t size, dead;
  agc_hamt *table;
  agc_keys *reversed;
  agc_seqs *dropped;
  uint64_t next_seq;
} agc_map;

/* The seqs of a map's dead key cells, from its dropped list: a cell is live unless its seq is there (a key put back
   after a delete gets a new seq, so only its old cell is dead). Building the set costs O(dead), not O(size). When the
   seqs are dense, a bitmap over [lo, hi) answers; when they are sparse, they are sorted from high to low and merged
   with the walk of the key list, whose seqs fall. Private to vm/map.c; it is here only so a walk can hold one. */
typedef struct {
  uint64_t *seqs, *bits;
  uint64_t lo, hi;
  size_t n, at;
} agc_seq_set;

/* A walk over the live keys of map a, newest first, with each key's value in a and in b (agc_map_pairs_begin and
   agc_map_pairs_next): one pair at a time, so a caller never holds every pair at once. It holds GC pointers, so it
   lives on the C stack or in agc_alloc memory. missing is set when the walk ended at a key of a that b lacks. */
typedef struct {
  const agc_map *a, *b;
  const agc_keys *cell;
  agc_seq_set dead;
  bool missing;
} agc_map_pairs;

typedef struct {
  uint32_t type, n;
  agc_value fields[];
} agc_struct;

typedef struct {
  uint32_t variant, n;
  agc_value payload[];
} agc_enum;

typedef struct {
  bool ok;
  agc_value value;
} agc_result;

typedef struct {
  uint32_t function, n;
  agc_value captured[];
} agc_fn;

typedef struct {
  int64_t start, end;
  bool exclusive;
} agc_range;

typedef enum {
  AGC_JSON_NULL, AGC_JSON_BOOL, AGC_JSON_INT, AGC_JSON_BIG, AGC_JSON_FLOAT, AGC_JSON_STRING, AGC_JSON_ARRAY, AGC_JSON_OBJECT
} agc_json_kind;

typedef struct {
  agc_string *key;
  agc_value value;
} agc_json_member;

/* An object keeps its members in the order they came (the first place of a repeated key, with its last value), as
   Ruby's JSON does, and `sorted` holds the same members by key for agc_json_find: `members` itself when they are in
   key order, NULL for a small object (at most 8 members), which a lookup scans. A float parsed from text whose double
   is halfway between two binary32 values keeps in `count` the side of that double its text was on (AGC_JSON_ABOVE or
   AGC_JSON_BELOW; 0 when the text is the double), so that a Float32 read from it rounds the text, not the double. */
enum { AGC_JSON_ABOVE = 1, AGC_JSON_BELOW };

typedef struct {
  agc_json_kind kind;
  agc_value scalar;
  size_t count;
  agc_json_member *members;
  agc_json_member *sorted;
} agc_json;

typedef struct {
  char *data;
  size_t len, cap;
} agc_json_buffer;

typedef enum {
  AGC_OP_MOVE, AGC_OP_CONST, AGC_OP_STEP,
  AGC_OP_ADD_I, AGC_OP_SUB_I, AGC_OP_MUL_I, AGC_OP_DIV_I, AGC_OP_MOD_I, AGC_OP_NEG_I,
  AGC_OP_NOT, AGC_OP_LT_I, AGC_OP_LE_I, AGC_OP_EQ, AGC_OP_NE,
  AGC_OP_JUMP, AGC_OP_JUMP_IF_FALSE, AGC_OP_JUMP_IF_TRUE,
  AGC_OP_CALL, AGC_OP_CALL_BUILTIN, AGC_OP_RETURN,
  AGC_OP_ADD_F, AGC_OP_SUB_F, AGC_OP_MUL_F, AGC_OP_DIV_F, AGC_OP_NEG_F, AGC_OP_LT_F, AGC_OP_LE_F,
  AGC_OP_CONCAT, AGC_OP_TO_TEXT, AGC_OP_INSPECT,
  AGC_OP_LIST, AGC_OP_LIST_LEN, AGC_OP_LIST_GET,
  AGC_OP_STRUCT, AGC_OP_FIELD, AGC_OP_ENUM, AGC_OP_IS_VARIANT, AGC_OP_PAYLOAD, AGC_OP_SAME,
  AGC_OP_TAIL_CALL,
  AGC_OP_TRY, AGC_OP_IS_OK, AGC_OP_RESULT_VALUE,
  AGC_OP_MAP, AGC_OP_MAP_GET,
  AGC_OP_CALL_VALUE, AGC_OP_CLOSURE,
  AGC_OP_RANGE, AGC_OP_RANGE_BOUNDS,
  AGC_OP_STRUCT_WITH,
  AGC_OP_GLOBAL, AGC_OP_GLOBAL_SET,
  AGC_OP_TRY_STEP,
  AGC_OP_JUMP_VARIANT,
  AGC_OP_NO_MATCH,
  AGC_OP_ADD_U, AGC_OP_SUB_U, AGC_OP_MUL_U, AGC_OP_DIV_U, AGC_OP_MOD_U, AGC_OP_LT_U, AGC_OP_LE_U,
  AGC_OP_COUNT
} agc_opcode;

/* A STEP, CONST or FIELD fused with the instruction after it (docs/vm/03-ir-and-bytecode.md §4.2). Only the loader
   writes these, after it has checked the file, on one whose next instruction has the opcode in the name (ARITH_I:
   ADD_I, SUB_I or MUL_I); that instruction stays in place. AGC_FUSED_STEP_CONST_* is a STEP before a fused CONST, so
   the three run in one dispatch, and AGC_FUSED_STEP_FIELD_FIELD one before a fused FIELD. The STEP forms come first,
   then the CONST forms (AGC_FUSED_CONST_FIRST), then FIELD_FIELD, for agc_plain_op. A file never holds them: the
   loader rejects them as unknown opcodes. */
typedef enum {
  AGC_FUSED_STEP_MOVE = AGC_OP_COUNT, AGC_FUSED_STEP_CONST, AGC_FUSED_STEP_FIELD, AGC_FUSED_STEP_LIST_GET,
  AGC_FUSED_STEP_IS_VARIANT, AGC_FUSED_STEP_GLOBAL, AGC_FUSED_STEP_ARITH_I, AGC_FUSED_STEP_LT_I,
  AGC_FUSED_STEP_RETURN,
  AGC_FUSED_STEP_CONST_ARITH_I, AGC_FUSED_STEP_CONST_DIV_I, AGC_FUSED_STEP_CONST_MOD_I, AGC_FUSED_STEP_CONST_LT_I,
  AGC_FUSED_STEP_CONST_LE_I, AGC_FUSED_STEP_CONST_EQ, AGC_FUSED_STEP_CONST_NE, AGC_FUSED_STEP_FIELD_FIELD,
  AGC_FUSED_CONST_ARITH_I, AGC_FUSED_CONST_DIV_I, AGC_FUSED_CONST_MOD_I, AGC_FUSED_CONST_LT_I, AGC_FUSED_CONST_LE_I,
  AGC_FUSED_CONST_EQ, AGC_FUSED_CONST_NE,
  AGC_FUSED_FIELD_FIELD,
  AGC_FUSED_END,
  AGC_FUSED_CONST_FIRST = AGC_FUSED_CONST_ARITH_I
} agc_fused_opcode;
_Static_assert(AGC_FUSED_STEP_FIELD_FIELD < AGC_FUSED_CONST_FIRST, "the STEP forms come before the CONST forms");
_Static_assert(AGC_FUSED_FIELD_FIELD + 1 == AGC_FUSED_END, "FIELD_FIELD comes last, after the CONST forms");

typedef struct { uint16_t op, a, b, c; } agc_instr;

typedef struct { uint32_t source, start_line, start_column, end_line, end_column; } agc_span;

typedef struct {
  agc_string *name;
  /* The name as the file stores it, without the "./" of a user file in a std/ folder: name until
     agc_program_set_source_root joins a folder to name. The location of an error uses it (agc_error_location), so the
     text is the same on every machine and leaks no folder of the host. */
  agc_string *stored;
  agc_string *text;
  uint32_t lines;
  uint32_t *line_start;
  uint32_t *line_chars;
  /* Not the program's own code: std/, the prelude or a fetched package. The loader sets it from the stored name, which
     agc_program_set_source_root may join to a folder later; --coverage leaves these out (vm/cover.c). */
  bool library;
} agc_source;

typedef struct agc_vm agc_vm;
typedef struct agc_task agc_task;
typedef struct agc_resource agc_resource;
typedef struct agc_channel agc_channel;

typedef struct {
  agc_resource *reader, *writer;
} agc_lines;

typedef struct {
  agc_resource *state, *reader, *writer;
  agc_lines channel;
} agc_process;

typedef struct {
  agc_resource *state, *reader, *writer;
} agc_socket;

typedef struct {
  agc_resource *state;
  int64_t port;
} agc_listener;

/* A UDP.Socket (vm/udp.c): its resource, the lock that keeps one UDP.recvfrom at a time, and its bound port. */
typedef struct {
  agc_resource *state, *reader;
  int64_t port;
} agc_udp_socket;

/* The builtin record Error (#671) as the catalog lays it out: kind, message, code (Optional[Int]), details
   (Map[String, String]), cause (Optional[Error]) and location ("path:line:col"). Equality compares the fields before
   AGC_ERROR_LOCATION. A file may declare a struct of this name and shape with any values in it, so every reader takes
   the fields through the checked accessors. */
#define AGC_ERROR_FIELDS 6
#define AGC_ERROR_KIND 0
#define AGC_ERROR_MESSAGE 1
#define AGC_ERROR_CODE 2
#define AGC_ERROR_DETAILS 3
#define AGC_ERROR_CAUSE 4
#define AGC_ERROR_LOCATION 5

/* The records of the Time family (#985) that vm/dates.c builds and reads, as indexes of agc_program.time_structs, in the
   order of agc_time_structs (vm/builtins.c). */
#define AGC_TIME_DATE 0
#define AGC_TIME_OF_DAY 1
#define AGC_TIME_NAIVE 2
#define AGC_TIME_DATETIME 3
#define AGC_TIME_RECORDS 4

typedef struct {
  agc_resource *state;
  agc_value listener;
  agc_task *group;
  /* The deadline of a graceful stop (HttpWire.stop), -1 while the server accepts. Read and written under rt->sync. */
  int64_t stop_at;
} agc_http_server;

/* A TLS.Context (vm/tls_context.c): an atomic GC block (no GC pointer in it) with one count on the native TLS config
   of its role, which `release` gives back. It has no close: a Boehm finalizer gives the count back once no value
   reaches the block, run between turns (agc_gc_finalize_pending), never inside a collection; the sockets and
   listeners made from it hold counts of their own. The one GC finalizer of the VM
   (docs/vm/05-values-execution-builtins.md §5.3). */
typedef struct {
  void *config;
  void (*release)(void *config);
  bool server;
} agc_tls_context;

/* An OpenSSL.PKey (vm/crypto.c): an atomic GC block (no GC pointer in it) holding a native EVP_PKEY *, freed by
   `release` through a Boehm finalizer between turns (agc_gc_finalize_pending). `algorithm` is a static literal
   describing the key type (such as "Ed25519"); `kind` identifies the algorithm and `has_private` whether private key
   material is present. */
typedef struct agc_pkey {
  void *key;
  void (*release)(void *key);
  const char *algorithm;
  size_t encoded_size;
  uint8_t kind;
  bool has_private;
#ifdef AGC_NO_GC
  struct agc_pkey *next_owned;
#endif
} agc_pkey;

struct agc_ffi_call;

/* A resource of native code (vm/ffi.c): the non-NULL C pointer that an extern function declared `-> Name` returned, the
   prepared call of the free function of its block, its name as declared (IO.inspect prints it) and its registry entry,
   whose native is this struct and which holds the owner task (§14.5). `jobs` counts the compute calls that use it now
   (and the fast calls that hold it under rt->sync), directly or through a resource that comes from it (`up`), and
   the closed resources that come from it whose free waits for such a call (`carries`). A close marks it `closed` and
   takes it off its owner; the free runs then, or at the end of the last of those calls, so C never sees the pointer
   freed while another thread uses it. An owned buffer
   (Native.memory_pointer or Native.from_string) is one too, with `buffer` set: `pointer` is its malloc'd memory of
   `size` bytes, freed with free(), and `free` is NULL; the program sees it as a C.Pointer. A resource declared
   `free: C.Function` has its own free function at `free_at`, the address that the call which made it got (`free` is
   then a call prepared without a symbol); NULL for the others.
   A resource declared `free_ref:` (`by_ref`) gives its free function the address of `pointer`, where C may
   write NULL.
   A view of a buffer (Native.offset) is a buffer too, with `parent` set to the owned buffer whose memory it shows:
   `pointer` and `size` are the bytes from its offset to the parent's end, and it has no state, no owner and no
   `closed` of its own: the parent's closed, jobs and free stand for it. NULL for the others.
   A callback (Native.callback) has `callback` set to its data in GC memory, which this keeps alive while C may call
   it: `pointer` is the code that C calls, `free_at` the closure (agc_ffi_closure, malloc'd) that the free gives back,
   and `free` is NULL. NULL for the others.
   `up` is what a resource of an extern function comes from, the resource or owned buffer that the call which made it
   held (a database under its statement), less any that another of those comes from, and none for a function of a
   native module marked AN_FRESH; `ups` (`up_count` entries, GC memory) holds them instead when there were two or
   more, and `up` is then NULL. A call that holds the resource holds what it comes from that is still open, one level
   up. A resource closed while held (`carries`) holds its own in turn until its free, so a close of one of them
   during a compute call on the resource frees it at the end of that call. A link that points at a freed resource
   with at most one parent of its own is moved to that parent when it is read, so a chain keeps no freed links.
   `seen` marks a resource while a call's arguments are sorted out
   (agc_ffi_cache.walk). A resource of a native module (vm/native_module.c) has `row` set to its row of the module's
   resource table (an_resource_type): `pointer` is its malloc'd state, which agc_native_free_state frees, and `free`
   is NULL. `main`: a main def made it, so its free runs on the main thread, a moment after `freed` is set. NULL, 0 and
   false for the others. Changes under rt->sync, except `calls`: the fast calls
   (`def`, not compute) that use it now, pinned without the lock, as `jobs` holds for the others; a close leaves the
   free to the last of them. They read `up`, `ups` and `closed` without the lock too, so those four are atomic. */
typedef struct agc_c_resource {
  struct agc_c_resource *parent;
  _Atomic(struct agc_c_resource *) up;
  _Atomic(struct agc_c_resource **) ups;
  size_t up_count;
  uint64_t seen;
  bool carries;
  agc_resource *state;
  void *pointer;
  struct agc_ffi_call *free;
  void *free_at;
  void *callback;
  const void *row;
  const char *name;
  size_t size;
  uint32_t jobs;
  _Atomic uint32_t calls;
  _Atomic bool closed;
  bool freed, buffer, by_ref, main;
} agc_c_resource;

typedef struct {
  agc_string *name;
  agc_value body;
  uint32_t span;
} agc_test_case;

typedef agc_value (*agc_builtin_fn)(agc_vm *vm, agc_value *args, uint32_t span);

typedef enum {
  AGC_NATIVE_NONE, AGC_NATIVE_MAP, AGC_NATIVE_FILTER, AGC_NATIVE_REDUCE, AGC_NATIVE_EACH,
  AGC_NATIVE_ANY, AGC_NATIVE_ALL, AGC_NATIVE_SORT_BY,
  AGC_NATIVE_RANGE_EACH, AGC_NATIVE_TIMES, AGC_NATIVE_UPTO, AGC_NATIVE_DOWNTO, AGC_NATIVE_STEPPER
} agc_native_kind;

typedef enum { AGC_COST_NONE, AGC_COST_SIZE } agc_cost_rule;

/* The builtin that every extern function lowers to (vm/ffi.c). Every builtin whose name starts with AGC_NATIVE_PREFIX
   (it, the waits Native.wait_readable and wait_writable, Native.close, Native.closed?, Native.null, Native.null?,
   Native.pointer and the memory reads and writes) is native code: the loader notes whether a program imports one, so a run
   can refuse native code before it starts (agc_ffi_refusal). */
#define AGC_NATIVE_CALL "Native.call"
/* The same for a `main def`. A program that imports it runs in UI mode (agc_launch_run). */
#define AGC_NATIVE_CALL_MAIN "Native.call_main"
#define AGC_NATIVE_PREFIX "Native."
#define AGC_NATIVE_PREFIX_LEN (sizeof AGC_NATIVE_PREFIX - 1)

/* No public builtin may have a name that starts with "__": that prefix marks the prelude-only builtins
   (agc_builtin_prelude_only), which the loader accepts only in prelude functions. */
typedef struct {
  const char *name;
  uint32_t arity;
  agc_builtin_fn fn;
  agc_native_kind native;
  agc_cost_rule cost;
  /* The builtin reads or writes state that several schedulers can reach (tasks, channels, handle locks, the logger
     table, stdin, service state): the interpreter calls it with rt->sync held once the VM is shared (agc_share). The
     rest, such as strings, numbers, JSON, lists, maps and the file calls that name a path, run in parallel. A row that
     is not marked must touch none of that state. vm/tests/sync_test.c checks the marks of whole tables and of chosen
     rows; in a shared VM agc_sync_assert in the mutators of the shared lists (docs/vm/16-architecture.md §16.9) fails a
     run that reaches one without the lock, and make test-shared runs the programs that way. */
  bool shared;
  /* A plain C call: the builtin never parks (agc_io_start, agc_task_park), never starts a stepper or a block, never
     charges turn cost (agc_charge, nor a helper that charges, such as a map lookup that hashes a String key) and never
     counts a step or asks to yield; it only returns a value or fails with agc_fail. Its work is O(1) or bounded, so a
     builtin whose work grows with a String or a list (a compare, a copy, a UTF-8 walk) is not a leaf even when it
     charges nothing today. List.append and List.set copy the whole list only when a value's tag does not match a packed
     Int, Float or Float32 list (list_wide in vm/list.c), which typed code never reaches. CALL_BUILTIN then stores the result and
     goes on without the generic tail; compiled code calls it below a native call (agc_jit_call_leaf). A leaf may take
     rt->sync and drop it before it returns to read shared state (Native.closed?). A leaf row is never shared, has
     AGC_NATIVE_NONE and AGC_COST_NONE (vm/tests/sync_test.c checks the tables), and the sanitizer and GC-stress builds
     abort when a leaf call breaks the rule (AGC_LEAF_CHECK in vm/port.h). When unsure, leave a row unmarked. A row
     in plain_leaves (vm/jit/jit.c) must never agc_fail once its checks there pass, except one that compiled code runs
     inline and never calls (Bytes.at, agc_jit_inline). */
  bool leaf;
  /* A call that compiled code makes itself (agc_jit_call_builtin, vm/jit/jit.c), without leaving for the interpreter:
     the builtin returns a value or fails with agc_fail, and never parks (nor asks to retry), never starts a stepper,
     a block or a native frame, and never pushes or pops a frame. Unlike a leaf it may allocate a lot, do work that
     grows with its arguments, charge turn cost (AGC_COST_SIZE or agc_charge) and fail. A direct row is not a leaf,
     never shared and has AGC_NATIVE_NONE (vm/tests/sync_test.c checks the tables), and the builds of AGC_LEAF_CHECK
     abort when a direct call parks or starts a stepper. When unsure, leave a row unmarked: it then takes the
     INTERPRET exit. */
  bool direct;
  /* The call may park: the turn ends while it waits, for a channel, a task, a timer or stdin (the woken task runs the
     call again) or for an I/O job on the loop or the thread pool (files, paths, processes, sockets, a native call or
     wait). Not marked: the `shared` rows that never park (Channel.close, Task.cancel, the logger, ...), the output rows
     (puts, IO.print, ...), which park only while the output is backed up, and the steppers (File.each_line, Task.map,
     the Lazy terminals), whose call leaves the code once, however often they wait inside it. The `on` heuristic of the
     JIT weighs such a call (AGC_JIT_PARK_WEIGHT). A parking row is neither leaf nor direct and has AGC_NATIVE_NONE
     (vm/tests/sync_test.c checks the tables). */
  bool parks;
} agc_builtin;

/* prelude marks a function of the compiler prelude: its spans are not
   the user's, so a runtime error in it is reported at the call the user wrote (agc_fail). */
typedef struct {
  agc_string *name;
  uint32_t params, captures, registers, span, count;
  bool prelude;
  agc_instr *code;
  uint32_t *spans;
} agc_function;

/* A JSON field type. AGC_TYPE_JSON_FIELD is JSON.Field[T], an optional and nullable struct field (arg is T), and
   AGC_TYPE_OPTIONAL is Optional[T] (null or T, anywhere a type is); both point to an earlier type like List and Map.
   AGC_TYPE_ENUM is a user enum (arg is its index), like STRUCT a leaf of the table: its payload types are in the
   variants (agc_enum_def.payload_types). AGC_TYPE_INSTANCE is an instance of a generic struct (arg is its index in
   agc_program.instances), a leaf too: a struct of its struct index with the instance's field types. AGC_TYPE_INT8 to
   AGC_TYPE_UINT32 are the narrow integer types, scalars like INT: their values are Ints in the VM. AGC_TYPE_UINT64 and
   AGC_TYPE_FLOAT32 are scalars too, each with a tag of its own. AGC_TYPE_BYTES and AGC_TYPE_NIL are scalars that only
   Term.decode builds (JSON has neither), and AGC_TYPE_INT_MAP is a Map from Int (arg is the value type), which only
   Term.decode builds too: JSON.decode fails on all three. */
typedef enum {
  AGC_TYPE_INT, AGC_TYPE_FLOAT, AGC_TYPE_BOOL, AGC_TYPE_STRING, AGC_TYPE_LIST, AGC_TYPE_MAP, AGC_TYPE_STRUCT,
  AGC_TYPE_JSON_FIELD, AGC_TYPE_OPTIONAL, AGC_TYPE_ENUM, AGC_TYPE_INSTANCE, AGC_TYPE_INT8, AGC_TYPE_INT16,
  AGC_TYPE_INT32, AGC_TYPE_UINT8, AGC_TYPE_UINT16, AGC_TYPE_UINT32, AGC_TYPE_UINT64, AGC_TYPE_FLOAT32,
  AGC_TYPE_BYTES, AGC_TYPE_NIL, AGC_TYPE_INT_MAP
} agc_type_kind;

/* True for a kind of the type table with no operand: Int, Float, Bool, String, the sized integers, Float32, Bytes and
   Nil. */
static inline bool agc_type_scalar(uint32_t kind) {
  return kind < AGC_TYPE_LIST || (kind >= AGC_TYPE_INT8 && kind <= AGC_TYPE_NIL);
}

/* True for a narrow integer kind; *least and *greatest are its range. */
static inline bool agc_type_narrow(uint32_t kind, int64_t *least, int64_t *greatest) {
  static const int64_t ranges[][2] = {{INT8_MIN, INT8_MAX},   {INT16_MIN, INT16_MAX}, {INT32_MIN, INT32_MAX},
                                      {0, UINT8_MAX},         {0, UINT16_MAX},        {0, UINT32_MAX}};
  if (kind < AGC_TYPE_INT8 || kind > AGC_TYPE_UINT32) return false;
  *least = ranges[kind - AGC_TYPE_INT8][0];
  *greatest = ranges[kind - AGC_TYPE_INT8][1];
  return true;
}

/* The variants of the builtin JSON.Field enum, in table order from agc_program.json_field. */
enum { AGC_JSON_FIELD_ABSENT, AGC_JSON_FIELD_NULL, AGC_JSON_FIELD_VALUE };

/* The variants of the builtin JSON.Node enum, in table order from agc_program.json_node. */
enum {
  AGC_JSON_NODE_NULL, AGC_JSON_NODE_BOOL, AGC_JSON_NODE_INT, AGC_JSON_NODE_BIG_INT, AGC_JSON_NODE_FLOAT,
  AGC_JSON_NODE_STRING, AGC_JSON_NODE_ARRAY, AGC_JSON_NODE_OBJECT, AGC_JSON_NODE_COUNT
};

typedef struct {
  uint32_t kind, arg;
} agc_type;

typedef struct {
  agc_string *name;
  uint32_t count;
  /* json_root: a decodable struct whose linked name has a `[` (List[app.T]) stands for a List or Map target of
     JSON.decode, which decodes the root as its one field (the loader checks the count). No declared struct has one.
     It sits in the padding after count, so the struct keeps its size and the hot loop its code. */
  bool json_root;
  agc_string **fields;
  agc_string *json_name;
  uint32_t *field_types;
} agc_struct_def;

/* One struct update (`value.with(...)`): the struct it applies to and the
   fields it overwrites, strictly increasing and below that struct's field
   count. The loader checks both, so STRUCT_WITH indexes without a bounds test. */
typedef struct {
  uint32_t type, count;
  uint32_t *fields;
} agc_update_def;

/* json_name is set when JSON.decode may build the enum (the Decodable enums section, docs/vm/03-ir-and-bytecode.md
   4.6), else NULL; payload_types then holds one type index for each payload item of its variants, in order (the
   variant arities add up to its length). The variants are kept small: a file may have 65,535 of them. nullary is
   true when the enum has variants and none has a payload: JSON writes such a value as its variant name. */
typedef struct {
  agc_string *name;
  uint32_t first, count;
  agc_string *json_name;
  uint32_t *payload_types;
  bool nullary;
} agc_enum_def;

typedef struct {
  agc_string *name;
  uint32_t owner, arity;
  agc_enum *shared;
} agc_variant_def;

/* An instance of a generic struct that JSON.decode may build (Box[Int]): the struct, its linked name with the type
   arguments, and one type index for each field of the struct (the Instances section, docs/vm/03-ir-and-bytecode.md
   4.6). */
typedef struct {
  uint32_t struct_index;
  agc_string *json_name;
  uint32_t *field_types;
} agc_instance_def;

/* A field default of the Field defaults section: kind 0 for a field without one, 1 the constant `number`, 2 an empty
   List, 3 an empty Map, 4 the variant `number`, which has no payload. The loader checks that it fits the field type of
   the struct and of each of its instances. */
typedef struct {
  uint32_t kind, number;
} agc_field_default;

enum { AGC_DEFAULT_NONE, AGC_DEFAULT_CONSTANT, AGC_DEFAULT_LIST, AGC_DEFAULT_MAP, AGC_DEFAULT_VARIANT };

typedef struct {
  uint32_t source_count, span_count, constant_count, builtin_count, function_count, entry;
  uint32_t struct_count, type_count, enum_count, variant_count, max_fields, max_arity, update_count, global_count;
  agc_source *sources;
  agc_span *spans;
  agc_value *constants;
  agc_struct_def *structs;
  agc_type *types;
  agc_enum_def *enums;
  agc_variant_def *variants;
  agc_update_def *updates;
  /* The variant id of JSON.Field.Absent (Null and Value follow it), or UINT32_MAX when the program has no JSON.Field
     enum. The loader checks the enum's shape, so typed JSON and the encoders trust these three ids. */
  uint32_t json_field;
  /* The variant id of JSON.Node.Null (the other seven follow it), or UINT32_MAX when the program has no JSON.Node
     enum; the loader checks the shape. */
  uint32_t json_node;
  /* The variant id of Optional.None (Some follows it), or UINT32_MAX when the program has no builtin Optional enum.
     The loader checks the shape, so the encoders and typed JSON trust these two ids. */
  uint32_t optional;
  const agc_builtin **builtins;
  agc_function *functions;
  /* The index in builtins of the first native import (a name that starts with AGC_NATIVE_PREFIX), and of the first
     function that calls it, or UINT32_MAX. */
  uint32_t native_import, native_function;
  /* The program imports AGC_NATIVE_CALL_MAIN. */
  bool native_main;
  /* The Globals slots (module constants): global_count values in zeroed memory, so an unset slot has tag
     AGC_T_VOID. No module constant has type Void, so tag 0 means "never
     set"; a hand-made CONST of a Void and a GLOBAL_SET can unset a slot again.
     The only part of a loaded program that a run writes. The loader allows
     GLOBAL_SET only in the entry function, which has no backward jump and, in
     a file with slots, cannot be called, so each GLOBAL_SET runs at most once,
     in straight line, before main. After the entry tail-calls main the table
     is read-only and needs no lock. A hand-made entry could spawn a task
     before its last write, which only a multicore scheduler would turn into a
     race: docs/vm/10-io-multicore.md §10.2.3 says what that build must do. The
     table lives inside the program, allocated by the loader, so the collector
     scans it as it scans constants. A loaded program is run once; the slots
     keep their values after the run. */
  agc_value *globals;
  /* The struct instances that JSON.decode may build: the Instances section, after the decodable enums; none when the
     file has no such section. */
  uint32_t instance_count;
  agc_instance_def *instances;
  /* The defaults that JSON.decode gives a missing key: for each struct, NULL, or one entry for each field (the Field
     defaults section, last in the file). At the end, so the fields the interpreter reads keep their offsets. */
  agc_field_default **field_defaults;
  /* A session load (agc_load_session) may repeat a JSON name: a type declared again keeps its old entry. JSON.decode
     and JSON.schema then take their target only by its type index; a name is refused (vm/json.c). */
  bool json_names_repeat;
  /* The struct of each Time record (AGC_TIME_*), or UINT32_MAX for one the program lacks, which the constructors of
     vm/dates.c report: found by the loader (agc_time_structs), since a constructor is a leaf and must not scan the
     struct table. At the end, so the fields the interpreter reads keep their offsets. */
  uint32_t time_structs[AGC_TIME_RECORDS];
} agc_program;

typedef struct {
  uint64_t s[4];
} agc_random;

typedef struct {
  uint64_t collections, heap, free, since, total_ms;
} agc_gc_info;

void agc_init(void);
const char *agc_gc_unmap_parse(const char *text);
bool agc_gc_heap_parse(const char *text, size_t *bytes);
void agc_release_all(void);
void agc_set_alloc_limit(jmp_buf *target, size_t limit);
#ifdef AGC_NO_GC
/* Past the soft allocation limit (fuzz and test builds only): the interpreter jumps out at a later step. */
bool agc_alloc_over_limit(void);
void agc_alloc_limit_check(void);
#endif
CC_GC_ALLOC void *agc_alloc(size_t size);
CC_GC_ALLOC void *agc_alloc_atomic(size_t size);
size_t agc_size_add(size_t a, size_t b);
size_t agc_size_mul(size_t a, size_t b);
_Noreturn void agc_out_of_memory(void);
/* --max-heap: the collector's heap may not grow past BYTES (0 is no limit), and memory counted with agc_heap_room
   counts too. Set once, before the program's threads start. Reaching it ends the process with one line that carries
   RUNTIME-HEAP-LIMIT (a JSON object when JSON is set) and status 70, as out of memory does. */
void agc_heap_limit_set(size_t bytes, bool json);
size_t agc_heap_limit(void);
/* Whether OUTSIDE bytes, held outside the collector's heap, fit under the limit; it may collect to find out. */
bool agc_heap_room(size_t outside);
/* With a limit, whether the memory in use is near it: a holder of memory that no collection frees lets it go. */
bool agc_heap_tight(void);
/* The count of that memory for the whole process: agc_heap_take adds BYTES and ends the run when they do not fit
   (agc_heap_limit_reached), agc_heap_give takes them off. */
void agc_heap_take(size_t bytes);
/* For native memory of a size known before it is taken: adds BYTES if they fit, else adds nothing and gives false, and
   the caller tells the program (an error Result, or a failure of the task). Same thread rule as agc_heap_room;
   agc_heap_give, on any thread. */
bool agc_heap_try(size_t bytes);
void agc_heap_give(size_t bytes);
_Noreturn void agc_heap_limit_reached(void);
unsigned agc_gc_version(void);
void agc_gc_allow_threads(void);
bool agc_gc_thread_enter(void);
void agc_gc_thread_leave(void);
void agc_gc_blocking(void (*fn)(void *arg), void *arg);
/* The stack that agc_gc_clear_stack clears: for the frames of an idle scheduler's wait, and for uv__io_poll with its event
   array (32 KiB on macOS). */
#define AGC_CLEAR_IDLE ((size_t)8 << 10)
#define AGC_CLEAR_POLL ((size_t)40 << 10)
void agc_gc_clear_stack(size_t size);
void agc_gc_pause(void);
void agc_gc_resume(void);
bool agc_gc_stats(agc_gc_info *info);
/* How many collections have run, read without the collector's lock: a caller compares two reads to see that one ran
   in between, and a read that is late by one only acts a turn later. Zero without a collector. */
uint64_t agc_gc_number(void);
void agc_gc_measure(void);
void agc_gc_collect(void);
void agc_gc_start(void);
/* Memory outside the collector that points into it: at each collection MORE hands each range to `push`, with the
   collector's lock held. agc_gc_locked runs FN under that lock, so what MORE reads changes only there; FN allocates
   nothing from the collector. */
typedef void (*agc_gc_roots_fn)(void (*push)(char *start, char *end));
void agc_gc_roots(agc_gc_roots_fn more);
void agc_gc_locked(void (*fn)(void *arg), void *arg);
/* Gives back an object that the caller made with agc_alloc and that nothing else reaches, so its memory is reused
   before the next collection. A stale copy of the pointer on a stack is harmless while nothing reads through it. The
   fuzz build keeps the block, since agc_release_all frees it. */
void agc_free(void *object);

/* What the calling thread allocated while it counted (the gc trace): objects and bytes with pointers (agc_alloc),
   without (agc_alloc_atomic), those of AGC_LARGE_OBJECT bytes or more of either kind, and what it gave back with
   agc_free (in the collector's block sizes; none counted without the collector). */
#define AGC_LARGE_OBJECT ((size_t)64 * 1024)
typedef struct {
  uint64_t scanned_objects, scanned_bytes, atomic_objects, atomic_bytes, large_objects, large_bytes, freed_objects,
    freed_bytes;
} agc_alloc_counts;
void agc_alloc_count_start(void);
agc_alloc_counts agc_alloc_count_end(void);

/* The young space of a task (vm/nursery.c): a bump region in a chunk that the collector gave, for each kind of
   object (with pointers, and atomic). `early` counts the young bytes the task allocated before it took a chunk.
   `region` (an array of the collector, made with the first chunk) holds the `regions` parts of chunks that the task
   has bumped in since its last evacuation: what an evacuation copies out. */
#define AGC_YOUNG_SMALL ((size_t)4096)
/* An object of the collector from this size on counts for the window of the task that makes or receives it. */
#define AGC_YOUNG_BIG ((size_t)2048)
typedef struct {
  char *next, *end;
  size_t size;
} agc_young_space;
/* `pool`: zero, or which chunks of a pool take the chunk that ends at `end` once the part is let go. */
typedef struct {
  char *start, *end;
  uint32_t pool;
} agc_young_region;
/* The chunks that the tasks of a scheduler let go, up to two of each size and kind and AGC_YOUNG_POOL bytes in all,
   for the next task that needs one (vm/nursery.c). The collector reaches them through here: the pool is in an object
   of the collector (agc_vm). */
#define AGC_YOUNG_SIZES 6
#define AGC_YOUNG_SPARE 2
#define AGC_YOUNG_POOL ((size_t)4 * 1024 * 1024)
typedef struct {
  char *chunk[2][AGC_YOUNG_SIZES][AGC_YOUNG_SPARE];
  size_t bytes;
} agc_young_pool;
typedef struct {
  const void *from;
  void *to;
} agc_evac_pair;
/* What only a task with chunks needs, made with its first chunk, so that a task without them stays small. */
typedef struct {
  /* Where the bytes bumped in each chunk of the window start, and the bytes bumped in the parts that take no more. */
  char *scanned_start, *atomic_start;
  size_t full;
  /* The bytes of the chunks it holds. They are in the sum of the runtime (agc_young.sum) unless `uncounted`: a
     parked task that kept chunks (agc_young_parked), which cannot give them back until it runs. */
  size_t taken;
  bool uncounted;
  /* The bytes of the big objects that the task made in the collector or received in the turns of this window, which
     the window's values may keep alive (agc_young_settle). In the sum of the runtime with `taken`. */
  size_t large;
  /* agc_gc_number when the window began, or when a collection last made an evacuation due (agc_young_collected). */
  uint64_t collection;
  /* The address, complemented so that it keeps nothing alive, of the last big value received, and the collection it
     came after: until the next one the address names the same value (agc_young_received). */
  uintptr_t received;
  uint64_t received_in;
  /* The copy of each object that left the window, by an escape or the evacuation. */
  agc_evac_pair *table;
  size_t cap, used;
  /* The task's registers or frames had much more room than they need at the last evacuation (evacuate, vm/task.c). */
  bool oversized;
} agc_young_window;
typedef struct {
  agc_young_space scanned, atomic;
  uint64_t early;
  agc_young_region *region;
  agc_young_window *window;
  uint32_t regions, region_cap;
  /* `chunks`: the task has made `early` bytes, so since the start of a turn it takes chunks. */
  bool chunks;
  /* The task's id, for the report of the check mode. */
  uint64_t owner;
  /* The bytes of the chunks, and of the big objects (`large`), of the tasks of this runtime that can run
     (agc_runtime.young_taken); NULL counts none. */
  _Atomic size_t *sum;
  /* The bytes of the big objects that the task made in the collector (large_block, vm/value.c) or received in this
     turn. */
  size_t made;
} agc_young;
/* agc_alloc and agc_alloc_atomic for an immutable value: in the young space of the task that the thread runs, if any
   and if SIZE is under AGC_YOUNG_SMALL. The result must never go to agc_free, agc_weak_new or a finalizer. Inline, so
   that with young allocation off a constructor pays one load of a global more than agc_alloc, and no thread-local
   access (a call on macOS and MinGW). */
extern bool agc_young_on; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
extern _Thread_local agc_young *agc_young_current; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
void *agc_young_alloc(agc_young *young, size_t size, bool atomic);
static inline void *agc_alloc_young(size_t size) {
  agc_young *y;
  if (__builtin_expect(agc_young_on, 0) && (y = agc_young_current) != NULL)
    return agc_young_alloc(y, size, false);
  return agc_alloc(size);
}
void *agc_young_alloc_values(agc_young *young, size_t size);
static inline void *agc_alloc_young_values(size_t size) {
  agc_young *y;
  if (__builtin_expect(agc_young_on, 0) && (y = agc_young_current) != NULL) return agc_young_alloc_values(y, size);
  return agc_alloc(size);
}
static inline void *agc_alloc_young_atomic(size_t size) {
  agc_young *y;
  if (__builtin_expect(agc_young_on, 0) && (y = agc_young_current) != NULL)
    return agc_young_alloc(y, size, true);
  return agc_alloc_atomic(size);
}
/* Makes YOUNG the thread's young space and returns the one before (NULL outside a turn); with young allocation off it
   changes nothing. agc_young_leave puts the one before back. */
agc_young *agc_young_enter(agc_young *young);
void agc_young_leave(agc_young *outer);
/* Makes POOL the one that this thread's tasks let chunks go to and take them from, and returns the one before (NULL:
   chunks go back to the collector). agc_young_pool_clear empties it: before the thread waits for work. */
agc_young_pool *agc_young_pool_enter(agc_young_pool *pool);
/* The bytes of the chunks that the windows and the pools of every thread hold now. */
size_t agc_young_bytes(void);
void agc_young_pool_clear(void);
#ifdef AGC_GC_STRESS
/* The GC stress build's step (vm/value.c): a full collection every 64 allocations, bumped young ones included. */
void agc_gc_stress_step(void);
#endif
/* Lets go of the task's chunks: the thread's pool gives them to the next task (in the check mode they are gone). */
void agc_young_drop(agc_young *young);
/* Whether a pointer into a window that was let go faults (the check mode). A stepper's state is not followed, so
   there an evacuation waits until no stepper is on the task's stack. */
/* The escape barrier: V, with what it reaches in the chunks of the task that the thread runs copied into the
   collector. Every store of a value where another task can read it, or in an object that an evacuation does not
   follow (a channel, an ATS, a task's result, a stepper's state, a runtime cache), stores the result, so an
   evacuation only has to follow the task's own frames. The task may keep using V. */
agc_value agc_young_escape(agc_value v);
/* The same for a task that does not run: its end copies out what a crash left for others to read. */
agc_value agc_young_escape_from(agc_young *young, agc_value v);
/* Whether the task that the thread runs has chunks and the object at P is in none of them, so that no evacuation
   will follow it: what such an object holds must be escaped. */
bool agc_young_outside(const void *p);
/* Whether the object at P is in the chunks of the task that the thread runs. */
bool agc_young_inside(const void *p);
static inline agc_value agc_escape(agc_value v) { return __builtin_expect(agc_young_on, 0) ? agc_young_escape(v) : v; }
/* The check mode's chunks (vm/nursery_posix.c): mappings outside the collector, which scans the SCANNED ones.
   agc_young_let_go takes the pages of START..END away, so a later access faults and the handler names OWNER.
   agc_young_check_exists is false where there is no check mode (Windows); agc_young_check_setup turns it on. */
bool agc_young_check_exists(void);
bool agc_young_check_setup(void);
char *agc_young_map(size_t size, bool scanned);
void agc_young_let_go(char *start, char *end, uint64_t owner);
/* Ends the process with a report when P is in a range that was let go: a root of TASK that an evacuation missed. */
void agc_young_stale(const void *p, uint64_t task);

/* An evacuation (vm/nursery.c), at the start or the end of a turn of the task that owns YOUNG: the caller hands
   each root to agc_evac_value, which copies the young values it reaches into the collector and points the root at the
   copy, then agc_evac_end copies what those copies reach and starts a new window. The chunks let go are used again
   (the scheduler's pool), so whatever else pointed into the window got a copy first (agc_escape); values are
   immutable, so either copy serves. Each layout copies its own children: agc_evac_copy queues a copy with pointers
   under its AGC_EVAC_ kind and the scan of that kind (list.c, map.c, json_value.c) hands each child back. */
typedef enum {
  AGC_EVAC_VALUES, AGC_EVAC_LIST, AGC_EVAC_BRANCH, AGC_EVAC_LEAF, AGC_EVAC_MAP, AGC_EVAC_HAMT, AGC_EVAC_KEYS,
  AGC_EVAC_JSON
} agc_evac_kind;
typedef struct {
  void *object;
  uint32_t kind, aux;
} agc_evac_item;
typedef struct {
  agc_young *young;
  agc_evac_item *todo;
  size_t todo_cap, todo_n, copied;
} agc_evac;
/* Whether an evacuation is due at the start of a turn: at a mark for the window's bytes and one for the big objects,
   which grow with SCAN, the bytes of the registers an evacuation reads, up to a cap; the first not near --max-heap
   (0 asks whether any SCAN could make it due). */
bool agc_young_due(const agc_young *young, size_t scan);
/* Whether a collection ran since the window began, true once for each: what only dropped values of the window hold
   stayed in use in it, and the next one frees it once they are evacuated. */
bool agc_young_collected(agc_young *young);
/* Counts V, which another task made and the running task received, as a big object of the turn if it is a big String or
   Bytes; not one that a list or a struct holds. The same value again counts once between two collections, so a task
   that is sent one big value over and over does not evacuate each time. */
void agc_young_received(agc_value v);
/* At the end of a turn, before the marks below: adds the big objects of the turn to the window. */
void agc_young_settle(agc_young *young);
/* The same at the end of a turn, after which agc_young_idle lets go what agc_evac_end keeps for the next window. For
   a task that ends it parked: at a lower mark. For any other: while the chunks of the tasks that can run are over
   their budget (agc_young_crowded), when it holds its share of it, the budget by TASKS, and SCAN at least. agc_young_parked takes the
   chunks that a parked task still holds out of the sum, and agc_young_resumed, at the start of its next turn, puts
   them back. */
bool agc_young_park_due(const agc_young *young, size_t scan);
bool agc_young_crowded(const agc_young *young);
bool agc_young_share_due(const agc_young *young, uint64_t tasks, size_t scan);
void agc_young_count(agc_young *young, bool counted);
static inline void agc_young_parked(agc_young *young) {
  if (young->window && young->window->taken && !young->window->uncounted) agc_young_count(young, false);
}
static inline void agc_young_resumed(agc_young *young) {
  if (young->window && young->window->uncounted) agc_young_count(young, true);
}
void agc_young_idle(agc_young *young);
void agc_evac_begin(agc_evac *e, agc_young *young);
bool agc_evac_young(const agc_evac *e, const void *p);
void agc_evac_value(agc_evac *e, agc_value *v);
/* The copy of the young object at P, of SIZE bytes: the one made before, or a new one, queued under KIND with AUX
   unless ATOMIC. */
void *agc_evac_copy(agc_evac *e, const void *p, size_t size, bool atomic, agc_evac_kind kind, uint32_t aux);
void agc_evac_end(agc_evac *e);
void agc_list_evac(agc_evac *e, agc_list **slot);
/* For a list outside the chunks that only its maker has: what it holds in them is copied out and the list is
   pointed at the copies. agc_young_escape_list is that, for the task that the thread runs. */
void agc_list_evac_inside(agc_evac *e, agc_list *l);
void agc_young_escape_list(agc_list *l);
/* The list a cursor walks, and a builder's: a list in the window is built again outside it, and the items written
   since the last evacuation are copied in place. */
void agc_list_cursor_evac(agc_evac *e, agc_list_cursor *c);
void agc_list_builder_evac(agc_evac *e, agc_list_builder *b);
/* The values a native frame of the interpreter holds (vm/interp.c). */
struct agc_native;
void agc_native_evac(agc_evac *e, struct agc_native *native);
void agc_list_evac_scan(agc_evac *e, agc_evac_kind kind, void *object, uint32_t aux);
void agc_map_evac(agc_evac *e, agc_map **slot);
void agc_map_evac_scan(agc_evac *e, agc_evac_kind kind, void *object, uint32_t aux);
void agc_json_evac(agc_evac *e, agc_json **slot);
void agc_json_evac_scan(agc_evac *e, agc_evac_kind kind, void *object, uint32_t aux);
/* AGENTICA_GC_YOUNG: "off", "all" (the default with libgc) or "check" (`all` with chunks that fault once let go;
   not on Windows). agc_young_setting is false for any other value (agc_launch_env reports it); agc_young_setup,
   from agc_init, falls back to "off" then. */
typedef enum { AGC_YOUNG_OFF, AGC_YOUNG_ALL, AGC_YOUNG_CHECK } agc_young_mode;
bool agc_young_setting(const char *text, agc_young_mode *out);
void agc_young_setup(const char *text);

/* The gc_survival trace (vm/gc_survival.c): the objects under AGC_SURVIVAL_SMALL bytes that the calling thread
   allocates, and how many of them a full collection at the first turn end past each window of bytes keeps. A site is
   the return address in the caller of agc_alloc or agc_alloc_atomic; the last slot of the table holds every site that
   did not fit. */
#define AGC_SURVIVAL_SMALL ((size_t)4096)
#define AGC_SURVIVAL_WINDOW ((size_t)1 << 20)
typedef struct {
  uint64_t windows, dropped, objects, bytes, kept_objects, kept_bytes, atomic_bytes, atomic_kept_bytes;
} agc_survival_totals;
typedef struct {
  uintptr_t site;
  uint64_t objects, bytes, kept_bytes;
} agc_survival_site;
/* WINDOW in bytes, 0 for AGC_SURVIVAL_WINDOW; one window in SAMPLE is measured (0 is every one). It starts the
   thread's allocation counts too. Returns NULL, or why it did not start (several SCHEDULERS, no collector). */
const char *agc_survival_start(size_t window, uint32_t sample, int64_t schedulers);
void agc_survival_note(void *object, size_t size, bool atomic, const void *site);
void agc_survival_turn_end(void);
/* Closes the last window if it is full, drops it otherwise, and stops: the totals, and in TOP up to ROOM sites, the
   most kept bytes first. Returns how many sites it wrote, or SIZE_MAX when the thread did not record. */
size_t agc_survival_end(agc_survival_totals *totals, agc_survival_site *top, size_t room);
/* Collects, then sets KEPT[k] to whether OBJECTS[k] (each one that agc_alloc or agc_alloc_atomic returned) is still
   live. False when no collection ran (the collector paused, or none in the build). */
bool agc_gc_kept(void *const *objects, size_t n, uint8_t *kept);

/* The stops of the world and the heap in use after each collection, recorded from agc_gc_record_start on (the gc
   trace). A pause runs from the stop of the world to its restart, in microseconds: `total_us` is their sum, beside
   the wall time and the process's CPU time since the start; p50 and p99 are the upper bounds of their buckets (a
   quarter wide at most), max is exact. `used` is the heap in blocks that still hold a live object after a
   collection. */
typedef struct {
  uint64_t total_us, wall_us, cpu_us, pauses, p50_us, p99_us, max_us, used_last, used_max;
} agc_gc_pauses;
void agc_gc_record_start(void);
bool agc_gc_record(agc_gc_pauses *out);
/* Runs the GC finalizers that are due (a TLS.Context no value reaches); a scheduler calls it between turns. */
void agc_gc_finalize_pending(void);
/* A weak reference to a GC object (an Address's channel): it does not keep the object alive, and the collector clears
   it once nothing else reaches the object, so agc_weak_get then gives NULL. The build without the collector never
   frees, so there it stays set. */
typedef struct agc_weak agc_weak;
agc_weak *agc_weak_new(void *object);
void *agc_weak_get(agc_weak *w);
void agc_weak_clear(agc_weak *w);

agc_value agc_result_value(bool ok, agc_value value);
agc_value agc_optional_make(const agc_program *p, bool some, agc_value value);
agc_value agc_optional_value(agc_vm *vm, bool some, agc_value value, uint32_t span);
agc_value agc_range_value(int64_t start, int64_t end, bool exclusive);
agc_value agc_handle_value(agc_resource *r);
agc_value agc_task_value(agc_task *t);
agc_value agc_process_value(agc_process *p);
agc_value agc_socket_value(agc_socket *s);
agc_value agc_listener_value(agc_listener *l);
agc_value agc_udp_value(agc_udp_socket *u);
agc_value agc_tls_context_value(void *config, void (*release)(void *config), bool server);
agc_pkey *agc_pkey_new(void);
agc_value agc_pkey_value(agc_pkey *key);
agc_value agc_test_case_value(agc_test_case *c);
agc_value agc_http_server_value(agc_http_server *s);
agc_value agc_channel_value(agc_channel *c);
/* A Lazy recipe (vm/lazy.c): an immutable node that the VM never looks inside outside that file. */
agc_value agc_lazy_value(const void *node);
/* A shared table (vm/ats.c): a mutable handle that the VM never looks inside outside that file. */
agc_value agc_ats_value(void *table);
/* A Native.Mutex (vm/mutex.c, which alone knows its struct). */
agc_value agc_mutex_value(void *mutex);
/* A Native.Waker (vm/waker.c): an atomic GC block with one count on WAKER, malloc memory, which RELEASE gives back from
   a finalizer, as for a TLS.Context. agc_as_waker gives WAKER. */
agc_value agc_waker_value(void *waker, void (*release)(void *waker));
void *agc_as_waker(agc_vm *vm, agc_value v);
agc_value agc_builder_value(void *builder);
/* An Address[M] (vm/channel.c, which alone knows its struct): one immutable object per channel, so two addresses are
   equal when they are the same object. */
agc_value agc_address_value(const void *address);
/* A C.Pointer of native code (vm/ffi.c), which may be NULL, and a resource. */
agc_value agc_c_pointer_value(void *pointer);
agc_value agc_c_resource_value(agc_c_resource *r);
agc_resource *agc_as_handle(agc_vm *vm, agc_value v);
agc_task *agc_as_task(agc_vm *vm, agc_value v);
agc_process *agc_as_process(agc_vm *vm, agc_value v);
agc_socket *agc_as_socket(agc_vm *vm, agc_value v);
agc_listener *agc_as_listener(agc_vm *vm, agc_value v);
agc_udp_socket *agc_as_udp(agc_vm *vm, agc_value v);
agc_tls_context *agc_as_tls_context(agc_vm *vm, agc_value v);
agc_pkey *agc_as_pkey(agc_vm *vm, agc_value v);
agc_test_case *agc_as_test_case(agc_vm *vm, agc_value v);
agc_http_server *agc_as_http_server(agc_vm *vm, agc_value v);
agc_channel *agc_as_channel(agc_vm *vm, agc_value v);
const void *agc_as_lazy(agc_vm *vm, agc_value v);
void *agc_as_ats(agc_vm *vm, agc_value v);
void *agc_as_mutex(agc_vm *vm, agc_value v);
void *agc_as_builder(agc_vm *vm, agc_value v);
const void *agc_as_address(agc_vm *vm, agc_value v);
void *agc_as_c_pointer(agc_vm *vm, agc_value v);
agc_c_resource *agc_as_c_resource(agc_vm *vm, agc_value v);
/* The constructors and checked accessors of the common value types are inline: the interpreter and the builtins
 * use them on every instruction, and a call for each access (they used to live in value.c) cost more than the
 * Int add they served. A value of the wrong type calls agc_wrong_tag, which fails with RUNTIME-INTERNAL and does not
 * return. The rest of the code still never reads the union. */
/* CC_JUMPS: it fails with agc_fail, which jumps to the scheduler's catch; cchecker infers from it that the checked
   accessors (agc_as_*) and their callers may jump. The raises of vm/port.h (agc_fail and its family) carry the mark
   too. */
CC_JUMPS _Noreturn void agc_wrong_tag(agc_vm *vm);

static inline agc_value agc_void(void) {
  agc_value v;
  memset(&v, 0, sizeof v);
  v.tag = AGC_T_VOID;
  return v;
}

static inline agc_value agc_nil(void) {
  agc_value v;
  v.tag = AGC_T_NIL;
  v.as.i = 0;
  return v;
}

static inline agc_value agc_bool(bool b) {
  agc_value v;
  v.tag = AGC_T_BOOL;
  v.as.i = b;
  return v;
}

static inline agc_value agc_int(int64_t i) {
  agc_value v;
  v.tag = AGC_T_INT;
  v.as.i = i;
  return v;
}

/* A Ref (Ref.new): the number of its run counter (agc_runtime.next_ref), so two Refs are equal when their numbers are
   and a later one sorts after an earlier one. No builtin turns a number into a Ref. */
static inline agc_value agc_ref(uint64_t id) {
  agc_value v;
  v.tag = AGC_T_REF;
  v.as.i = (int64_t)id;
  return v;
}

/* A UInt64: its 64 bits in as.i, read unsigned. It has a tag of its own, so no Int builtin or opcode takes one. */
static inline agc_value agc_uint64(uint64_t u) {
  agc_value v;
  v.tag = AGC_T_UINT64;
  v.as.i = (int64_t)u;
  return v;
}

static inline agc_value agc_float(double f) {
  agc_value v;
  v.tag = AGC_T_FLOAT;
  v.as.f = f;
  return v;
}

/* A Float32: a double that holds a binary32 value, rounded by agc_round_f32. */
static inline agc_value agc_float32(double f) {
  agc_value v;
  v.tag = AGC_T_FLOAT32;
  v.as.f = f;
  return v;
}

/* The 4 bytes of a Float32 in a packed list (17.12): its binary32 bits. The double is exactly a binary32, so both
   conversions lose nothing, the sign and payload of a NaN included. */
static inline uint32_t agc_float32_word(agc_value v) {
  float narrow = (float)v.as.f;
  uint32_t word;
  memcpy(&word, &narrow, sizeof word);
  return word;
}

static inline agc_value agc_word_float32(uint32_t word) {
  float narrow;
  memcpy(&narrow, &word, sizeof narrow);
  return agc_float32((double)narrow);
}

static inline agc_value agc_string_value(agc_string *s) {
  agc_value v;
  v.tag = AGC_T_STRING;
  v.as.p = s;
  return v;
}

/* A Bytes is never written after it is made (the empty one is read-only memory), so the value keeps a const
   object and agc_as_bytes gives it back const. */
static inline agc_value agc_bytes_value(const agc_bytes *b) {
  agc_value v;
  v.tag = AGC_T_BYTES;
  v.as.p = (void *)b;
  return v;
}

static inline agc_value agc_list_value(agc_list *l) {
  agc_value v;
  v.tag = AGC_T_LIST;
  v.as.p = l;
  return v;
}

static inline agc_value agc_map_value(agc_map *m) {
  agc_value v;
  v.tag = AGC_T_MAP;
  v.as.p = m;
  return v;
}

static inline agc_value agc_set_value(agc_map *m) {
  agc_value v;
  v.tag = AGC_T_SET;
  v.as.p = m;
  return v;
}

static inline agc_value agc_struct_value(agc_struct *s) {
  agc_value v;
  v.tag = AGC_T_STRUCT;
  v.as.p = s;
  return v;
}

static inline agc_value agc_enum_value(agc_enum *e) {
  agc_value v;
  v.tag = AGC_T_ENUM;
  v.as.p = e;
  return v;
}

static inline agc_value agc_fn_value(agc_fn *f) {
  agc_value v;
  v.tag = AGC_T_FN;
  v.as.p = f;
  return v;
}

static inline agc_value agc_json_value(agc_json *j) {
  agc_value v;
  v.tag = AGC_T_JSON;
  v.as.p = j;
  return v;
}

static inline bool agc_as_bool(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_BOOL) agc_wrong_tag(vm);
  return v.as.i != 0;
}

static inline int64_t agc_as_int(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_INT) agc_wrong_tag(vm);
  return v.as.i;
}

static inline uint64_t agc_as_ref(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_REF) agc_wrong_tag(vm);
  return (uint64_t)v.as.i;
}

static inline uint64_t agc_as_uint64(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_UINT64) agc_wrong_tag(vm);
  return (uint64_t)v.as.i;
}

/* A tag of a Map key or a Set element. */
static inline bool agc_key_tag(agc_value v) {
  return v.tag == AGC_T_INT || v.tag == AGC_T_STRING || v.tag == AGC_T_BYTES || v.tag == AGC_T_REF ||
         v.tag == AGC_T_UINT64;
}

static inline double agc_as_float(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_FLOAT) agc_wrong_tag(vm);
  return v.as.f;
}

static inline double agc_as_float32(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_FLOAT32) agc_wrong_tag(vm);
  return v.as.f;
}

static inline agc_string *agc_as_string(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_STRING) agc_wrong_tag(vm);
  return v.as.p;
}

static inline const agc_bytes *agc_as_bytes(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_BYTES) agc_wrong_tag(vm);
  return v.as.p;
}

/* The input helper of the byte builtins: the data and length of a Bytes argument, RUNTIME-INTERNAL for another tag. */
static inline const uint8_t *agc_bytes_data(agc_vm *vm, agc_value v, size_t *len) {
  const agc_bytes *b = agc_as_bytes(vm, v);
  *len = b->len;
  return b->data;
}

static inline agc_list *agc_as_list(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_LIST) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_map *agc_as_map(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_MAP) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_map *agc_as_set(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_SET) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_struct *agc_as_struct(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_STRUCT) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_enum *agc_as_enum(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_ENUM) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_result *agc_as_result(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_RESULT) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_fn *agc_as_fn(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_FN) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_range *agc_as_range(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_RANGE) agc_wrong_tag(vm);
  return v.as.p;
}

static inline agc_json *agc_as_json(agc_vm *vm, agc_value v) {
  if (v.tag != AGC_T_JSON) agc_wrong_tag(vm);
  return v.as.p;
}

static inline bool agc_is(agc_value v, agc_tag tag) { return v.tag == (uint32_t)tag; }

CC_OWNS char *agc_cstr(const agc_string *s);
bool agc_range_bounds(const agc_range *r, int64_t *first, int64_t *last);

size_t agc_float_text(double x, char out[AGC_SCALAR_TEXT]);
/* Float32 (vm/value.c): x rounded to binary32, ties to even, an infinity past the largest; true when x is halfway
   between two binary32 values; the binary32 nearest a decimal text, false when it is not
   [-]digits[.digits][(e|E)[+-]digits]; and the shortest text that reads back as the binary32 x. */
double agc_round_f32(double x);
bool agc_f32_midpoint(double x);
bool agc_read_float32(const char *s, size_t len, double *out);
size_t agc_float32_text(double x, char out[AGC_SCALAR_TEXT]);
size_t agc_utf8_width(uint8_t lead);
uint32_t agc_utf8_next(const uint8_t *s, size_t len, size_t *at);
size_t agc_utf8_valid(const uint8_t *s, size_t len);
size_t agc_utf8_bad_at(const uint8_t *s, size_t len);
size_t agc_utf8_count(const uint8_t *s, size_t len);
/* The length of the `@N::` that the linker puts before a name of another module, or 0: the source writes the rest. */
size_t agc_link_prefix(const char *name, size_t len);
bool agc_utf8_chars(const uint8_t *data, size_t len, size_t *chars);
/* The bytes of the UTF-8 in data with the replacement for each bad sequence (one per maximal subpart), written to out
   when it is not NULL; returns their count, with the characters in *chars. */
size_t agc_utf8_scrub(const uint8_t *data, size_t len, const char *replacement, size_t rbytes, size_t rchars,
                      char *out, size_t *chars);
/* How many bytes at the end of data are the start of a valid UTF-8 character that the data cuts short (0 to 3): what a
   reader keeps for the next chunk. A bad sequence is not one. */
size_t agc_utf8_cut_tail(const uint8_t *data, size_t len);
agc_string *agc_utf8_decode(const uint8_t *data, size_t len, const char *replacement);
agc_string *agc_new_string(size_t bytes, size_t chars);
agc_string *agc_make_string(const char *data, size_t bytes, size_t chars);
/* The String of these bytes: the run's shared empty String for no bytes, its shared one-character String for one ASCII
   byte, else a new String. chars is the number of characters in the bytes. */
agc_string *agc_small_string(agc_vm *vm, const char *data, size_t bytes, size_t chars);
/* A Bytes object of len bytes, not filled: the caller writes every byte before the value is stored anywhere. */
agc_bytes *agc_new_bytes(size_t len);
/* The one empty Bytes of the process, a constant outside the GC heap: like the shared empty String of a run
   (docs/vm/05-values-execution-builtins.md §5.4), but with nothing in it that belongs to a run. Never written. */
const agc_bytes *agc_empty_bytes(void);
/* The output helper of the byte builtins: agc_empty_bytes for no bytes, else a copy of data. */
const agc_bytes *agc_make_bytes(const uint8_t *data, size_t len);
bool agc_same_bytes(agc_vm *vm, const agc_bytes *x, const agc_bytes *y);
/* A failed Result with MESSAGE as a String payload, the form of a program without the Error struct. Builtins call
   agc_error, which picks the form of the running program; this one is for the C tests. */
agc_value agc_error_value(const char *message);
/* The text of KIND, a dotted name ("io.not_found"). */
const char *agc_error_kind_name(agc_error_kind kind);
/* The String of every kind, indexed by agc_error_kind: agc_vm_init keeps them as the run's shared kinds (rt->kinds). */
agc_string **agc_error_kinds(void);
/* The failed Result of an error built in C: an Error of KIND (AGC_KIND_ERROR, "error", by default) with MESSAGE, no code,
   no details, no cause and the location of the builtin call (agc_error_location), when the program has the Error
   struct; else a String payload with MESSAGE alone. */
agc_value agc_error(agc_vm *vm, agc_error_kind kind, const char *message);
agc_value agc_error_string(agc_vm *vm, agc_error_kind kind, agc_string *message);
/* agc_error_string with KIND as a String, a dotted name that the caller checked (a native module's kind). */
agc_value agc_error_named(agc_vm *vm, agc_string *kind, agc_string *message);
/* agc_error_string with some(CODE) as the code: an errno, an HTTP status. */
agc_value agc_error_code(agc_vm *vm, agc_error_kind kind, agc_string *message, int64_t code);
/* RESULT, a failed Result that agc_error* just built and no program has seen, with DATA (LEN bytes, decoded as
   UTF-8 with U+FFFD for bad bytes) as details[KEY]. The String form of a program without the Error struct is left
   as it is. */
agc_value agc_error_detail(agc_vm *vm, agc_value result, const char *key, const char *data, size_t len);
/* Whether V is an Error of the running program (a struct of rt->error_struct). */
bool agc_is_error(const agc_vm *vm, agc_value v);
/* The text of an error payload: a String as it is, the message of an Error. Any other value is a wrong tag. */
agc_string *agc_error_message(agc_vm *vm, agc_value payload);
/* The text a halt shows for an error payload (RUNTIME-UNWRAP-ERROR, RUNTIME-TEST-ERROR): the message, followed by
   " (kind)" when an Error's kind is not "error", as Ruby prints `boom (RuntimeError)`. */
agc_string *agc_error_halt_text(agc_vm *vm, agc_value payload);
agc_struct *agc_new_struct(uint32_t type, uint32_t n);
agc_enum *agc_new_enum(uint32_t variant, uint32_t n);
agc_fn *agc_new_fn(uint32_t function, uint32_t n);

uint64_t agc_key_hash(agc_vm *vm, agc_value key);
/* Whether two keys that agc_key_hash took (Int, String or Bytes) are the same key. It charges nothing and never
   raises, so a caller may hold a lock. */
bool agc_key_same(agc_value a, agc_value b);
agc_map *agc_new_map(void);
agc_map *agc_map_put(agc_vm *vm, const agc_map *m, agc_value key, agc_value value);
agc_map *agc_map_put_hash(agc_vm *vm, const agc_map *m, uint64_t hash, agc_value key, agc_value value);
agc_map *agc_map_add_hash(agc_vm *vm, const agc_map *m, uint64_t hash, agc_value key, agc_value value);
bool agc_map_get(agc_vm *vm, const agc_map *m, agc_value key, agc_value *value);
bool agc_map_get_hash(agc_vm *vm, const agc_map *m, uint64_t hash, agc_value key, agc_value *value);
agc_value *agc_map_keys(agc_vm *vm, const agc_map *m, uint32_t span);
/* agc_map_keys into KEYS (M->size slots) with no GC memory made, for a thread that must not make any; false when the
   key list does not match the table, which a valid map never does. */
bool agc_map_keys_into(const agc_map *m, agc_value *keys);
/* agc_map_get with no charge and no GC memory, for a thread that must not touch a task (a dirty native call): HASH_KEY
   is the run's (agc_runtime.hash_key), and *BYTES grows by what the lookup reads, for the caller to charge later. */
bool agc_map_find(const uint64_t hash_key[2], const agc_map *m, agc_value key, agc_value *value, size_t *bytes);
/* The keys of M in its order into KEYS and their values into VALUES (M->size slots each), as agc_map_find gives them;
   false when the map does not match itself, which a valid one never does. */
bool agc_map_entries_into(const uint64_t hash_key[2], const agc_map *m, agc_value *keys, agc_value *values,
                          size_t *bytes);
void agc_map_each_value(const agc_map *m, void (*visit)(agc_value value, void *data), void *data);
bool agc_map_any_value(const agc_map *m, agc_value *out);
bool agc_set_subset(agc_vm *vm, const agc_map *a, const agc_map *b);
void agc_map_pairs_begin(agc_vm *vm, agc_map_pairs *walk, const agc_map *a, const agc_map *b);
bool agc_map_pairs_next(agc_vm *vm, agc_map_pairs *walk, agc_value *left, agc_value *right);
agc_map *agc_map_delete(agc_vm *vm, const agc_map *m, agc_value key);
agc_map *agc_map_delete_hash(agc_vm *vm, const agc_map *m, uint64_t hash, agc_value key);

size_t agc_list_len(const agc_list *l);
agc_value agc_list_get(const agc_list *l, size_t i);
void agc_list_builder_sized(agc_list_builder *b, size_t n);
void agc_list_builder_more(agc_list_builder *b, agc_value v);
agc_list *agc_list_builder_finish(agc_list_builder *b);
agc_list *agc_list_from_array(const agc_value *items, size_t n);
/* A List of Int with one item per byte (0 to 255): the one copy of bytes into a list (Bytes.to_a). */
agc_list *agc_list_of_bytes(const uint8_t *data, size_t n);
/* A List of Float32 whose items are the N binary32 values at DATA, copied in one pass: the one copy of C floats into a
   list (an_float32s). */
agc_list *agc_list_of_float32(const float *data, size_t n);
void agc_list_to_array(const agc_list *l, agc_value *out);
void agc_list_cursor_begin(agc_list_cursor *c, const agc_list *l, size_t at);
bool agc_list_cursor_fill(agc_list_cursor *c);
agc_list *agc_list_append(const agc_list *l, agc_value v);
agc_list *agc_list_set(const agc_list *l, size_t i, agc_value v);
agc_list *agc_list_slice(const agc_list *l, size_t from, size_t count);
agc_list *agc_list_concat(const agc_list *a, const agc_list *b);
agc_list *agc_list_reverse(const agc_list *l);
agc_list *agc_list_repeat(agc_value v, size_t n);
uint32_t agc_list_kind(const agc_list *l);

/* The Float32 case of the inline push and cursor below, out of line: the 8-byte and boxed paths stay small (17.12). */
void agc_list_builder_push_narrow(agc_list_builder *b, agc_value v);
agc_value agc_list_item_narrow(const char *items, size_t k);

static inline void agc_list_builder_push(agc_list_builder *b, agc_value v) {
  if (b->next == b->stop || (b->kind && v.tag != b->kind)) {
    agc_list_builder_more(b, v);
  } else if (b->kind) {
    /* kept nested: see 17.12 */
    if (b->kind == AGC_T_FLOAT32) {
      agc_list_builder_push_narrow(b, v);
    } else {
      *(uint64_t *)b->next = agc_value_word(v);
      b->next += sizeof(uint64_t);
    }
  } else {
    *(agc_value *)b->next = v;
    b->next += sizeof(agc_value);
  }
}

static inline bool agc_list_cursor_next(agc_list_cursor *c, agc_value *out) {
  if (c->index >= c->end && !agc_list_cursor_fill(c)) return false;
  size_t k = c->index++ - c->start;
  if (c->kind) {
    /* kept nested: see 17.12 */
    if (c->kind == AGC_T_FLOAT32) {
      *out = agc_list_item_narrow(c->chunk, k);
    } else {
      uint64_t word;
      memcpy(&word, c->chunk + k * sizeof word, sizeof word);
      *out = agc_word_value(c->kind, word);
    }
  } else {
    *out = ((const agc_value *)c->chunk)[k];
  }
  return true;
}

extern const uint32_t agc_write_raw_ranges[][2];
extern const size_t agc_write_raw_count;
extern const uint32_t agc_write_joiner_ranges[][2];
extern const size_t agc_write_joiner_count;
extern const uint32_t agc_write_blank_ranges[][2];
extern const size_t agc_write_blank_count;
bool agc_in_ranges(const uint32_t (*ranges)[2], size_t count, uint32_t cp);
bool agc_write_raw(uint32_t cp);
size_t agc_write_form(const agc_string *s, char *out, size_t *chars);
agc_string *agc_concat(const agc_string *a, const agc_string *b);
size_t agc_scalar_text(agc_vm *vm, agc_value v, char text[AGC_SCALAR_TEXT]);
agc_string *agc_text(agc_vm *vm, agc_value v);
agc_string *agc_debug(agc_vm *vm, agc_value v);
bool agc_text_checked(agc_vm *vm, agc_value v, agc_string **text);
agc_string *agc_test_text(agc_vm *vm, agc_value v);
bool agc_same_string(agc_vm *vm, const agc_string *x, const agc_string *y);
bool agc_equal(agc_vm *vm, agc_value a, agc_value b, uint32_t span);
const agc_struct_def *agc_struct_def_of(agc_vm *vm, const agc_struct *st);

agc_value agc_sort_by_keys(agc_vm *vm, const agc_list *items, const agc_list *keys);

extern const uint32_t agc_upcase_map[][4];
extern const size_t agc_upcase_map_count;
extern const uint32_t agc_downcase_map[][4];
extern const size_t agc_downcase_map_count;
extern const uint32_t agc_cased_ranges[][2];
extern const size_t agc_cased_count;
extern const uint32_t agc_case_ignorable_ranges[][2];
extern const size_t agc_case_ignorable_count;

agc_string *agc_json_ascii(const char *text, size_t n);
void *agc_json_grow(void *stack, size_t *capacity, size_t depth, size_t size);
/* The value that the encoders of JSON and Term write for *item when it is an Optional: nil for none, x for some(x), at
   any depth. Any other value is unchanged. */
void agc_unwrap_optional(agc_vm *vm, agc_value *item);
agc_json *agc_json_container(bool object, size_t n, agc_list_builder *items);
void agc_json_store(agc_json *node, agc_list_builder *items, size_t k, agc_value v);
agc_value agc_json_finish(agc_json *node, agc_list_builder *items, size_t n);
void agc_json_put(agc_json_buffer *b, const char *text, size_t n);
agc_value agc_json_leaf(agc_json_kind kind, agc_value scalar);
agc_value agc_json_number(int64_t n);
agc_json_member agc_json_pair(const char *key, agc_value value);
agc_value agc_json_object(agc_json_member *members, size_t n);
agc_value agc_json_array(agc_list *items);
const agc_json_member *agc_json_find(const agc_json *j, const agc_string *key);
agc_string *agc_json_encode(agc_vm *vm, agc_value v, uint32_t span);
agc_value agc_json_from(agc_vm *vm, agc_value v, uint32_t span);

void agc_random_seed(agc_random *r, uint64_t seed);
uint64_t agc_random_next(agc_random *r);
double agc_random_float(agc_random *r);
bool agc_random_int(agc_random *r, int64_t low, int64_t high, int64_t *out);

#endif
