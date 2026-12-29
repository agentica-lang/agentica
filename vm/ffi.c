/*
 * Native calls (docs/grammar/06d-io-and-network.md, "Native code"): Native.call, which every extern function lowers
 * to, Native.load and agc_ffi_refusal. It prepares one call per signature, converts values both ways, and runs a fast
 * call on the scheduler and a compute call on the compute pool; dlopen and libffi are the adapter's (ffi_os.h). Also
 * the resources of extern functions (agc_c_resource) and Native.close, null, pointer and address, the owned buffers
 * and their views, the memory reads and writes (Native.get_*, put_*, size_of), Native.wait_readable and wait_writable,
 * and Native.callback, which runs a function in the task of the native call that C calls it from. Service layer.
 */
#include "ffi_os.h"
#include "file_io.h"
#include "net_os.h"
#include "services.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The turn cost of one call, besides the size of its arguments and result: a fast call runs on the scheduler and
   cannot be stopped in the middle, so it is charged as a long builtin. */
#define FFI_CALL_COST 64
/* The free word of a resource kind declared `free: C.Function`: no C name holds a dot. */
#define BY_POINTER "C.Function"
#define BY_POINTER_LEN (sizeof BY_POINTER - 1)
/* The mark in front of the free word of a resource kind declared `free_ref:`: its free function takes the address
   of the pointer (void free(void **)). No C name starts with it. */
#define BY_REF '&'
/* The word in front of the signature of a compute def (compiler/lower/lower_native.agc). */
#define COMPUTE_PREFIX "compute "
#define COMPUTE_PREFIX_LEN (sizeof COMPUTE_PREFIX - 1)
/* The word in front of the signature of a main def, which only a function of a native module has. */
#define MAIN_PREFIX "main "
#define MAIN_PREFIX_LEN (sizeof MAIN_PREFIX - 1)
/* The word, after any "compute " or "main ", of the signature of a function of a native module (vm/native_module.c). */
#define MODULE_PREFIX "module "
#define MODULE_PREFIX_LEN (sizeof MODULE_PREFIX - 1)
/* The most signatures one run prepares. A program has one per extern function; only hand-made bytecode can build
   more, so the cap bounds the table without limiting a real program. */
#define FFI_MAX_CALLS 65536
/* The largest owned buffer, 256 TiB: more than the user address space of every target with native calls (48-bit
   virtual addresses on x86_64 and arm64), so no allocator could serve it. A larger size is refused before calloc is
   asked, so the answer does not depend on the allocator: a sanitizer's allocator ends the process on such a request
   where libc returns NULL. */
#define BUFFER_MAX (UINT64_C(1) << 48)
/* The name an owned buffer inspects as: it is a C.Pointer to the program. */
#define BUFFER_NAME "C.Pointer"
/* The limits of a struct of a signature: how deep it nests and how many fields it has, nested ones counted. The front
   end refuses more (PARSE-EXTERN-ARITY), so only hand-made bytecode reaches them; with at most 8 bytes per field,
   no struct within them is larger than STRUCT_MAX_SIZE, which is checked too. */
#define STRUCT_MAX_DEPTH 16
#define STRUCT_MAX_FIELDS 1024
#define STRUCT_MAX_SIZE 16384
/* The bytes a struct argument takes in the memory of a call: each starts at a multiple of 16, which no C struct of a
   signature needs more than. */
#define STRUCT_ROUND(size) (((size) + 15) & ~(size_t)15)
/* The most pins of one fast call (pin_all): each held resource and the one resource it comes from. */
#define PIN_MAX (2 * AGC_FFI_MAX_PARAMS)

/* How agc_ffi_end tells a stop signal (agc_io_stop_signal, which the driver passes): nonzero once one came. */
typedef struct {
  int (*signal)(void);
} stop_check;

/* The resources and owned buffers that running compute calls hold, gathered at the end of the run (running_holds). */
typedef struct {
  const agc_c_resource **items;
  size_t count, cap;
} held_set;

/* What the steps of agc_ffi_end share: the stop check and the deadline; what a running call holds, or a free that the
   main thread has not run (BUSY); whether a resource of those was met, which ends the frees; whether the main thread is
   STUCK in a call, so that it gets no more frees; and whether one was LEFT to it. */
typedef struct {
  stop_check stop;
  uint64_t by;
  held_set busy;
  bool held, stuck, left;
} end_wait;

/* The frees of one step of agc_ffi_end, copied out of GC memory for the thread that makes them, in order. A
   callback is never one of them: its closure is never freed. */
typedef struct {
  agc_ffi_call *free;
  void *at, *pointer;
  const void *row;
  size_t size;
  bool buffer, by_ref;
} end_free;

typedef struct {
  size_t count;
  end_free items[];
} end_frees;

/* The frees of the resource states that finished dirty calls staged for a task that never took their value. */
typedef struct {
  end_frees *batch;
  size_t cap;
  /* Whether the walk takes the states of the main calls or of the others. */
  bool main;
  held_set *busy;
} staged_frees;

/* A resource kind that a call makes: the prepared call of its free function (void free(void *)) and its name. A kind
   declared `free: C.Function` (by_pointer) frees through the address that the call got: its call has no symbol. A
   kind declared `free_ref:` (by_ref) gives its free function the address of the pointer instead. */
typedef struct {
  agc_ffi_call *free;
  CC_OWNS char *name;
  bool by_pointer, by_ref;
} made_kind;

/* A prepared signature. An out parameter (out[k]) is not an argument of Native.call: C gets a pointer to a zeroed slot
   of type params[k] and writes its value there. An optional one (optional[k], an Optional of a callback) is a resource
   given as an Optional: none passes NULL. For the others, arg[k] is the index of the argument in the List of
   Native.call (`inputs` of them). For a function that returns a resource, `free` is the prepared call of the resource's
   free function (`free_by_ref` when it takes the pointer's address), `resource` the resource's name and `symbol`
   the C name of the function, which the error of a NULL result names; all three are NULL otherwise. `made` holds the
   kind of each out resource (NULL when the call has none). A function with out parameters (`outs` > 0) gives a List:
   the C result, unless Void, then each out value. `params` and the rest index the C parameters only. A call through a C
   function pointer (`by_pointer`, code c) takes the function's address as argument 0, and the free function of the
   resources it makes of a `free: C.Function` kind (`free_by_pointer` for the result's) as argument `free_input` (code
   e), -1 when it has none; neither goes to C. A struct parameter has its layout in structs[k] (NULL for the others) and
   a struct result in `result_struct`; a call copies its struct arguments into `struct_bytes` of memory (each at a
   multiple of 16), then gives the result's buffer. `holds` counts what a compute call may hold: one per C parameter,
   then one per C.Pointer field of each struct argument, in order. A `layout` entry is no signature but the layout code
   of one struct ("{N:CODES}") for Native.size_of, get_struct and put_struct: only `result_struct` is set, laid out
   without a call. A function of a native module has only `module` (bound by agc_native_bind), `inputs` and
   `compute`. */
typedef struct {
  char *key;
  size_t key_len;
  uint64_t hash;
  agc_ffi_call *call;
  agc_c_type params[AGC_FFI_MAX_PARAMS];
  bool out[AGC_FFI_MAX_PARAMS];
  bool optional[AGC_FFI_MAX_PARAMS];
  uint8_t arg[AGC_FFI_MAX_PARAMS];
  agc_c_type result;
  agc_c_struct *structs[AGC_FFI_MAX_PARAMS];
  agc_c_struct *result_struct;
  size_t struct_bytes;
  uint32_t count, inputs, outs, holds;
  agc_call_mode mode;
  bool by_pointer, free_by_pointer, free_by_ref, layout;
  int32_t free_input;
  agc_ffi_call *free;
  CC_OWNS char *resource, *symbol;
  made_kind *made;
  agc_native_fn *module;
} ffi_entry;

/* What the resources that one call makes come from (agc_c_resource.up): the one resource or owned buffer that the call
   held in `up`, or the `count` of two or more in `ups` (GC memory, shared by every resource of the call). */
typedef struct {
  agc_c_resource *up;
  agc_c_resource **ups;
  size_t count;
} made_from;

/* A list of resources of one call: what it holds (origins), or the holds still to drop of open resources
   (release_held). The first RES_INLINE entries are on the C stack, more in malloc memory. It lives only during one
   call's release or origins, and each entry stays alive apart from it: a held resource through the registry or the
   call's arguments, an open one through the registry. So the malloc part may hold GC pointers. */
#define RES_INLINE 8
typedef struct {
  agc_c_resource **items;
  size_t count, cap;
  agc_c_resource *inline_items[RES_INLINE];
} res_list;

/* One compute call, in malloc memory: the C arguments copied on the scheduler (each C.String and C.Bytes a malloc'd
   copy), the resource of each resource argument and the owned buffer of each C.Pointer one (NULL for the others),
   which the call holds (`jobs`) until its end on a scheduler, and the result, which the pool thread stores with a
   malloc'd copy of a C.String result, made right after the call, before a later call can reuse the text the function
   returned. The entry is never freed, so the pool thread may read it. `slots` and `held` point into the same block,
   after `in`; the registry keeps each held resource alive. The slot of an out parameter is zeroed on the scheduler,
   written by C on the pool thread, and read only by `done` after `ran`. `ran` is set by the pool thread once the call
   is made: the work of a job cancelled while it waited is skipped (run_compute in vm/loop.c), and then `out` and the
   slots hold no result. `fn` is the address a call through a function pointer calls (else NULL) and `free_at` the free
   function of the resources it makes of a `free: C.Function` kind (else NULL). `held` has `holds` entries, the owned
   buffers in the C.Pointer fields of struct arguments after those of the parameters. `structs` (at a multiple of 16
   in the block) holds the struct arguments, copied on the scheduler, then the buffer of a struct result, which `out.p`
   points at. `lease` keeps the Native.Mutex locks that the task held at the start taken until `done` (agc_mutex_lease),
   even when the task is cancelled meanwhile, since C still runs. */
typedef struct {
  const ffi_entry *entry;
  void *fn, *free_at;
  struct agc_mutex_lease *lease;
  agc_c_value *slots;
  agc_c_resource **held;
  uint8_t *structs;
  uint32_t span;
  bool ran, refused;
  _Atomic int phase;
  agc_c_value out;
  agc_c_value in[];
} compute_call;

/* One dirty call of a native module (a `compute def` or `main def` of an `extern module` block), in malloc memory: the
   call itself (vm/native_module.c, which keeps its arguments and stages what it makes), the resource arguments it holds
   (`jobs`) until its end on a scheduler, and the Native.Mutex lease of its task, as a compute call keeps them. The job's
   context is the List of the arguments, which the registry keeps alive until the job ends, so the pool thread reads
   them in place. `phase` is a compute call's. */
typedef struct {
  agc_native_dirty *call;
  struct agc_mutex_lease *lease;
  uint32_t holds, span;
  bool main;
  _Atomic int phase;
  agc_c_resource *held[AGC_FFI_MAX_PARAMS];
} module_job;

/* The frees that run on the main thread, in malloc memory: a job of the main pool that is never skipped
   (agc_io_main_always). What a main def made is freed there, since its toolkit works on no other thread. The free may
   use what its resource comes from, so until it has run the job holds HELD (HOLDS entries, kept alive by the job's
   context): the freed resource itself (`one`), which holds its parents, or for the dropped states of a call the
   arguments of CALL. */
typedef struct {
  end_frees *batch;
  agc_c_resource *one;
  module_job *call;
  agc_c_resource *const *held;
  uint32_t holds;
  _Atomic uint64_t *pending;
  /* Its holds are in the end's busy set (add_pending_holds). */
  bool counted;
  _Atomic bool ran;
} main_frees;

/* The phase of a compute call: QUEUED until a pool thread takes it, then RUNNING while C runs and FINISHED after. The
   end of the run moves every queued call to ABANDONED (agc_ffi_stop_queued) and a pool thread then skips it: one CAS
   decides, so a call is either made in full or never. */
enum { CALL_QUEUED, CALL_RUNNING, CALL_FINISHED, CALL_ABANDONED };

/* The native call that runs on this thread now (current_site), which a callback that C makes runs in. A fast call sets
   it around its C call and puts back the one it found, so a call that a callback makes nests. A compute call sets one
   with no `vm` on its pool thread, where no callback can run: a callback there only sets `refused`, and C gets zero. A
   thread that C started has none, and C gets zero there too, and so does a free function of a resource or a native
   module's function, which run with refused_site (agc_ffi_refusing_callbacks): a free function may run inside a
   callback or a cancel walk, with rt->sync let go and the task's state half changed. Once a callback has failed
   (`failed`) every later one of the call gives zero at once, and the call raises the failure when C returns: the
   outcome that the callback's run kept (`kept`, in GC memory, made only then), or CODE and MESSAGE when its value could
   not go back to C. A run that stopped for a cancel or the end of the run keeps an outcome of kind AGC_DONE, and the
   call then gives Void and ends the turn. `ran` is set once a callback has run in the call (its nested run is cleared
   when C returns). */
typedef struct native_site {
  agc_vm *vm;
  uint32_t span;
  bool failed, refused, ran;
  const char *code, *message;
  agc_outcome *kept;
  struct native_site *outer;
} native_site;

static _Thread_local native_site *current_site; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
/* The site with no `vm` that refuses every callback. It lives as long as the thread, so a current_site left on it by a
   longjmp out of agc_ffi_refusing_callbacks (agc_task_run_nested does not put current_site back) still refuses and
   never points at a dead frame. Only its `refused` is ever written, and nothing reads it. */
static _Thread_local native_site refused_site; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

/* A free function to run with callbacks refused (free_pointer): the function at AT, or CALL's when AT is NULL. */
typedef struct {
  agc_ffi_call *call;
  void *at;
  agc_c_value arg;
} free_run;

/* What C runs when it calls a callback: one per pair of a callback type and a function (Native.callback), made at the
   first Native.callback of the pair and kept for the whole run, so its code (the closure) is never freed and C may
   call it at any time, from any thread, without a use after free. In GC memory, listed in agc_runtime.ffi_callbacks
   (the closure's data pointer is invisible to the collector). `open` counts the handles of the pair that are open: C
   gets zero from the code while none is (callback_entry), whichever thread calls it. The handles are resources
   (agc_c_resource.callback); closing one changes `open` only (close_resource). The list and `open` change under rt->sync;
   `open` is atomic since callback_entry reads it with no lock. The list is capped (FFI_MAX_CALLBACKS). */
typedef struct agc_ffi_callback {
  struct agc_ffi_callback *next;
  agc_value fn;
  uint32_t function;
  agc_c_type result;
  agc_c_type params[AGC_FFI_MAX_PARAMS];
  uint32_t count;
  _Atomic uint32_t open;
  void *code;
} callback_data;

/* The free functions of a signature, in the library: the result's (index 0 when the result is a resource), then each
   out resource's, as named by the signature (without the & of a free_ref: kind, which sets by_ref). */
typedef struct {
  const char *names[AGC_FFI_MAX_PARAMS + 1];
  size_t lens[AGC_FFI_MAX_PARAMS + 1];
  const char *kinds[AGC_FFI_MAX_PARAMS + 1];
  size_t kind_lens[AGC_FFI_MAX_PARAMS + 1];
  agc_ffi_call *calls[AGC_FFI_MAX_PARAMS + 1];
  bool by_pointer[AGC_FFI_MAX_PARAMS + 1];
  bool by_ref[AGC_FFI_MAX_PARAMS + 1];
  uint32_t count;
} free_list;

/* One Native.wait_readable or wait_writable, in malloc memory. The task's descriptor FD is never polled itself: the
   poller polls a new open of its file, or a duplicate (agc_poller_open_copy), which it owns and closes once its wait is
   over. So the native code keeps its descriptor whatever happens to the wait, a descriptor the loop already watches can
   still be waited on, and two tasks can wait on one descriptor (not on one Windows socket: EBUSY). The copy is made on
   the I/O thread when the job starts, so a descriptor closed before then fails the wait (EBADF). `more`, `ready`,
   `cancel`, `pause` and `drop` run on the I/O thread; `done` and `expired` on the scheduler that resumes the task,
   after the job's outcome has published what the I/O thread wrote. */
typedef struct {
  agc_vm *vm;
  agc_io_job *job;
  agc_poller *poller;
  /* The descriptor of the native code. */
  int fd;
  /* The errno of a poller that could not be made, else 0: a regular file cannot be polled (EPERM on Linux, EINVAL on
     macOS). */
  int err;
  bool writing;
} native_wait;

/* The kinds of item that the typed reads and writes move: Native.get_int8 to get_pointer, put_int8 to put_pointer, and
   the array forms. ITEM_WIDTHS has the size of each. */
typedef enum {
  ITEM_INT8, ITEM_INT16, ITEM_INT32, ITEM_INT64, ITEM_UINT8, ITEM_UINT16, ITEM_UINT32, ITEM_FLOAT32, ITEM_FLOAT64,
  ITEM_POINTER
} item_kind;

/* What a memory builtin reads or writes: COUNT items of SIZE bytes at OFFSET bytes past its pointer. A bad offset
   fails at OFFSET_SPAN, and a bad count, or memory that runs past an owned buffer, at COUNT_SPAN. */
typedef struct {
  int64_t offset, count;
  size_t size;
  uint32_t offset_span, count_span;
} memory_ask;

/* The block form of Native.memory_pointer and Native.from_string: the buffer it yields, and whether the block has
   been called. */
typedef struct {
  agc_stepper stepper;
  agc_value buffer;
  bool called;
} buffer_block;

/* A Native.arena block (agc_task.arena): the enclosing one of the same task, and the resources and owned buffers that
   the task registered while the block ran, in that order, in GC memory. Closed ones are dropped when the list grows
   (arena_add), so a block that opens and closes in a loop keeps a short list. */
typedef struct agc_arena {
  struct agc_arena *outer;
  agc_c_resource **items;
  size_t count, cap;
} agc_arena;

typedef struct {
  agc_stepper stepper;
  agc_arena arena;
  bool running;
} arena_block;

/* The prepared calls of the run, by signature string, and the struct layouts of Native.size_of, get_struct and
   put_struct, by layout code, in malloc memory (no GC pointers): open addressing over a
   power-of-two table, kept at most half full. find_entry runs with rt->sync held (call_entry takes it on a miss of
   the scheduler's memo), so the table needs no lock of its own. Entries live until the process ends, like the
   libraries. `walk` numbers the walks up from held resources (agc_c_resource.seen), under rt->sync. `holds` are the
   libraries that Native.load keeps open, one hold each (keep_hold), under rt->sync. */
/* The most missing libraries one run warns about: hostile bytecode may try any number of paths. */
#define MISSING_MAX 16

typedef struct agc_ffi_cache {
  ffi_entry **slots;
  size_t size, used;
  uint64_t walk;
  void **holds;
  size_t holds_used, holds_cap;
  /* The stored library paths that Native.load could not open in a run of a .agcb file (note_missing), for the
     warning at the end of the run; malloc'd copies, at most MISSING_MAX, under rt->sync. */
  CC_OWNS char *missing[MISSING_MAX];
  size_t missing_used;
} agc_ffi_cache;

/* The memo of one scheduler (agc_vm.ffi_memo): the entry of each signature String it looked up lately, in 64 sets of
   two by the String's address, the one used last first, so a call site, whose signature is one constant of the
   program, finds its prepared call with no hash of the text and no lock, and two hot signatures that share a set do
   not push each other out. A hit compares the address alone, which is sound because the memo keeps the String alive
   (GC memory, reachable from the scheduler), and a String never changes: no other text can come to live at that
   address while a slot names it. Hand-made bytecode that builds signatures at run time only misses more. The entries
   are malloc'd and never freed (agc_ffi_cache), so a slot never points at a freed one. */
#define MEMO_SETS 64
typedef struct agc_ffi_memo {
  const agc_string *keys[MEMO_SETS][2];
  ffi_entry *entries[MEMO_SETS][2];
} agc_ffi_memo;

/* A prepare of agc_ffi_prepare for agc_ffi_placed. */
typedef struct {
  const char *symbol;
  agc_c_type result;
  const agc_c_type *params;
  uint32_t count, fixed;
  agc_c_struct *result_struct;
  agc_c_struct *const *structs;
} prepare_try;

/* What a fast call holds while C runs, and how. PINNED (n entries) are pinned without rt->sync (pin_all): each held
   resource and the one it comes from. A call that makes resources, or whose resources the pins do not cover (one
   closed, or that comes from two or more), holds them under rt->sync instead (`locked`, hold): HELD has its e->holds
   entries then, on the stack unless struct fields make it longer. */
typedef struct {
  agc_c_resource *stack_held[AGC_FFI_MAX_PARAMS], **held;
  agc_c_resource *pinned[PIN_MAX];
  size_t n;
  bool locked;
} call_holds;

static const size_t ITEM_WIDTHS[] = {1, 2, 4, 8, 1, 2, 4, sizeof(float), sizeof(double), sizeof(void *)};
/* The kind of a compute call, defined after its halves: the end of the run walks only the jobs of this kind
   (agc_io_compute_each), since the compute pool runs other kinds too (the KDF and RSA key generation jobs of
   vm/crypto.c). */
static const agc_io_kind compute_io;
/* The kind of a dirty call of a native module (module_job), which the end of the run walks too. */
static const agc_io_kind module_io;
/* The jobs of the frees that run on the main thread. */
static const agc_io_kind frees_io;

static uint64_t text_hash(const char *data, size_t len) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t k = 0; k < len; k++) h = (h ^ (uint8_t)data[k]) * 1099511628211ULL;
  return h;
}

/* The integer type of a code of the signature or of a struct layout: i C.Int32, l C.Int64, g C.Int8, h C.Int16,
   u C.UInt8, w C.UInt16, j C.UInt32 and n C.Long. False for any other code. */
static bool int_type_of(char code, agc_c_type *type) {
  switch (code) {
    case 'i': *type = AGC_C_INT; return true;
    case 'l': *type = AGC_C_INT64; return true;
    case 'g': *type = AGC_C_INT8; return true;
    case 'h': *type = AGC_C_INT16; return true;
    case 'u': *type = AGC_C_UINT8; return true;
    case 'w': *type = AGC_C_UINT16; return true;
    case 'j': *type = AGC_C_UINT32; return true;
    case 'n': *type = AGC_C_LONG; return true;
    default: return false;
  }
}

/* The case labels of the integer types of a signature, the types whose int_bits is not 0. */
#define INT_CASES                                                                                                     \
  case AGC_C_INT:                                                                                                     \
  case AGC_C_INT64:                                                                                                   \
  case AGC_C_INT8:                                                                                                    \
  case AGC_C_INT16:                                                                                                   \
  case AGC_C_UINT8:                                                                                                   \
  case AGC_C_UINT16:                                                                                                  \
  case AGC_C_UINT32:                                                                                                  \
  case AGC_C_LONG

/* The bits of an integer type of a signature (C.Long has the platform's: 32 on Windows, 64 elsewhere), 0 for the other
   types. */
static unsigned int_bits(agc_c_type type) {
  switch (type) {
    case AGC_C_INT8:
    case AGC_C_UINT8: return 8;
    case AGC_C_INT16:
    case AGC_C_UINT16: return 16;
    case AGC_C_INT:
    case AGC_C_UINT32: return 32;
    case AGC_C_INT64: return 64;
    case AGC_C_LONG: return (unsigned)(sizeof(long) * CHAR_BIT);
    default: return 0;
  }
}

/* The one range rule of every integer that the VM writes into C, an argument, a struct field or a memory item of
   Native.put_*: N fits in BITS read as signed or as unsigned (8 bits take -128 to 255). C then gets N's low bits, so
   -1 and 255 are the same int8_t or uint8_t, as in C. */
static bool fits_bits(int64_t n, unsigned bits) {
  return bits >= 64 || (n >= -(INT64_C(1) << (bits - 1)) && n <= (INT64_C(1) << bits) - 1);
}

/* The C integer of TYPE at AT (a value slot or a struct field), which may be unaligned: a signed type is
   sign-extended and an unsigned one zero-extended, so a C.UInt32 above 2^31 is a positive Int. */
static agc_value int_load(agc_c_type type, const void *at) {
  bool sign = type != AGC_C_UINT8 && type != AGC_C_UINT16 && type != AGC_C_UINT32;
  switch (int_bits(type)) {
    case 8: {
      int8_t s;
      uint8_t u;
      memcpy(&s, at, sizeof s);
      memcpy(&u, at, sizeof u);
      return agc_int(sign ? (int64_t)s : (int64_t)u);
    }
    case 16: {
      int16_t s;
      uint16_t u;
      memcpy(&s, at, sizeof s);
      memcpy(&u, at, sizeof u);
      return agc_int(sign ? (int64_t)s : (int64_t)u);
    }
    case 32: {
      int32_t s;
      uint32_t u;
      memcpy(&s, at, sizeof s);
      memcpy(&u, at, sizeof u);
      return agc_int(sign ? (int64_t)s : (int64_t)u);
    }
    default: {
      int64_t s;
      memcpy(&s, at, sizeof s);
      return agc_int(s);
    }
  }
}

/* Writes N, which fits_bits has checked, as the C integer of TYPE at AT, which may be unaligned: its low bits. */
static void int_store(agc_c_type type, int64_t n, void *at) {
  switch (int_bits(type)) {
    case 8: {
      uint8_t x = (uint8_t)n;
      memcpy(at, &x, sizeof x);
      break;
    }
    case 16: {
      uint16_t x = (uint16_t)n;
      memcpy(at, &x, sizeof x);
      break;
    }
    case 32: {
      uint32_t x = (uint32_t)n;
      memcpy(at, &x, sizeof x);
      break;
    }
    default: memcpy(at, &n, sizeof n); break;
  }
}

/* The C type of a code of the signature; a capital is an out parameter of that type (*OUT set), for the types that
   can be one. */
static bool c_type_of(char code, bool result, agc_c_type *type, bool *out) {
  *out = false;
  if (!result && code != '\0' && strchr("ILGHUWJNDFBPR", code)) {
    *out = true;
    code = (char)(code - 'A' + 'a');
  }
  if (int_type_of(code, type)) return true;
  switch (code) {
    case 'd': *type = AGC_C_DOUBLE; return true;
    case 'f': *type = AGC_C_FLOAT; return true;
    case 'b': *type = AGC_C_BOOL; return true;
    case 's': *type = AGC_C_STRING; return true;
    case 'p': *type = AGC_C_POINTER; return true;
    case 'r': *type = AGC_C_RESOURCE; return true;
    case 'y': *type = AGC_C_BYTES; return !result;
    case 'v': *type = AGC_C_VOID; return result;
    case '{': *type = AGC_C_STRUCT; return true;
    default: return false;
  }
}

/* A malloc'd NUL-terminated copy of LEN bytes. */
static CC_OWNS char *text_copy(const char *data, size_t len) {
  char *out = malloc(len + 1);
  if (!out) agc_out_of_memory();
  memcpy(out, data, len);
  out[len] = '\0';
  return out;
}

/* The next word of [*at, *at + *left) up to a space, which is skipped; false when no space is left or the word is
   empty. */
static bool next_word(const char **at, size_t *left, const char **word, size_t *len) {
  const char *space = memchr(*at, ' ', *left);
  if (!space || space == *at) return false;
  *word = *at;
  *len = (size_t)(space - *at);
  *left -= *len + 1;
  *at = space + 1;
  return true;
}

/* An ASCII identifier: the resource name is shown by IO.inspect, so it must be valid UTF-8 that no cut can split. */
static bool identifier(const char *text, size_t len) {
  for (size_t k = 0; k < len; k++) {
    char c = text[k];
    bool letter = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    if (!letter && (k == 0 || c < '0' || c > '9')) return false;
  }
  return len > 0;
}

static _Noreturn void bad_signature(agc_vm *vm, uint32_t span) {
  agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: bad native signature", span);
}

/* The String of a message of the system loader, whose bytes (a path, the OS text) may not be UTF-8: those become
   U+FFFD. */
static agc_string *loader_text(const char *error) {
  return agc_utf8_decode((const uint8_t *)error, strlen(error), "\xEF\xBF\xBD");
}

static _Noreturn void load_failed(agc_vm *vm, const char *error, uint32_t span) {
  agc_fail_text(vm, "RUNTIME-NATIVE-LOAD", loader_text(error), span);
}

static void *try_prepare(const char *library, void *ctx, char *error, size_t size) {
  const prepare_try *w = ctx;
  return agc_ffi_prepare(library, w->symbol, w->result, w->params, w->count, w->fixed, w->result_struct, w->structs,
                         error, size);
}

static void *try_open(const char *library, void *ctx, char *error, size_t size) {
  (void)ctx;
  return agc_ffi_open(library, error, size);
}

/* CTX is the function name; any non-NULL pointer says found. */
static void *try_function(const char *library, void *ctx, char *error, size_t size) {
  (void)error;
  (void)size;
  return agc_ffi_has_function(library, ctx) ? ctx : NULL;
}

/* The length of the struct "{...}" at the start of TEXT (LEN bytes), up to its closing brace, or 0 when its braces do
   not close or nest deeper than STRUCT_MAX_DEPTH. Every layout comes through here, so no recursion over one nests
   deeper than that. */
static size_t group_length(const char *text, size_t len) {
  uint32_t depth = 0;
  for (size_t k = 0; k < len; k++) {
    if (text[k] == '{' && ++depth > STRUCT_MAX_DEPTH) return 0;
    if (text[k] == '}' && --depth == 0) return k + 1;
  }
  return 0;
}

static void struct_free(agc_c_struct *s) { // NOLINT(misc-no-recursion)
  if (!s) return;
  for (uint32_t k = 0; k < s->count; k++) struct_free(s->nested[k]);
  free(s);
}

/* The layout of the struct "{N:CODES}" at *AT, whose braces group_length has checked, before END; *AT moves past it. N
   is a struct of the program P with one field per code: an integer code (int_type_of), d, f, b, p or a nested struct.
   *LEAVES counts the fields of the whole tree, nested ones included. NULL when any part is wrong, with nothing left
   allocated. */
static agc_c_struct *struct_parse(const agc_program *p, const char **at, const char *end, uint32_t *leaves) { // NOLINT(misc-no-recursion)
  const char *c = *at + 1;
  uint32_t index = 0, digits = 0;
  for (; c < end && *c >= '0' && *c <= '9' && digits < 9; c++, digits++) index = index * 10 + (uint32_t)(*c - '0');
  if (!digits || c == end || *c != ':' || !p || index >= p->struct_count) return NULL;
  c++;
  uint32_t count = 0;
  for (const char *f = c; f < end && *f != '}'; count++) {
    size_t len = *f == '{' ? group_length(f, (size_t)(end - f)) : 1;
    if (!len) return NULL;
    f += len;
  }
  if (!count || count != p->structs[index].count) return NULL;
  agc_c_struct *s = calloc(1, sizeof *s + count * (sizeof(size_t) + sizeof(agc_c_struct *) + sizeof(agc_c_type)));
  if (!s) agc_out_of_memory();
  s->offsets = (size_t *)(void *)(s + 1);
  s->nested = (agc_c_struct **)(void *)(s->offsets + count);
  s->types = (agc_c_type *)(void *)(s->nested + count);
  s->count = count;
  s->index = index;
  bool good = true;
  for (uint32_t k = 0; k < count && good; k++) {
    agc_c_type type = AGC_C_VOID;
    switch (*c) {
      case 'd': type = AGC_C_DOUBLE; break;
      case 'f': type = AGC_C_FLOAT; break;
      case 'b': type = AGC_C_BOOL; break;
      case 'p': type = AGC_C_POINTER; break;
      case '{': type = AGC_C_STRUCT; break;
      default: (void)int_type_of(*c, &type); break;
    }
    s->types[k] = type;
    if (type == AGC_C_STRUCT) {
      s->nested[k] = struct_parse(p, &c, end, leaves);
      good = s->nested[k] != NULL;
      if (good) s->pointers += s->nested[k]->pointers;
    } else {
      good = type != AGC_C_VOID && ++*leaves <= STRUCT_MAX_FIELDS;
      s->pointers += type == AGC_C_POINTER;
      c++;
    }
  }
  if (!good || c == end || *c != '}') {
    struct_free(s);
    return NULL;
  }
  *at = c + 1;
  return s;
}

/* The layout of the struct that is exactly the LEN bytes at TEXT, or NULL. */
static agc_c_struct *layout_of(agc_vm *vm, const char *text, size_t len) {
  const char *at = text;
  uint32_t leaves = 0;
  agc_c_struct *s = struct_parse(vm->rt->program, &at, text + len, &leaves);
  if (s && at != text + len) {
    struct_free(s);
    return NULL;
  }
  return s;
}

static void discard_frees(free_list *frees) {
  for (uint32_t k = 0; k < frees->count; k++)
    if (frees->calls[k]) agc_ffi_discard(frees->calls[k]);
}

static void free_layouts(agc_c_struct *result_struct, agc_c_struct **structs, uint32_t count) {
  struct_free(result_struct);
  for (uint32_t k = 0; k < count; k++) struct_free(structs[k]);
}

/* Whether every struct of a prepared signature is at most STRUCT_MAX_SIZE bytes. */
static bool layouts_fit(const agc_c_struct *result_struct, agc_c_struct *const *structs, uint32_t count) {
  bool fit = !result_struct || result_struct->size <= STRUCT_MAX_SIZE;
  for (uint32_t k = 0; k < count; k++) fit = fit && (!structs[k] || structs[k]->size <= STRUCT_MAX_SIZE);
  return fit;
}

static bool starts(const char *data, size_t len, const char *prefix, size_t prefix_len) {
  return len >= prefix_len && memcmp(data, prefix, prefix_len) == 0;
}

/* The mode of a signature of DATA (LEN bytes), by its first word, and in *AT where the text after that word starts. */
static agc_call_mode call_mode(const char *data, size_t len, size_t *at) {
  bool compute = starts(data, len, COMPUTE_PREFIX, COMPUTE_PREFIX_LEN);
  bool main = starts(data, len, MAIN_PREFIX, MAIN_PREFIX_LEN);
  *at = compute ? COMPUTE_PREFIX_LEN : main ? MAIN_PREFIX_LEN : 0;
  return compute ? AGC_CALL_COMPUTE : main ? AGC_CALL_MAIN : AGC_CALL_SHORT;
}

/* Where the text after "module " starts in a signature of DATA (LEN bytes), or 0 when it is no signature of a native
   module. */
static size_t module_start(const char *data, size_t len) {
  size_t at;
  (void)call_mode(data, len, &at);
  return starts(data + at, len - at, MODULE_PREFIX, MODULE_PREFIX_LEN) ? at + MODULE_PREFIX_LEN : 0;
}

/* The entry of a function of a native module: the text after "module " of its signature, bound by the module. */
static ffi_entry *module_entry(agc_vm *vm, const agc_string *text, size_t start, agc_call_mode mode,
                               uint32_t span) {
  agc_native_fn *fn = agc_native_bind(vm, text->data + start, text->bytes - start, mode, span);
  ffi_entry *e = calloc(1, sizeof(ffi_entry));
  if (!e) agc_out_of_memory();
  e->module = fn;
  e->mode = mode;
  e->inputs = agc_native_arity(fn);
  return e;
}

/* "CODES SYMBOL LIBRARY": the result code, then one code per parameter (a capital for an out parameter), a space, the C
   name, a space, and the library (which may hold spaces), with "compute " in front for a compute def. A variadic
   function has a "." among the codes where its variadic part starts, after one C parameter at least; the codes after it
   are never an out parameter, a C.Bool, a C.Float or an integer narrower than an int, which C would promote. Each
   resource the call makes adds two words after the C name, the C name of its free function and the resource's name, an
   identifier: the result's first (code r), then each out resource's (code R), in order. A free word that starts with &
   (`free_ref:`) names a function that takes the address of the pointer, void free(void **). A call through a C
   function pointer has the code c first: the argument is the address to call, and SYMBOL (the def's name) is only
   shown. The code e, only as the last code (a "." may follow), is the argument that holds the free function of each
   resource the call makes whose free word is C.Function; the call has one exactly when such a resource needs it. A
   struct passed or returned by value is one code "{N:CODES}": N is its index in the program's struct table and CODES
   has one code per field, in the struct's field order, an integer code, d, f, b, p or a nested struct; it is never an
   out parameter or after the ".". The front end writes it (compiler/lower/lower_native.agc); the bytecode may hold
   anything, so every part is checked here. A signature whose word after any "compute " or "main " is "module " is a
   function of a native module instead, which vm/native_module.c binds; no other may start with "main ". */
static ffi_entry *parse_signature(agc_vm *vm, const agc_string *text, uint32_t span) {
  const char *at = text->data;
  size_t left = text->bytes;
  size_t skipped;
  agc_call_mode mode = call_mode(at, left, &skipped);
  size_t module = module_start(at, left);
  if (module) return module_entry(vm, text, module, mode, span);
  if (mode == AGC_CALL_MAIN) bad_signature(vm, span);
  at += skipped;
  left -= skipped;
  const char *codes, *symbol;
  size_t codes_len, symbol_len;
  if (!next_word(&at, &left, &codes, &codes_len) || !next_word(&at, &left, &symbol, &symbol_len))
    bad_signature(vm, span);
  /* The codes, one item each: a letter, or a struct up to its closing brace (GROUPS has where each starts and its
     length). The "." comes out of them, after the result and one parameter at least; a second one is then an unknown
     code. BEFORE counts the parameter codes in front of it. */
  uint32_t before = UINT32_MAX, items = 0;
  char kinds[AGC_FFI_MAX_PARAMS + 1] = {0};
  const char *groups[AGC_FFI_MAX_PARAMS + 1];
  size_t group_lens[AGC_FFI_MAX_PARAMS + 1];
  for (size_t k = 0; k < codes_len;) {
    if (codes[k] == '.' && before == UINT32_MAX && items >= 2) {
      before = items - 1;
      k++;
      continue;
    }
    size_t len = codes[k] == '{' ? group_length(codes + k, codes_len - k) : 1;
    if (items == AGC_FFI_MAX_PARAMS + 1 || len == 0) bad_signature(vm, span);
    kinds[items] = codes[k];
    groups[items] = codes + k;
    group_lens[items++] = len;
    k += len;
  }
  agc_c_type result, params[AGC_FFI_MAX_PARAMS], c_params[AGC_FFI_MAX_PARAMS];
  bool out[AGC_FFI_MAX_PARAMS], optional[AGC_FFI_MAX_PARAMS] = {false}, result_out;
  uint8_t arg[AGC_FFI_MAX_PARAMS];
  /* The item of each C parameter, for the layout of a struct. */
  uint32_t item_of[AGC_FFI_MAX_PARAMS];
  if (!c_type_of(kinds[0], true, &result, &result_out)) bad_signature(vm, span);
  uint32_t total = items - 1, count = 0, outs = 0, inputs = 0, fixed = AGC_FFI_NOT_VARIADIC;
  int32_t free_input = -1;
  bool by_pointer = false;
  free_list frees;
  frees.count = 0;
  bool made = result == AGC_C_RESOURCE;
  if (made) frees.count++;
  /* COUNT is the number of C parameters so far; the c and e arguments are not passed to C. */
  for (uint32_t k = 0; k < total; k++) {
    if (k == before) fixed = count;
    char code = kinds[k + 1];
    if (code == 'c' && k == 0) {
      by_pointer = true;
      inputs++;
      continue;
    }
    if (code == 'e' && k + 1 == total && k < before) {
      free_input = (int32_t)inputs++;
      continue;
    }
    /* An Optional of a callback (code o): a resource, or none for NULL. */
    optional[count] = code == 'o';
    if (optional[count]) {
      params[count] = AGC_C_RESOURCE;
      out[count] = false;
    } else if (!c_type_of(code, false, &params[count], &out[count])) {
      bad_signature(vm, span);
    }
    bool promoted = params[count] == AGC_C_BOOL || params[count] == AGC_C_FLOAT ||
                    (int_bits(params[count]) && int_bits(params[count]) < 32);
    if (k >= before && (out[count] || promoted || params[count] == AGC_C_STRUCT)) bad_signature(vm, span);
    item_of[count] = k + 1;
    /* C gets a pointer to the slot of an out parameter. */
    c_params[count] = out[count] ? AGC_C_POINTER : params[count];
    if (!out[count]) arg[count] = (uint8_t)inputs++;
    outs += out[count];
    if (out[count] && params[count] == AGC_C_RESOURCE) frees.count++;
    count++;
  }
  if (before == total) fixed = count;
  if (before != UINT32_MAX && fixed == 0) bad_signature(vm, span);
  bool any_by_pointer = false;
  for (uint32_t k = 0; k < frees.count; k++) {
    if (!next_word(&at, &left, &frees.names[k], &frees.lens[k]) ||
        !next_word(&at, &left, &frees.kinds[k], &frees.kind_lens[k]) ||
        !identifier(frees.kinds[k], frees.kind_lens[k]))
      bad_signature(vm, span);
    frees.by_ref[k] = frees.names[k][0] == BY_REF;
    if (frees.by_ref[k]) {
      frees.names[k]++;
      frees.lens[k]--;
    }
    frees.by_pointer[k] = frees.lens[k] == BY_POINTER_LEN && memcmp(frees.names[k], BY_POINTER, BY_POINTER_LEN) == 0;
    /* A free_ref: kind is always a C name: a lone & or &C.Function is no signature of the front end. */
    if (frees.by_ref[k] && (frees.lens[k] == 0 || frees.by_pointer[k])) bad_signature(vm, span);
    any_by_pointer = any_by_pointer || frees.by_pointer[k];
    frees.calls[k] = NULL;
  }
  if (any_by_pointer != (free_input >= 0)) bad_signature(vm, span);
  /* A NUL inside a name would cut it short for the system loader: such a name opens nothing. */
  bool nul = left == 0 || memchr(at, 0, left) || memchr(symbol, 0, symbol_len);
  for (uint32_t k = 0; k < frees.count && !nul; k++) nul = memchr(frees.names[k], 0, frees.lens[k]) != NULL;
  if (nul) load_failed(vm, "a library or function name is empty or holds a NUL character", span);
  agc_c_struct *result_struct = NULL, *structs[AGC_FFI_MAX_PARAMS] = {NULL};
  bool laid_out = result != AGC_C_STRUCT || (result_struct = layout_of(vm, groups[0], group_lens[0])) != NULL;
  for (uint32_t k = 0; k < count && laid_out; k++)
    if (params[k] == AGC_C_STRUCT)
      laid_out = (structs[k] = layout_of(vm, groups[item_of[k]], group_lens[item_of[k]])) != NULL;
  if (!laid_out) {
    free_layouts(result_struct, structs, count);
    bad_signature(vm, span);
  }
  char *stored = text_copy(at, left), *symbol_text = text_copy(symbol, symbol_len);
  char error[512];
  prepare_try want = {by_pointer ? NULL : symbol_text, result, c_params, count, fixed, result_struct, structs};
  /* LIBRARY is the path the call opened, so the free functions come from that same file. */
  char *library = NULL;
  agc_ffi_call *call = agc_ffi_placed(vm->rt, stored, try_prepare, &want, &library, error, sizeof error);
  if (!library) library = text_copy(stored, strlen(stored));
  free(stored);
  if (call && !layouts_fit(result_struct, structs, count)) {
    agc_ffi_discard(call);
    free(library);
    free(symbol_text);
    free_layouts(result_struct, structs, count);
    bad_signature(vm, span);
  }
  bool prepared = call != NULL;
  for (uint32_t k = 0; k < frees.count && prepared; k++) {
    /* Each free function is in the same library, or at the address the call gets, and takes the pointer, or its
       address: void free(void *) or void free(void **), both one pointer to libffi. */
    char *free_text = frees.by_pointer[k] ? NULL : text_copy(frees.names[k], frees.lens[k]);
    const agc_c_type pointer = AGC_C_POINTER;
    frees.calls[k] = agc_ffi_prepare(library, free_text, AGC_C_VOID, &pointer, 1, AGC_FFI_NOT_VARIADIC, NULL, NULL,
                                     error, sizeof error);
    free(free_text);
    prepared = frees.calls[k] != NULL;
  }
  free(library);
  if (!prepared) {
    if (call) agc_ffi_discard(call);
    discard_frees(&frees);
    free(symbol_text);
    free_layouts(result_struct, structs, count);
    load_failed(vm, error, span);
  }
  ffi_entry *e = calloc(1, sizeof(ffi_entry));
  if (!e) agc_out_of_memory();
  e->mode = mode;
  e->by_pointer = by_pointer;
  e->free_input = free_input;
  e->call = call;
  e->result = result;
  e->count = count;
  e->outs = outs;
  memcpy(e->params, params, count * sizeof(agc_c_type));
  memcpy(e->out, out, count * sizeof(bool));
  memcpy(e->optional, optional, count * sizeof(bool));
  memcpy(e->structs, structs, count * sizeof(agc_c_struct *));
  e->result_struct = result_struct;
  e->holds = count;
  for (uint32_t k = 0; k < count; k++) {
    if (!structs[k]) continue;
    e->struct_bytes += STRUCT_ROUND(structs[k]->size);
    e->holds += structs[k]->pointers;
  }
  if (result_struct) e->struct_bytes += AGC_FFI_RESULT_SIZE(result_struct->size);
  uint32_t kind = made ? 1 : 0;
  for (uint32_t k = 0; k < count; k++) {
    if (!out[k]) {
      e->arg[k] = arg[k];
    } else if (params[k] == AGC_C_RESOURCE) {
      if (!e->made) {
        e->made = calloc(count, sizeof(made_kind));
        if (!e->made) agc_out_of_memory();
      }
      made_kind *m = &e->made[k];
      m->free = frees.calls[kind];
      m->name = text_copy(frees.kinds[kind], frees.kind_lens[kind]);
      m->by_pointer = frees.by_pointer[kind];
      m->by_ref = frees.by_ref[kind];
      kind++;
    }
  }
  e->inputs = inputs;
  if (made) {
    e->free = frees.calls[0];
    e->free_by_pointer = frees.by_pointer[0];
    e->free_by_ref = frees.by_ref[0];
    e->resource = text_copy(frees.kinds[0], frees.kind_lens[0]);
    e->symbol = symbol_text;
  } else {
    free(symbol_text);
  }
  return e;
}

static void cache_grow(agc_ffi_cache *c) {
  size_t size = c->size ? c->size * 2 : 64;
  ffi_entry **slots = calloc(size, sizeof(ffi_entry *));
  if (!slots) agc_out_of_memory();
  for (size_t k = 0; k < c->size; k++) {
    ffi_entry *e = c->slots[k];
    if (!e) continue;
    size_t at = e->hash & (size - 1);
    while (slots[at]) at = (at + 1) & (size - 1);
    slots[at] = e;
  }
  free(c->slots);
  c->slots = slots;
  c->size = size;
}

/* The entry of the layout code TEXT, exactly one struct "{N:CODES}" (parse_signature has the codes), laid out as a
   struct argument is, at most STRUCT_MAX_SIZE bytes. Its braces go through group_length first, as a struct of a
   signature does, so the depth limit is the same. */
static ffi_entry *parse_layout(agc_vm *vm, const agc_string *text, uint32_t span) {
  bool grouped = text->bytes && text->data[0] == '{' && group_length(text->data, text->bytes) == text->bytes;
  agc_c_struct *s = grouped ? layout_of(vm, text->data, text->bytes) : NULL;
  if (s && (!agc_ffi_layout(s) || s->size > STRUCT_MAX_SIZE)) {
    struct_free(s);
    s = NULL;
  }
  if (!s) bad_signature(vm, span);
  ffi_entry *e = calloc(1, sizeof(ffi_entry));
  if (!e) agc_out_of_memory();
  e->layout = true;
  e->result_struct = s;
  return e;
}

/* The cache of the run, made at its first use. */
static agc_ffi_cache *ffi_cache(agc_vm *vm) {
  agc_runtime *rt = vm->rt;
  if (!rt->ffi) {
    rt->ffi = calloc(1, sizeof(agc_ffi_cache));
    if (!rt->ffi) agc_out_of_memory();
    cache_grow(rt->ffi);
  }
  return rt->ffi;
}

/* The prepared signature TEXT, or with LAYOUT the layout entry of a struct, from the cache of the run. One cache holds
   both, so an entry of the other kind is bad bytecode. */
static ffi_entry *find_entry(agc_vm *vm, const agc_string *text, bool layout, uint32_t span) {
  agc_ffi_cache *c = ffi_cache(vm);
  uint64_t hash = text_hash(text->data, text->bytes);
  size_t at = hash & (c->size - 1);
  for (ffi_entry *e = c->slots[at]; e; e = c->slots[at]) {
    if (e->hash == hash && e->key_len == text->bytes && memcmp(e->key, text->data, text->bytes) == 0) {
      if (e->layout != layout) bad_signature(vm, span);
      return e;
    }
    at = (at + 1) & (c->size - 1);
  }
  if (c->used >= FFI_MAX_CALLS) agc_fail(vm, "RUNTIME-NATIVE-LOAD", "too many native signatures in one run", span);
  ffi_entry *e = layout ? parse_layout(vm, text, span) : parse_signature(vm, text, span);
  e->key = malloc(text->bytes ? text->bytes : 1);
  if (!e->key) agc_out_of_memory();
  memcpy(e->key, text->data, text->bytes);
  e->key_len = text->bytes;
  e->hash = hash;
  if ((c->used + 1) * 2 > c->size) cache_grow(c);
  at = hash & (c->size - 1);
  while (c->slots[at]) at = (at + 1) & (c->size - 1);
  c->slots[at] = e;
  c->used++;
  return e;
}

/* The entry of the signature or layout code SIGNATURE (a String; with LAYOUT a layout entry) through the scheduler's
   memo; a miss looks it up in the cache of the run under rt->sync and fills the slot. An entry of the other kind is
   bad bytecode, as in find_entry. */
static ffi_entry *call_entry(agc_vm *vm, agc_value signature, bool layout, uint32_t span) {
  const agc_string *text = agc_as_string(vm, signature);
  agc_ffi_memo *memo = vm->ffi_memo;
  if (!memo) memo = vm->ffi_memo = agc_alloc(sizeof *memo);
  /* Fibonacci hashing of the address above its alignment bits; MEMO_SETS is 2^6. */
  size_t at = (size_t)(((uint64_t)((uintptr_t)text >> 3) * UINT64_C(0x9E3779B97F4A7C15)) >> 58);
  const agc_string **keys = memo->keys[at];
  ffi_entry **entries = memo->entries[at];
  ffi_entry *e;
  if (keys[0] == text) {
    e = entries[0];
  } else if (keys[1] == text) {
    e = entries[1];
    keys[1] = keys[0];
    entries[1] = entries[0];
    keys[0] = text;
    entries[0] = e;
  } else {
    agc_sync_take(vm);
    e = find_entry(vm, text, layout, span);
    agc_sync_drop(vm);
    /* A signature made at run time in the task's chunks is not kept: its address may name another text later. */
    if (__builtin_expect(agc_young_on, 0) && agc_young_inside(text)) return e;
    keys[1] = keys[0];
    entries[1] = entries[0];
    keys[0] = text;
    entries[0] = e;
    return e;
  }
  if (e->layout != layout) bad_signature(vm, span);
  return e;
}

static void run_free(void *arg) {
  free_run *run = arg;
  agc_c_value unused;
  agc_ffi_invoke(run->call, run->at, &run->arg, &unused);
}

/* Runs FREE_CALL on the pointer in SLOT unless it is NULL: the function at AT, or the prepared one when AT is NULL. A
   void free(void *) gets the pointer; a void free(void **) (BY_REF, free_ref:) gets SLOT, where C may write NULL. A
   callback that the free function calls (SQLite's xDestroy) runs nothing and gives zero. */
static void free_pointer(agc_ffi_call *free_call, void *at, bool by_ref, void **slot) {
  if (!*slot) return;
  free_run run = {free_call, at, {.p = by_ref ? (void *)slot : *slot}};
  agc_ffi_refusing_callbacks(run_free, &run);
}

/* Frees the pointer in SLOT: an owned buffer (BUFFER) is malloc'd memory, whose SIZE bytes new_buffer counted against
   --max-heap and this gives back (no other place frees one), the state of a resource of a native module goes to the
   free function of its ROW, and any other resource to FREE_CALL as in free_pointer. */
static void free_native(bool buffer, size_t size, const void *row, agc_ffi_call *free_call, void *at, bool by_ref,
                        void **slot) {
  if (buffer) {
    free(*slot);
    if (agc_heap_limit()) agc_heap_give(size);
  } else if (row)
    agc_native_free_state(row, *slot);
  else
    free_pointer(free_call, at, by_ref, slot);
}

/* Calls the free function of the resource, once. A callback has none: its closure is shared and never freed. */
static void call_free(agc_c_resource *res) {
  res->closed = res->freed = true;
  if (res->callback) {
    res->pointer = NULL;
    return;
  }
  free_native(res->buffer, res->size, res->row, res->free, res->free_at, res->by_ref, &res->pointer);
}

static void list_init(res_list *l) {
  l->items = l->inline_items;
  l->count = 0;
  l->cap = RES_INLINE;
}

static void list_push(res_list *l, agc_c_resource *res) {
  if (l->count == l->cap) {
    size_t cap = agc_size_mul(l->cap, 2);
    agc_c_resource **items = malloc(agc_size_mul(cap, sizeof *items));
    if (!items) agc_out_of_memory();
    memcpy(items, l->items, l->count * sizeof *items);
    if (l->items != l->inline_items) free(l->items);
    l->items = items;
    l->cap = cap;
  }
  l->items[l->count++] = res;
}

static void list_free(res_list *l) {
  if (l->items != l->inline_items) free(l->items);
}

static size_t up_count(const agc_c_resource *res) { return res->ups ? res->up_count : res->up != NULL; }
static agc_c_resource *up_at(const agc_c_resource *res, size_t j) { return res->ups ? res->ups[j] : res->up; }

/* What a link to FIRST stands for: a resource that is open, a freed one with two or more parents, or NULL. A freed
   one with one parent or none is passed over, and the caller moves the link to what it gives, so later reads skip it
   in one step and a chain of resources each closed once used (x = next(x)) keeps only its open links. Moving past a
   freed resource keeps every open one above it in reach. Each freed one passed over is moved to the same end too
   (path compression), so a chain closed in one batch is walked once, not once per resource below it: with y made from
   each x of the chain, a call on every y would otherwise walk the whole freed chain above it. A freed resource holds
   nothing, so moving its link changes no hold. */
static agc_c_resource *settle(agc_c_resource *first) {
  agc_c_resource *top = first;
  while (top && top->freed && !top->ups) top = top->up;
  for (agc_c_resource *res = first, *next; res != top; res = next) {
    next = res->up;
    res->up = top;
  }
  return top;
}

/* Settles every link of RES. A sole link that ends at a freed resource with two or more parents takes those over
   (the array is shared, and settling it is right for both), so a chain made by next(ctx, x) skips its freed links
   too. `ups` is set before `up` is cleared: a fast call reads them without rt->sync, `up` first (pin_all), so it finds
   the freed parent or the array, never neither. */
static void settle_links(agc_c_resource *res) {
  if (!res->ups) {
    agc_c_resource *p = settle(res->up);
    if (p != res->up) res->up = p;
    if (!p || !p->freed) return;
    res->up_count = p->up_count;
    res->ups = p->ups;
    res->up = NULL;
  }
  for (size_t j = 0; j < res->up_count; j++) res->ups[j] = settle(res->ups[j]);
}

/* Counts one hold in each open resource that RES comes from. The links are settled first, and a link that holds is
   never moved while it holds (a held resource is not freed), so the release finds the same ones (push_parents). */
static void hold_parents(agc_c_resource *res) {
  settle_links(res);
  for (size_t j = 0, n = up_count(res); j < n; j++) {
    agc_c_resource *p = up_at(res, j);
    if (p && !p->freed) p->jobs++;
  }
}

/* Counts the call in the `jobs` of each resource of HELD (HOLDS entries, NULL ones skipped) and of each open resource
   that one comes from (release_held undoes it): a fixed number of links per call, whatever the chain above. */
static void hold(agc_c_resource *const *held, uint32_t holds) {
  for (uint32_t k = 0; k < holds; k++) {
    // cchecker: ignore CC-TIDY-CLANG-ANALYZER-CORE-UNINITIALIZED-BRANCH: every caller fills the first HOLDS entries
    if (!held[k]) continue;
    held[k]->jobs++;
    hold_parents(held[k]);
  }
}

static end_free free_of(const agc_c_resource *res) {
  return (end_free){res->free, res->free_at, res->pointer, res->row, res->size, res->buffer, res->by_ref};
}

/* A free is posted at once, so it runs before any main def that is called after it. */
static void free_on_main(agc_vm *vm, end_frees *batch, agc_c_resource *one, module_job *call, agc_value context) {
  main_frees *f = malloc(sizeof *f);
  if (!f) agc_out_of_memory();
  atomic_fetch_add(&vm->rt->main_frees, 1);
  f->pending = &vm->rt->main_frees;
  f->counted = false;
  f->batch = batch;
  f->one = one;
  f->call = call;
  f->held = call ? call->held : &f->one;
  f->holds = call ? call->holds : one != NULL;
  atomic_init(&f->ran, false);
  agc_io_main_always(vm, &frees_io, f, context);
}

static void free_one_on_main(agc_vm *vm, agc_c_resource *res) {
  end_frees *batch = malloc(sizeof *batch + sizeof(end_free));
  if (!batch) agc_out_of_memory();
  batch->count = 1;
  batch->items[0] = free_of(res);
  /* A resource closed while held holds its parents already. */
  if (!res->carries) hold_parents(res);
  res->jobs++;
  res->closed = res->freed = true;
  free_on_main(vm, batch, res, NULL, agc_c_resource_value(res));
}

/* Frees the resource and drops its registry entry; under rt->sync, with no call holding or pinning it. */
static void free_resource(agc_vm *vm, agc_c_resource *res) {
  if (res->main)
    free_one_on_main(vm, res);
  else
    call_free(res);
  res->state->native = NULL;
  agc_unregister(vm, res->state);
}

/* Pushes on TODO each open resource that RES comes from: one hold of each to drop (hold_parents counted it). */
static void push_parents(agc_c_resource *res, res_list *todo) {
  settle_links(res);
  for (size_t j = 0, n = up_count(res); j < n; j++) {
    agc_c_resource *p = up_at(res, j);
    if (p && !p->freed) list_push(todo, p);
  }
}

/* Whether no native call can reach RES any more: none holds it or pins it (`calls`, read seq_cst after a close
   stores `closed`: see pin_one). A callback is never held, so a close frees it at once. */
static bool unreached(const agc_c_resource *res) { return !res->jobs && !atomic_load(&res->calls); }

/* Frees RES if it was closed and nothing reaches it any more; one that carried holds for what it comes from
   (close_resource) pushes them on TODO, unless its free runs later, on the main thread, and needs them until then
   (main_frees_done). Under rt->sync. */
static void free_if_unreached(agc_vm *vm, agc_c_resource *res, res_list *todo) {
  if (!res->closed || res->freed || !unreached(res)) return;
  free_resource(vm, res);
  if (res->carries && !res->main) push_parents(res, todo);
}

/* Drops one hold of RES; the last one frees it if it was closed meanwhile (free_if_unreached). */
static void drop_hold(agc_vm *vm, agc_c_resource *res, res_list *todo) {
  if (--res->jobs) return;
  free_if_unreached(vm, res, todo);
}

/* Pins RES for a fast call that holds no rt->sync, and lists it in PINNED (*N) for unpin_all: true when it is open,
   and then nothing frees it until the unpin. The pin is a seq_cst add to `calls` before a seq_cst read of `closed`;
   close_resource stores `closed` before it reads `calls` (unreached). So either the close sees the pin and leaves the
   free to the last unpin, or the pin sees the close and the call does not use the pointer. */
static bool pin_one(agc_c_resource *res, agc_c_resource **pinned, size_t *n) {
  atomic_fetch_add(&res->calls, 1);
  pinned[(*n)++] = res;
  return !res->closed;
}

/* Pins each resource of HELD (HOLDS entries, NULL ones skipped) and the open resource it comes from, as hold and
   hold_parents count them, without rt->sync. False when one is closed, or comes from two or more resources (`ups`),
   which the locked path sorts out; what was pinned so far is in PINNED for the caller to undo. A link moves only past
   a freed resource (settle), so once its target is pinned open it stays; `up` is read before `ups`, the reverse of
   the order settle_links writes them in. */
static bool pin_all(agc_c_resource *const *held, uint32_t holds, agc_c_resource **pinned, size_t *n) {
  for (uint32_t k = 0; k < holds; k++) {
    // cchecker: ignore CC-TIDY-CLANG-ANALYZER-CORE-UNINITIALIZED-ASSIGN: every caller fills the first HOLDS entries
    agc_c_resource *res = held[k];
    if (!res) continue;
    if (!pin_one(res, pinned, n)) return false;
    agc_c_resource *up = res->up;
    if (res->ups) return false;
    if (up && !pin_one(up, pinned, n)) return false;
  }
  return true;
}

/* Undoes the N pins of PINNED. A resource closed while pinned was left to its last call (close_resource found `calls`
   set): the unpin that drops the last pin and then reads `closed` set frees it under rt->sync, as drop_hold does for
   a held one; free_if_unreached decides, so a free that the close or another unpin made is not made twice. */
static void unpin_all(agc_vm *vm, agc_c_resource *const *pinned, size_t n) {
  bool closed = false;
  for (size_t k = 0; k < n; k++)
    if (atomic_fetch_sub(&pinned[k]->calls, 1) == 1 && pinned[k]->closed) closed = true;
  if (!closed) return;
  agc_sync_take(vm);
  res_list todo;
  list_init(&todo);
  for (size_t k = 0; k < n; k++) free_if_unreached(vm, pinned[k], &todo);
  while (todo.count) drop_hold(vm, todo.items[--todo.count], &todo);
  list_free(&todo);
  agc_sync_drop(vm);
}

/* Native.close and the end of the owning task (§14.5): the resource is closed and leaves its owner at once, and is
   freed now, or by the end of the last call that holds it (release_held). Until then it holds what it comes from in
   turn (`carries`), for those calls: so a database closed while a call runs on a statement made from a closed
   connection waits too. A closed resource is left alone. A callback handle drops the count of open handles of its
   pair at once, held or not: C gets zero from the shared code as soon as none is open. */
static void close_resource(agc_vm *vm, agc_c_resource *res) {
  agc_sync_assert(vm);
  if (res->closed) return;
  res->closed = true;
  if (res->callback) atomic_fetch_sub(&((callback_data *)res->callback)->open, 1);
  agc_disown(res->state);
  if (unreached(res)) {
    free_resource(vm, res);
    return;
  }
  res->carries = true;
  hold_parents(res);
}

static void close_owned(agc_vm *vm, agc_resource *r, agc_task *ender) {
  (void)ender;
  close_resource(vm, r->native);
}

/* The end of the run (release_handles) and the dropped result of a cancelled compute call (discard in vm/loop.c): the
   free runs unless a compute call still holds the resource, which the end of the run does not wait for. Neither needs
   rt->sync: discard drops a resource that compute_done made a moment before, which no other task has seen (at more
   than one scheduler it runs inside agc_io_service, which holds the lock anyway), and at the end of the run only one
   thread is left. */
static void release_resource(void *native) {
  agc_c_resource *res = native;
  if (!res->freed && !res->jobs) call_free(res);
}

static void arena_add(agc_arena *a, agc_c_resource *res) {
  if (a->count == a->cap) {
    size_t open = 0;
    for (size_t k = 0; k < a->count; k++)
      if (!a->items[k]->closed) a->items[open++] = a->items[k];
    for (size_t k = open; k < a->count; k++) a->items[k] = NULL;
    a->count = open;
    if (!a->cap || a->count * 2 > a->cap) {
      size_t cap = a->cap ? agc_size_mul(a->cap, 2) : 16;
      agc_c_resource **items = agc_alloc(agc_size_mul(cap, sizeof *items));
      if (a->count) memcpy(items, a->items, a->count * sizeof *items);
      a->items = items;
      a->cap = cap;
    }
  }
  a->items[a->count++] = res;
}

/* Registers RES (open) and gives it to the running task, and to its innermost Native.arena. */
static void own_resource(agc_vm *vm, agc_c_resource *res) {
  res->state = agc_register(vm, res, release_resource);
  agc_own(vm, res->state, close_owned);
  if (vm->in_turn && vm->task->arena) arena_add(vm->task->arena, res);
}

static void make_end_frees(void *data) {
  end_frees *batch = data;
  for (size_t k = 0; k < batch->count; k++) {
    end_free *f = &batch->items[k];
    free_native(f->buffer, f->size, f->row, f->free, f->at, f->by_ref, &f->pointer);
  }
}

static int newest_first(const void *a, const void *b) {
  uint64_t x = (*(agc_resource *const *)a)->id, y = (*(agc_resource *const *)b)->id;
  return x < y ? 1 : x > y ? -1 : 0;
}

static void abandon(_Atomic int *phase) {
  int queued = CALL_QUEUED;
  (void)atomic_compare_exchange_strong(phase, &queued, CALL_ABANDONED);
}

static void abandon_queued(void *data, void *arg) {
  (void)arg;
  abandon(&((compute_call *)data)->phase);
}

static void abandon_module(void *data, void *arg) {
  (void)arg;
  abandon(&((module_job *)data)->phase);
}

void agc_ffi_stop_queued(agc_vm *vm) {
  agc_io_compute_each(vm, &compute_io, abandon_queued, NULL);
  agc_io_compute_each(vm, &module_io, abandon_module, NULL);
}

static void held_set_add(held_set *set, const agc_c_resource *res) {
  if (set->count == set->cap) {
    set->cap = set->cap ? agc_size_mul(set->cap, 2) : 16;
    set->items = realloc(set->items, agc_size_mul(set->cap, sizeof *set->items));
    if (!set->items) agc_out_of_memory();
  }
  set->items[set->count++] = res;
}

static void add_running_holds(void *data, void *arg) {
  const compute_call *c = data;
  held_set *set = arg;
  if (atomic_load(&c->phase) != CALL_RUNNING) return;
  for (uint32_t k = 0; k < c->entry->holds; k++)
    if (c->held[k]) held_set_add(set, c->held[k]);
}

static void add_module_holds(void *data, void *arg) {
  const module_job *j = data;
  if (atomic_load(&j->phase) != CALL_RUNNING) return;
  for (uint32_t k = 0; k < j->holds; k++) held_set_add(arg, j->held[k]);
}

static void add_loop_holds(void *data, void *arg) {
  const module_job *j = data;
  if (!j->main || atomic_load(&j->phase) != CALL_FINISHED) return;
  for (uint32_t k = 0; k < j->holds; k++) held_set_add(arg, j->held[k]);
}

/* What the compute calls that run now hold. A queued call never runs any more (agc_ffi_stop_queued) and a finished one
   is done with its pointers, so neither counts, but for the main call whose loop is still attached: a hook runs, which
   may use them. */
static held_set running_holds(agc_vm *vm) {
  held_set set = {NULL, 0, 0};
  agc_io_compute_each(vm, &compute_io, add_running_holds, &set);
  agc_io_compute_each(vm, &module_io, add_module_holds, &set);
  if (agc_io_main_attached(vm)) agc_io_compute_each(vm, &module_io, add_loop_holds, &set);
  return set;
}

static bool in_held_set(const held_set *set, const agc_c_resource *res) {
  for (size_t k = 0; k < set->count; k++)
    if (set->items[k] == res) return true;
  return false;
}

/* What a free of RES may still use: the resources that it comes from. */
static void add_parents(agc_c_resource *res, held_set *set) {
  settle_links(res);
  for (size_t k = 0, n = up_count(res); k < n; k++)
    if (up_at(res, k)) held_set_add(set, up_at(res, k));
}

static void add_pending_holds(void *data, void *arg) {
  main_frees *f = data;
  if (f->counted || atomic_load(&f->ran)) return;
  f->counted = true;
  for (uint32_t k = 0; k < f->holds; k++) {
    held_set_add(arg, f->held[k]);
    add_parents(f->held[k], arg);
  }
}

static bool frees_pending(const agc_vm *vm) { return atomic_load(&vm->rt->main_frees) != 0; }

static void find_main_call(void *data, void *arg) {
  const module_job *j = data;
  if (j->main && atomic_load(&j->phase) == CALL_RUNNING) *(bool *)arg = true;
}

static bool main_call_runs(agc_vm *vm) {
  bool runs = false;
  agc_io_compute_each(vm, &module_io, find_main_call, &runs);
  return runs;
}

/* Whether the end waits for no running call: after a stop signal (STOP), except while a toolkit's loop is attached,
   which was asked to return, so its call ends. */
static bool stopped(agc_vm *vm, const stop_check *stop) { return stop->signal() && !agc_io_main_attached(vm); }

/* No free waits for the main thread, or none that the end waits for: behind a running main call after a stop. */
static bool main_frees_over(agc_vm *vm, void *arg) {
  return !frees_pending(vm) || (stopped(vm, arg) && main_call_runs(vm));
}

/* The same, and no running compute call holds a resource or owned buffer that is still to free. */
static bool holds_released(agc_vm *vm, void *arg) {
  if (!main_frees_over(vm, arg)) return false;
  if (stopped(vm, arg)) return true;
  held_set set = running_holds(vm);
  bool released = true;
  for (size_t k = 0; k < set.count && released; k++) released = set.items[k]->freed || set.items[k]->callback;
  free(set.items);
  return released;
}

/* The resource or owned buffer of registry entry R, or NULL for another kind of entry or one already let go. */
static agc_c_resource *native_of(const agc_resource *r) {
  return r->release == release_resource ? r->native : NULL;
}

/* Waits for the frees that the main thread has. When some are left, what they may use is busy. The loop runs in each
   wait of the end, where the end of a cancelled call may give the main thread the free of a closed resource, so this
   comes before each batch. */
static void settle_main_frees(agc_vm *vm, end_wait *e) {
  if (!frees_pending(vm)) return;
  (void)agc_io_wait_for(vm, main_frees_over, &e->stop, e->by);
  if (!frees_pending(vm)) return;
  e->stuck = e->left = true;
  agc_io_compute_each(vm, &frees_io, add_pending_holds, &e->busy);
}

/* Runs the frees of BATCH (NULL: none), on the main thread (MAIN) or on a thread apart, and waits for them within E->by.
   E->stuck is set when the main thread did not get to them: it may never, so they and the later ones are left to the
   exit. False when a free apart did not end in time. */
static bool run_frees(agc_vm *vm, end_frees *batch, bool main, end_wait *e) {
  if (!batch) return true;
  if (main && e->stuck) {
    e->left = true;
    free(batch);
    return true;
  }
  if (main) {
    free_on_main(vm, batch, NULL, NULL, agc_void());
    (void)agc_io_wait_for(vm, main_frees_over, &e->stop, e->by);
    e->stuck = e->left = frees_pending(vm);
    return true;
  }
  bool done = agc_io_run_aside(vm, make_end_frees, batch, e->by);
  if (done) free(batch);
  return done;
}

/* The next frees of ITEMS (the registry, newest first) from *AT on that run on one thread (*MAIN), up to the first
   resource of E->busy: that one and every older one are left, since an older one may be what it points into (a database
   under its statement). Each is marked freed here, before its free runs, so the end of a compute call that the loop
   finishes meanwhile (release_held, discard) does not free it again. NULL when there is none. A view (Native.offset)
   has no registry entry: its parent stands for it. */
static end_frees *next_frees(agc_resource **items, size_t count, size_t *at, bool *main, end_wait *e) {
  end_frees *batch = malloc(agc_size_add(sizeof *batch, agc_size_mul(count - *at, sizeof(end_free))));
  if (!batch) agc_out_of_memory();
  batch->count = 0;
  for (; *at < count; ++*at) {
    agc_c_resource *res = native_of(items[*at]);
    /* A callback has nothing to free: its closure is shared and kept (callback_data). */
    if (!res || res->callback || res->freed) continue;
    if (batch->count && res->main != *main) break;
    if (!(res->main && e->stuck) && in_held_set(&e->busy, res)) {
      e->held = true;
      break;
    }
    *main = res->main;
    /* Marked freed now: on a timeout or a failure below the free never runs, which the exit that follows does not
       mind. */
    res->closed = res->freed = true;
    batch->items[batch->count++] = free_of(res);
  }
  if (batch->count) return batch;
  free(batch);
  return NULL;
}

/* Frees the resources and owned buffers of ITEMS that are still to free, in order. True when every free that was started
   apart has run. */
static bool end_step(agc_vm *vm, agc_resource **items, size_t count, end_wait *e) {
  size_t at = 0;
  while (!e->held) {
    settle_main_frees(vm, e);
    size_t from = at;
    bool main = false;
    end_frees *batch = next_frees(items, count, &at, &main, e);
    if (!batch) return true;
    if (!run_frees(vm, batch, main, e)) return false;
    /* A main free that is left may be what the main thread runs now, or uses in its call. */
    for (size_t k = from; main && e->stuck && k < at; k++) {
      agc_c_resource *res = native_of(items[k]);
      if (res && res->main) add_parents(res, &e->busy);
    }
  }
  return true;
}

static void add_staged_free(const void *row, void *state, void *arg) {
  staged_frees *f = arg;
  if (!f->batch || f->batch->count == f->cap) {
    bool first = !f->batch;
    f->cap = first ? 8 : agc_size_mul(f->cap, 2);
    f->batch = realloc(f->batch, agc_size_add(sizeof *f->batch, agc_size_mul(f->cap, sizeof(end_free))));
    if (!f->batch) agc_out_of_memory();
    if (first) f->batch->count = 0;
  }
  f->batch->items[f->batch->count++] = (end_free){NULL, NULL, state, row, 0, false, false};
}

/* A state may be made from the arguments of its call, so the call keeps a hold on them that is never dropped: the end
   of its job, which may come before the free, then frees none of them that was closed. */
static void add_finished_states(void *data, void *arg) {
  const module_job *j = data;
  staged_frees *f = arg;
  if (j->main != f->main || atomic_load(&j->phase) != CALL_FINISHED) return;
  size_t before = f->batch ? f->batch->count : 0;
  agc_native_dirty_states(j->call, add_staged_free, f);
  if (!f->batch || f->batch->count == before) return;
  hold(j->held, j->holds);
  for (uint32_t k = 0; k < j->holds; k++) held_set_add(f->busy, j->held[k]);
}

/* The module's free of each state that the finished dirty calls (MAIN: the main calls) staged and no task took (newest
   first within a call), as end_step frees: a resource is freed once, also when its task was still parked at the end of
   the run. The states leave their calls before the frees start, so a later end of the job does not free them again. */
static bool staged_step(agc_vm *vm, bool main, end_wait *e) {
  size_t busy = e->busy.count;
  staged_frees f = {NULL, 0, main, &e->busy};
  agc_io_compute_each(vm, &module_io, add_finished_states, &f);
  if (!run_frees(vm, f.batch, main, e)) return false;
  if (!main || !e->stuck) e->busy.count = busy;
  return true;
}

bool agc_ffi_end(agc_vm *vm, int (*stop_signal)(void)) {
  size_t count;
  agc_resource **items = agc_registry_copy(vm, &count);
  if (!count) return true;
  qsort(items, count, sizeof *items, newest_first);
  /* agc_io_flush_files, which runs first, set the deadline. */
  end_wait e = {.stop = {stop_signal}, .by = vm->rt->flush_by};
  /* One pass, newest first, as at a task's end, after the running calls that hold a resource have returned: an older
     resource that a held one points into (a database under its statement) is never freed while C still uses it. The
     frees that already wait for the main thread come before all, and the states that finished dirty calls staged are the
     newest of the rest. No call starts any more, so only a free given to the main thread meanwhile adds to what is
     busy now. With a flush limit of 0 nothing is freed. */
  (void)agc_io_wait_for(vm, holds_released, &e.stop, e.by);
  e.stuck = !vm->rt->flush_timeout;
  e.busy = running_holds(vm);
  settle_main_frees(vm, &e);
  bool done = staged_step(vm, true, &e) && staged_step(vm, false, &e) && end_step(vm, items, count, &e);
  free(e.busy.items);
  /* After a stop signal what a running call holds is left on purpose: no timeout to report. */
  return done && (!(e.held || e.left) || stop_signal());
}

char *agc_ffi_text_copy(const char *data, size_t len) { return text_copy(data, len); }

/* The file name of LIBRARY when it is a path (the front end lets only a name or an absolute path through), else NULL.
   `\\` counts as a separator on every system, since the path may come from a Windows build machine. A path that ends
   in a separator (the folder that stands for an optional module that was not built) has none. */
static const char *stored_name(const char *library) {
  const char *name = NULL;
  for (const char *p = library; *p; p++)
    if (*p == '/' || *p == '\\') name = p + 1;
  if (!name || !*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return NULL;
  return name;
}

char *agc_ffi_beside(const agc_runtime *rt, const char *library) {
  const char *name = rt->native_dir ? stored_name(library) : NULL;
  if (!name) return NULL;
  size_t dir_len = strlen(rt->native_dir), name_len = strlen(name);
  /* A root folder ("/", "C:/") ends in its separator already. */
  bool sep = dir_len && (rt->native_dir[dir_len - 1] == '/' || rt->native_dir[dir_len - 1] == '\\');
  char *path = malloc(agc_size_add(agc_size_add(dir_len, name_len), 2));
  if (!path) agc_out_of_memory();
  memcpy(path, rt->native_dir, dir_len);
  if (!sep) path[dir_len++] = '/';
  memcpy(path + dir_len, name, name_len + 1);
  agc_fs_info info;
  if (agc_fs_stat(path, &info, true) == 0 && AGC_FS_ISREG(info.mode)) return path;
  free(path);
  return NULL;
}

void *agc_ffi_placed(const agc_runtime *rt, const char *library, agc_ffi_attempt attempt, void *ctx,
                     CC_OWNS_OUT char **used, char *error, size_t size) {
  char *beside = agc_ffi_beside(rt, library);
  char first[512] = "";
  /* The hold keeps the file loaded while ATTEMPT opens it again, so it is not unloaded and loaded twice. */
  void *hold = beside ? agc_ffi_open(beside, first, sizeof first) : NULL;
  if (hold) {
    void *found = attempt(beside, ctx, error, size);
    agc_ffi_release(hold);
    if (found && used) {
      *used = beside;
    } else {
      free(beside);
    }
    return found;
  }
  bool tried = beside != NULL;
  free(beside);
  void *found = attempt(library, ctx, error, size);
  if (found && used) *used = text_copy(library, strlen(library));
  if (!found && tried && size) snprintf(error, size, "%s", first);
  return found;
}

const char *agc_ffi_missing(const agc_vm *vm, size_t k) {
  const agc_ffi_cache *c = vm->rt->ffi;
  return c && k < c->missing_used ? c->missing[k] : NULL;
}

/* A longjmp out of RUN leaves current_site on refused_site, which outlives every frame, so a later callback on this
   thread is refused rather than reading dead stack; agc_ffi_forget clears it after a fuzz input. */
void agc_ffi_refusing_callbacks(void (*run)(void *arg), void *arg) {
  native_site *outer = current_site;
  current_site = &refused_site;
  run(arg);
  current_site = outer;
}

void agc_ffi_forget(agc_vm *vm) {
  current_site = NULL;
  agc_runtime *rt = vm->rt;
  /* The fuzz driver's allocation limit may stop agc_vm_init before the runtime is set. */
  if (!rt) return;
  agc_ffi_cache *c = rt->ffi;
  for (size_t k = 0; c && k < c->size; k++) {
    ffi_entry *e = c->slots[k];
    /* A prepared call is never freed (C may still run it); no_files makes none. */
    if (!e || e->call) continue;
    if (e->module) agc_native_unbind(e->module);
    if (e->result_struct) struct_free(e->result_struct);
    free(e->key);
    free(e);
  }
  if (c) {
    free(c->slots);
    free(c->holds);
    for (size_t k = 0; k < c->missing_used; k++) free(c->missing[k]);
    free(c);
  }
  rt->ffi = NULL;
  agc_native_forget(rt);
}

/* A resource NAME around POINTER, freed by FREE_CALL (at the address FREE_AT unless NULL; with the address of the
   pointer when BY_REF), coming from FROM, and owned by the calling task (none for a detached compute call, whose
   result is dropped and so freed at once). A NULL pointer (an out resource that C left NULL) gives a resource that is
   closed already and was never registered: no close, owner's end or end of the run frees it, and a call that takes it
   is RUNTIME-NATIVE-CLOSED. */
static agc_c_resource *new_resource(agc_vm *vm, agc_ffi_call *free_call, void *free_at, bool by_ref, const char *name,
                                    void *pointer, const made_from *from) {
  agc_c_resource *res = agc_alloc(sizeof *res);
  res->parent = NULL;
  res->up = from->up;
  res->ups = from->ups;
  res->up_count = from->ups ? from->count : 0;
  res->pointer = pointer;
  res->free = free_call;
  res->free_at = free_at;
  res->by_ref = by_ref;
  res->name = name;
  res->size = 0;
  res->jobs = 0;
  res->closed = res->freed = pointer == NULL;
  res->buffer = false;
  res->state = NULL;
  if (pointer) own_resource(vm, res);
  return res;
}

static agc_value make_resource(agc_vm *vm, agc_ffi_call *free_call, void *free_at, bool by_ref, const char *name,
                               void *pointer, const made_from *from) {
  return agc_c_resource_value(new_resource(vm, free_call, free_at, by_ref, name, pointer, from));
}

/* The address that frees a resource of a kind: FREE_AT, the free function that the call got (code e), for a kind
   declared free: C.Function (BY_POINTER), else NULL, so its prepared call by name runs. */
static void *free_target(bool by_pointer, void *free_at) { return by_pointer ? free_at : NULL; }

/* The resource that a call returned, as Result ok; NULL is an error that names the function. FREE_AT is the free
   function that the call got (code e), else NULL. */
static agc_value resource_result(agc_vm *vm, const ffi_entry *e, void *pointer, void *free_at, const made_from *from) {
  if (!pointer) {
    char message[512];
    snprintf(message, sizeof message, "%s returned NULL", e->symbol);
    return agc_error(vm, AGC_KIND_NATIVE_FAILED, message);
  }
  return agc_result_value(true, make_resource(vm, e->free, free_target(e->free_by_pointer, free_at),
                                              e->free_by_ref, e->resource, pointer, from));
}

static uint64_t next_walk(agc_vm *vm) { return ++ffi_cache(vm)->walk; }

/* The calls that held these resources are over: a resource closed meanwhile is freed by the last of them, and then
   lets go of what it carried. The parents are listed before any free, while every held resource is still alive; the
   held ones are let go first, so a statement closed with its database during the call is freed first. No recursion:
   TODO holds the holds still to drop, each of an open resource. */
static void release_held(agc_vm *vm, agc_c_resource *const *held, uint32_t holds) {
  agc_sync_assert(vm);
  res_list todo;
  list_init(&todo);
  for (uint32_t k = 0; k < holds; k++)
    if (held[k]) push_parents(held[k], &todo);
  for (uint32_t k = 0; k < holds; k++)
    if (held[k]) drop_hold(vm, held[k], &todo);
  while (todo.count) drop_hold(vm, todo.items[--todo.count], &todo);
  list_free(&todo);
}

/* Whether a call of E makes a resource, as its result or an out parameter. */
static bool makes_resources(const ffi_entry *e) { return e->resource || e->made; }

/* What the resources that a call makes come from: the distinct resources and owned buffers that it holds (HELD,
   HOLDS entries), less any that another of them comes from (next(ctx, x) gets x alone, since x comes from ctx).
   One, the common case, needs no allocation. The links of each are settled first, so the new resource never keeps a
   freed one alive. Under rt->sync, before the release of HELD, which keeps each one alive across the allocation. */
static made_from origins(agc_vm *vm, agc_c_resource *const *held, uint32_t holds) {
  agc_c_resource *only = NULL;
  bool more = false;
  for (uint32_t k = 0; k < holds && !more; k++) {
    if (!held[k] || held[k] == only) continue;
    more = only != NULL;
    if (!only) only = held[k];
  }
  if (!more) {
    if (only) settle_links(only);
    return (made_from){only, NULL, only != NULL};
  }
  res_list distinct;
  list_init(&distinct);
  uint64_t walk = next_walk(vm);
  for (uint32_t k = 0; k < holds; k++) {
    agc_c_resource *res = held[k];
    if (!res || res->seen == walk) continue;
    res->seen = walk;
    settle_links(res);
    list_push(&distinct, res);
  }
  /* A parent of one of them is marked with the next walk number and left out. */
  uint64_t parent = next_walk(vm);
  for (size_t k = 0; k < distinct.count; k++) {
    agc_c_resource *res = distinct.items[k];
    for (size_t j = 0, n = up_count(res); j < n; j++) {
      agc_c_resource *p = up_at(res, j);
      if (p && p->seen == walk) p->seen = parent;
    }
  }
  size_t n = 0;
  for (size_t k = 0; k < distinct.count; k++)
    if (distinct.items[k]->seen == walk) distinct.items[n++] = distinct.items[k];
  made_from from = {n ? distinct.items[0] : NULL, NULL, n};
  if (n > 1) {
    from.ups = agc_alloc(agc_size_mul(n, sizeof *from.ups));
    memcpy(from.ups, distinct.items, n * sizeof *from.ups);
    from.up = NULL;
  }
  list_free(&distinct);
  return from;
}

/* The owned buffer that V is, or NULL when V is a plain C.Pointer: both are a C.Pointer to the program. Anything else
   (only hand-made bytecode passes it) is a wrong tag. */
static agc_c_resource *buffer_of(agc_vm *vm, agc_value v) {
  if (agc_is(v, AGC_T_C_POINTER)) return NULL;
  agc_c_resource *res = agc_as_c_resource(vm, v);
  if (!res->buffer) agc_wrong_tag(vm);
  return res;
}

/* The buffer of Native.memory_pointer that RES shows: its parent for a view (Native.offset), else RES itself. Its
   `closed` and `jobs` stand for every view of it. */
static agc_c_resource *root_of(agc_c_resource *res) { return res && res->parent ? res->parent : res; }

/* The resource of an optional argument V (ffi_entry.optional), or NULL for none. Any other value, or an owned buffer
   in it, is a wrong tag: only hand-made bytecode passes one. */
static agc_c_resource *optional_resource(agc_vm *vm, agc_value v) {
  const agc_program *p = vm->rt->program;
  const agc_enum *o = agc_as_enum(vm, v);
  if (p->optional == UINT32_MAX || o->variant < p->optional || o->variant > p->optional + 1) agc_wrong_tag(vm);
  if (o->variant == p->optional) return NULL;
  if (o->n != 1) agc_wrong_tag(vm);
  agc_c_resource *res = agc_as_c_resource(vm, o->payload[0]);
  if (res->buffer) agc_wrong_tag(vm);
  return res;
}

/* The C pointer of a C.Pointer value: an owned buffer gives its memory. Whether a buffer is closed is checked apart. */
static void *pointer_of(agc_vm *vm, agc_value v) {
  agc_c_resource *res = buffer_of(vm, v);
  return res ? res->pointer : agc_as_c_pointer(vm, v);
}

/* Checks argument V against its C type before anything is allocated, so a failure (agc_fail longjmps) leaks
   nothing. An integer outside fits_bits of its type and a C.String with a NUL inside fail: C cannot take them, and
   cutting them short would call the function with another value. The items of a C.Bytes are checked while they are
   copied (copy_bytes), and whether a resource or an owned buffer is closed before and after that (check_open). A
   C.Float takes any Float: one outside the range of a float becomes an infinity (IEEE 754, C11 Annex F). A struct
   (LAYOUT) is a struct value of the program's type that the layout names, whose fields are checked the same way. */
static void check_argument(agc_vm *vm, agc_c_type type, const agc_c_struct *layout, agc_value v, uint32_t span) { // NOLINT(misc-no-recursion)
  switch (type) {
    INT_CASES:
      if (!fits_bits(agc_as_int(vm, v), int_bits(type)))
        agc_fail(vm, "RUNTIME-INTEGER-OVERFLOW", "an integer argument does not fit in the bits of its C type", span);
      break;
    case AGC_C_DOUBLE:
    case AGC_C_FLOAT: agc_as_float(vm, v); break;
    case AGC_C_BOOL: agc_as_bool(vm, v); break;
    case AGC_C_STRING: {
      const agc_string *s = agc_as_string(vm, v);
      if (s->bytes && memchr(s->data, 0, s->bytes))
        agc_fail(vm, "RUNTIME-INVALID-CHARACTER", "a C.String argument holds a NUL character", span);
      /* The scan here and the copy in c_argument cost in proportion to the text. */
      agc_charge_bytes(vm, s->bytes);
      break;
    }
    case AGC_C_POINTER: (void)buffer_of(vm, v); break;
    case AGC_C_BYTES: (void)agc_as_bytes(vm, v); break;
    /* A resource parameter takes a resource of an extern block, never an owned buffer or a view of one: only
       hand-made bytecode passes one, and held_by and c_argument read a resource as its own. */
    case AGC_C_RESOURCE:
      if (agc_as_c_resource(vm, v)->buffer) agc_wrong_tag(vm);
      break;
    case AGC_C_STRUCT: {
      const agc_struct *st = agc_as_struct(vm, v);
      if (st->type != layout->index || st->n != layout->count) agc_wrong_tag(vm);
      for (uint32_t k = 0; k < layout->count; k++)
        check_argument(vm, layout->types[k], layout->nested[k], st->fields[k], span);
      break;
    }
    case AGC_C_VOID: agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: a Void parameter", span);
  }
}

/* Writes the checked struct V into BASE at the offsets of LAYOUT. A C.Bool is the byte 0 or 1 (C's bool is one byte on
   every target with native calls) and a C.Float the float nearest the Float, as for an argument. */
static void struct_write(agc_vm *vm, const agc_c_struct *layout, agc_value v, uint8_t *base) { // NOLINT(misc-no-recursion)
  const agc_struct *st = agc_as_struct(vm, v);
  for (uint32_t k = 0; k < layout->count; k++) {
    uint8_t *at = base + layout->offsets[k];
    agc_value field = st->fields[k];
    if (int_bits(layout->types[k])) {
      int_store(layout->types[k], agc_as_int(vm, field), at);
      continue;
    }
    switch (layout->types[k]) {
      case AGC_C_DOUBLE: {
        double x = agc_as_float(vm, field);
        memcpy(at, &x, sizeof x);
        break;
      }
      case AGC_C_FLOAT: {
        float x = (float)agc_as_float(vm, field);
        memcpy(at, &x, sizeof x);
        break;
      }
      case AGC_C_BOOL: *at = agc_as_bool(vm, field) ? 1 : 0; break;
      case AGC_C_POINTER: {
        void *p = pointer_of(vm, field);
        memcpy(at, &p, sizeof p);
        break;
      }
      case AGC_C_STRUCT: struct_write(vm, layout->nested[k], field, at); break;
      default: break;
    }
  }
}

/* The struct value of the program's type that LAYOUT names, read from the C struct at BASE: a C.Bool field is read as
   the byte C wrote, as an out C.Bool is. */
static agc_value struct_value(const agc_c_struct *layout, const uint8_t *base) { // NOLINT(misc-no-recursion)
  agc_struct *st = agc_new_struct(layout->index, layout->count);
  for (uint32_t k = 0; k < layout->count; k++) {
    const uint8_t *at = base + layout->offsets[k];
    agc_value field = agc_void();
    if (int_bits(layout->types[k])) {
      st->fields[k] = int_load(layout->types[k], at);
      continue;
    }
    switch (layout->types[k]) {
      case AGC_C_DOUBLE: {
        double x;
        memcpy(&x, at, sizeof x);
        field = agc_float(x);
        break;
      }
      case AGC_C_FLOAT: {
        float x;
        memcpy(&x, at, sizeof x);
        field = agc_float(x);
        break;
      }
      case AGC_C_BOOL: field = agc_bool(*at != 0); break;
      case AGC_C_POINTER: {
        void *p;
        memcpy(&p, at, sizeof p);
        field = agc_c_pointer_value(p);
        break;
      }
      case AGC_C_STRUCT: field = struct_value(layout->nested[k], at); break;
      default: break;
    }
    st->fields[k] = field;
  }
  return agc_struct_value(st);
}

/* The C value of a checked argument. A C.String is a malloc'd copy, which the caller frees after the call
   (free_copies); a C.Bytes is BYTES, its copy made before (copy_bytes), which free_copies frees too. A struct (LAYOUT)
   is copied into MEMORY, its place in the memory of the call, and C gets a pointer to it. */
// cchecker: ignore CC-OWN-LEAK: the copy of a C.String goes out in the value, which free_copies frees after the call
static agc_c_value c_argument(agc_vm *vm, agc_c_type type, const agc_c_struct *layout, agc_value v, uint8_t *bytes,
                              uint8_t *memory) {
  agc_c_value out;
  memset(&out, 0, sizeof out);
  switch (type) {
    INT_CASES: int_store(type, agc_as_int(vm, v), &out); break;
    case AGC_C_DOUBLE: out.d = agc_as_float(vm, v); break;
    /* An infinity when out of range: every target with native calls is IEEE 754 (C11 Annex F). */
    case AGC_C_FLOAT: out.f = (float)agc_as_float(vm, v); break;
    case AGC_C_BOOL: out.b = agc_as_bool(vm, v); break;
    case AGC_C_STRING: out.s = agc_cstr(agc_as_string(vm, v)); break;
    case AGC_C_POINTER: out.p = pointer_of(vm, v); break;
    case AGC_C_RESOURCE: out.p = agc_as_c_resource(vm, v)->pointer; break;
    case AGC_C_BYTES: out.p = bytes; break;
    case AGC_C_STRUCT:
      struct_write(vm, layout, v, memory);
      out.p = memory;
      break;
    case AGC_C_VOID: break;
  }
  return out;
}

/* The C value of the checked argument K of E (not an out one), as c_argument gives it; an optional one is its
   resource's pointer, or NULL for none. */
static agc_c_value entry_argument(agc_vm *vm, const ffi_entry *e, const agc_list *values, uint32_t k, uint8_t *bytes,
                                  uint8_t *memory) {
  agc_value v = agc_list_get(values, e->arg[k]);
  if (e->optional[k]) {
    const agc_c_resource *res = optional_resource(vm, v);
    return (agc_c_value){.p = res ? res->pointer : NULL};
  }
  return c_argument(vm, e->params[k], e->structs[k], v, bytes, memory);
}

/* A malloc'd copy of the Bytes argument V into *OUT. It runs without rt->sync (a Bytes is immutable) and adds the
   bytes to *DATA, which the caller charges. */
static void copy_bytes(agc_vm *vm, agc_value v, uint8_t **out, size_t *data) {
  const agc_bytes *b = agc_as_bytes(vm, v);
  uint8_t *copy = malloc(b->len ? b->len : 1);
  if (!copy) agc_out_of_memory();
  if (b->len) memcpy(copy, b->data, b->len);
  *data += b->len;
  *out = copy;
}

static void free_bytes(const ffi_entry *e, uint8_t **bytes) {
  for (uint32_t k = 0; k < e->count; k++) free(bytes[k]);
}

/* Copies the C.Bytes arguments of a call into BYTES (NULL for the other parameters); the caller has checked that
   each is a Bytes. A long copy takes long, so it runs with rt->sync dropped (compute_start takes it once; a fast call
   holds none here), and the lock is taken again before anything shared is read. The turn is charged by size. */
static void copy_byte_arguments(agc_vm *vm, const ffi_entry *e, const agc_list *values, uint8_t **bytes) {
  bool any = false;
  for (uint32_t k = 0; k < e->count; k++) {
    bytes[k] = NULL;
    any = any || (e->params[k] == AGC_C_BYTES && !e->out[k]);
  }
  if (!any) return;
  bool unlock = vm->sync_depth == 1;
  if (unlock) agc_sync_drop(vm);
  size_t data = 0;
  for (uint32_t k = 0; k < e->count; k++) {
    if (e->params[k] != AGC_C_BYTES || e->out[k]) continue;
    copy_bytes(vm, agc_list_get(values, e->arg[k]), &bytes[k], &data);
  }
  if (unlock) agc_sync_take(vm);
  agc_charge_bytes(vm, data);
}

/* The resource or owned buffer that argument K holds (a resource parameter, or a C.Pointer one given a buffer), or
   NULL. A view gives its parent: the call holds the memory through it. */
static agc_c_resource *held_by(agc_vm *vm, const ffi_entry *e, const agc_list *values, uint32_t k) {
  if (e->out[k]) return NULL;
  if (e->optional[k]) return optional_resource(vm, agc_list_get(values, e->arg[k]));
  if (e->params[k] == AGC_C_RESOURCE) return agc_as_c_resource(vm, agc_list_get(values, e->arg[k]));
  if (e->params[k] == AGC_C_POINTER) return root_of(buffer_of(vm, agc_list_get(values, e->arg[k])));
  return NULL;
}

/* Stores in HELD[*N] on the owned buffer (or NULL) of each C.Pointer field of the checked struct V (LAYOUT), nested
   ones included, in order; a compute call holds them as it holds its parameters'. */
static void struct_held(agc_vm *vm, const agc_c_struct *layout, agc_value v, agc_c_resource **held, uint32_t *n) { // NOLINT(misc-no-recursion)
  if (!layout->pointers) return;
  const agc_struct *st = agc_as_struct(vm, v);
  for (uint32_t k = 0; k < layout->count; k++) {
    if (layout->types[k] == AGC_C_POINTER) held[(*n)++] = root_of(buffer_of(vm, st->fields[k]));
    if (layout->types[k] == AGC_C_STRUCT) struct_held(vm, layout->nested[k], st->fields[k], held, n);
  }
}

/* Whether a C.Pointer field of the checked struct V (LAYOUT), nested ones included, holds an owned buffer that is
   closed. */
static bool struct_closed(agc_vm *vm, const agc_c_struct *layout, agc_value v) { // NOLINT(misc-no-recursion)
  if (!layout->pointers) return false;
  const agc_struct *st = agc_as_struct(vm, v);
  bool closed = false;
  for (uint32_t k = 0; k < layout->count && !closed; k++) {
    agc_c_resource *res = layout->types[k] == AGC_C_POINTER ? root_of(buffer_of(vm, st->fields[k])) : NULL;
    closed = (res && res->closed) ||
             (layout->types[k] == AGC_C_STRUCT && struct_closed(vm, layout->nested[k], st->fields[k]));
  }
  return closed;
}

/* A closed resource or owned buffer fails, also in a C.Pointer field of a struct: its pointer is freed, or about to
   be. Under rt->sync. The call checks once before the byte copies (BYTES NULL), so a closed resource fails first, and
   once after them, with the lock taken again, so no close comes between this check and the call; a failure then frees
   the copies. */
static void check_open(agc_vm *vm, const ffi_entry *e, const agc_list *values, uint8_t **bytes, uint32_t span) {
  for (uint32_t k = 0; k < e->count; k++) {
    agc_c_resource *res = held_by(vm, e, values, k);
    bool in_struct = e->structs[k] && struct_closed(vm, e->structs[k], agc_list_get(values, e->arg[k]));
    if ((res && res->closed) || in_struct) {
      if (bytes) free_bytes(e, bytes);
      agc_fail(vm, "RUNTIME-NATIVE-CLOSED", "a native call takes a resource that is closed", span);
    }
  }
}

/* A String copy of the N bytes of C memory at P (NULL when N is 0). Bytes that are not UTF-8 become U+FFFD, as in
   every String the VM builds from outside text. */
static agc_value text_value(const uint8_t *p, size_t n) {
  return agc_string_value(agc_utf8_decode(n ? p : (const uint8_t *)"", n, "\xEF\xBF\xBD"));
}

static agc_value result_value(agc_vm *vm, const ffi_entry *e, const agc_c_value *r, void *free_at,
                              const made_from *from) {
  switch (e->result) {
    INT_CASES: return int_load(e->result, r);
    case AGC_C_DOUBLE: return agc_float(r->d);
    case AGC_C_FLOAT: return agc_float(r->f);
    case AGC_C_BOOL: return agc_bool(r->b);
    case AGC_C_STRING: {
      /* The function keeps the text it returns (Agentica copies it and frees nothing); NULL reads as "". */
      const char *s = r->s ? r->s : "";
      return text_value((const uint8_t *)s, strlen(s));
    }
    case AGC_C_POINTER: return agc_c_pointer_value(r->p);
    case AGC_C_RESOURCE: return resource_result(vm, e, r->p, free_at, from);
    case AGC_C_STRUCT: return struct_value(e->result_struct, r->p);
    case AGC_C_BYTES:
    case AGC_C_VOID: break;
  }
  return agc_void();
}

/* The value of the out parameter K from its slot, which C wrote (or left zeroed). A C.Bool is read as the byte C
   wrote, so a slot that does not hold 0 or 1 is never read as a _Bool. */
static agc_value out_value(agc_vm *vm, const ffi_entry *e, uint32_t k, const agc_c_value *slot, void *free_at,
                           const made_from *from) {
  switch (e->params[k]) {
    INT_CASES: return int_load(e->params[k], slot);
    case AGC_C_DOUBLE: return agc_float(slot->d);
    case AGC_C_FLOAT: return agc_float(slot->f);
    case AGC_C_BOOL: {
      uint8_t byte;
      memcpy(&byte, slot, 1);
      return agc_bool(byte != 0);
    }
    case AGC_C_POINTER: return agc_c_pointer_value(slot->p);
    case AGC_C_RESOURCE: {
      const made_kind *kind = &e->made[k];
      // cchecker: ignore CC-TIDY-CLANG-ANALYZER-CORE-NULLDEREFERENCE: prepare allocates e->made for out resources
      return make_resource(vm, kind->free, free_target(kind->by_pointer, free_at), kind->by_ref, kind->name,
                           slot->p, from);
    }
    case AGC_C_STRING:
    case AGC_C_BYTES:
    case AGC_C_STRUCT:
    case AGC_C_VOID: break;
  }
  return agc_void();
}

/* The value of a call: the C result, or for a function with out parameters the List of the fields of its record (the
   C result unless Void, then each out value from its slot). FREE_AT is the free function that the call got, FROM what
   the resources it makes come from. */
static agc_value call_value(agc_vm *vm, const ffi_entry *e, const agc_c_value *r, const agc_c_value *slots,
                            void *free_at, const made_from *from) {
  if (!e->outs) return result_value(vm, e, r, free_at, from);
  agc_value items[AGC_FFI_MAX_PARAMS + 1];
  size_t n = 0;
  if (e->result != AGC_C_VOID) items[n++] = result_value(vm, e, r, free_at, from);
  for (uint32_t k = 0; k < e->count; k++)
    if (e->out[k]) items[n++] = out_value(vm, e, k, &slots[k], free_at, from);
  return agc_list_value(agc_list_from_array(items, n));
}

/* The resources that a compute call with out parameters made, when nobody takes its value (the task was cancelled):
   each pointer that is not NULL is freed here, once, and no value is made. */
static void drop_made(const ffi_entry *e, const agc_c_value *r, const agc_c_value *slots, void *free_at) {
  if (e->result == AGC_C_RESOURCE) {
    void *pointer = r->p;
    free_pointer(e->free, free_target(e->free_by_pointer, free_at), e->free_by_ref, &pointer);
  }
  for (uint32_t k = 0; k < e->count; k++) {
    if (!e->out[k] || e->params[k] != AGC_C_RESOURCE) continue;
    const made_kind *kind = &e->made[k];
    void *pointer = slots[k].p;
    // cchecker: ignore CC-TIDY-CLANG-ANALYZER-CORE-NULLDEREFERENCE: prepare allocates e->made for out resources
    free_pointer(kind->free, free_target(kind->by_pointer, free_at), kind->by_ref, &pointer);
  }
}

static void free_copies(const ffi_entry *e, agc_c_value *in) {
  for (uint32_t k = 0; k < e->count; k++)
    if (!e->out[k] && (e->params[k] == AGC_C_STRING || e->params[k] == AGC_C_BYTES)) free(in[k].p);
}

static void compute_free(void *data) {
  compute_call *c = data;
  free_copies(c->entry, c->in);
  if (c->ran && c->entry->result == AGC_C_STRING) free((char *)c->out.s);
  free(c);
}

/* On a pool thread: C values only, no GC memory. */
static void compute_work(void *data) {
  compute_call *c = data;
  int queued = CALL_QUEUED;
  if (!atomic_compare_exchange_strong(&c->phase, &queued, CALL_RUNNING)) return;
  native_site site = {.outer = current_site};
  current_site = &site;
  agc_ffi_invoke(c->entry->call, c->fn, c->in, &c->out);
  current_site = site.outer;
  c->refused = site.refused;
  if (c->entry->result == AGC_C_STRING && c->out.s) {
    size_t n = strlen(c->out.s);
    char *copy = malloc(n + 1);
    if (!copy) agc_out_of_memory();
    memcpy(copy, c->out.s, n + 1);
    c->out.s = copy;
  }
  c->ran = true;
  atomic_store(&c->phase, CALL_FINISHED);
}

/* On the scheduler that resumes the task, with rt->sync held (the kind is `locked`): the held resources are let go and
   the result becomes a value there. For a cancelled task it runs too and the value is dropped (the detached end of the
   job), a resource result with it; a call whose work was skipped (cancelled while it waited) has no result, so it
   gives Void, which the detached end drops. A call skipped because the run was over (run_compute in vm/loop.c, or
   ABANDONED) has none either, and its task is never woken (drain in vm/loop.c), so no task takes that Void. A call
   whose pool work could not start runs this half too when its task was cancelled (end_detached), so a waiter of the
   lease's mutex gets it; one whose task still waits fails it with RUNTIME-INTERNAL, which ends the run. A job dropped
   without this half once the run is over keeps its holds and its lease: a resource that it held is never freed, a
   leak and never a use after free, and no task takes the mutex any more. */
static agc_value compute_done(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  compute_call *c = data;
  const ffi_entry *e = c->entry;
  /* Before the release, which may free and unregister a held resource that nothing else keeps alive. */
  made_from from = c->ran && makes_resources(e) ? origins(vm, c->held, e->holds) : (made_from){NULL, NULL, 0};
  release_held(vm, c->held, e->holds);
  agc_mutex_unlease(vm, c->lease);
  agc_value v = agc_void();
  /* A call with out parameters gives a List, which the detached end (discard in vm/loop.c) does not look into, so its
     resources are freed here when nobody takes the value. Invariant (the one agc_own relies on too): `done` runs with
     vm->in_turn set exactly when a task takes the value (agc_io_finish, from resume in the task's turn); a detached
     job's `done` runs from end_detached, which the drain and agc_io_service call only between turns. The job's own
     `detached` flag is private to vm/loop.c and reaches no half. */
  bool refused = c->refused && vm->in_turn;
  if (c->ran && (refused || (e->outs && !vm->in_turn)))
    drop_made(e, &c->out, c->slots, c->free_at);
  else if (c->ran)
    v = call_value(vm, e, &c->out, c->slots, c->free_at, &from);
  uint32_t span = c->span;
  compute_free(c);
  /* C called a callback on the pool thread, where it gave zero: the call's result may be wrong, so the task fails. */
  if (refused)
    agc_fail(vm, "RUNTIME-NATIVE-CALLBACK", "a compute def ran a callback on the compute pool, where none can run",
             span);
  return v;
}

/* Never reached: the job has no deadline and nothing else wakes the task. Should it be, there is no value of the
   call's type to give, so the run ends with RUNTIME-INTERNAL; the job stays (the work may still use its data), which
   the end of the run does not mind. */
static agc_value compute_expired(agc_vm *vm, void *data, agc_value context) {
  (void)data;
  (void)context;
  agc_fail(vm, "RUNTIME-INTERNAL", "a compute call ended without its result", 0);
}

static const agc_io_kind compute_io = {compute_work, compute_done, compute_expired, compute_free, false, "compute",
                                       NULL, true, NULL};

/* The address of the C function that argument V (a C.Pointer) holds, for a call through a function pointer or a free
   function of a resource: NULL is refused, and so is an owned buffer, whose memory holds no function. Any other
   address is trusted, as a signature is: a wrong one is undefined behavior. */
static void *function_at(agc_vm *vm, agc_value v, uint32_t span) {
  if (buffer_of(vm, v))
    agc_fail(vm, "RUNTIME-NATIVE-BOUNDS", "a C.Function argument is an owned buffer, which holds no function", span);
  void *fn = agc_as_c_pointer(vm, v);
  if (!fn) agc_fail(vm, "RUNTIME-NATIVE-NULL", "a C.Function argument is NULL", span);
  return fn;
}

/* Fills HELD (e->holds entries) with what a call holds, in order: the resource or owned buffer of each parameter
   (held_by), then those in the C.Pointer fields of the struct arguments. */
static void find_held(agc_vm *vm, const ffi_entry *e, const agc_list *values, agc_c_resource **held) {
  uint32_t holds = e->count;
  for (uint32_t k = 0; k < e->count; k++) {
    held[k] = held_by(vm, e, values, k);
    if (e->structs[k]) struct_held(vm, e->structs[k], agc_list_get(values, e->arg[k]), held, &holds);
  }
}

/* The compute half of Native.call: the call runs on the compute pool while the task waits (agc_io_compute). It runs
   with rt->sync held, which the resources and the job's start need, but for the copies of the C.Bytes arguments
   (copy_byte_arguments). The resources are checked open before and after those copies, so none closes before the
   job holds them. Nothing between the other copies and the start of the job, which then owns them, can fail. */
static agc_value compute_start(agc_vm *vm, const ffi_entry *e, const agc_list *values, void *fn, void *free_at,
                               uint32_t span) {
  agc_sync_take(vm);
  agc_task_check_park(vm, "a callback of native code cannot wait for a compute call", span);
  check_open(vm, e, values, NULL, span);
  uint8_t *bytes[AGC_FFI_MAX_PARAMS];
  copy_byte_arguments(vm, e, values, bytes);
  check_open(vm, e, values, bytes, span);
  agc_charge(vm, FFI_CALL_COST);
  /* The struct arguments are copied in proportion to their size. */
  agc_charge_bytes(vm, e->struct_bytes);
  /* in, then the slots, then held, then the structs at a multiple of 16: one block (malloc aligns it for any C
     object). */
  size_t in_size = agc_size_mul(agc_size_mul(e->count, 2), sizeof(agc_c_value));
  size_t held_size = agc_size_mul(e->holds, sizeof(agc_c_resource *));
  size_t structs_at = STRUCT_ROUND(agc_size_add(agc_size_add(sizeof(compute_call), in_size), held_size));
  compute_call *c = malloc(agc_size_add(structs_at, e->struct_bytes));
  if (!c) agc_out_of_memory();
  c->entry = e;
  c->fn = fn;
  c->free_at = free_at;
  c->slots = c->in + e->count;
  c->held = (agc_c_resource **)(void *)(c->slots + e->count);
  c->structs = (uint8_t *)c + structs_at;
  c->ran = false;
  atomic_init(&c->phase, CALL_QUEUED);
  memset(&c->out, 0, sizeof c->out);
  memset(c->structs, 0, e->struct_bytes);
  c->span = span;
  c->refused = false;
  c->lease = agc_mutex_lease(vm);
  size_t used = 0;
  for (uint32_t k = 0; k < e->count; k++) {
    memset(&c->slots[k], 0, sizeof c->slots[k]);
    if (e->out[k]) {
      c->in[k].p = &c->slots[k];
      continue;
    }
    uint8_t *memory = e->structs[k] ? c->structs + used : NULL;
    // cchecker: ignore CC-TIDY-CLANG-ANALYZER-CORE-CALLANDMESSAGE: copy_byte_arguments NULLs every bytes[k] first
    c->in[k] = entry_argument(vm, e, values, k, bytes[k], memory);
    if (e->structs[k]) used += STRUCT_ROUND(e->structs[k]->size);
  }
  find_held(vm, e, values, c->held);
  hold(c->held, e->holds);
  if (e->result_struct) c->out.p = c->structs + used;
  agc_io_compute(vm, &compute_io, c, agc_void());
  agc_sync_drop(vm);
  return agc_void();
}

/* Holds the resources of a fast call (call_holds). The pins come first; when they do not cover the call, they are
   undone and the call takes rt->sync: the resources are checked open (a closed one fails the call, after its BYTES
   are freed) and held as a compute call holds them, and the lock is let go before C runs. */
static void hold_for_call(agc_vm *vm, const ffi_entry *e, const agc_list *values, uint8_t **bytes, call_holds *h,
                          uint32_t span) {
  h->held = h->stack_held;
  h->n = 0;
  h->locked = makes_resources(e) || e->holds > AGC_FFI_MAX_PARAMS;
  if (!h->locked) {
    find_held(vm, e, values, h->held);
    h->locked = !pin_all(h->held, e->holds, h->pinned, &h->n);
    if (h->locked) {
      unpin_all(vm, h->pinned, h->n);
      h->n = 0;
    }
  }
  if (!h->locked) return;
  agc_sync_take(vm);
  check_open(vm, e, values, bytes, span);
  if (e->holds > AGC_FFI_MAX_PARAMS) {
    h->held = malloc(agc_size_mul(e->holds, sizeof *h->held));
    if (!h->held) agc_out_of_memory();
  }
  find_held(vm, e, values, h->held);
  hold(h->held, e->holds);
  agc_sync_drop(vm);
}

/* Lets go of what hold_for_call held: the pins, or under rt->sync (which the caller holds then) the holds. */
static void release_for_call(agc_vm *vm, const ffi_entry *e, call_holds *h) {
  if (!h->locked) {
    unpin_all(vm, h->pinned, h->n);
    return;
  }
  release_held(vm, h->held, e->holds);
  if (h->held != h->stack_held) free(h->held);
}

agc_value agc_ffi_module_resource(agc_vm *vm, const void *row, const char *name, void *state,
                                  agc_c_resource *const *held, uint32_t holds, bool main) {
  agc_sync_take(vm);
  made_from from = origins(vm, held, holds);
  agc_c_resource *res = new_resource(vm, NULL, NULL, false, name, state, &from);
  res->row = row;
  res->main = main;
  agc_sync_drop(vm);
  return agc_c_resource_value(res);
}

/* On a pool thread: the dirty call, unless the end of the run abandoned it first (one CAS decides, as in
   compute_work). */
static void module_work(void *data) {
  module_job *j = data;
  int queued = CALL_QUEUED;
  if (!atomic_compare_exchange_strong(&j->phase, &queued, CALL_RUNNING)) return;
  agc_native_dirty_run(j->call);
  atomic_store(&j->phase, CALL_FINISHED);
}

static void module_free(void *data) {
  module_job *j = data;
  agc_native_dirty_free(j->call);
  free(j);
}

/* On the scheduler that resumes the task, or for a cancelled one at the detached end of the job: the call's value is
   built there from what it staged (only when a task takes it: vm->in_turn, as in compute_done), outside rt->sync,
   which each resource it makes takes for a moment; a call that did not run, or whose value is dropped, frees what it
   staged. Then the holds go, under rt->sync: a resource closed during the call (by another task, or by the end of its
   cancelled owner) is freed by the last of them, now that C is done with it. What a main call staged is freed on the
   main thread, and the holds go after that (main_frees_done). A failure of the call is raised once all of that is let
   go. */
static agc_value module_done(agc_vm *vm, void *data, agc_value context) {
  module_job *j = data;
  bool ran = atomic_load(&j->phase) == CALL_FINISHED;
  agc_native_outcome out = agc_native_dirty_done(vm, j->call, ran && vm->in_turn);
  staged_frees left = {NULL, 0, true, NULL};
  if (j->main) agc_native_dirty_states(j->call, add_staged_free, &left);
  agc_sync_take(vm);
  if (!left.batch) release_held(vm, j->held, j->holds);
  agc_mutex_unlease(vm, j->lease);
  agc_sync_drop(vm);
  uint32_t span = j->span;
  if (left.batch)
    free_on_main(vm, left.batch, NULL, j, context);
  else
    module_free(j);
  if (out.code) agc_fail_text(vm, out.code, out.message, span);
  return out.value;
}

/* The halves run without rt->sync (`locked` false), so a big result is built beside the other schedulers. */
static const agc_io_kind module_io = {module_work, module_done, compute_expired, module_free, false, "native_module",
                                      NULL, false, NULL};

static void main_frees_work(void *data) {
  main_frees *f = data;
  make_end_frees(f->batch);
  atomic_store(&f->ran, true);
  atomic_fetch_sub(f->pending, 1);
}

static void main_frees_drop(void *data) {
  main_frees *f = data;
  if (!atomic_load(&f->ran)) atomic_fetch_sub(f->pending, 1);
  if (f->call) module_free(f->call);
  free(f->batch);
  free(f);
}

/* On a scheduler, under rt->sync: what the frees could use is let go, and freed if it was closed meanwhile. */
static agc_value main_frees_done(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  main_frees *f = data;
  release_held(vm, f->held, f->holds);
  main_frees_drop(f);
  return agc_void();
}

static const agc_io_kind frees_io = {main_frees_work, main_frees_done, compute_expired, main_frees_drop, false,
                                     "native_free", NULL, true, NULL};

/* Fails the call when one of the HOLDS resources of HELD is closed; under rt->sync. */
static void check_held_open(agc_vm *vm, agc_c_resource *const *held, uint32_t holds, uint32_t span) {
  for (uint32_t k = 0; k < holds; k++)
    if (held[k]->closed) agc_fail(vm, "RUNTIME-NATIVE-CLOSED", "a native call takes a resource that is closed", span);
}

/* A call of a function of a native module, with the List of its arguments. The module half checks every argument and
   gives the resources among them (HELD). A dirty call holds them under rt->sync and parks its task on the compute pool,
   or the main pool for a main call, with the List as the job's context (module_io). A short call pins them, or holds
   them under rt->sync when the pins do not cover them (hold_for_call), runs on this scheduler, and lets go before it
   raises what the call failed with, so a failure leaves no pin behind. */
static agc_value module_call(agc_vm *vm, const ffi_entry *e, agc_value list, uint32_t span) {
  agc_value argv[AGC_FFI_MAX_PARAMS];
  agc_c_resource *held[AGC_FFI_MAX_PARAMS];
  /* C reads the arguments of a dirty call in place on a pool thread, and goes on after a cancel: they leave the
     task's chunks first, and the job's context keeps these copies. */
  if (e->mode != AGC_CALL_SHORT) list = agc_escape(list);
  uint32_t holds = agc_native_arguments(vm, e->module, agc_as_list(vm, list), argv, held, span);
  if (e->mode != AGC_CALL_SHORT) {
    agc_sync_take(vm);
    agc_task_check_park(vm, "a callback of native code cannot wait for a call on another thread", span);
    check_held_open(vm, held, holds, span);
    module_job *j = calloc(1, sizeof *j);
    if (!j) agc_out_of_memory();
    atomic_init(&j->phase, CALL_QUEUED);
    j->holds = holds;
    j->span = span;
    j->main = e->mode == AGC_CALL_MAIN;
    memcpy(j->held, held, holds * sizeof *held);
    j->call = agc_native_dirty_new(vm, e->module, argv, j->held, holds);
    hold(j->held, holds);
    j->lease = agc_mutex_lease(vm);
    if (j->main)
      agc_io_main(vm, &module_io, j, list);
    else
      agc_io_compute(vm, &module_io, j, list);
    agc_sync_drop(vm);
    return agc_void();
  }
  agc_c_resource *pinned[PIN_MAX];
  size_t n = 0;
  bool locked = !pin_all(held, holds, pinned, &n);
  if (locked) {
    unpin_all(vm, pinned, n);
    agc_sync_take(vm);
    check_held_open(vm, held, holds, span);
    hold(held, holds);
    agc_sync_drop(vm);
  }
  agc_native_outcome out = agc_native_call(vm, e->module, argv, held, holds);
  if (locked) {
    agc_sync_take(vm);
    release_held(vm, held, holds);
    agc_sync_drop(vm);
  } else {
    unpin_all(vm, pinned, n);
  }
  if (out.code) agc_fail_text(vm, out.code, out.message, span);
  return out.value;
}

/* Native.call(signature, arguments): one call of an extern function, on the scheduler, or for a compute def on the
   compute pool while the task waits (compute_start). Native.call_main is this function too: the signature has the mode,
   and the import of that name is what puts the run in UI mode. The arguments are a List with one value per parameter,
   of the Agentica type the checker gave it. Every argument is checked before the first copy is made. A fast call runs C
   without rt->sync, so calls on several schedulers run at once (a library that is not thread-safe takes a
   Native.Mutex): it holds its resources first (hold_for_call), so a close by another task, or by a callback, leaves the
   free to the end of the call, and takes the lock after C returns only for what needs it: a callback that C ran (its
   nested run is cleared), the resources the call makes (origins, make_resource), the holds of a locked call, and a free
   that a close left to it. Its value is made while the resources are still held, since a C.String result may point into
   one (sqlite3_column_text). Not a shared row: the compute half and each of those sections take rt->sync themselves. */
static agc_value builtin_native_call(agc_vm *vm, agc_value *args, uint32_t span) {
  /* The fuzzer runs hand-made bytecode with no_files: it must open no library. A function of a native module is
     checked by the module half, since the modules that the binary carries run there. */
  const agc_string *signature = agc_as_string(vm, args[0]);
  if (vm->rt->no_files && !module_start(signature->data, signature->bytes))
    agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  ffi_entry *e = call_entry(vm, args[0], false, span);
  const agc_list *values = agc_as_list(vm, args[1]);
  if (agc_list_len(values) != e->inputs)
    agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: wrong number of native arguments", span);
  if (e->module) return module_call(vm, e, args[1], span);
  void *fn = e->by_pointer ? function_at(vm, agc_list_get(values, 0), span) : NULL;
  void *free_at = e->free_input >= 0 ? function_at(vm, agc_list_get(values, (size_t)e->free_input), span) : NULL;
  for (uint32_t k = 0; k < e->count; k++) {
    if (e->optional[k])
      (void)optional_resource(vm, agc_list_get(values, e->arg[k]));
    else if (!e->out[k])
      check_argument(vm, e->params[k], e->structs[k], agc_list_get(values, e->arg[k]), span);
  }
  if (e->mode == AGC_CALL_COMPUTE) return compute_start(vm, e, values, fn, free_at, span);
  uint8_t *bytes[AGC_FFI_MAX_PARAMS];
  copy_byte_arguments(vm, e, values, bytes);
  call_holds h;
  hold_for_call(vm, e, values, bytes, &h, span);
  agc_charge(vm, FFI_CALL_COST);
  /* The struct arguments are copied in proportion to their size. */
  agc_charge_bytes(vm, e->struct_bytes);
  agc_c_value in[AGC_FFI_MAX_PARAMS], slots[AGC_FFI_MAX_PARAMS];
  /* The memory of the struct arguments and of a struct result; zeroed, so padding bytes hold no old data. */
  uint8_t *structs = e->struct_bytes ? calloc(1, e->struct_bytes) : NULL;
  if (e->struct_bytes && !structs) agc_out_of_memory();
  size_t used = 0;
  for (uint32_t k = 0; k < e->count; k++) {
    if (e->out[k]) {
      memset(&slots[k], 0, sizeof slots[k]);
      in[k].p = &slots[k];
    } else {
      uint8_t *memory = e->structs[k] ? structs + used : NULL;
      in[k] = entry_argument(vm, e, values, k, bytes[k], memory);
      if (e->structs[k]) used += STRUCT_ROUND(e->structs[k]->size);
    }
  }
  agc_c_value out;
  memset(&out, 0, sizeof out);
  if (e->result_struct) out.p = structs + used;
  native_site site = {.vm = vm, .span = span, .outer = current_site};
  current_site = &site;
  agc_ffi_invoke(e->call, fn, in, &out);
  current_site = site.outer;
  free_copies(e, in);
  bool locked = h.locked || site.ran;
  if (locked) agc_sync_take(vm);
  if (site.ran) agc_task_clear_nested(vm->task);
  if (site.failed) {
    /* The call fails as the callback did, or stops with it: what it made is freed and no value is made. */
    drop_made(e, &out, slots, free_at);
    free(structs);
    release_for_call(vm, e, &h);
    if (locked) agc_sync_drop(vm);
    if (site.code) agc_fail(vm, site.code, site.message, span);
    if (site.kept->kind == AGC_DONE) return agc_void();
    agc_raise(vm, site.kept);
  }
  /* Before the release, as in compute_done. The values of the arguments keep what HELD points at alive. */
  made_from from = h.locked && makes_resources(e) ? origins(vm, h.held, e->holds) : (made_from){NULL, NULL, 0};
  agc_value v = call_value(vm, e, &out, slots, free_at, &from);
  free(structs);
  release_for_call(vm, e, &h);
  if (locked) agc_sync_drop(vm);
  return v;
}

/* Native.close(resource): see close_resource. A view has no owner to close it; only hand-made bytecode passes one. */
static agc_value builtin_native_close(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  agc_c_resource *res = agc_as_c_resource(vm, args[0]);
  if (res->parent) agc_wrong_tag(vm);
  close_resource(vm, res);
  return agc_void();
}

static agc_value builtin_native_null(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)vm;
  (void)args;
  (void)span;
  return agc_c_pointer_value(NULL);
}

/* Native.null?(pointer): an owned buffer is never NULL, even once freed. */
static agc_value builtin_native_null_p(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_bool(!buffer_of(vm, args[0]) && agc_as_c_pointer(vm, args[0]) == NULL);
}

/* Whether the resource or owned buffer RES (for a view, its parent) is closed, read under rt->sync, which the caller
   does not hold. */
static bool buffer_closed(agc_vm *vm, agc_c_resource *res) {
  agc_sync_take(vm);
  bool closed = root_of(res)->closed;
  agc_sync_drop(vm);
  return closed;
}

/* Native.closed?(value): true when the program can no longer use VALUE: a resource closed by Native.close or by the
   end of the task that owned it, an out resource that C left NULL (closed from the start), and an owned buffer that
   Native.free or its owner's end freed. A live resource or buffer is false, and so is a C.Pointer of C, NULL included:
   it is not the program's to close (Native.null? tests NULL). A resource closed while a compute call still holds it is
   true at once, though its free waits for the call. `closed` only ever goes from false to true, under rt->sync
   (close_resource), so the read takes rt->sync as memory_at does; the row stays a leaf, since it takes and drops the
   lock itself and does nothing else. A view is closed when its parent is. */
static agc_value builtin_native_closed_p(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  if (agc_is(args[0], AGC_T_C_POINTER)) return agc_bool(false);
  return agc_bool(buffer_closed(vm, agc_as_c_resource(vm, args[0])));
}

/* Native.pointer(address): the C.Pointer with this integer value, such as SQLITE_TRANSIENT, (void *)-1. */
static agc_value builtin_native_pointer(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)span;
  return agc_c_pointer_value((void *)(intptr_t)agc_as_int(vm, args[0]));
}

/* Native.address(pointer), the inverse of Native.pointer: the integer value of the pointer, for a difference of two
   pointers into one block, a comparison with a sentinel or a log line. A freed buffer is RUNTIME-NATIVE-CLOSED: its
   address may already be another block's. */
static agc_value builtin_native_address(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_c_resource *res = buffer_of(vm, args[0]);
  if (res && buffer_closed(vm, res)) agc_fail(vm, "RUNTIME-NATIVE-CLOSED", "the owned buffer is freed", span + 1);
  return agc_int((int64_t)(intptr_t)(res ? res->pointer : agc_as_c_pointer(vm, args[0])));
}

/* Native.offset(pointer, n): the pointer N bytes further. A C pointer gives the plain sum, wrapping as an address
   does; C vouches for it, as for any pointer it gives. An owned buffer gives a view: the same memory from byte N to the
   buffer's end (N from 0 to its size, else RUNTIME-NATIVE-BOUNDS), with the bounds checks of a buffer. The view keeps
   its parent (the buffer of Native.memory_pointer, also for a view of a view), which owns the memory: the parent's
   free closes the view, a compute call that takes the view holds the parent (held_by), and Native.free of a view is
   RUNTIME-NATIVE-NOT-OWNED. The view is allocated first, so a failure after it leaves only garbage; its pointer is
   computed after the check, and a parent freed later fails every use of the view before the pointer is read. */
static agc_value builtin_native_offset(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_c_resource *res = buffer_of(vm, args[0]);
  int64_t n = agc_as_int(vm, args[1]);
  if (!res) return agc_c_pointer_value((void *)((uintptr_t)agc_as_c_pointer(vm, args[0]) + (uintptr_t)n));
  agc_c_resource *view = agc_alloc(sizeof *view);
  if (buffer_closed(vm, res)) agc_fail(vm, "RUNTIME-NATIVE-CLOSED", "the owned buffer is freed", span + 1);
  if (n < 0 || (uint64_t)n > res->size)
    agc_fail(vm, "RUNTIME-NATIVE-BOUNDS", "the offset is outside the owned buffer", span + 2);
  view->parent = root_of(res);
  view->state = NULL;
  view->pointer = (uint8_t *)res->pointer + n;
  view->free = NULL;
  view->free_at = NULL;
  view->by_ref = false;
  view->name = BUFFER_NAME;
  view->size = res->size - (size_t)n;
  view->jobs = 0;
  view->closed = view->freed = false;
  view->buffer = true;
  return agc_c_resource_value(view);
}

/* A new owned buffer of SIZE zeroed bytes (calloc), which the calling task owns like a resource: Native.free, the
   owner's end or the end of the run frees it. The program sees a C.Pointer. The fuzzer's hand-made bytecode (no_files)
   may not make one, as it may not call: each caller checks no_files before it reads its argument. A bad size fails
   at SIZE_SPAN. */
static agc_value new_buffer(agc_vm *vm, int64_t size, uint32_t size_span) {
  if (size < 0) agc_fail(vm, "RUNTIME-INVALID-COUNT", "size must be nonnegative", size_span);
  /* The GC struct first: a failed allocation then leaks no memory of calloc. A size the system cannot give is the
     program's error, not the VM's out of memory. */
  agc_c_resource *res = agc_alloc(sizeof *res);
  res->parent = NULL;
  bool possible = (uint64_t)size <= BUFFER_MAX && (uint64_t)size < SIZE_MAX;
  size_t limit = agc_heap_limit();
  if (possible && limit && !agc_heap_try((size_t)size))
    agc_fail(vm, "RUNTIME-INVALID-COUNT",
             (size_t)size >= limit ? "the buffer needs more memory than --max-heap allows"
                                   : "the buffer needs more memory than --max-heap leaves now",
             size_span);
  void *memory = possible ? calloc(size ? (size_t)size : 1, 1) : NULL;
  if (!memory) {
    if (possible && limit) agc_heap_give((size_t)size);
    agc_fail(vm, "RUNTIME-INVALID-COUNT", "the system cannot give a buffer of this size", size_span);
  }
  /* Zeroing the memory grows with the size, as the copy of a C.String argument does. */
  agc_charge_bytes(vm, (size_t)size);
  res->pointer = memory;
  res->free = NULL;
  res->free_at = NULL;
  res->by_ref = false;
  res->name = BUFFER_NAME;
  res->size = (size_t)size;
  res->jobs = 0;
  res->closed = res->freed = false;
  res->buffer = true;
  own_resource(vm, res);
  return agc_c_resource_value(res);
}

/* Native.memory_pointer(size): a new owned buffer of SIZE zeroed bytes (new_buffer). */
static agc_value builtin_memory_pointer(agc_vm *vm, agc_value *args, uint32_t span) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  return new_buffer(vm, agc_as_int(vm, args[0]), span + 1);
}

/* Native.from_string(text), Ruby ffi's MemoryPointer.from_string: a new owned buffer of the text's UTF-8 bytes and a
   trailing NUL (new_buffer zeroes it), so its size is text.bytesize + 1. A NUL inside the text is copied like any
   byte: C that takes the length reads it all, which a C.String cannot give. A String lies in memory, so bytes + 1
   fits an int64_t; a size the system cannot give is new_buffer's to refuse (its BUFFER_MAX and SIZE_MAX check). */
static agc_value builtin_from_string(agc_vm *vm, agc_value *args, uint32_t span) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  const agc_string *text = agc_as_string(vm, args[0]);
  agc_value buffer = new_buffer(vm, (int64_t)text->bytes + 1, span + 1);
  if (text->bytes) memcpy(agc_as_c_resource(vm, buffer)->pointer, text->data, text->bytes);
  return buffer;
}

/* The first step calls the block with the buffer; the second frees the buffer, as Native.free does, and ends the call
   with what the block returned, an error Result from a `try` included. Ownership wins: a buffer that the block handed
   to another task (Task.spawn_owning) is left to its new owner, whose end frees it. A runtime failure in the block
   never comes back here: it ends the task, and the owner's end frees the buffer. */
static void buffer_block_evac(agc_evac *e, agc_stepper *self) {
  agc_evac_value(e, &((buffer_block *)self)->buffer);
}

static agc_step buffer_block_step(agc_vm *vm, agc_stepper *self, agc_value last) {
  buffer_block *b = (buffer_block *)self;
  if (!b->called) {
    b->called = true;
    return (agc_step){.kind = AGC_STEP_CALL, .value = b->buffer, .fn = agc_void()};
  }
  /* The stepper is not `unlocked`, so this step runs with rt->sync held, which the owner check and close_resource
     need. A buffer freed in the block has no owner any more and is left as it is. */
  if (agc_task_owns(vm, b->buffer)) close_resource(vm, agc_as_c_resource(vm, b->buffer));
  return (agc_step){.kind = AGC_STEP_END, .value = last};
}

/* Yields BUFFER, a new owned buffer, to the block (the last argument) and frees it when the block ends. */
static agc_value buffer_for_block(agc_vm *vm, agc_value buffer) {
  buffer_block *b = agc_alloc(sizeof *b);
  b->buffer = buffer;
  b->stepper.step = buffer_block_step;
  b->stepper.evac = buffer_block_evac;
  agc_task_stepper(vm, &b->stepper);
  return agc_void();
}

/* Native.memory_pointer(size) do |buf| ... end, Ruby ffi's MemoryPointer.new(size) { |p| ... }: a new owned buffer
   for the block, freed when the block ends; the call returns the block's value. */
static agc_value builtin_memory_pointer_block(agc_vm *vm, agc_value *args, uint32_t span) {
  return buffer_for_block(vm, builtin_memory_pointer(vm, args, span));
}

/* Native.from_string(text) do |buf| ... end: the buffer of Native.from_string for the block, as above. */
static agc_value builtin_from_string_block(agc_vm *vm, agc_value *args, uint32_t span) {
  return buffer_for_block(vm, builtin_from_string(vm, args, span));
}

/* Marks with WALK each resource that a value of FOUND (N handle values) is or shows (a view shows its buffer), and
   what each one comes from, all the way up: a kept statement keeps its database. No recursion: TODO holds the ones
   still to mark. Under rt->sync, which the links and `seen` need. */
static void mark_kept(agc_vm *vm, const agc_value *found, size_t n, uint64_t walk) {
  res_list todo;
  list_init(&todo);
  for (size_t k = 0; k < n; k++)
    if (agc_is(found[k], AGC_T_C_RESOURCE)) list_push(&todo, root_of(agc_as_c_resource(vm, found[k])));
  while (todo.count) {
    agc_c_resource *res = todo.items[--todo.count];
    if (res->seen == walk || res->freed) continue;
    res->seen = walk;
    settle_links(res);
    for (size_t j = 0, m = up_count(res); j < m; j++) {
      agc_c_resource *p = up_at(res, j);
      if (p && !p->freed) list_push(&todo, p);
    }
  }
  list_free(&todo);
}

static bool arena_holds(const agc_task *t, const agc_c_resource *res) {
  return !res->closed && res->state->owner == t;
}

/* The end of a Native.arena block whose value is VALUE: each resource of A that is open and still this task's (one
   that Task.spawn_owning handed over belongs to its new owner) closes, newest first, as Native.close closes it, unless
   VALUE holds it (mark_kept); a kept one goes to the enclosing arena, in its order. The walk over VALUE runs without
   rt->sync, as Task.spawn_owning's does, and only when a resource may still be open; the rest runs under it, since
   another task may close a resource it shares or mark `seen` in its own call meanwhile. */
static void arena_end(agc_vm *vm, agc_arena *a, agc_value value) {
  bool any = false;
  for (size_t k = 0; k < a->count && !any; k++) any = !a->items[k]->closed;
  if (!any) return;
  agc_task *t = vm->task;
  size_t n = 0;
  agc_value *found = agc_handles_in(vm, value, &n);
  agc_charge(vm, a->count);
  agc_sync_take(vm);
  uint64_t walk = next_walk(vm);
  mark_kept(vm, found, n, walk);
  for (size_t k = a->count; k-- > 0;) {
    agc_c_resource *res = a->items[k];
    if (res->seen != walk && arena_holds(t, res)) close_resource(vm, res);
  }
  if (a->outer)
    for (size_t k = 0; k < a->count; k++)
      if (a->items[k]->seen == walk && arena_holds(t, a->items[k])) arena_add(a->outer, a->items[k]);
  agc_sync_drop(vm);
}

/* The first step makes the arena the task's innermost and calls the block; the second ends it (arena_end) and ends
   the call with what the block returned, an error Result from a `try` included. A runtime failure or a cancel in the
   block never comes back here: it ends the task, whose end closes every resource it owns, newest first. The step
   touches only the task's own state, and arena_end locks rt->sync itself. */
static agc_step arena_step(agc_vm *vm, agc_stepper *self, agc_value last) {
  arena_block *b = (arena_block *)self;
  agc_task *t = vm->task;
  if (!b->running) {
    b->running = true;
    b->arena.outer = t->arena;
    t->arena = &b->arena;
    return (agc_step){.kind = AGC_STEP_CALL0};
  }
  t->arena = b->arena.outer;
  arena_end(vm, &b->arena, last);
  return (agc_step){.kind = AGC_STEP_END, .value = last};
}

/* Native.arena do ... end: runs the block (the last argument) and closes what it opened and does not return. */
static agc_value builtin_native_arena(agc_vm *vm, agc_value *args, uint32_t span) {
  (void)args;
  (void)span;
  arena_block *b = agc_alloc(sizeof *b);
  b->stepper.step = arena_step;
  b->stepper.evac = agc_stepper_holds_none;
  b->stepper.unlocked = true;
  agc_task_stepper(vm, &b->stepper);
  return agc_void();
}

/* Native.free(pointer): frees an owned buffer once, as Native.close frees a resource; a C.Pointer that C gave is not
   the program's to free, and neither is a view (Native.offset), whose parent owns the memory. */
static agc_value builtin_native_free(agc_vm *vm, agc_value *args, uint32_t span) {
  agc_c_resource *res = buffer_of(vm, args[0]);
  if (!res || res->parent)
    agc_fail(vm, "RUNTIME-NATIVE-NOT-OWNED", "Native.free takes a buffer of Native.memory_pointer", span + 1);
  close_resource(vm, res);
  return agc_void();
}

/* The address of what a memory builtin reads or writes (ASK) at the pointer P, its first argument (span + 1). The
   fuzzer's hand-made bytecode (no_files) may not touch memory, as it may not call. An owned buffer knows its size: a
   freed one is RUNTIME-NATIVE-CLOSED, and any byte before or past it RUNTIME-NATIVE-BOUNDS, so nothing outside it is
   ever read or written; a view (Native.offset) has the size from its offset to its parent's end, and is freed when
   the parent is. A C.Pointer of C has no size: NULL fails unless nothing is asked for (a count of 0, the C way
   to say "empty": SQLite gives NULL for an empty blob), a negative offset fails, and any other address is used as it
   is. Native code is trusted: memory that C does not own is undefined behavior, like a wrong signature. Then a
   negative count fails. The memory rows are not shared: a read at a C pointer runs beside the other schedulers. For an
   owned buffer this takes rt->sync (*LOCKED set), so no free comes between the check and the copy; the caller drops it
   after the copy (memory_done), and a failure in between leaves it to agc_sync_reset. */
// cchecker: ignore CC-PATH-LOCK-NOT-RELEASED: takes rt->sync only for an owned buffer (*locked); memory_done drops it
static uint8_t *memory_at(agc_vm *vm, agc_value p, memory_ask ask, uint32_t span, bool *locked) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  agc_c_resource *res = buffer_of(vm, p);
  *locked = res != NULL;
  if (res) agc_sync_take(vm);
  uint8_t *base = res ? res->pointer : agc_as_c_pointer(vm, p);
  if (res && root_of(res)->closed) agc_fail(vm, "RUNTIME-NATIVE-CLOSED", "the owned buffer is freed", span + 1);
  if (!base && ask.count != 0) agc_fail(vm, "RUNTIME-NATIVE-NULL", "a memory access at a NULL C.Pointer", span + 1);
  if (ask.offset < 0) agc_fail(vm, "RUNTIME-NATIVE-BOUNDS", "a memory offset must be nonnegative", ask.offset_span);
  if (ask.count < 0) agc_fail(vm, "RUNTIME-INVALID-COUNT", "length must be nonnegative", ask.count_span);
  uint64_t bytes;
  bool over = __builtin_mul_overflow((uint64_t)ask.count, (uint64_t)ask.size, &bytes);
  if (res && (uint64_t)ask.offset > res->size)
    agc_fail(vm, "RUNTIME-NATIVE-BOUNDS", "the offset is past the end of the owned buffer", ask.offset_span);
  if (res && (over || bytes > res->size - (uint64_t)ask.offset))
    agc_fail(vm, "RUNTIME-NATIVE-BOUNDS", "the memory runs past the end of the owned buffer", ask.count_span);
  /* A count this large at a C pointer cannot be memory C owns. A smaller wrong one is trusted; a read sizes its list
     before it reads C memory, so a count too large for the VM's memory ends the run there (out of memory). */
  if (!res && (over || bytes > (uint64_t)PTRDIFF_MAX))
    agc_fail(vm, "RUNTIME-NATIVE-BOUNDS", "the memory is larger than any C object", ask.count_span);
  /* Integer arithmetic: the address of a C pointer is C's to vouch for, and NULL (with nothing asked) stays NULL. */
  return base ? (uint8_t *)(uintptr_t)((uintptr_t)base + (uint64_t)ask.offset) : NULL;
}

/* Gives back rt->sync that memory_at took for an owned buffer, once the copy is made. */
// cchecker: ignore CC-PATH-LOCK-NOT-HELD: drops rt->sync only when memory_at took it (LOCKED)
static void memory_done(agc_vm *vm, bool locked) {
  if (locked) agc_sync_drop(vm);
}

/* The text at OFFSET bytes past the pointer P (Native.get_string(pointer, offset)): a copy up to the first NUL. In an
   owned buffer the text must end before the buffer does. */
static agc_value text_until_nul(agc_vm *vm, agc_value p, int64_t offset, uint32_t offset_span, uint32_t span) {
  agc_c_resource *res = buffer_of(vm, p);
  bool locked;
  const uint8_t *at = memory_at(vm, p, (memory_ask){offset, res ? 0 : 1, 1, offset_span, offset_span}, span, &locked);
  const uint8_t *nul = res ? memchr(at, 0, res->size - (size_t)offset) : at + strlen((const char *)at);
  if (!nul) agc_fail(vm, "RUNTIME-NATIVE-BOUNDS", "the owned buffer holds no NUL byte to end the text", span + 1);
  agc_value text = text_value(at, (size_t)(nul - at));
  memory_done(vm, locked);
  return text;
}

/* Native.get_string(pointer, offset) and get_string(pointer, offset, length), Ruby ffi's get_string: the text from
   OFFSET bytes past the pointer up to its NUL, or exactly LENGTH bytes. */
static agc_value builtin_get_string(agc_vm *vm, agc_value *args, uint32_t span) {
  return text_until_nul(vm, args[0], agc_as_int(vm, args[1]), span + 2, span);
}

static agc_value builtin_get_string_length(agc_vm *vm, agc_value *args, uint32_t span) {
  memory_ask ask = {agc_as_int(vm, args[1]), agc_as_int(vm, args[2]), 1, span + 2, span + 3};
  bool locked;
  const uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  agc_value text = text_value(at, (size_t)ask.count);
  memory_done(vm, locked);
  return text;
}

/* The item of KIND at AT, which may be unaligned (memcpy). */
static agc_value load_item(item_kind kind, const uint8_t *at) {
  switch (kind) {
    case ITEM_INT8: { int8_t x; memcpy(&x, at, sizeof x); return agc_int(x); }
    case ITEM_INT16: { int16_t x; memcpy(&x, at, sizeof x); return agc_int(x); }
    case ITEM_INT32: { int32_t x; memcpy(&x, at, sizeof x); return agc_int(x); }
    case ITEM_INT64: { int64_t x; memcpy(&x, at, sizeof x); return agc_int(x); }
    case ITEM_UINT8: { uint8_t x; memcpy(&x, at, sizeof x); return agc_int(x); }
    case ITEM_UINT16: { uint16_t x; memcpy(&x, at, sizeof x); return agc_int(x); }
    case ITEM_UINT32: { uint32_t x; memcpy(&x, at, sizeof x); return agc_int(x); }
    case ITEM_FLOAT32: { float x; memcpy(&x, at, sizeof x); return agc_float(x); }
    case ITEM_FLOAT64: { double x; memcpy(&x, at, sizeof x); return agc_float(x); }
    case ITEM_POINTER: { void *x; memcpy(&x, at, sizeof x); return agc_c_pointer_value(x); }
  }
  return agc_void();
}

/* Checks V before an item of KIND is written: an Int that fits in the item's bits read as signed or as unsigned (an
   int8 takes -128 to 255, the same bits), a Float (a float32 takes any, one outside the range of a float becomes an
   infinity), or a C.Pointer (an owned buffer, unless freed, gives its address). */
static void check_item(agc_vm *vm, item_kind kind, agc_value v, uint32_t span) {
  if (kind == ITEM_FLOAT32 || kind == ITEM_FLOAT64) {
    (void)agc_as_float(vm, v);
  } else if (kind == ITEM_POINTER) {
    agc_c_resource *res = buffer_of(vm, v);
    if (!res) (void)agc_as_c_pointer(vm, v);
    if (res && root_of(res)->closed) agc_fail(vm, "RUNTIME-NATIVE-CLOSED", "the owned buffer is freed", span);
  } else if (!fits_bits(agc_as_int(vm, v), (unsigned)ITEM_WIDTHS[kind] * 8)) {
    agc_fail(vm, "RUNTIME-INTEGER-OVERFLOW", "the value does not fit in the memory item", span);
  }
}

/* Writes the checked V as the item of KIND at AT, which may be unaligned. An Int keeps its low bits, so 255 and -1 give
   one int8. */
static void store_item(agc_vm *vm, item_kind kind, uint8_t *at, agc_value v) {
  switch (kind) {
    case ITEM_INT8:
    case ITEM_UINT8: { uint8_t x = (uint8_t)agc_as_int(vm, v); memcpy(at, &x, sizeof x); break; }
    case ITEM_INT16:
    case ITEM_UINT16: { uint16_t x = (uint16_t)agc_as_int(vm, v); memcpy(at, &x, sizeof x); break; }
    case ITEM_INT32:
    case ITEM_UINT32: { uint32_t x = (uint32_t)agc_as_int(vm, v); memcpy(at, &x, sizeof x); break; }
    case ITEM_INT64: { int64_t x = agc_as_int(vm, v); memcpy(at, &x, sizeof x); break; }
    /* Out of range, the conversion gives an infinity: every target with native calls is IEEE 754 (C11 Annex F). */
    case ITEM_FLOAT32: { float x = (float)agc_as_float(vm, v); memcpy(at, &x, sizeof x); break; }
    case ITEM_FLOAT64: { double x = agc_as_float(vm, v); memcpy(at, &x, sizeof x); break; }
    case ITEM_POINTER: { void *x = pointer_of(vm, v); memcpy(at, &x, sizeof x); break; }
  }
}

/* Native.get_KIND(pointer, offset): the item at OFFSET bytes past the pointer. */
static agc_value get_one(agc_vm *vm, agc_value *args, uint32_t span, item_kind kind) {
  memory_ask ask = {agc_as_int(vm, args[1]), 1, ITEM_WIDTHS[kind], span + 2, span + 2};
  bool locked;
  agc_value v = load_item(kind, memory_at(vm, args[0], ask, span, &locked));
  memory_done(vm, locked);
  return v;
}

/* Native.put_KIND(pointer, offset, value): writes VALUE at OFFSET bytes past the pointer. */
// cchecker: ignore CC-PATH-LOCK-NOT-RELEASED: memory_done drops rt->sync when LOCKED says it was taken
static agc_value put_one(agc_vm *vm, agc_value *args, uint32_t span, item_kind kind) {
  memory_ask ask = {agc_as_int(vm, args[1]), 1, ITEM_WIDTHS[kind], span + 2, span + 2};
  bool locked;
  uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  /* A buffer stored as a pointer is checked open under rt->sync too. */
  if (!locked && kind == ITEM_POINTER && buffer_of(vm, args[2])) {
    agc_sync_take(vm);
    locked = true;
  }
  check_item(vm, kind, args[2], span + 3);
  store_item(vm, kind, at, args[2]);
  memory_done(vm, locked);
  return agc_void();
}

/* Native.get_array_of_KIND(pointer, offset, count): a List of COUNT items from OFFSET bytes past the pointer. */
static agc_value get_array(agc_vm *vm, agc_value *args, uint32_t span, item_kind kind) {
  memory_ask ask = {agc_as_int(vm, args[1]), agc_as_int(vm, args[2]), ITEM_WIDTHS[kind], span + 2, span + 3};
  bool locked;
  const uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  size_t n = (size_t)ask.count;
  agc_list_builder b;
  agc_list_builder_sized(&b, n);
  for (size_t k = 0; k < n; k++) agc_list_builder_push(&b, load_item(kind, at + k * ask.size));
  agc_list *items = agc_list_builder_finish(&b);
  memory_done(vm, locked);
  return agc_list_value(items);
}

/* Native.put_array_of_KIND(pointer, offset, list): writes the items of LIST from OFFSET bytes past the pointer. Every
   item is checked before the first is written, so a bad one leaves the memory as it was. */
static agc_value put_array(agc_vm *vm, agc_value *args, uint32_t span, item_kind kind) {
  const agc_list *items = agc_as_list(vm, args[2]);
  size_t n = agc_list_len(items);
  memory_ask ask = {agc_as_int(vm, args[1]), (int64_t)n, ITEM_WIDTHS[kind], span + 2, span + 3};
  bool locked;
  uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  agc_list_cursor c;
  agc_value v;
  agc_list_cursor_begin(&c, items, 0);
  while (agc_list_cursor_next(&c, &v)) check_item(vm, kind, v, span + 3);
  agc_list_cursor_begin(&c, items, 0);
  for (size_t k = 0; agc_list_cursor_next(&c, &v); k++) store_item(vm, kind, at + k * ask.size, v);
  memory_done(vm, locked);
  return agc_void();
}

/* Native.put_string(pointer, offset, text): the bytes of TEXT and a NUL after them at OFFSET bytes past the pointer,
   an owned C string; a NUL inside TEXT would cut it short for C, so it fails, as for a C.String argument. */
static agc_value builtin_put_string(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_string *text = agc_as_string(vm, args[2]);
  memory_ask ask = {agc_as_int(vm, args[1]), (int64_t)text->bytes + 1, 1, span + 2, span + 3};
  bool locked;
  uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  if (text->bytes && memchr(text->data, 0, text->bytes))
    agc_fail(vm, "RUNTIME-INVALID-CHARACTER", "the text holds a NUL character", span + 3);
  if (text->bytes) memcpy(at, text->data, text->bytes);
  at[text->bytes] = 0;
  memory_done(vm, locked);
  return agc_void();
}

/* The layout of the C struct that the layout code TEXT names ("{N:CODES}", compiler/lower/lower_native.agc), laid out
   as a struct argument is. The struct rows are shared: the cache is read and grown under rt->sync. */
static const agc_c_struct *struct_layout(agc_vm *vm, agc_value text, uint32_t span) {
  return call_entry(vm, text, true, span)->result_struct;
}

/* Native.size_of(Struct), Ruby ffi's Struct.size: the bytes of the C struct, its tail padding included, so element k
   of an array of them is at k times the size. */
static agc_value builtin_size_of(agc_vm *vm, agc_value *args, uint32_t span) {
  return agc_int((int64_t)struct_layout(vm, args[0], span + 1)->size);
}

/* Native.get_struct(pointer, offset, Struct), Ruby ffi's Struct.new(pointer): the struct value read from the C struct
   at OFFSET bytes past the pointer, as a struct result is read, with the bounds of get_int32. */
static agc_value builtin_get_struct(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_c_struct *layout = struct_layout(vm, args[2], span + 3);
  memory_ask ask = {agc_as_int(vm, args[1]), 1, layout->size, span + 2, span + 2};
  bool locked;
  const uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  agc_value v = struct_value(layout, at);
  memory_done(vm, locked);
  return v;
}

/* Native.put_struct(pointer, offset, value): writes VALUE as its C struct (the layout code is the fourth argument,
   which the front end adds) at OFFSET bytes past the pointer, as a struct argument is written. The fields are checked
   first, so a bad one leaves the memory as it was; a freed buffer in a C.Pointer field fails like a freed buffer that
   put_pointer stores, and a live one is stored as an untracked address. The row is shared, so no free comes between
   the check and the write. */
static agc_value builtin_put_struct(agc_vm *vm, agc_value *args, uint32_t span) {
  const agc_c_struct *layout = struct_layout(vm, args[3], span + 4);
  memory_ask ask = {agc_as_int(vm, args[1]), 1, layout->size, span + 2, span + 2};
  bool locked;
  uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  check_argument(vm, AGC_C_STRUCT, layout, args[2], span + 3);
  if (struct_closed(vm, layout, args[2])) agc_fail(vm, "RUNTIME-NATIVE-CLOSED", "the owned buffer is freed", span + 3);
  struct_write(vm, layout, args[2], at);
  memory_done(vm, locked);
  return agc_void();
}

static agc_value builtin_get_int8(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_INT8);
}
static agc_value builtin_get_int16(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_INT16);
}
static agc_value builtin_get_int32(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_INT32);
}
static agc_value builtin_get_int64(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_INT64);
}
static agc_value builtin_get_uint8(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_UINT8);
}
static agc_value builtin_get_uint16(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_UINT16);
}
static agc_value builtin_get_uint32(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_UINT32);
}
static agc_value builtin_get_float32(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_FLOAT32);
}
static agc_value builtin_get_float64(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_FLOAT64);
}
static agc_value builtin_get_pointer(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_one(vm, args, span, ITEM_POINTER);
}
static agc_value builtin_put_int8(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_one(vm, args, span, ITEM_INT8);
}
static agc_value builtin_put_int16(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_one(vm, args, span, ITEM_INT16);
}
static agc_value builtin_put_int32(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_one(vm, args, span, ITEM_INT32);
}
static agc_value builtin_put_int64(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_one(vm, args, span, ITEM_INT64);
}
static agc_value builtin_put_float32(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_one(vm, args, span, ITEM_FLOAT32);
}
static agc_value builtin_put_float64(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_one(vm, args, span, ITEM_FLOAT64);
}
static agc_value builtin_put_pointer(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_one(vm, args, span, ITEM_POINTER);
}
static agc_value builtin_get_ints32(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_array(vm, args, span, ITEM_INT32);
}
static agc_value builtin_get_ints64(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_array(vm, args, span, ITEM_INT64);
}
static agc_value builtin_get_floats32(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_array(vm, args, span, ITEM_FLOAT32);
}
static agc_value builtin_get_floats64(agc_vm *vm, agc_value *args, uint32_t span) {
  return get_array(vm, args, span, ITEM_FLOAT64);
}
static agc_value builtin_put_ints32(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_array(vm, args, span, ITEM_INT32);
}
static agc_value builtin_put_ints64(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_array(vm, args, span, ITEM_INT64);
}
static agc_value builtin_put_floats32(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_array(vm, args, span, ITEM_FLOAT32);
}
static agc_value builtin_put_floats64(agc_vm *vm, agc_value *args, uint32_t span) {
  return put_array(vm, args, span, ITEM_FLOAT64);
}
/* Native.get_bytes(pointer, offset, length) and put_bytes(pointer, offset, bytes), Ruby ffi's get_bytes and put_bytes
   with a Bytes for their String. */
static agc_value builtin_get_bytes(agc_vm *vm, agc_value *args, uint32_t span) {
  memory_ask ask = {agc_as_int(vm, args[1]), agc_as_int(vm, args[2]), 1, span + 2, span + 3};
  bool locked;
  const uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  /* NULL with length 0 is the empty Bytes: agc_make_bytes reads nothing for no bytes. */
  agc_value v = agc_bytes_value(agc_make_bytes(at, (size_t)ask.count));
  memory_done(vm, locked);
  return v;
}
static agc_value builtin_put_bytes(agc_vm *vm, agc_value *args, uint32_t span) {
  size_t n;
  const uint8_t *data = agc_bytes_data(vm, args[2], &n);
  memory_ask ask = {agc_as_int(vm, args[1]), (int64_t)n, 1, span + 2, span + 3};
  bool locked;
  uint8_t *at = memory_at(vm, args[0], ask, span, &locked);
  /* memmove: a raw C.Pointer may name any address, the data of this Bytes included. */
  if (n) memmove(at, data, n);
  memory_done(vm, locked);
  return agc_void();
}

/* An error or a hang-up on the descriptor ends the wait as readiness does: as with poll(2), the next call of the
   native code does not block and reports the error itself (a refused connect, for example). */
static void wait_ready(void *data, int status) {
  (void)status;
  native_wait *w = data;
  agc_poller_pause(w->poller);
  agc_io_ready(w->job);
}

/* The job's START, on the I/O thread, before its deadline is armed (agc_io_start_then). */
static bool wait_begin(void *data, agc_io_job *job) {
  native_wait *w = data;
  w->job = job;
  int err = 0;
  w->poller = agc_poller_open_copy(w->vm, w->fd, &err);
  if (!w->poller) {
    /* ERR is libuv's code, negated: the errno on POSIX, mapped to one on Windows. */
    w->err = err ? agc_net_errno(-err) : EIO;
    agc_io_ready(job);
    return false;
  }
  agc_poller_wait(w->poller, w->writing, wait_ready, w);
  return true;
}

static void wait_drop(void *data) {
  native_wait *w = data;
  if (w->poller) agc_poller_close(w->poller);
  free(w);
}

static agc_value wait_done(agc_vm *vm, void *data, agc_value context) {
  (void)context;
  native_wait *w = data;
  agc_value v = w->err ? agc_system_error(vm, AGC_FAMILY_NATIVE, "native: cannot wait on the descriptor", w->err)
                       : agc_result_value(true, agc_void());
  wait_drop(w);
  return v;
}

/* The deadline passed; `pause` has stopped the poll on the I/O thread already, and `drop` frees the data later. */
static agc_value wait_expired(agc_vm *vm, void *data, agc_value context) {
  (void)vm;
  (void)data;
  (void)context;
  return agc_error(vm, AGC_KIND_NATIVE_TIMEOUT, "native: timed out");
}

static void wait_pause(void *data) {
  native_wait *w = data;
  if (w->poller) agc_poller_pause(w->poller);
}

/* A cancel (or the deadline of a detached job): the poll stops and the job can be dropped. A job whose poller could
   not be made has ended already. */
static bool wait_cancel(agc_vm *vm, void *data, agc_value context, bool deadline) {
  (void)vm;
  (void)context;
  (void)deadline;
  native_wait *w = data;
  if (!w->poller) return false;
  agc_poller_pause(w->poller);
  return true;
}

static const agc_io_kind wait_io = {NULL, wait_done, wait_expired, wait_drop, true, "native_wait", wait_cancel, false,
                                    wait_pause};

/* Native.wait_readable(fd, timeout_ms) and wait_writable: the task parks on a job while the I/O thread polls the
   descriptor, until it is ready (ok), the timeout passes (`native: timed out`) or the task is cancelled. A program
   that calls them is refused at load like one with extern functions (agc_ffi_refusal), so a build without native
   calls never reaches the builtin. */
static agc_value native_wait_on(agc_vm *vm, agc_value *args, uint32_t span, bool writing) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  int64_t fd = agc_as_int(vm, args[0]);
  int64_t timeout = agc_as_int(vm, args[1]);
  if (timeout <= 0) return agc_error(vm, AGC_KIND_ARGUMENT, "native: timeout must be positive milliseconds");
  if (fd < 0 || fd > INT_MAX) return agc_error(vm, AGC_KIND_ARGUMENT, "native: invalid descriptor");
  agc_task_check_wait(vm);
  native_wait *w = malloc(sizeof *w);
  if (!w) agc_out_of_memory();
  *w = (native_wait){vm, NULL, NULL, (int)fd, 0, writing};
  agc_io_start_then(vm, &wait_io, w, agc_void(), timeout, wait_begin);
  return agc_void();
}

static agc_value builtin_wait_readable(agc_vm *vm, agc_value *args, uint32_t span) {
  return native_wait_on(vm, args, span, false);
}

static agc_value builtin_wait_writable(agc_vm *vm, agc_value *args, uint32_t span) {
  return native_wait_on(vm, args, span, true);
}

/* Keeps HOLD, a hold of a library from agc_ffi_open, for the process, unless the run holds that library already: one
   hold per library, however many loads, and a few libraries a run. Returns the hold the caller gives back
   (agc_ffi_release) once it has dropped rt->sync, which is HOLD for a library held already and NULL when HOLD is
   kept: the loader's close may run a destructor, which does not belong under the lock. Under rt->sync, so two loads of
   one library see each other: the loader's own count is no proof of a hold (a probe's open and close of the same
   library can drop the last reference between a check and its return), which is why a load keeps a hold of its own. */
static void *keep_hold(agc_vm *vm, void *hold) {
  agc_ffi_cache *c = ffi_cache(vm);
  for (size_t k = 0; k < c->holds_used; k++)
    if (c->holds[k] == hold) return hold;
  if (c->holds_used == c->holds_cap) {
    size_t cap = c->holds_cap ? c->holds_cap * 2 : 8;
    void **holds = realloc(c->holds, agc_size_mul(cap, sizeof(void *)));
    if (!holds) agc_out_of_memory();
    c->holds = holds;
    c->holds_cap = cap;
  }
  c->holds[c->holds_used++] = hold;
  return NULL;
}

/* Keeps LIBRARY, a stored path that Native.load could not open in a run of a .agcb file, for the warning at the
   end of the run (agc_ffi_missing): a program that goes on without an optional module would hide a release that
   left its library out. Once per path. */
static void note_missing(agc_vm *vm, const char *library) {
  if (!vm->rt->native_dir || !stored_name(library)) return;
  agc_sync_take(vm);
  agc_ffi_cache *c = ffi_cache(vm);
  bool known = c->missing_used == MISSING_MAX;
  for (size_t k = 0; k < c->missing_used && !known; k++) known = strcmp(c->missing[k], library) == 0;
  if (!known) c->missing[c->missing_used++] = text_copy(library, strlen(library));
  agc_sync_drop(vm);
}

/* Native.load(library): opens the library that the front end resolved like the one of an extern block, so a program
   can handle a missing one (error with the loader's text) before its first call. The library stays open: the run
   keeps one hold of it (keep_hold), and the calls prepared later find it loaded; a missing function is still
   RUNTIME-NATIVE-LOAD at its call. Refused at load like any Native.* builtin (agc_ffi_refusal). DECLARED is
   Native.load_declared, which the front end writes for a library of a `[native]` entry: only such a library is
   warned about (note_missing), so a program's own fallback chain of paths stays quiet. */
static agc_value native_load(agc_vm *vm, agc_value *args, uint32_t span, bool declared) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  char *library = agc_cstr(agc_as_string(vm, args[0]));
  /* The error has the "native: " prefix of the other Native.* results, then the loader's message. */
  char error[512] = "native: ";
  size_t prefix = strlen(error);
  bool opened = false;
  if (!library || !*library) {
    snprintf(error + prefix, sizeof error - prefix, "cannot open the library: its name is empty or holds a NUL");
  } else {
    void *hold = agc_ffi_placed(vm->rt, library, try_open, NULL, NULL, error + prefix, sizeof error - prefix);
    if (hold) {
      agc_sync_take(vm);
      void *extra = keep_hold(vm, hold);
      agc_sync_drop(vm);
      if (extra) agc_ffi_release(extra);
      opened = true;
    } else if (declared) {
      note_missing(vm, library);
    }
  }
  free(library);
  agc_charge(vm, FFI_CALL_COST);
  if (opened) return agc_result_value(true, agc_void());
  return agc_error_string(vm, AGC_KIND_NATIVE_FAILED, loader_text(error));
}

static agc_value builtin_native_load(agc_vm *vm, agc_value *args, uint32_t span) {
  return native_load(vm, args, span, false);
}

static agc_value builtin_native_load_declared(agc_vm *vm, agc_value *args, uint32_t span) {
  return native_load(vm, args, span, true);
}

/* Native.function?(library, name): whether the library that the front end resolved (as for Native.load) exports the
   function NAME, so a program can pick a fallback before it calls one that a block declares and the library lacks
   (that call is RUNTIME-NATIVE-LOAD). False when the library does not open or NAME is empty, holds a NUL or is longer
   than FUNCTION_NAME_MAX bytes (no symbol is: the lookup would cost far more than the fixed charge). Nothing stays open
   that was not open before. Refused at load like any Native.* builtin (agc_ffi_refusal). */
#define FUNCTION_NAME_MAX 4096
static agc_value builtin_native_function(agc_vm *vm, agc_value *args, uint32_t span) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  /* Both strings are read before the first copy: agc_as_string fails on bad bytecode, and a copy would leak. */
  const agc_string *library_text = agc_as_string(vm, args[0]);
  const agc_string *name_text = agc_as_string(vm, args[1]);
  bool found = false;
  if (name_text->bytes <= FUNCTION_NAME_MAX) {
    char *library = agc_cstr(library_text);
    char *name = agc_cstr(name_text);
    found = library && *library && name && *name && agc_ffi_placed(vm->rt, library, try_function, name, NULL, NULL, 0);
    free(library);
    free(name);
  }
  agc_charge(vm, FFI_CALL_COST);
  return agc_bool(found);
}

/* Keeps the failure CODE and MESSAGE of a callback whose value cannot go back to C, for the native call to raise once C
   has returned: nothing can jump out while C's frames are on the stack. */
static void site_fail(native_site *site, const char *code, const char *message) {
  site->failed = true;
  site->code = code;
  site->message = message;
}

/* The Agentica value of a callback's argument of TYPE: a C.String is copied, and NULL reads as "", as for a result. */
static agc_value callback_argument(agc_c_type type, const agc_c_value *v) {
  switch (type) {
    INT_CASES: return int_load(type, v);
    case AGC_C_DOUBLE: return agc_float(v->d);
    case AGC_C_FLOAT: return agc_float(v->f);
    case AGC_C_BOOL: return agc_bool(v->b);
    case AGC_C_STRING: {
      const char *s = v->s ? v->s : "";
      return text_value((const uint8_t *)s, strlen(s));
    }
    default: return agc_c_pointer_value(v->p);
  }
}

/* Writes V, the value of a callback's function, as its C result of TYPE. The checker gave the function the Agentica
   type, so only hand-made bytecode returns another tag (RUNTIME-INTERNAL); an integer outside fits_bits is
   RUNTIME-INTEGER-OVERFLOW, as for an argument, and a closed owned buffer RUNTIME-NATIVE-CLOSED. The tags are tested
   first, so no accessor fails here. */
static void callback_result(native_site *site, agc_c_type type, agc_value v, agc_c_value *out) {
  agc_vm *vm = site->vm;
  switch (type) {
    INT_CASES:
      if (!agc_is(v, AGC_T_INT)) break;
      if (!fits_bits(agc_as_int(vm, v), int_bits(type))) {
        site_fail(site, "RUNTIME-INTEGER-OVERFLOW", "a callback's result does not fit in the bits of its C type");
        return;
      }
      int_store(type, agc_as_int(vm, v), out);
      return;
    case AGC_C_DOUBLE:
      if (!agc_is(v, AGC_T_FLOAT)) break;
      out->d = agc_as_float(vm, v);
      return;
    case AGC_C_FLOAT:
      if (!agc_is(v, AGC_T_FLOAT)) break;
      out->f = (float)agc_as_float(vm, v);
      return;
    case AGC_C_BOOL:
      if (!agc_is(v, AGC_T_BOOL)) break;
      out->b = agc_as_bool(vm, v);
      return;
    case AGC_C_POINTER: {
      if (agc_is(v, AGC_T_C_POINTER)) {
        out->p = agc_as_c_pointer(vm, v);
        return;
      }
      if (!agc_is(v, AGC_T_C_RESOURCE) || !agc_as_c_resource(vm, v)->buffer) break;
      agc_c_resource *res = agc_as_c_resource(vm, v);
      if (root_of(res)->closed) {
        site_fail(site, "RUNTIME-NATIVE-CLOSED", "a callback returned an owned buffer that is closed");
        return;
      }
      // cchecker: ignore CC-GCC-ANALYZER-NULL-DEREFERENCE: res is the resource of a C resource value, never NULL
      out->p = res->pointer;
      return;
    }
    case AGC_C_VOID: return;
    default: break;
  }
  site_fail(site, "RUNTIME-INTERNAL", "invalid bytecode: a callback returned a value of another type");
}

/* What C runs when it calls a callback (agc_ffi_handler): the function runs in the task of the native call on this
   thread (native_site), and its value goes back to C. C gets zero when no call can run it (a thread of C's own, a free
   function, which gets a site with no `vm`, the compute pool, where it refuses), when no handle of the pair is open
   (callback_data.open: the program closed them all, and C kept the code, as a handler it calls later or a free
   function it runs) or when one of the call's callbacks has failed already. The code is never freed, so C may reach it
   at any time. With another handle of the pair open the function runs, which is harmless: it takes no captures and
   runs in the task that made the native call. A scheduler that holds rt->sync here (no native call does) could not
   run Agentica code, whose builtins take it as at the top of a turn, so C gets zero then. */
static void callback_entry(void *data, const agc_c_value *args, agc_c_value *result) {
  const callback_data *cb = data;
  native_site *site = current_site;
  if (!site) return;
  if (!site->vm) {
    site->refused = true;
    return;
  }
  agc_vm *vm = site->vm;
  bool locked = vm->rt->shared && vm->sync_depth != 0;
  if (site->failed || locked || !atomic_load(&cb->open)) return;
  site->ran = true;
  agc_value values[AGC_FFI_MAX_PARAMS];
  for (uint32_t k = 0; k < cb->count; k++) values[k] = callback_argument(cb->params[k], &args[k]);
  agc_value got;
  agc_outcome failed;
  bool ran = agc_task_run_nested(vm, cb->fn, values, cb->count, site->span, &got, &failed);
  if (!ran) {
    site->failed = true;
    site->kept = agc_alloc(sizeof *site->kept);
    *site->kept = failed;
    return;
  }
  callback_result(site, cb->result, got, result);
}

/* The C types that a callback takes and returns (compiler/syntax/parser.agc, CALLBACK_PARAM_CODES and
   CALLBACK_RESULT_CODES): the integers, C.Double, C.Float, C.Bool, C.Pointer, C.String as a parameter and Void as the
   result. */
static bool callback_type(agc_c_type type, bool result) {
  switch (type) {
    INT_CASES:
    case AGC_C_DOUBLE:
    case AGC_C_FLOAT:
    case AGC_C_BOOL:
    case AGC_C_POINTER: return true;
    case AGC_C_STRING: return !result;
    case AGC_C_VOID: return result;
    default: return false;
  }
}

/* The most callbacks (pairs of function and C types) a run makes: each keeps a closure of about 6 KB until the run
   ends. The front end's bytecode makes at most one for each callback function and type that the program names, so only
   hand-made bytecode, which can build the pairs from runtime signatures, reaches it. */
#define FFI_MAX_CALLBACKS 4096

/* The callback of the pair (function, C types) that the signature of Native.callback names, made now when the run has
   none: its closure and data stay for the run (callback_data). Under rt->sync, which also keeps the list from changing
   during the search. NULL with ERROR set when libffi refuses the closure or the run has FFI_MAX_CALLBACKS of them. */
static callback_data *callback_of(agc_vm *vm, const callback_data *want, char *error, size_t size) {
  agc_sync_assert(vm);
  size_t made = 0;
  for (callback_data *cb = vm->rt->ffi_callbacks; cb; cb = cb->next, made++) {
    if (cb->function == want->function && cb->result == want->result && cb->count == want->count &&
        memcmp(cb->params, want->params, want->count * sizeof(agc_c_type)) == 0)
      return cb;
  }
  if (made >= FFI_MAX_CALLBACKS) {
    snprintf(error, size, "too many callbacks in one run");
    return NULL;
  }
  callback_data *cb = agc_alloc(sizeof *cb);
  cb->fn = agc_escape(want->fn);
  cb->function = want->function;
  cb->result = want->result;
  cb->count = want->count;
  memcpy(cb->params, want->params, want->count * sizeof(agc_c_type));
  agc_ffi_closure *closure = agc_ffi_closure_new(cb->result, cb->params, cb->count, callback_entry, cb, error, size);
  if (!closure) return NULL;
  cb->code = agc_ffi_closure_code(closure);
  cb->next = vm->rt->ffi_callbacks;
  vm->rt->ffi_callbacks = cb;
  return cb;
}

/* Native.callback(signature, function): a callback of an extern block that runs FUNCTION, a resource that the calling
   task owns, whose pointer is the code that C calls. The signature is "CODES NAME" (compiler/lower/lower_native.agc),
   the result's code first. The front end checked that the function takes and returns the Agentica types of the codes,
   and that it is a named function with no captures; the VM checks the codes, the number of parameters and the missing
   captures, so hand-made bytecode cannot make the closure read past them or share one code between two values. The
   code is shared by every handle of the same function and C types (callback_of). A shared builtin: the resource joins
   the registry. */
static agc_value builtin_native_callback(agc_vm *vm, agc_value *args, uint32_t span) {
  if (vm->rt->no_files) agc_fail(vm, "RUNTIME-NATIVE-DENIED", "native calls are off in this run", span);
  const agc_string *text = agc_as_string(vm, args[0]);
  const agc_fn *fn = agc_as_fn(vm, args[1]);
  const char *at = text->data, *codes;
  size_t left = text->bytes, codes_len;
  if (!next_word(&at, &left, &codes, &codes_len) || codes_len > AGC_FFI_MAX_PARAMS + 1 || !identifier(at, left))
    bad_signature(vm, span);
  callback_data want = {0};
  bool out;
  if (!c_type_of(codes[0], true, &want.result, &out) || !callback_type(want.result, true)) bad_signature(vm, span);
  want.count = (uint32_t)codes_len - 1;
  for (uint32_t k = 0; k < want.count; k++)
    if (!c_type_of(codes[k + 1], false, &want.params[k], &out) || out || !callback_type(want.params[k], false))
      bad_signature(vm, span);
  const agc_program *p = vm->rt->program;
  if (!agc_fn_takes(p, fn, want.count) || fn->n != 0)
    agc_fail(vm, "RUNTIME-INTERNAL", "invalid bytecode: the function of a callback does not take its parameters", span);
  want.function = fn->function;
  want.fn = args[1];
  char *name = agc_alloc_atomic(left + 1);
  memcpy(name, at, left);
  name[left] = '\0';
  char error[256];
  callback_data *cb = callback_of(vm, &want, error, sizeof error);
  if (!cb) agc_fail_text(vm, "RUNTIME-NATIVE-CALLBACK", loader_text(error), span);
  atomic_fetch_add(&cb->open, 1);
  agc_c_resource *res = agc_alloc(sizeof *res);
  res->pointer = cb->code;
  res->callback = cb;
  res->name = name;
  own_resource(vm, res);
  agc_charge(vm, FFI_CALL_COST);
  return agc_c_resource_value(res);
}

const char *agc_ffi_refusal(const agc_program *program, bool deny, const char **message, uint32_t *span) {
  if (program->native_import == UINT32_MAX) return NULL;
  *span = program->native_function == UINT32_MAX ? 0 : program->functions[program->native_function].span;
  if (!agc_ffi_supported()) {
    *message = "this program uses native code (extern functions or Native.* builtins), which is not supported on this "
               "system yet";
    return "RUNTIME-NATIVE-UNSUPPORTED";
  }
  if (deny) {
    *message = "this program uses native code (extern functions or Native.* builtins), and --deny-native (or any "
               "--deny-* flag) refuses it";
    return "RUNTIME-NATIVE-DENIED";
  }
  return NULL;
}

const agc_builtin agc_ffi_builtins[] = {
  {AGC_NATIVE_CALL, 2, builtin_native_call, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, true},
  {"Native.close", 1, builtin_native_close, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.null", 0, builtin_native_null, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.null?", 1, builtin_native_null_p, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.closed?", 1, builtin_native_closed_p, AGC_NATIVE_NONE, AGC_COST_NONE, false, true, false, false},
  {"Native.pointer", 1, builtin_native_pointer, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.address", 1, builtin_native_address, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.offset", 2, builtin_native_offset, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_string", 2, builtin_get_string, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.get_string", 3, builtin_get_string_length, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.get_bytes.bytes", 3, builtin_get_bytes, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.memory_pointer", 1, builtin_memory_pointer, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.memory_pointer", 2, builtin_memory_pointer_block, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.from_string", 1, builtin_from_string, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.from_string", 2, builtin_from_string_block, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.free", 1, builtin_native_free, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.get_int8", 2, builtin_get_int8, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_int16", 2, builtin_get_int16, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_int32", 2, builtin_get_int32, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_int64", 2, builtin_get_int64, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_uint8", 2, builtin_get_uint8, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_uint16", 2, builtin_get_uint16, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_uint32", 2, builtin_get_uint32, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_float32", 2, builtin_get_float32, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_float64", 2, builtin_get_float64, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.get_pointer", 2, builtin_get_pointer, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_int8", 3, builtin_put_int8, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_int16", 3, builtin_put_int16, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_int32", 3, builtin_put_int32, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_int64", 3, builtin_put_int64, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_float32", 3, builtin_put_float32, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_float64", 3, builtin_put_float64, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_pointer", 3, builtin_put_pointer, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.put_string", 3, builtin_put_string, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.get_array_of_int32", 3, builtin_get_ints32, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.get_array_of_int64", 3, builtin_get_ints64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.get_array_of_float32", 3, builtin_get_floats32, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.get_array_of_float64", 3, builtin_get_floats64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.put_array_of_int32", 3, builtin_put_ints32, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.put_array_of_int64", 3, builtin_put_ints64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.put_array_of_float32", 3, builtin_put_floats32, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.put_array_of_float64", 3, builtin_put_floats64, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.put_bytes.bytes", 3, builtin_put_bytes, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, false},
  {"Native.size_of", 1, builtin_size_of, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.get_struct", 3, builtin_get_struct, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, false},
  {"Native.put_struct", 4, builtin_put_struct, AGC_NATIVE_NONE, AGC_COST_SIZE, true, false, false, false},
  {"Native.wait_readable", 2, builtin_wait_readable, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, true},
  {"Native.wait_writable", 2, builtin_wait_writable, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, true},
  {"Native.load", 1, builtin_native_load, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.function?", 2, builtin_native_function, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.callback", 2, builtin_native_callback, AGC_NATIVE_NONE, AGC_COST_NONE, true, false, false, false},
  {"Native.arena", 1, builtin_native_arena, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {"Native.load_declared", 1, builtin_native_load_declared, AGC_NATIVE_NONE, AGC_COST_NONE, false, false, false, false},
  {AGC_NATIVE_CALL_MAIN, 2, builtin_native_call, AGC_NATIVE_NONE, AGC_COST_SIZE, false, false, false, true},
};

const size_t agc_ffi_builtin_count = sizeof agc_ffi_builtins / sizeof agc_ffi_builtins[0];
