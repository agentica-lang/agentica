/* The contract between the VM and the C that compiler/aot writes for the functions marked @Native(pure): the types, what
   each side does (below, from "Saved points"), and the operators of the generated C.
   A library has one kernel for each function worth entering. A kernel runs one call of its function on the registers of
   the call's bytecode frame. It raises nothing, allocates nothing and calls the VM only through `more` and `find`: what
   it cannot do, the bytecode does, from the last saved point.
   The code of a library runs at any address: it has no relocation, no import and no writable data, so what it needs
   from outside is in the agc_aot_call. Only a compiler for Windows other than gcc, such as clang, gives one that is a
   usual DLL, with the C library in it or imported: it gets no -nostdlib (compiler/io/native_build.agc). */
#ifndef AGENTICA_AOT_H
#define AGENTICA_AOT_H

#include <float.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Saved points. A saved point is a place where the interpreter can go on: `pc` is the number of the next instruction to
   run and the frame holds every register that the bytecode has there. The numbers are those of the .agcb file: a run of
   steps is one STEP, and the loader fuses instructions in place, so a pc stays valid. There are three kinds:
     - pc 0, the call itself, with the arguments in the first registers;
     - a loop head: the STEP that a backward jump goes to, not charged yet, or pc 0 again after a tail call that comes
       back to the function, its own or one through other functions;
     - the instruction after a CALL_BUILTIN of Task.pass, with its Void result written.

   Loading. The VM takes a library only when `version` is AGC_AOT_VERSION, `value_size` is the size of agc_value, each of
   its `count` keys names a function of the program, by rising function index, and `code` is the hash of those functions
   (vm/aot_library.c). It calls nothing of a library before that (Windows runs the start of a DLL when it loads it), and
   then agentica_aot_fill with `count`, which writes its kernels only when it has that many. If a kernel then does not
   fit its function, that is a bug.
     - A key finds its function by the name that the user wrote, without the number of its module (`@N::`): `name` is
       its hash, h = h * 16777619 + byte for each byte from h = 0, in 32 bits. `skipped` is how many functions with that
       hash are between the function of the key before (or the start of the table) and this one. The VM cannot see the
       marks, and two functions may differ only in their types, which the bytecode does not have.
     - `code` is the SHA-256 of all that the kernels are made from, so an edit elsewhere in the program keeps the
       library: numbers as u32, low byte first, and texts as their size in bytes (u32) and those bytes. First the Agentica
       version and `count`. Then the functions of the keys in order, and after them those that they call, at any depth,
       each when its first call is met: params, registers, instructions, and for each instruction the opcode, `a` and
       what the last two operands (b + c * 65536) stand for:
         CONST                the tag of the constant and its word, low half first
         CALL, TAIL_CALL      the place of the callee in this list, from 1
         CALL_BUILTIN         the name of the builtin
         any other            the operands
       A function of the prelude has only 0xffffffff and its name.
       compiler/aot/fingerprint.agc writes the same.
     - It has the code as the file has it, before the loader fuses instructions. It has no source text and no line, so an
       edit of a comment keeps the library.
     - It does not know the translator but by the release. Between two releases, a change of the C that is written for the
       same program, in the emitter or in an operator below, needs a new AGC_AOT_VERSION, or a cache that has the C, this
       file, the compiler and its flags in the key of the library.
     - Nothing in a library says that a mark went away: the bytecode of a program is the same without one. So the cache
       key of a library must have its C, or a function that lost its mark would still be entered.
   No library is taken in a session (`rt->session`): agc_load_session loads a longer program over the running one.

   Entering. Only functions with the mark have a kernel here: in one without it that they call, a direct call must still
   give turns. At a frame of a kernel's function whose pc is one of `points`, the VM fills an agc_aot_call and calls
   `enter` with the registers of the frame. It enters none with the profile on (AGC_PROFILE_ON, also --coverage), which
   counts at each STEP. What must be true meanwhile:
     - No failure jumps over the kernel, which would leave its steps out of the budget. The kernel itself never fails and
       allocates nothing, so this is up to `more`: it returns false, and never calls agc_fail, agc_stop or step_slow. It
       may allocate and collect (a timer that it fires), but never fails by a jump.
     - The registers stay where they are: no collection moves them and nothing grows the register stack.
     - The lists and Bytes in the registers stay too. Only an evacuation moves one (vm/nursery.c), and none of a task runs
       inside its turn. A kernel makes none and gets none but in the frame, so each one that it uses is in the frame as the
       last saved point left it, where the collector finds it. After AGC_AOT_PASS they may have moved: the next entry
       reads the registers from the frame again, and a kernel keeps no other pointer across.
     - AGC_AOT_STACK is free on the C stack. A scheduler thread has 8 MiB or more (vm/sync.c). With one scheduler the turns
       run on the main thread, whose size the system sets (on Windows the link, mk/vm.mk), so the VM asks for it once and
       takes no library when it is too small (unlimited is enough); only in UI mode (run_beside_main in vm/launch.c) they
       have a thread of their own with 8 MiB or more. In a callback of native code (`callbacks` of the task
       is not 0) C frames of others are below, and the VM enters none.
   Then, by the result:
     AGC_AOT_RETURN   The function returned `result`. Give `left` back to the budget and return `result` from the frame
                      as RETURN does. The registers of the frame are stale.
     AGC_AOT_PASS     The function called Task.pass. Give `left` back, copy `pc` and `tail` to the frame and end the turn
                      as the builtin does. The next turn enters again at that pc.
     AGC_AOT_GIVE_UP  The bytecode goes on. Give `kept` back, not `left`, copy `pc` and `tail` to the frame, and run the
                      interpreter from there. It meets what stopped the kernel and reports it: an error with its place, no
                      steps left, and at the end of a turn a stop, a cancel or the crash of a linked task. The VM drops
                      the kernel of this function for the rest of the run, unless `more` ended the turn: the reason
                      would mostly come again, and each frame of a deep recursion would run the work under it once more.
                      So each function gives up once, and then runs as if the library had none.
   A kernel gives no turn to other tasks but at AGC_AOT_PASS, so the VM ends the turn after one that used it up.

   Steps. The VM takes steps from the budget of the run and gives them in `left`, up to AGC_AOT_WINDOW, and the kernel
   subtracts what each STEP counts. When they are used up it calls `more`: at a loop head, before a return and before a
   pass. So `left` is 0 or more in a result other than AGC_AOT_GIVE_UP, and the kernel spent exactly what the bytecode
   would have. At a saved point it copies `left` to `kept`. With more than one scheduler and a finite budget the VM
   fills `left` only up to AGC_TURN_STEPS, as steps that a kernel holds are missing to the others ("Quotas" in
   docs/vm/10-io-scheduler.md).

   Cost. A builtin that reads many bytes has a turn cost (AGC_AOT_COST_BYTES for a unit), which is no step: it only makes
   the turn end sooner. The kernel takes it from `left` too and adds it to `cost`, so it calls `more` as soon as steps and
   cost together used up a window. The VM gives the cost back to `left` there and after the kernel, and takes it from the
   turn, also that of a give-up, whose searches the bytecode does and charges again. `kept` is without it. So `left` may be too low by `cost` anywhere, and what is said of it above holds for both
   together. One call of such a builtin is not divided, as in the interpreter.

   Calls. Calls between compiled functions are C calls, with no frame, and `depth` limits how many nest. Functions that
   tail-call each other in a circle are one C function: such a call takes no depth, as in the bytecode. When a callee
   gives up, all give up, down to the kernel that the VM entered, and the bytecode does the call again from that kernel's
   saved point. The code is pure, so nothing happens twice that anyone can see but the time.

   How much is done again. Only the entered function saves, at its first loop head after a window ended, in a callee too.
   In a loop of that function it is at most a window and one turn of the loop with all that the turn calls. After its
   last loop head, or without one, it is everything since then or since the call, with no bound but the budget: a long
   callee after a short loop, a tail call to another function, a loop in another function of its circle, a recursion
   that is not a tail call. */

/* Any change of this file that a built library can see is a new version. The VM loads only its own. */
#define AGC_AOT_VERSION 5

/* The steps between two calls of `more`. */
#define AGC_AOT_WINDOW 100000

/* The bytes of one unit of turn cost, AGC_COST_BYTES of vm/value.h. */
#define AGC_AOT_COST_BYTES 64

/* The C calls that nest in one kernel, the most registers of a compiled function, and the C stack that a kernel may use
   with both (tests/test_aot.py): the most measured is 2.8 MiB on Windows, whose frames are larger, and 1.8 elsewhere,
   where more than 4 MiB would refuse the usual main thread of 8. */
#define AGC_AOT_DEPTH 512
#define AGC_AOT_REGISTERS 128
#ifdef _WIN32
#define AGC_AOT_STACK (6 << 20)
#else
#define AGC_AOT_STACK (4 << 20)
#endif

/* The bytes of a SHA-256. */
#define AGC_AOT_CODE 32

#if defined(_WIN32)
#define AGC_AOT_EXPORT __declspec(dllexport)
#else
#define AGC_AOT_EXPORT __attribute__((visibility("default")))
#endif

/* The members, names and types of agc_value (vm/value.h), in its order, so both name the same objects. The VM asserts
   the size, the offsets and the tags. */
typedef struct {
  uint32_t tag;
  union { bool b; int64_t i; double f; void *p; } as;
} agc_aot_value;

enum { AGC_AOT_VOID = 0, AGC_AOT_BOOL = 2, AGC_AOT_INT = 3, AGC_AOT_FLOAT = 4, AGC_AOT_LIST = 6, AGC_AOT_BYTES = 27 };

/* What a kernel reads of an agc_list (vm/list_impl.h) and of an agc_bytes (vm/value.h), which nothing writes once a
   program has them. The items of a list are 32 to a leaf: whole leaves below `root`, a trie with 32 children a node, and
   the last 1 to 32 in `tail`. With `kind` AGC_AOT_INT or AGC_AOT_FLOAT each item is 8 bytes without its tag, with 0 an
   agc_aot_value, and with any other (the 4-byte items of a List[Float32]) the kernel gives up. vm/list.c asserts the
   layout. */
typedef struct {
  size_t length;
  const void *root;
  uint32_t shift, kind;
  char tail[];
} agc_aot_list;

typedef struct {
  size_t length;
  uint8_t data[];
} agc_aot_bytes;

typedef enum { AGC_AOT_RETURN, AGC_AOT_PASS, AGC_AOT_GIVE_UP } agc_aot_status;

/* One entry into a kernel. The VM puts it first in a struct of its own, which `more` gets back.
   left    in: the steps given, 0 or more. out: those not used.
   kept    in: the same number. out: those not used at the last saved point.
   cost    in: 0. out: the turn cost that is in `left` and not given back yet.
   pc      in: the frame's. out: the last saved point.
   depth   the C calls that may nest: the least of AGC_AOT_DEPTH, the calls that --max-depth still allows above this
           frame, and (AGC_MAX_REGISTERS - base - AGC_AOT_REGISTERS) / AGC_AOT_REGISTERS with the frame's `base`, 0 when
           that is negative: each call may need AGC_AOT_REGISTERS more, and push_frame fails past AGC_MAX_REGISTERS.
   tail    in and out: the frame's `tail` flag, for the stack trace.
   due     false. The kernel's own: a window ended since the last saved point.
   result  out: the value of AGC_AOT_RETURN.
   more    asks for steps. The VM returns false when the run is over, a stop signal came, the task was cancelled, a
           task linked to it crashed, or the budget cannot bring `left` to 0 or more. Else it fills `left` up to a
           window, or as far as the budget goes, and adds the same number to `kept`. With several schedulers it
           first fires the timers that are due on this one and gives the task in its slot to the others: the timeout of
           a Task.map is one of them. When every scheduler is in a kernel nobody is left to run a task: only what `more`
           looks at then ends one, and Task.pass is the way out. Before all this it adds `cost` to `left` and sets it
           to 0.
   find    memchr of the C library. */
typedef struct agc_aot_call agc_aot_call;
struct agc_aot_call {
  int64_t left, kept, cost;
  uint32_t pc, depth;
  bool tail, due;
  agc_aot_value result;
  bool (*more)(agc_aot_call *call);
  void *(*find)(const void *bytes, int byte, size_t size);
};

/* A kernel. `function` is its index in the function table, which the VM writes. `points` are the pcs that `enter` takes,
   0 first and rising; any other pc is AGC_AOT_GIVE_UP with nothing changed. The kernel writes only registers of its
   function, only at a saved point. */
typedef struct {
  uint32_t function;
  const uint32_t *points;
  uint32_t point_count;
  agc_aot_status (*enter)(agc_aot_call *call, agc_aot_value *registers);
} agc_aot_function;

/* What says which function a kernel is of ("Loading"). */
typedef struct {
  uint32_t name, skipped;
} agc_aot_key;

/* What a library exports as `agentica_aot`. `version` and `value_size` are first in every version. */
typedef struct {
  uint32_t version, value_size, count;
  uint8_t code[AGC_AOT_CODE];
  agc_aot_key keys[];
} agc_aot_library;

/* What it exports as `agentica_aot_fill`: writes its kernels to TO, in the order of the keys, when it has COUNT of them.
   A table in the library would need relocations. */
typedef void agc_aot_fill(agc_aot_function *to, uint32_t count);

/* The rest is for the generated C. Each operator does what its opcode does in vm/interp.c, and is false where the
   opcode fails. Results must not depend on the compiler: no wider or contracted arithmetic, no fast math. */
#ifdef AGC_AOT_GENERATED

#ifndef __OPTIMIZE__
#error "compile with -O1 or more: without it a frame is some 40 KiB, too much for AGC_AOT_DEPTH calls"
#endif
#if FLT_EVAL_METHOD != 0 || defined(__FAST_MATH__)
#error "compile with IEEE double arithmetic"
#endif
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif !defined(__STRICT_ANSI__)
#error "compile with -std=c11, which turns off contracted arithmetic in gcc"
#endif

/* `build --exe`: the file must run on the oldest processor of its kind, and the flags do not undo every option of CC.
   With SSE3 come all later SSE and AVX. The M1 has the ARM extensions of the second list. */
#ifdef AGC_AOT_OLDEST
#if defined(__SSE3__) || defined(__POPCNT__) || defined(__LZCNT__) || defined(__BMI__) || defined(__BMI2__) || \
    defined(__TBM__) || defined(__MOVBE__) || defined(__CRC32__) || defined(__PCLMUL__) || defined(__GFNI__) || \
    defined(__APX_F__) || defined(__ARM_FEATURE_SVE) || defined(__ARM_FEATURE_SME) || defined(__ARM_FEATURE_BF16) || \
    defined(__ARM_FEATURE_MATMUL_INT8) || defined(__ARM_FEATURE_CSSC) || \
    defined(__ARM_FEATURE_MOPS)
#error "the compiler may use more than the oldest processor has"
#elif !defined(__APPLE__) && (defined(__ARM_FEATURE_CRC32) || defined(__ARM_FEATURE_CRYPTO) || \
    defined(__ARM_FEATURE_ATOMICS) || defined(__ARM_FEATURE_QRDMX) || defined(__ARM_FEATURE_DOTPROD) || \
    defined(__ARM_FEATURE_FP16_SCALAR_ARITHMETIC) || defined(__ARM_FEATURE_FP16_VECTOR_ARITHMETIC) || \
    defined(__ARM_FEATURE_COMPLEX) || defined(__ARM_FEATURE_JCVT) || defined(__ARM_FEATURE_RCPC) || \
    defined(__ARM_FEATURE_SHA3) || defined(__ARM_FEATURE_FRINT))
#error "the compiler may use more than the oldest processor has"
#endif
#endif

#define AGC_AOT_RARE(x) __builtin_expect(!!(x), 0)
#define AGC_AOT_OP static inline __attribute__((always_inline))

/* Without the C library (-ffreestanding -nostdlib): the functions that a compiler may call on its own. None may become a
   call of itself: the empty asm keeps a compiler from making its loop one, and a word at any address is read as an
   agc_aot_word, as __builtin_memcpy is a call of memcpy under strict alignment. */
#if !__STDC_HOSTED__
#define AGC_AOT_OWN __attribute__((used))
#define AGC_AOT_KEEP __asm__ volatile("" : : : "memory")
typedef uint64_t __attribute__((may_alias, aligned(1))) agc_aot_word;

AGC_AOT_OWN void *memset(void *to, int byte, size_t size) {
  char *at = (char *)to;
  uint64_t word = (uint8_t)byte * UINT64_C(0x0101010101010101);
  for (; size >= 16; size -= 16, at += 16) {
    ((agc_aot_word *)(void *)at)[0] = word;
    ((agc_aot_word *)(void *)at)[1] = word;
    AGC_AOT_KEEP;
  }
  for (; size; size--) { *at++ = (char)byte; AGC_AOT_KEEP; }
  return to;
}

/* Upwards, and each word is read before it is written, so memmove may use it when TO is below FROM. */
AGC_AOT_OWN void *memcpy(void *to, const void *from, size_t size) {
  char *at = (char *)to;
  const char *source = (const char *)from;
  for (; size >= 8; size -= 8, at += 8, source += 8) {
    *(agc_aot_word *)(void *)at = *(const agc_aot_word *)(const void *)source;
    AGC_AOT_KEEP;
  }
  for (; size; size--) { *at++ = *source++; AGC_AOT_KEEP; }
  return to;
}

AGC_AOT_OWN void *memmove(void *to, const void *from, size_t size) {
  if ((uintptr_t)to <= (uintptr_t)from) return memcpy(to, from, size);
  while (size--) { ((char *)to)[size] = ((const char *)from)[size]; AGC_AOT_KEEP; }
  return to;
}

AGC_AOT_OWN int memcmp(const void *a, const void *b, size_t size) {
  for (size_t at = 0; at < size; at++) {
    int order = ((const uint8_t *)a)[at] - ((const uint8_t *)b)[at];
    if (order) return order;
    AGC_AOT_KEEP;
  }
  return 0;
}

#ifdef __APPLE__
/* What clang calls for many zeros: the first on Apple ARM, the second on Intel. */
AGC_AOT_OWN void bzero(void *to, size_t size) { memset(to, 0, size); }
AGC_AOT_OWN void __bzero(void *to, size_t size) { memset(to, 0, size); }
#endif

#ifdef _WIN32
/* The start of a DLL, or the linker takes another function for it. */
int DllMainCRTStartup(void *library, unsigned long reason, void *reserved) {
  (void)library, (void)reason, (void)reserved;
  return 1;
}
#endif
#endif

/* Writes a row of the table. gcc for ARM copies a struct literal from data with relocations; the asm keeps a compiler
   from putting the pointers in such data in another way. */
AGC_AOT_OP void agc_aot_row(agc_aot_function *to, const uint32_t *points, uint32_t point_count,
                            agc_aot_status (*enter)(agc_aot_call *call, agc_aot_value *registers)) {
  __asm__("" : "+r"(points), "+r"(enter));
  to->points = points;
  to->point_count = point_count;
  to->enter = enter;
}

AGC_AOT_OP agc_aot_value agc_aot_void(void) { return (agc_aot_value){AGC_AOT_VOID, {.i = 0}}; }
AGC_AOT_OP agc_aot_value agc_aot_bool(bool b) { return (agc_aot_value){AGC_AOT_BOOL, {.i = b}}; }
AGC_AOT_OP agc_aot_value agc_aot_int(int64_t i) { return (agc_aot_value){AGC_AOT_INT, {.i = i}}; }
AGC_AOT_OP agc_aot_value agc_aot_float(double f) { return (agc_aot_value){AGC_AOT_FLOAT, {.f = f}}; }
/* The Float with these bits. */
AGC_AOT_OP agc_aot_value agc_aot_float_bits(uint64_t bits) {
  union { uint64_t bits; double f; } image = {bits};
  return agc_aot_float(image.f);
}

/* Hides from clang what it knows of a value that a loop starts with, or it may follow the loop for minutes. */
AGC_AOT_OP void agc_aot_hide(agc_aot_value *value) {
#if defined(__clang__)
  __asm__("" : "+r"(value->as.i));
#else
  (void)value;
#endif
}

AGC_AOT_OP bool agc_aot_are(agc_aot_value a, agc_aot_value b, uint32_t tag) { return a.tag == tag && b.tag == tag; }

#define AGC_AOT_CHECKED(name, builtin)                                                  \
  AGC_AOT_OP bool name(agc_aot_value *to, agc_aot_value a, agc_aot_value b) {           \
    int64_t x;                                                                          \
    if (AGC_AOT_RARE(!agc_aot_are(a, b, AGC_AOT_INT) || builtin(a.as.i, b.as.i, &x))) return false; \
    *to = agc_aot_int(x);                                                               \
    return true;                                                                        \
  }
AGC_AOT_CHECKED(agc_aot_add_i, __builtin_add_overflow)
AGC_AOT_CHECKED(agc_aot_sub_i, __builtin_sub_overflow)
AGC_AOT_CHECKED(agc_aot_mul_i, __builtin_mul_overflow)

#define AGC_AOT_BINARY(name, type, member, make, expression)                  \
  AGC_AOT_OP bool name(agc_aot_value *to, agc_aot_value a, agc_aot_value b) { \
    if (AGC_AOT_RARE(!agc_aot_are(a, b, type))) return false;                 \
    *to = make(a.as.member expression b.as.member);                           \
    return true;                                                              \
  }
AGC_AOT_BINARY(agc_aot_lt_i, AGC_AOT_INT, i, agc_aot_bool, <)
AGC_AOT_BINARY(agc_aot_le_i, AGC_AOT_INT, i, agc_aot_bool, <=)
AGC_AOT_BINARY(agc_aot_add_f, AGC_AOT_FLOAT, f, agc_aot_float, +)
AGC_AOT_BINARY(agc_aot_sub_f, AGC_AOT_FLOAT, f, agc_aot_float, -)
AGC_AOT_BINARY(agc_aot_mul_f, AGC_AOT_FLOAT, f, agc_aot_float, *)
AGC_AOT_BINARY(agc_aot_lt_f, AGC_AOT_FLOAT, f, agc_aot_bool, <)
AGC_AOT_BINARY(agc_aot_le_f, AGC_AOT_FLOAT, f, agc_aot_bool, <=)

AGC_AOT_OP bool agc_aot_div_i(agc_aot_value *to, agc_aot_value a, agc_aot_value b) {
  if (AGC_AOT_RARE(!agc_aot_are(a, b, AGC_AOT_INT) || b.as.i == 0 || (a.as.i == INT64_MIN && b.as.i == -1))) return false;
  *to = agc_aot_int(a.as.i / b.as.i);
  return true;
}

AGC_AOT_OP bool agc_aot_mod_i(agc_aot_value *to, agc_aot_value a, agc_aot_value b) {
  if (AGC_AOT_RARE(!agc_aot_are(a, b, AGC_AOT_INT) || b.as.i == 0)) return false;
  *to = agc_aot_int(b.as.i == -1 ? 0 : a.as.i % b.as.i);
  return true;
}

AGC_AOT_OP bool agc_aot_neg_i(agc_aot_value *to, agc_aot_value a) {
  if (AGC_AOT_RARE(a.tag != AGC_AOT_INT || a.as.i == INT64_MIN)) return false;
  *to = agc_aot_int(-a.as.i);
  return true;
}

AGC_AOT_OP bool agc_aot_div_f(agc_aot_value *to, agc_aot_value a, agc_aot_value b) {
  if (AGC_AOT_RARE(!agc_aot_are(a, b, AGC_AOT_FLOAT) || b.as.f == 0)) return false;
  *to = agc_aot_float(a.as.f / b.as.f);
  return true;
}

AGC_AOT_OP bool agc_aot_neg_f(agc_aot_value *to, agc_aot_value a) {
  if (AGC_AOT_RARE(a.tag != AGC_AOT_FLOAT)) return false;
  *to = agc_aot_float(-a.as.f);
  return true;
}

AGC_AOT_OP bool agc_aot_to_f(agc_aot_value *to, agc_aot_value a) {
  if (AGC_AOT_RARE(a.tag != AGC_AOT_INT)) return false;
  *to = agc_aot_float((double)a.as.i);
  return true;
}

AGC_AOT_OP bool agc_aot_not(agc_aot_value *to, agc_aot_value a) {
  if (AGC_AOT_RARE(a.tag != AGC_AOT_BOOL)) return false;
  *to = agc_aot_bool(!a.as.b);
  return true;
}

AGC_AOT_OP bool agc_aot_eq(agc_aot_value *to, agc_aot_value a, agc_aot_value b) {
  if (agc_aot_are(a, b, AGC_AOT_INT)) *to = agc_aot_bool(a.as.i == b.as.i);
  else if (agc_aot_are(a, b, AGC_AOT_FLOAT)) *to = agc_aot_bool(a.as.f == b.as.f);
  else if (agc_aot_are(a, b, AGC_AOT_BOOL)) *to = agc_aot_bool(a.as.b == b.as.b);
  else return false;
  return true;
}

AGC_AOT_OP bool agc_aot_ne(agc_aot_value *to, agc_aot_value a, agc_aot_value b) {
  return agc_aot_eq(to, a, b) && agc_aot_not(to, *to);
}

/* Whether a value is a literal pattern of a `case`: 0.0 is not -0.0. A literal is never a NaN. */
AGC_AOT_OP bool agc_aot_same(agc_aot_value *to, agc_aot_value a, agc_aot_value b) {
  if (!agc_aot_are(a, b, AGC_AOT_FLOAT)) return agc_aot_eq(to, a, b);
  *to = agc_aot_bool(a.as.f == b.as.f && !__builtin_signbit(a.as.f) == !__builtin_signbit(b.as.f));
  return true;
}

AGC_AOT_OP bool agc_aot_list_size(agc_aot_value *to, agc_aot_value list) {
  if (AGC_AOT_RARE(list.tag != AGC_AOT_LIST)) return false;
  *to = agc_aot_int((int64_t)((const agc_aot_list *)list.as.p)->length);
  return true;
}

/* A negative index is more than any length once it is unsigned. An item that is no number is for the interpreter: only
   bytecode made by hand has one here. */
AGC_AOT_OP bool agc_aot_list_get(agc_aot_value *to, agc_aot_value list, agc_aot_value index) {
  if (AGC_AOT_RARE(list.tag != AGC_AOT_LIST || index.tag != AGC_AOT_INT)) return false;
  const agc_aot_list *l = (const agc_aot_list *)list.as.p;
  uint64_t at = (uint64_t)index.as.i;
  if (AGC_AOT_RARE(at >= l->length)) return false;
  const char *items = l->tail;
  if (at < ((l->length - 1) & ~(size_t)31)) {
    items = (const char *)l->root;
    for (uint32_t shift = l->shift; shift; shift -= 5) items = ((const char *const *)(const void *)items)[(at >> shift) & 31];
  }
  if (AGC_AOT_RARE(l->kind == 0)) {
    agc_aot_value item;
    __builtin_memcpy(&item, items + (at & 31) * sizeof item, sizeof item);
    if (item.tag != AGC_AOT_INT && item.tag != AGC_AOT_FLOAT) return false;
    *to = item;
    return true;
  }
  uint64_t word;
  if (AGC_AOT_RARE(l->kind != AGC_AOT_INT && l->kind != AGC_AOT_FLOAT)) return false;
  __builtin_memcpy(&word, items + (at & 31) * sizeof word, sizeof word);
  *to = l->kind == AGC_AOT_INT ? agc_aot_int((int64_t)word) : agc_aot_float_bits(word);
  return true;
}

AGC_AOT_OP bool agc_aot_bytes_length(agc_aot_value *to, agc_aot_value bytes) {
  if (AGC_AOT_RARE(bytes.tag != AGC_AOT_BYTES)) return false;
  *to = agc_aot_int((int64_t)((const agc_aot_bytes *)bytes.as.p)->length);
  return true;
}

AGC_AOT_OP bool agc_aot_bytes_at(agc_aot_value *to, agc_aot_value bytes, agc_aot_value index) {
  if (AGC_AOT_RARE(bytes.tag != AGC_AOT_BYTES || index.tag != AGC_AOT_INT)) return false;
  const agc_aot_bytes *b = (const agc_aot_bytes *)bytes.as.p;
  if (AGC_AOT_RARE((uint64_t)index.as.i >= b->length)) return false;
  *to = agc_aot_int(b->data[index.as.i]);
  return true;
}

/* Takes the cost from call->left too: a give-up leaves that one as it is, and the VM adds `cost` to it. */
AGC_AOT_OP void agc_aot_charge(agc_aot_call *call, int64_t *left, uint64_t bytes) {
  int64_t units = (int64_t)(bytes / AGC_AOT_COST_BYTES);
  *left -= units;
  call->left -= units;
  call->cost += units;
}

/* The place of BYTE at or after FROM, and in COUNT the bytes read; false also when there is none. A `from` still negative
   after the length is added is more than any length once it is unsigned. This one and agc_aot_parse are C functions of
   their own, as hundreds of copies in one kernel keep a C compiler busy for long. */
__attribute__((unused, noinline)) static bool agc_aot_search(const agc_aot_call *call, const agc_aot_bytes *b,
                                                             int64_t byte, int64_t from, int64_t *place,
                                                             uint64_t *count) {
  uint64_t start = (uint64_t)from + (from < 0 ? b->length : 0);
  if ((uint64_t)byte > 255 || start > b->length) return false;
  const uint8_t *found = (const uint8_t *)call->find(b->data + start, (int)byte, b->length - start);
  if (!found) return false;
  *place = found - b->data;
  *count = (uint64_t)*place - start + 1;
  return true;
}

/* Bytes.index and its unwrap!. */
AGC_AOT_OP bool agc_aot_bytes_index(agc_aot_value *to, agc_aot_value bytes, agc_aot_value byte, agc_aot_value from,
                                    agc_aot_call *call, int64_t *left) {
  if (AGC_AOT_RARE(bytes.tag != AGC_AOT_BYTES || !agc_aot_are(byte, from, AGC_AOT_INT))) return false;
  int64_t place;
  uint64_t count;
  const agc_aot_bytes *b = (const agc_aot_bytes *)bytes.as.p;
  if (AGC_AOT_RARE(!agc_aot_search(call, b, byte.as.i, from.as.i, &place, &count))) return false;
  agc_aot_charge(call, left, count);
  *to = agc_aot_int(place);
  return true;
}

/* agc_parse_int of vm/strings.c, false for no Int and for one outside the range. It counts below 0, where the least Int
   fits too. */
__attribute__((unused, noinline)) static bool agc_aot_parse(const uint8_t *text, uint64_t count, int64_t *number) {
  uint64_t at = count && (text[0] == '+' || text[0] == '-');
  int64_t n = 0;
  if (at == count) return false;
  for (; at < count; at++) {
    uint32_t digit = (uint32_t)text[at] - '0';
    if (digit > 9 || __builtin_mul_overflow(n, 10, &n) || __builtin_sub_overflow(n, (int64_t)digit, &n)) return false;
  }
  if (text[0] != '-' && __builtin_sub_overflow((int64_t)0, n, &n)) return false;
  *number = n;
  return true;
}

/* Bytes.to_i and its unwrap!. */
AGC_AOT_OP bool agc_aot_bytes_to_i(agc_aot_value *to, agc_aot_value bytes, agc_aot_value start, agc_aot_value length,
                                   agc_aot_call *call, int64_t *left) {
  if (AGC_AOT_RARE(bytes.tag != AGC_AOT_BYTES || !agc_aot_are(start, length, AGC_AOT_INT))) return false;
  const agc_aot_bytes *b = (const agc_aot_bytes *)bytes.as.p;
  uint64_t from = (uint64_t)start.as.i, count = (uint64_t)length.as.i;
  if (AGC_AOT_RARE(from > b->length || count > b->length - from)) return false;
  int64_t number;
  if (AGC_AOT_RARE(!agc_aot_parse(b->data + from, count, &number))) return false;
  agc_aot_charge(call, left, count);
  *to = agc_aot_int(number);
  return true;
}

/* Brings LEFT back to 0 or more. */
AGC_AOT_OP bool agc_aot_more(agc_aot_call *call, int64_t *left) {
  if (*left > 0) return true;
  call->left = *left;
  call->due = true;
  if (!call->more(call)) return false;
  *left = call->left;
  return true;
}

/* Makes PC the last saved point, after the registers were written. */
AGC_AOT_OP void agc_aot_save(agc_aot_call *call, uint32_t pc, int64_t left, bool tail) {
  call->pc = pc;
  call->kept = left + call->cost;
  call->tail = tail;
  call->due = false;
}

#endif
#endif
