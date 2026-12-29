/*
 * The machine code of the JIT (docs/vm/05-values-execution-builtins.md §6.4), for Linux on x86-64 and arm64, with
 * AsmJit. The one C++ file of the VM: no exceptions, no RTTI and no C++ library, behind asmjit_emit.h.
 *
 * `Generator` decides what the code does, and writes it with the operations of `Machine`, which has the instructions of
 * the architecture, one struct for each. Every function is one function of AsmJit's Compiler, which allocates the
 * registers. What that decides:
 * - The code of a function is an ordinary C function, `exit code(vm, R, K, at)`, called for the frame on top. `at` is
 *   the pc to start at, with the depth of native calls in its high half. The Compiler owns the prologue, so there are
 *   no entries at fixed offsets: a start at another pc than 0 goes through a table of entry stubs, and only the pcs
 *   where an exit comes back have one. Any other pc answers INTERPRET, and the interpreter runs that one instruction.
 * - A native CALL is an invoke, and a RETURN to it gives RETURNED and the tag in the low half of the result and the
 *   payload in a second result.
 * - The Compiler cannot jump from one function into another. A TAIL_CALL of another function replaces the frame and
 *   returns TAILED with the code to run in the second result, to a loop at the call (or in run_compiled), so the C
 *   stack does not grow, but each one costs a return and an indirect call where a jump would do.
 * - Known numbers live in virtual registers and are written to the frame at an exit or where C reads them (`dirty`).
 *   Pointers stay in the frame, which the collector scans. The frames move only when the register file grows, which
 *   compiled code leaves to the interpreter.
 * - Exits and slow paths go to the end of the function, written at once with a second cursor, so each is made from the
 *   state of its moment. Scratch registers are few and used again: the allocator's sets grow with their number.
 */
#include "asmjit_emit.h"

#if defined(__aarch64__)
#include <asmjit/a64.h>
#else
#include <asmjit/x86.h>
#endif
#include <stdlib.h>
#include <string.h>

using namespace asmjit;
#if defined(__aarch64__)
namespace cpu = asmjit::a64;
#else
namespace cpu = asmjit::x86;
#endif
using cpu::CondCode;
using cpu::Gp;
using cpu::Mem;
using cpu::Vec;

namespace {

struct Failed : ErrorHandler {
  Error first = Error::kOk;
  void handle_error(Error error, const char *, BaseEmitter *) override {
    if (first == Error::kOk) first = error;
  }
  static void operator delete(void *) {} /* never on the heap; the C++ library would have it */
};

/* The tracked registers that are in a machine register (`held`), that are a known constant (`fixed`), and those whose
   frame does not have the value yet (`dirty`). `loose` is the register whose tag and payload, the same as in the frame,
   are in dtag and dpay, or NONE. `known`: the tags that the code here made or checked, the proof of what
   asmjit_lower.c claims (agree, settle). */
struct State {
  uint64_t held = 0, fixed = 0, dirty = 0;
  uint32_t loose = UINT32_MAX;
  uint8_t tags[AGC_ASM_TRACKED], known[AGC_ASM_TRACKED];
  State() { memset(known, ASM_T_UNKNOWN, sizeof known); }
};
constexpr uint32_t NONE = UINT32_MAX;

/* The most bytes of AsmJit's nodes for one function, whose compile then takes about 350 MB at its peak. Every exit
   writes all the numbers that the frame does not have, so with 64 of them an instruction makes 15 KB of nodes; an
   ordinary one makes 2 to 5 KB. A function that needs more stays interpreted. */
constexpr size_t MOST_NODES = size_t(128) << 20;
/* The most blocks that AsmJit may have to go through, one at a time, for the dominators of the joins, which takes time
   with the square of the size of code made for it: this much takes one to two seconds. For each jump into a join
   (`leave` is one) it climbs no more than `height()` from the jump, and as much from another jump. The jumps since the
   last label are on one way up, which it climbs once, so they count only when another label comes. */
constexpr uint64_t MOST_JOINS = 300000000;

constexpr uint64_t exit_word(uint32_t status, uint32_t pc) { return (uint64_t(pc) << 32) | status; }

/* The operations that the generator writes its code with. Nothing here knows of State. What the generator counts on, for
   any architecture:
   - An operand is a machine register, a place in memory or a constant, and an operation takes every constant of its
     parameter's type. `fits` only says which ones the generator leaves as constants (Generator::word); the others it
     keeps in registers.
   - A compare, `sub`, `subtract` and what answers a condition set the flags for the jump_if, set_bool or jump_when that
     comes directly after it. Any other operation may change them.
   - R is the result. It may be X. It is Y only when X is too, since X may go to R first; in the MUL of `compute` it is
     neither.
   - An operation of 32 bits clears the upper half of R. compare32, compare8, jump_zero32 and jump_not_zero32 read the
     lower bits alone, whatever is above them.
   - s0 to s3, v0 and v1 are scratch, and an operation says which ones it takes.
   - With SHORT_JUMPS a function may be too long for its jumps, which AsmJit then reports (kInvalidDisplacement): it is
     written once more with `far` set, where every jump reaches any place. */
#if !defined(__aarch64__)
struct Machine {
  static constexpr bool SHORT_JUMPS = false;
  static constexpr CondCode Equal = CondCode::kE, Unequal = CondCode::kNE, Less = CondCode::kL, LessEqual = CondCode::kLE,
                            Below = CondCode::kB, BelowEqual = CondCode::kBE, Above = CondCode::kA,
                            AboveEqual = CondCode::kAE;
  static constexpr uint32_t SECOND = Gp::kIdDx; /* the register of a second result */
  x86::Compiler cc;
  Gp s0, s1, s2, s3;
  Vec v0, v1;
  bool far = false;

  void make_scratch() {
    for (Gp *r : {&s0, &s1, &s2, &s3}) *r = cc.new_gp64();
    v0 = new_real();
    v1 = new_real();
  }
  Vec new_real() { return cc.new_xmm_sd(); }

  static Mem place(const Gp &base, int32_t offset) { return x86::ptr(base, offset); }
  static Mem item_of(const Gp &base, const Gp &index, uint32_t shift, int32_t offset) {
    return x86::ptr(base, index, shift, offset);
  }
  static Operand sized(const Operand &x, uint32_t size) {
    if (!x.is_mem()) return x;
    Mem m = x.as<Mem>();
    m.set_size(size);
    return m;
  }
  static bool fits(int64_t value) { return value == int32_t(value); }

  /* Moves. */

  void set(const Gp &r, uint64_t value) { cc.mov(r, Imm(int64_t(value))); }
  void set32(const Gp &r, uint32_t value) { cc.mov(r.r32(), Imm(value)); }
  void clear(const Gp &r) { cc.xor_(r.r32(), r.r32()); }
  void move(const Gp &r, const Operand &x) { cc.emit(x86::Inst::kIdMov, r, sized(x, 8)); }
  void move32(const Gp &r, const Gp &x) { cc.mov(r.r32(), x.r32()); }
  void address_of(const Gp &r, const Mem &at) { cc.lea(r, at); }
  void load(const Gp &r, const Mem &from) { cc.mov(r, from); }
  void load32(const Gp &r, const Mem &from) { cc.mov(r.r32(), from); }
  void load8(const Gp &r, const Mem &from) { cc.emit(x86::Inst::kIdMovzx, r.r32(), sized(from, 1)); }
  /* What another thread wrote before it stored R's value at [FROM] is seen after this by loads. That is not enough to
     run code that it wrote: a processor whose instruction fetch is not coherent must synchronize that too. */
  void load_acquire(const Gp &r, const Gp &from) { cc.mov(r, x86::ptr(from)); }
  void store(const Mem &to, const Gp &x) { cc.mov(to, x); }
  void store32(const Mem &to, const Gp &x) { cc.mov(to, x.r32()); }
  /* Takes s3 for a VALUE that does not fit. */
  void store(const Mem &to, uint64_t value) {
    if (fits(int64_t(value))) {
      cc.emit(x86::Inst::kIdMov, sized(to, 8), Imm(int64_t(value)));
      return;
    }
    set(s3, value);
    store(to, s3);
  }
  void store32(const Mem &to, uint32_t value) { cc.emit(x86::Inst::kIdMov, sized(to, 4), Imm(value)); }
  void store8(const Mem &to, uint8_t value) { cc.emit(x86::Inst::kIdMov, sized(to, 1), Imm(value)); }

  /* Jumps. */

  void jump(const Label &to) { cc.jmp(to); }
  void jump_if(CondCode when, const Label &to) { cc.j(when, to); }
  void jump_zero(const Gp &x, const Label &to) {
    cc.test(x, x);
    cc.jz(to);
  }
  void jump_zero32(const Gp &x, const Label &to) { jump_zero(x.r32(), to); }
  void jump_not_zero32(const Gp &x, const Label &to) {
    cc.test(x.r32(), x.r32());
    cc.jnz(to);
  }
  /* What makes the code that load_acquire found fit to run, before the call. */
  void synchronize_fetch() {}
  /* To one of PLACES, whose distance from TABLE is there, 4 bytes each, for the low half of INDEX. Takes s0 and s1.
     Answers whether TABLE must come right here, close to the jump, or after the function. */
  bool jump_by_table(const Label &table, const Gp &index, JumpAnnotation *places) {
    cc.lea(s0, x86::ptr(table));
    cc.mov(s1.r32(), index.r32());
    cc.movsxd(s1, x86::dword_ptr(s0, s1, 2));
    cc.add(s1, s0);
    cc.jmp(s1, places);
    return false;
  }

  /* Integers. */

  /* Takes s0 when X is a constant, or both are in memory. */
  void compare(Operand x, const Operand &y) {
    if (x.is_imm() || (x.is_mem() && y.is_mem())) {
      move(s0, x);
      x = s0;
    }
    cc.emit(x86::Inst::kIdCmp, sized(x, 8), sized(y, 8));
  }
  /* Takes s0 when X is a constant. */
  void compare_zero(const Operand &x) {
    if (x.is_mem()) {
      compare(x, Imm(0));
      return;
    }
    if (x.is_imm()) move(s0, x);
    Gp r = x.is_imm() ? s0 : x.as<Gp>();
    cc.test(r, r);
  }
  void compare32(const Mem &x, uint32_t y) { cc.emit(x86::Inst::kIdCmp, sized(x, 4), Imm(y)); }
  void compare32(const Gp &x, uint32_t y) { cc.cmp(x.r32(), Imm(y)); }
  void compare32(const Gp &x, const Mem &y) { cc.cmp(x.r32(), y); }
  void compare8(const Mem &x, uint8_t y) { cc.emit(x86::Inst::kIdCmp, sized(x, 1), Imm(y)); }
  void compare8(const Gp &x, uint8_t y) { cc.cmp(x.r8(), Imm(y)); }

  void apply(InstId id, const Gp &r, const Gp &x, const Operand &y) {
    if (r.id() != x.id()) cc.mov(r, x);
    cc.emit(id, r, sized(y, 8));
  }
  /* R = X + Y and X - Y; after `sub`, jump_if asks about X and Y. */
  void add(const Gp &r, const Gp &x, const Operand &y) { apply(x86::Inst::kIdAdd, r, x, y); }
  void sub(const Gp &r, const Gp &x, const Operand &y) { apply(x86::Inst::kIdSub, r, x, y); }
  void or_(const Gp &r, const Gp &x, const Operand &y) { apply(x86::Inst::kIdOr, r, x, y); }
  void and_(const Gp &r, uint64_t mask) { cc.and_(r, Imm(int64_t(mask))); }
  void decrement(const Gp &r) { cc.dec(r); }
  void lsl(const Gp &r, const Gp &x, uint32_t by) { apply(x86::Inst::kIdShl, r, x, Imm(by)); }
  void lsr(const Gp &r, const Gp &x, uint32_t by) { apply(x86::Inst::kIdShr, r, x, Imm(by)); }
  void asr(const Gp &r, const Gp &x, uint32_t by) { apply(x86::Inst::kIdSar, r, x, Imm(by)); }
  void lsl32(const Gp &r, const Gp &x, uint32_t by) { apply(x86::Inst::kIdShl, r.r32(), x.r32(), Imm(by)); }
  void lsr32(const Gp &r, const Gp &x, uint32_t by) { apply(x86::Inst::kIdShr, r.r32(), x.r32(), Imm(by)); }
  void add32(const Gp &r, uint32_t y) { cc.add(r.r32(), Imm(y)); }
  void sub32(const Gp &r, uint32_t y) { cc.sub(r.r32(), Imm(y)); }
  void or32(const Gp &r, uint32_t y) { cc.or_(r.r32(), Imm(y)); }
  void increment32(const Mem &at) { cc.emit(x86::Inst::kIdInc, sized(at, 4)); }
  void decrement32(const Mem &at) { cc.emit(x86::Inst::kIdDec, sized(at, 4)); }
  /* The 8 bytes at AT less BY, and jump_if asks about the two; add_back undoes it. */
  void subtract(const Mem &at, uint32_t by) { cc.emit(x86::Inst::kIdSub, sized(at, 8), Imm(by)); }
  void add_back(const Mem &at, uint32_t by) { cc.emit(x86::Inst::kIdAdd, sized(at, 8), Imm(by)); }

  /* R = X OP Y for ADD, SUB and MUL, or -X. X and Y may both be constants. Answers the condition of an overflow; R has
     the wrapped result then. */
  CondCode compute(agc_asm_op op, const Gp &r, const Operand &x, const Operand &y) {
    if (op == ASM_MUL && y.is_imm() && !x.is_imm()) {
      cc.emit(x86::Inst::kIdImul, r, sized(x, 8), y);
      return CondCode::kO;
    }
    if (!x.is_gp() || x.id() != r.id()) move(r, x);
    cc.emit(op == ASM_ADD ? x86::Inst::kIdAdd : op == ASM_SUB ? x86::Inst::kIdSub : x86::Inst::kIdImul, r, sized(y, 8));
    return CondCode::kO;
  }
  CondCode negate(const Gp &r, const Operand &x) {
    if (!x.is_gp() || x.id() != r.id()) move(r, x);
    cc.neg(r);
    return CondCode::kO;
  }
  /* R = R / Y or its rest, for a Y that is not 0 or -1. Takes s1. */
  void divide(const Gp &r, const Gp &y, bool rest) {
    cc.cqo(s1, r);
    cc.idiv(s1, r, y);
    if (rest) cc.mov(r, s1);
  }

  /* Floats. */

  void set_real(const Vec &r, uint64_t bits) {
    if (bits) cc.movsd(r, cc.new_uint64_const(ConstPoolScope::kLocal, bits));
    else cc.xorps(r, r);
  }
  void move_real(const Vec &r, const Vec &x) { cc.movaps(r, x); }
  /* R = the Float whose bits are in X, a general register or a place. */
  void load_real(const Vec &r, const Operand &x) {
    if (x.is_gp()) cc.movq(r, x.as<Gp>());
    else cc.movsd(r, x.as<Mem>());
  }
  void store_real(const Mem &to, const Vec &x) { cc.movsd(to, x); }
  /* R = the 8 bytes of X, whatever they are. */
  void load_bits(const Gp &r, const Operand &x) {
    if (x.is_vec()) cc.movq(r, x.as<Vec>());
    else move(r, x);
  }
  void flip_sign(const Gp &r) { cc.btc(r, 63); }
  /* R = X OP Y, for FADD to FDIV. */
  void compute_real(agc_asm_op op, const Vec &r, const Vec &x, const Operand &y) {
    static constexpr InstId ids[] = {x86::Inst::kIdAddsd, x86::Inst::kIdSubsd, x86::Inst::kIdMulsd, x86::Inst::kIdDivsd};
    if (x.id() != r.id()) cc.movaps(r, x);
    cc.emit(ids[op - ASM_FADD], r, sized(y, 8));
  }
  /* Takes s0 when X is a constant. */
  void real_from_int(const Vec &r, Operand x) {
    if (x.is_imm()) {
      move(s0, x);
      x = s0;
    }
    cc.xorps(r, r);
    cc.emit(x86::Inst::kIdCvtsi2sd, r, sized(x, 8));
  }
  /* To ZERO when X is 0.0 or -0.0, and not for a NaN. FINE is a new label, for this alone. Takes v0. */
  void jump_real_zero(const Vec &x, const Label &zero, const Label &fine) {
    cc.xorps(v0, v0);
    cc.ucomisd(x, v0);
    cc.jne(fine);
    cc.jnp(zero);
    cc.bind(fine);
  }

  /* The condition of a compare. With `parity` a NaN, which sets the parity flag, makes E false and NE true. */
  struct Compared {
    CondCode yes;
    bool parity = false;
  };
  /* compare_real takes the operands of OP the other way round: x < y is asked as y > x, since a NaN sets the carry. */
  static bool swaps(agc_asm_op op) { return op == ASM_FLT || op == ASM_FLE; }
  Compared compare_real(agc_asm_op op, const Vec &x, const Operand &y) {
    cc.emit(x86::Inst::kIdUcomisd, x, sized(y, 8));
    if (swaps(op)) return {op == ASM_FLT ? CondCode::kA : CondCode::kAE};
    return {op == ASM_EQ ? CondCode::kE : CondCode::kNE, true};
  }
  /* R = 1 or 0. Takes s1. */
  void set_bool(const Gp &r, Compared by) {
    cc.set(by.yes, r.r8());
    if (by.parity) {
      bool equal = by.yes == CondCode::kE;
      cc.set(equal ? CondCode::kNP : CondCode::kP, s1.r8());
      cc.emit(equal ? x86::Inst::kIdAnd : x86::Inst::kIdOr, r.r8(), s1.r8());
    }
    cc.movzx(r.r32(), r.r8());
  }
  /* To TO when the answer is WHEN. */
  void jump_when(Compared by, bool when, const Label &to) {
    if (!by.parity) cc.j(when ? by.yes : x86::negate_cond(by.yes), to);
    else if ((by.yes == CondCode::kE) != when) {
      cc.jne(to);
      cc.jp(to);
    } else {
      Label no = cc.new_label();
      cc.jp(no);
      cc.je(to);
      cc.bind(no);
    }
  }
};
#else
/* Only a load or a store reads memory here, at a base and an offset that fits it, and only `add`, `sub` and `cmp` take
   constants, of 12 bits: an operation brings the rest into its own scratch registers, t0, t1 and tv. */
struct Machine {
  static constexpr bool SHORT_JUMPS = true; /* 1 MiB for one with a condition; the 128 of `b` are more than all the code */
  static constexpr CondCode Equal = CondCode::kEQ, Unequal = CondCode::kNE, Less = CondCode::kLT,
                            LessEqual = CondCode::kLE, Below = CondCode::kLO, BelowEqual = CondCode::kLS,
                            Above = CondCode::kHI, AboveEqual = CondCode::kHS;
  static constexpr uint32_t SECOND = 1; /* x1, the register of a second result */
  a64::Compiler cc;
  Gp s0, s1, s2, s3, t0, t1;
  Vec v0, v1, tv;
  bool far = false;

  void make_scratch() {
    for (Gp *r : {&s0, &s1, &s2, &s3, &t0, &t1}) *r = cc.new_gp64();
    for (Vec *r : {&v0, &v1, &tv}) *r = new_real();
  }
  Vec new_real() { return cc.new_vec_d(); }

  static Mem place(const Gp &base, int32_t offset) { return a64::ptr(base, offset); }
  /* No instruction takes this as it is, only `reach`. */
  static Mem item_of(const Gp &base, const Gp &index, uint32_t shift, int32_t offset) {
    Mem at = a64::ptr(base, index, a64::lsl(shift));
    at.set_offset_lo32(offset);
    return at;
  }
  static uint64_t size_of(int64_t value) { return value < 0 ? 0 - uint64_t(value) : uint64_t(value); }
  static bool fits(int64_t value) { return arm::Utils::is_add_sub_imm(size_of(value)); }

  static bool direct(int64_t offset, uint32_t size) {
    return (offset >= 0 && offset % size == 0 && offset / size < 4096) || (offset >= -256 && offset < 256);
  }
  /* AT as a load or a store of SIZE bytes takes it. Takes t1, and leaves the flags. */
  Mem reach(const Mem &at, uint32_t size) {
    int32_t offset = at.offset_lo32(), low = offset & 0xfff;
    Gp base = at.base_reg().as<Gp>(), index = at.index_reg().as<Gp>();
    if (at.has_index() && direct(offset, size)) {
      cc.add(t1, base, index, a64::lsl(at.shift()));
      return a64::ptr(t1, offset);
    }
    if (at.has_index() || !direct(low, size) || !fits(offset - low)) {
      cc.mov(t1, Imm(int64_t(offset)));
      cc.add(t1, t1, base);
      if (at.has_index()) cc.add(t1, t1, index, a64::lsl(at.shift()));
      return a64::ptr(t1);
    }
    if (direct(offset, size)) return at;
    if (offset < 0) cc.sub(t1, base, Imm(low - offset));
    else cc.add(t1, base, Imm(offset - low));
    return a64::ptr(t1, low);
  }
  /* X in a register: its own, or SPARE, which is t0 or t1. Takes t1 for a place. */
  Gp value(const Operand &x, const Gp &spare) {
    if (x.is_gp()) return x.as<Gp>();
    move(spare, x);
    return spare;
  }

  /* Moves. */

  void set(const Gp &r, uint64_t value) { cc.mov(r, Imm(value)); }
  void set32(const Gp &r, uint32_t value) { cc.mov(r.w(), Imm(value)); }
  void clear(const Gp &r) { set32(r, 0); }
  void move(const Gp &r, const Operand &x) {
    if (x.is_mem()) load(r, x.as<Mem>());
    else cc.emit(a64::Inst::kIdMov, r, x);
  }
  void move32(const Gp &r, const Gp &x) { cc.mov(r.w(), x.w()); }
  void address_of(const Gp &r, const Mem &at) {
    Gp base = at.base_reg().as<Gp>();
    if (at.has_index()) {
      cc.add(r, base, at.index_reg().as<Gp>(), a64::lsl(at.shift()));
      base = r;
    }
    combine(false, false, r, base, Imm(int64_t(at.offset_lo32())));
  }
  void load(const Gp &r, const Mem &from) { cc.ldr(r, reach(from, 8)); }
  void load32(const Gp &r, const Mem &from) { cc.ldr(r.w(), reach(from, 4)); }
  void load8(const Gp &r, const Mem &from) { cc.ldrb(r.w(), reach(from, 1)); }
  /* What another thread wrote before it stored R's value at [FROM] is seen after this by loads, but its instructions
     only after `synchronize_fetch` too. */
  void load_acquire(const Gp &r, const Gp &from) { cc.ldar(r, a64::ptr(from)); }
  void store(const Mem &to, const Gp &x) { cc.str(x, reach(to, 8)); }
  void store32(const Mem &to, const Gp &x) { cc.str(x.w(), reach(to, 4)); }
  void store(const Mem &to, uint64_t value) {
    set(t0, value);
    store(to, t0);
  }
  void store32(const Mem &to, uint32_t value) {
    set32(t0, value);
    store32(to, t0);
  }
  void store8(const Mem &to, uint8_t value) {
    set32(t0, value);
    cc.strb(t0.w(), reach(to, 1));
  }

  /* Jumps. A `far` one goes over a `b`. The `nop` keeps `next` in a block of its own: with a label right after it AsmJit
     makes one block of both, and when that one has its registers from another way in, the jump to `next` goes to code
     that moves them, at the end of the function. */

  template <typename Jump> void jump_over(Jump &&when_not, const Label &to) {
    Label next = cc.new_label();
    when_not(next);
    cc.b(to);
    cc.bind(next);
    cc.nop();
  }
  void jump(const Label &to) { cc.b(to); }
  void jump_if(CondCode when, const Label &to) {
    if (far) jump_over([&](const Label &next) { cc.b(arm::negate_cond(when), next); }, to);
    else cc.b(when, to);
  }
  void jump_zero(const Gp &x, const Label &to) {
    if (far) jump_over([&](const Label &next) { cc.cbnz(x, next); }, to);
    else cc.cbz(x, to);
  }
  void jump_zero32(const Gp &x, const Label &to) { jump_zero(x.w(), to); }
  void jump_not_zero32(const Gp &x, const Label &to) {
    if (far) jump_over([&](const Label &next) { cc.cbz(x.w(), next); }, to);
    else cc.cbnz(x.w(), to);
  }
  void synchronize_fetch() { cc.isb(Imm(15)); }
  bool jump_by_table(const Label &table, const Gp &index, JumpAnnotation *places) {
    cc.adr(s0, table);
    cc.ldrsw(s1, a64::ptr(s0, index.w(), a64::uxtw(2)));
    cc.add(s1, s1, s0);
    cc.br(s1, places);
    return true;
  }

  /* Integers. */

  /* Y as `add`, `sub` and `cmp` take it. OTHER is flipped when that is -Y, for the other one of `add` and `sub`: the
     result and the flags are the same, as Y is not 0 then nor the smallest Int. Takes t1. */
  Operand term(const Operand &y, bool *other) {
    if (!y.is_imm()) return value(y, t1);
    int64_t constant = y.as<Imm>().value();
    if (!fits(constant)) return value(y, t1);
    *other ^= constant < 0;
    return Imm(size_of(constant));
  }
  /* R = X + Y, or X - Y when MINUS. */
  void combine(bool minus, bool flags, const Gp &r, const Gp &x, const Operand &y) {
    static constexpr InstId ids[2][2] = {{a64::Inst::kIdAdd, a64::Inst::kIdAdds},
                                          {a64::Inst::kIdSub, a64::Inst::kIdSubs}};
    Operand by = term(y, &minus);
    cc.emit(ids[minus][flags], r, x, by);
  }
  void combine32(bool minus, const Gp &r, uint32_t y) {
    bool small = arm::Utils::is_add_sub_imm(y);
    if (!small) set32(t1, y);
    cc.emit(minus ? a64::Inst::kIdSub : a64::Inst::kIdAdd, r.w(), r.w(), small ? Operand(Imm(y)) : Operand(t1.w()));
  }
  void compare(const Operand &x, const Operand &y) {
    Gp a = value(x, t0);
    bool negative = false;
    Operand by = term(y, &negative);
    cc.emit(negative ? a64::Inst::kIdCmn : a64::Inst::kIdCmp, a, by);
  }
  void compare_zero(const Operand &x) { compare(x, Imm(0)); }
  void compare32(const Gp &x, uint32_t y) {
    bool small = arm::Utils::is_add_sub_imm(y);
    if (!small) set32(t1, y);
    cc.emit(a64::Inst::kIdCmp, x.w(), small ? Operand(Imm(y)) : Operand(t1.w()));
  }
  void compare32(const Mem &x, uint32_t y) {
    load32(t0, x);
    compare32(t0, y);
  }
  void compare32(const Gp &x, const Mem &y) {
    load32(t0, y);
    cc.cmp(x.w(), t0.w());
  }
  void compare8(const Mem &x, uint8_t y) {
    load8(t0, x);
    cc.cmp(t0.w(), Imm(y));
  }
  void compare8(const Gp &x, uint8_t y) {
    cc.uxtb(t0.w(), x.w());
    cc.cmp(t0.w(), Imm(y));
  }

  void add(const Gp &r, const Gp &x, const Operand &y) { combine(false, false, r, x, y); }
  void sub(const Gp &r, const Gp &x, const Operand &y) { combine(true, true, r, x, y); }
  /* Y as the operations on bits take it: a constant that is not a run of ones, turned and repeated, in SPARE. */
  Operand bits(const Operand &y, const Gp &spare) {
    if (y.is_imm() && arm::Utils::is_logical_imm(y.as<Imm>().value_as<uint64_t>(), 64)) return y;
    return value(y, spare);
  }
  void or_(const Gp &r, const Gp &x, const Operand &y) { cc.emit(a64::Inst::kIdOrr, r, x, bits(y, t1)); }
  void and_(const Gp &r, uint64_t mask) { cc.emit(a64::Inst::kIdAnd, r, r, bits(Imm(mask), t1)); }
  void decrement(const Gp &r) { cc.sub(r, r, Imm(1)); }
  void lsl(const Gp &r, const Gp &x, uint32_t by) { cc.lsl(r, x, Imm(by)); }
  void lsr(const Gp &r, const Gp &x, uint32_t by) { cc.lsr(r, x, Imm(by)); }
  void asr(const Gp &r, const Gp &x, uint32_t by) { cc.asr(r, x, Imm(by)); }
  void lsl32(const Gp &r, const Gp &x, uint32_t by) { cc.lsl(r.w(), x.w(), Imm(by)); }
  void lsr32(const Gp &r, const Gp &x, uint32_t by) { cc.lsr(r.w(), x.w(), Imm(by)); }
  void add32(const Gp &r, uint32_t y) { combine32(false, r, y); }
  void sub32(const Gp &r, uint32_t y) { combine32(true, r, y); }
  void or32(const Gp &r, uint32_t y) {
    set32(t1, y);
    cc.orr(r.w(), r.w(), t1.w());
  }
  void increment32(const Mem &at) {
    load32(t0, at);
    cc.add(t0.w(), t0.w(), Imm(1));
    store32(at, t0);
  }
  void decrement32(const Mem &at) {
    load32(t0, at);
    cc.sub(t0.w(), t0.w(), Imm(1));
    store32(at, t0);
  }
  void subtract(const Mem &at, uint32_t by) {
    load(t0, at);
    sub(t0, t0, Imm(by));
    store(at, t0);
  }
  void add_back(const Mem &at, uint32_t by) {
    load(t0, at);
    add(t0, t0, Imm(by));
    store(at, t0);
  }

  /* `mul` sets no flags: the product fits when its high half is the sign of the low one. */
  CondCode compute(agc_asm_op op, const Gp &r, const Operand &x, const Operand &y) {
    Gp a = value(x, t0);
    if (op != ASM_MUL) {
      combine(op == ASM_SUB, true, r, a, y);
      return CondCode::kVS;
    }
    Gp b = value(y, t1);
    cc.mul(r, a, b);
    cc.smulh(t0, a, b);
    cc.cmp(t0, r, a64::asr(63));
    return CondCode::kNE;
  }
  CondCode negate(const Gp &r, const Operand &x) {
    cc.negs(r, value(x, t0));
    return CondCode::kVS;
  }
  /* Takes s1. */
  void divide(const Gp &r, const Gp &y, bool rest) {
    if (!rest) {
      cc.sdiv(r, r, y);
      return;
    }
    cc.sdiv(s1, r, y);
    cc.msub(r, s1, y, r);
  }

  /* Floats. */

  void set_real(const Vec &r, uint64_t bits) {
    set(t0, bits);
    cc.fmov(r, t0);
  }
  void move_real(const Vec &r, const Vec &x) { cc.fmov(r, x); }
  void load_real(const Vec &r, const Operand &x) {
    if (x.is_gp()) cc.fmov(r, x.as<Gp>());
    else cc.ldr(r, reach(x.as<Mem>(), 8));
  }
  void store_real(const Mem &to, const Vec &x) { cc.str(x, reach(to, 8)); }
  void load_bits(const Gp &r, const Operand &x) {
    if (x.is_vec()) cc.fmov(r, x.as<Vec>());
    else move(r, x);
  }
  void flip_sign(const Gp &r) { cc.eor(r, r, Imm(uint64_t(1) << 63)); }
  /* X in a register: its own, or tv. */
  Vec real(const Operand &x) {
    if (x.is_vec()) return x.as<Vec>();
    load_real(tv, x);
    return tv;
  }
  void compute_real(agc_asm_op op, const Vec &r, const Vec &x, const Operand &y) {
    static constexpr InstId ids[] = {a64::Inst::kIdFadd_v, a64::Inst::kIdFsub_v, a64::Inst::kIdFmul_v,
                                     a64::Inst::kIdFdiv_v};
    cc.emit(ids[op - ASM_FADD], r, x, real(y));
  }
  void real_from_int(const Vec &r, const Operand &x) { cc.scvtf(r, value(x, t0)); }
  /* Without FINE: a NaN is not equal. */
  void jump_real_zero(const Vec &x, const Label &zero, const Label &) {
    cc.fcmp(x, Imm(0.0));
    jump_if(CondCode::kEQ, zero);
  }

  /* The condition of a compare; after one of Floats each is false for a NaN, and its negation true. */
  struct Compared {
    CondCode yes;
  };
  static bool swaps(agc_asm_op) { return false; }
  Compared compare_real(agc_asm_op op, const Vec &x, const Operand &y) {
    cc.fcmp(x, real(y));
    return {op == ASM_FLT ? CondCode::kMI : op == ASM_FLE ? CondCode::kLS : op == ASM_EQ ? CondCode::kEQ : CondCode::kNE};
  }
  void set_bool(const Gp &r, Compared by) { cc.cset(r.w(), by.yes); }
  void jump_when(Compared by, bool when, const Label &to) { jump_if(when ? by.yes : arm::negate_cond(by.yes), to); }
};
#endif

struct Generator : Machine {
  const agc_asm_function &f;
  const agc_asm_layout &o;
  Gp vm, R, at, depth, left, out, val, dtag, dpay;
  Gp ints[AGC_ASM_TRACKED];
  Vec floats[AGC_ASM_TRACKED];
  uint64_t constants[AGC_ASM_TRACKED];
  Label *labels, *stubs; /* of each instruction, invalid without one */
  Label restart, leave, missed;
  BaseNode *cold_end = nullptr;
  State now;
  bool reachable = true, table_after = false;
  const char *refused = nullptr;
  uint64_t work = 0;
  /* For MOST_JOINS: the instructions so far, a JUMP_VARIANT once more for each variant; `blocks()` at the last entry; the
     climbs since the last label, and those before it; and the least height of the jumps to each label. */
  uint64_t passed = 0, ground = 0, climbs = 0, climbed = 0;
  uint32_t *heights;

  Generator(const agc_asm_function &function_, const agc_asm_layout &layout, Label *space)
      : f(function_), o(layout), labels(space), stubs(space + function_.count),
        heights(reinterpret_cast<uint32_t *>(space + 2 * size_t(function_.count))) {}

  /* At least the blocks so far, and those between here and the entry that comes here. */
  uint64_t blocks() { return passed + cc.code()->label_count(); }
  uint64_t height() { return blocks() - ground; }

  /* Code written out of the way, with the state as it is here; both come back at the end of the scope. */
  struct Cold {
    Generator &g;
    BaseNode *cursor;
    State state;
    explicit Cold(Generator &g_) : g(g_), cursor(g_.cc.cursor()), state(g_.now) { g.cc.set_cursor(g.cold_end); }
    ~Cold() {
      g.cold_end = g.cc.set_cursor(cursor);
      g.now = state;
    }
  };

  /* Places in the frame, and sets of tracked registers. */

  Mem tag_of(uint32_t r) { return place(R, int32_t(r) * 16); }
  Mem word_of(uint32_t r) { return place(R, int32_t(r) * 16 + 8); }
  uint32_t slot(uint32_t r) const { return f.slots[r]; }
  uint64_t bit(uint32_t r) const { return slot(r) < AGC_ASM_TRACKED ? uint64_t(1) << slot(r) : 0; }
  uint64_t from(uint32_t r) const {
    uint64_t set = 0;
    for (uint32_t k = 0; k < f.tracked; k++)
      if (f.registers[k] >= r) set |= uint64_t(1) << k;
    return set;
  }
  uint64_t all() const { return f.tracked < 64 ? (uint64_t(1) << f.tracked) - 1 : ~uint64_t(0); }
  uint64_t live(uint32_t pc) const { return f.facts[pc].live; }
  uint64_t numbers(uint32_t pc) const {
    const agc_asm_facts &x = f.facts[pc];
    return (x.ints | x.bools | x.floats) & x.live;
  }
  uint8_t tag_at(uint32_t pc, uint32_t k) const {
    const agc_asm_facts &x = f.facts[pc];
    return x.ints >> k & 1 ? ASM_T_INT : x.bools >> k & 1 ? ASM_T_BOOL : ASM_T_FLOAT;
  }
  template <typename F> static void each(uint64_t set, F &&run) {
    for (; set; set &= set - 1) run(uint32_t(__builtin_ctzll(set)));
  }

  /* The machine register of tracked register K for a value of its tag. */
  Gp &gp(uint32_t k) {
    if (!ints[k].is_valid()) ints[k] = cc.new_gp64();
    return ints[k];
  }
  Vec &real_of(uint32_t k) {
    if (!floats[k].is_valid()) floats[k] = new_real();
    return floats[k];
  }
  void load_slot(uint32_t k, uint8_t tag, const Operand &word) {
    if (tag == ASM_T_FLOAT) load_real(real_of(k), word);
    else move(gp(k), word);
    now.tags[k] = now.known[k] = tag;
    now.held |= uint64_t(1) << k;
    now.fixed &= ~(uint64_t(1) << k);
  }
  /* A constant of the state gets its machine register. */
  void settle_constant(uint32_t k) {
    if (now.tags[k] == ASM_T_FLOAT) set_real(real_of(k), constants[k]);
    else set(gp(k), constants[k]);
    now.held |= uint64_t(1) << k;
  }
  /* Nothing is known of the registers of SET any more, whose values are in the frame or dead. */
  void forget(uint64_t set) {
    each(set, [&](uint32_t k) { now.known[k] = ASM_T_UNKNOWN; });
    now.held &= ~set;
    now.fixed &= ~set;
    now.dirty &= ~set;
  }
  void forget(uint32_t r) {
    forget(bit(r));
    if (now.loose == r) now.loose = NONE;
  }

  /* The registers of SET that the frame does not have go there. */
  void flush(uint64_t set) {
    set &= now.dirty;
    each(set, [&](uint32_t k) {
      uint32_t r = f.registers[k];
      store(tag_of(r), now.tags[k]);
      if (!(now.held >> k & 1)) store(word_of(r), constants[k]);
      else if (now.tags[k] == ASM_T_FLOAT) store_real(word_of(r), real_of(k));
      else store(word_of(r), gp(k));
    });
    now.dirty &= ~set;
  }

  /* Exits. */

  Mem next_stop() { return place(vm, o.next_stop); }
  void go() {
    climbs += height();
    jump(leave);
  }
  void leave_with(uint32_t status, uint32_t pc) {
    if (f.counted) store(next_stop(), left);
    leave_after_c(status, pc);
  }
  /* The same after C that may have changed next_stop, for example to end the turn: `left` is older than memory. */
  void leave_after_c(uint32_t status, uint32_t pc) {
    set(out, exit_word(status, pc));
    go();
  }
  /* The place of the exit STATUS at PC. The registers that live before instruction LIVES go to the frame first; UNDO,
     when given, is the ADD or SUB of X and Y to take back before that. */
  Label exit(uint32_t status, uint32_t pc, uint32_t lives, agc_asm_op undo = ASM_SKIP, const Gp &x = Gp(),
             const Operand &y = Operand()) {
    Label l = cc.new_label();
    Cold cold(*this);
    cc.bind(l);
    if (undo == ASM_ADD) sub(x, x, y);
    if (undo == ASM_SUB) add(x, x, y);
    flush(live(lives));
    leave_with(status, pc);
    return l;
  }
  /* An exit where the instruction at PC runs again, or fails. */
  Label exit_at(uint32_t status, uint32_t pc) { return exit(status, pc, pc); }
  Label exit_after(uint32_t status, uint32_t pc) { return exit(status, pc, pc + 1); }

  /* The answer of C in s0 leaves with its status when it is not 0; the lives are those before instruction LIVES. */
  void exit_on_status(uint32_t pc, uint32_t lives) {
    Label l = cc.new_label();
    jump_not_zero32(s0, l);
    Cold cold(*this);
    cc.bind(l);
    flush(live(lives));
    if (f.counted) store(next_stop(), left);
    set(s1, exit_word(0, pc));
    move32(out, s0);
    or_(out, out, s1);
    go();
  }
  /* A turn cost that a helper left is applied by the interpreter. */
  void exit_on_cost(uint32_t pc) {
    load(s0, place(vm, o.task));
    compare(place(s0, o.turn_cost), Imm(0));
    jump_if(Unequal, exit_after(AGC_JIT_EXIT_COST, pc));
  }

  /* Calls of C, whose answer lands in s0. */

  static void set_arg(InvokeNode *call, uint32_t k, const Gp &x) { call->set_arg(k, x); }
  static void set_arg(InvokeNode *call, uint32_t k, uint64_t x) { call->set_arg(k, Imm(int64_t(x))); }
  template <typename... Args> void call(uint64_t fn, const Args &...args) {
    FuncSignature signature(CallConvId::kCDecl);
    signature.set_ret(TypeId::kUInt64);
    for (size_t k = 0; k < sizeof...(args); k++) signature.add_arg(TypeId::kUInt64);
    InvokeNode *node = nullptr;
    set(s0, fn);
    if (cc.invoke(Out(node), s0, signature) != Error::kOk) return;
    uint32_t k = 0;
    (set_arg(node, k++, args), ...);
    node->set_ret(0, s0);
    now.loose = NONE;
  }
  Gp &address(Gp &to, uint32_t r) {
    address_of(to, tag_of(r));
    return to;
  }
  void helper(uint64_t fn, const agc_asm_instr &t, bool two) {
    flush(bit(t.b) | (two ? bit(t.c) : 0));
    if (two) call(fn, vm, address(s1, t.a), address(s2, t.b), address(s3, t.c));
    else call(fn, vm, address(s1, t.a), address(s2, t.b));
  }
  /* Before and after code that reads or writes next_stop and may write the registers from R[a] on. */
  void before_call(uint32_t pc) {
    uint32_t a = f.code[pc].a;
    flush(from(a) & (live(pc) | live(pc + 1)));
    if (f.counted) store(next_stop(), left);
  }
  void after_call(uint32_t pc) {
    forget(from(f.code[pc].a));
    now.loose = NONE;
    if (f.counted) load(left, next_stop());
  }

  /* Reading registers. */

  /* The payload of R[r] as an operand: a constant that fits an instruction, a machine register or the frame. */
  Operand word(uint32_t r) {
    uint32_t k = slot(r);
    if (k < AGC_ASM_TRACKED) {
      bool real = now.tags[k] == ASM_T_FLOAT;
      if (now.fixed >> k & 1 && !real) {
        int64_t constant = int64_t(constants[k]);
        if (fits(constant)) return Imm(constant);
      }
      if (now.fixed >> k & 1 && !(now.held >> k & 1)) settle_constant(k);
      if (now.held >> k & 1) return real ? Operand(real_of(k)) : Operand(gp(k));
    }
    if (now.loose == r) return dpay;
    return word_of(r);
  }
  Gp in_register(const Operand &x, Gp &scratch) {
    if (x.is_gp()) return x.as<Gp>();
    load_bits(scratch, x);
    return scratch;
  }
  Gp pointer(uint32_t r, Gp &scratch) { return in_register(word(r), scratch); }
  Vec real_register(const Operand &x, Vec &scratch) {
    if (x.is_vec()) return x.as<Vec>();
    load_real(scratch, x);
    return scratch;
  }
  Operand real_word(uint32_t r, Vec &scratch) {
    Operand x = word(r);
    return x.is_gp() ? Operand(real_register(x, scratch)) : x;
  }

  /* The code has shown that R[r] holds TAG. */
  void prove(uint32_t r, uint8_t tag) {
    if (bit(r)) now.known[slot(r)] = tag;
  }
  uint8_t proved(uint32_t r) const { return bit(r) ? now.known[slot(r)] : uint8_t(ASM_T_UNKNOWN); }
  /* asmjit_lower.c claims TAG for R[r], an operand. A claim without proof would read a payload as what it is not. A
     number that it does not claim goes to the frame, where the code for any tag reads it. */
  void agree(uint32_t r, uint8_t tag) {
    uint8_t mine = proved(r);
    if (mine == tag) return;
    if (tag != ASM_T_UNKNOWN) refused = "unproved";
    else if (number(mine)) {
      flush(bit(r));
      forget(bit(r));
    }
  }
  void agree(const agc_asm_instr &t) {
    if (asm_reads_a(&t)) agree(t.a, t.tb);
    if (asm_reads_b(&t)) agree(t.b, t.tb);
    if (asm_reads_c(&t)) agree(t.c, t.tc);
  }

  static bool number(uint8_t tag) { return tag == ASM_T_INT || tag == ASM_T_BOOL || tag == ASM_T_FLOAT; }

  /* R[r] must hold TAG, else to WRONG. KNOWN is TAG or unknown: asmjit_lower.c leaves out what always fails. */
  void check(uint32_t r, uint8_t known, uint8_t tag, const Label &wrong) {
    if (known == tag) return;
    if (now.loose == r) compare32(dtag, tag);
    else compare32(tag_of(r), tag);
    jump_if(Unequal, wrong);
    prove(r, tag);
  }
  /* A number whose tag was just checked goes to its machine register when it is in LIVES. */
  void learn(uint32_t r, uint8_t known, uint8_t tag, uint64_t lives) {
    if (known == tag || !number(tag) || !(bit(r) & lives) || (now.held | now.fixed) & bit(r)) return;
    load_slot(slot(r), tag, now.loose == r ? Operand(dpay) : Operand(word_of(r)));
  }
  /* The operands of T hold TAG, else to WRONG. */
  void check_two(const agc_asm_instr &t, uint32_t pc, uint8_t tag, bool two, const Label &wrong) {
    check(t.b, t.tb, tag, wrong);
    if (two && t.c != t.b) check(t.c, t.tc, tag, wrong);
    learn(t.b, t.tb, tag, live(pc + 1));
    if (two) learn(t.c, t.tc, tag, live(pc + 1));
  }
  void need_ints(const agc_asm_instr &t, uint32_t pc, bool two) {
    if (t.tb == ASM_T_INT && (!two || t.tc == ASM_T_INT)) return;
    check_two(t, pc, ASM_T_INT, two, exit_at(o.wrong_tag, pc));
  }

  /* Writing registers. */

  void mark(uint32_t r, uint8_t tag) {
    now.tags[slot(r)] = now.known[slot(r)] = tag;
    now.held |= bit(r);
    now.fixed &= ~bit(r);
    now.dirty |= bit(r);
    if (now.loose == r) now.loose = NONE;
  }
  void fix(uint32_t r, uint8_t tag, uint64_t value) {
    mark(r, tag);
    now.held &= ~bit(r);
    now.fixed |= bit(r);
    constants[slot(r)] = value;
  }
  /* Where an instruction may make the Int or Bool of R[a]: its own register, or s0 when that is one of its operands. */
  Gp room(const agc_asm_instr &t, bool two = true) {
    return bit(t.a) && t.a != t.b && (!two || t.a != t.c) ? gp(slot(t.a)) : s0;
  }
  void define(uint32_t a, uint8_t tag, const Gp &x) {
    if (bit(a)) {
      if (x.id() != gp(slot(a)).id()) move(gp(slot(a)), x);
      mark(a, tag);
      return;
    }
    store(tag_of(a), tag);
    store(word_of(a), x);
    if (now.loose == a) now.loose = NONE;
  }
  void define(uint32_t a, const Vec &x) {
    if (bit(a)) {
      if (x.id() != real_of(slot(a)).id()) move_real(real_of(slot(a)), x);
      mark(a, ASM_T_FLOAT);
      return;
    }
    store(tag_of(a), ASM_T_FLOAT);
    store_real(word_of(a), x);
    if (now.loose == a) now.loose = NONE;
  }

  /* The value of T, in the frame already, has not the tag that the code after it needs: it leaves before NEXT, where
     the interpreter goes on. When NEXT is what needs the tag, that is its failure. */
  void leave_guard(const agc_asm_instr &t, uint32_t next) {
    const agc_asm_instr &n = f.code[next];
    bool fails = !n.target && ((n.op >= ASM_ADD && n.op <= ASM_LE && (n.b == t.a || (n.c == t.a && n.op != ASM_NEG))) ||
                               (n.op == ASM_BRANCH && n.a == t.a));
    flush(live(next));
    leave_with(fails ? o.wrong_tag : uint32_t(AGC_JIT_EXIT_INTERPRET), next);
  }
  void store_loose(uint32_t a) {
    store(tag_of(a), dtag);
    store(word_of(a), dpay);
  }
  /* R[a] = the value in dtag and dpay, whose tag is SURE when it is not checked here. */
  void define_loose(const agc_asm_instr &t, uint32_t next, uint8_t sure = ASM_T_UNKNOWN) {
    forget(uint32_t(t.a));
    now.loose = NONE; /* dtag and dpay were another register's */
    if (!t.guard) {
      store_loose(t.a);
      now.loose = t.a;
      prove(t.a, sure);
      return;
    }
    Label other = cc.new_label();
    compare32(dtag, t.result);
    jump_if(Unequal, other);
    {
      Cold cold(*this);
      cc.bind(other);
      store_loose(t.a);
      leave_guard(t, next);
    }
    load_slot(slot(t.a), t.result, dpay);
    mark(t.a, t.result);
  }
  /* C wrote R[a] in the frame: a value of `result`, by what the function is, or any other with `guard`. */
  void define_frame(const agc_asm_instr &t, uint32_t pc) {
    forget(uint32_t(t.a));
    if (t.guard) {
      Label other = cc.new_label();
      compare32(tag_of(t.a), t.result);
      jump_if(Unequal, other);
      Cold cold(*this);
      cc.bind(other);
      leave_guard(t, pc + 1);
    }
    prove(t.a, t.result);
    if (number(t.result) && bit(t.a) & live(pc + 1)) load_slot(slot(t.a), t.result, word_of(t.a));
  }

  /* Labels. */

  uint8_t claimed(uint32_t pc, uint32_t k) const {
    return f.states ? f.states[size_t(f.row[pc]) * (f.tracked + 1) + k] : uint8_t(ASM_T_UNKNOWN);
  }
  /* The state that a jump to PC finds: each number known there in its machine register, any other in the frame. */
  void settle(uint32_t pc) {
    climbs += height();
    if (height() < heights[pc]) heights[pc] = uint32_t(height());
    uint64_t known = numbers(pc);
    each(live(pc) & all(), [&](uint32_t k) {
      uint8_t tag = known >> k & 1 ? tag_at(pc, k) : claimed(pc, k);
      if (tag != ASM_T_UNKNOWN && tag != now.known[k]) refused = "unproved";
    });
    flush(live(pc) & ~known);
    each(known & ~now.held, [&](uint32_t k) {
      if (now.fixed >> k & 1) settle_constant(k);
      else load_slot(k, tag_at(pc, k), word_of(f.registers[k]));
    });
  }
  /* The entry stub of PC: loads what the code there holds in machine registers. The interpreter comes with what it has,
     maybe along a path that the compiled code gave up, so nothing that only compiled code showed holds here: the tag of
     every live register that the code counts on is compared, and the value of a constant, else to `missed`. */
  void stub(uint32_t pc) {
    Cold cold(*this);
    cc.bind(stubs[pc]);
    each(live(pc) & all(), [&](uint32_t k) {
      uint32_t r = f.registers[k];
      if (now.known[k] == ASM_T_UNKNOWN) return;
      compare32(tag_of(r), now.known[k]);
      jump_if(Unequal, missed);
      if (!(now.fixed >> k & 1)) return;
      set(s0, constants[k]);
      compare(word_of(r), s0);
      jump_if(Unequal, missed);
    });
    each(now.held, [&](uint32_t k) { load_slot(k, now.tags[k], word_of(f.registers[k])); });
    if (now.loose != NONE) {
      load(dtag, tag_of(now.loose));
      load(dpay, word_of(now.loose));
    }
    if (f.counted) load(left, next_stop());
    jump(labels[pc]);
  }
  /* The next code is TO blocks over an entry, and may be on another way up than the code before it. */
  void rise(uint64_t to) {
    climbed += climbs;
    climbs = 0;
    ground = blocks() - to;
  }
  /* The start of a block. Each one is reached: asmjit_lower.c leaves out what is not (drop_unreached). */
  void label(uint32_t pc) {
    const agc_asm_instr &t = f.code[pc];
    if (t.target || !reachable) {
      if (reachable) settle(pc);
      rise(t.entry ? 0 : heights[pc]);
      State old = now;
      now = State();
      now.held = now.dirty = numbers(pc);
      each(live(pc) & all(), [&](uint32_t k) {
        uint8_t tag = t.target ? claimed(pc, k) : old.known[k];
        if (now.held >> k & 1) now.tags[k] = now.known[k] = tag_at(pc, k);
        else if (t.target || !number(tag)) now.known[k] = tag;
      });
    } else {
      climbs += height();
      rise(0);
      forget(~live(pc));
    }
    reachable = true;
    cc.bind(labels[pc]);
    if (t.entry) stub(pc);
  }

  /* Numbers. */

  void arithmetic(const agc_asm_instr &t, uint32_t pc) {
    need_ints(t, pc, true);
    uint32_t b = t.b, c = t.c;
    agc_asm_op op = agc_asm_op(t.op);
    if (t.op != ASM_SUB && b != t.a && (c == t.a || word(b).is_imm())) {
      b = t.c;
      c = t.b;
    }
    Operand x = word(b), y = word(c);
    Gp r = room(t);
    if (t.op != ASM_MUL && b == t.a && b != c && bit(b) && x.is_gp() && x.id() == gp(slot(b)).id()) {
      r = x.as<Gp>();
      CondCode over = compute(op, r, r, y);
      jump_if(over, exit(o.overflow, pc, pc, op, r, y));
    } else {
      CondCode over = compute(op, r, x, y);
      jump_if(over, exit_at(o.overflow, pc));
    }
    define(t.a, ASM_T_INT, r);
  }

  void negation(const agc_asm_instr &t, uint32_t pc) {
    need_ints(t, pc, false);
    Gp r = room(t, false);
    CondCode over = negate(r, word(t.b));
    jump_if(over, exit_at(o.overflow, pc));
    define(t.a, ASM_T_INT, r);
  }

  /* x / 2^SHIFT or its rest, rounded to zero. */
  void divide_by_power(const agc_asm_instr &t, int shift) {
    Gp x = in_register(word(t.b), s1);
    asr(s0, x, 63);
    lsr(s0, s0, 64 - shift);
    add(s0, s0, x);
    if (t.op == ASM_DIV) {
      asr(s0, s0, shift);
      define(t.a, ASM_T_INT, s0);
      return;
    }
    lsr(s0, s0, shift);
    lsl(s0, s0, shift);
    sub(s2, x, s0);
    define(t.a, ASM_T_INT, s2);
  }
  /* DIV and MOD, which round to zero. The smallest Int by -1 overflows, which a machine's division does not
     report (it traps, or wraps): the quotient by -1 is the negation, which does, and the rest is 0. */
  void division(const agc_asm_instr &t, uint32_t pc) {
    bool mod = t.op == ASM_MOD;
    need_ints(t, pc, true);
    bool fixed = now.fixed & bit(t.c);
    int64_t by = fixed ? int64_t(constants[slot(t.c)]) : 0;
    if (by > 1 && !(by & (by - 1))) {
      divide_by_power(t, __builtin_ctzll(uint64_t(by)));
      return;
    }
    fixed = fixed && by != 0 && by != -1;
    Gp y = in_register(word(t.c), s2);
    Label done = cc.new_label(), minus = cc.new_label();
    if (!fixed) jump_zero(y, exit_at(o.division_by_zero, pc));
    move(s0, word(t.b));
    if (!fixed) {
      compare(y, Imm(-1));
      jump_if(Equal, minus);
      Cold cold(*this);
      cc.bind(minus);
      if (mod) clear(s0);
      else {
        CondCode over = negate(s0, s0);
        jump_if(over, exit_at(o.overflow, pc));
      }
      jump(done);
    }
    divide(s0, y, mod);
    cc.bind(done);
    define(t.a, ASM_T_INT, s0);
  }

  /* Whether the instruction after PC only jumps on the Bool that PC makes. Its target is settled at once then, as the
     flags of the compare do not survive that. */
  bool fuses(uint32_t pc) {
    if (pc + 2 >= f.count) return false;
    const agc_asm_instr &t = f.code[pc], &j = f.code[pc + 1];
    if (j.op != ASM_BRANCH || j.a != t.a || j.target || j.entry || !bit(t.a) || (live(pc + 2) | live(j.x)) & bit(t.a))
      return false;
    settle(j.x);
    return true;
  }
  /* The end of a compare: the jump after it when it is FUSED, else the Bool. Answers how many instructions that is. */
  uint32_t conclude(const agc_asm_instr &t, uint32_t pc, bool fused, Compared by) {
    if (!fused) {
      set_bool(s0, by);
      define(t.a, ASM_T_BOOL, s0);
      return 1;
    }
    const agc_asm_instr &j = f.code[pc + 1];
    jump_when(by, j.flags & ASM_WHEN, labels[j.x]);
    forget(uint32_t(t.a));
    return 2;
  }
  void compare_words(uint32_t b, uint32_t c) {
    Operand x = word(b), y = word(c);
    compare(x, y);
  }
  Compared compare_reals(const agc_asm_instr &t) {
    bool swapped = swaps(agc_asm_op(t.op));
    Vec x = real_register(word(swapped ? t.c : t.b), v0);
    return compare_real(agc_asm_op(t.op), x, real_word(swapped ? t.b : t.c, v1));
  }

  uint32_t less(const agc_asm_instr &t, uint32_t pc) {
    need_ints(t, pc, true);
    bool fused = fuses(pc);
    compare_words(t.b, t.c);
    return conclude(t, pc, fused, {t.op == ASM_LT ? Less : LessEqual});
  }

  uint32_t equal(const agc_asm_instr &t, uint32_t pc) {
    Compared by = {t.op == ASM_EQ ? Equal : Unequal};
    uint64_t fn = t.op == ASM_EQ ? o.eq : o.ne;
    if (t.tb == t.tc && number(t.tb)) {
      bool fused = fuses(pc);
      if (t.tb == ASM_T_FLOAT) by = compare_reals(t);
      else compare_words(t.b, t.c);
      return conclude(t, pc, fused, by);
    }
    if ((t.tb != ASM_T_UNKNOWN && t.tb != ASM_T_INT) || (t.tc != ASM_T_UNKNOWN && t.tc != ASM_T_INT)) {
      helper(fn, t, true);
      exit_on_status(pc, pc);
      forget(uint32_t(t.a));
      exit_on_cost(pc);
      define_frame(t, pc);
      return 1;
    }
    Label slow = cc.new_label(), done = cc.new_label();
    uint8_t b = proved(t.b), c = proved(t.c);
    word(t.b); /* a constant takes its register before the paths part */
    word(t.c);
    check(t.b, t.tb, ASM_T_INT, slow);
    if (t.c != t.b) check(t.c, t.tc, ASM_T_INT, slow);
    {
      Cold cold(*this);
      cc.bind(slow);
      helper(fn, t, true);
      exit_on_status(pc, pc);
      forget(uint32_t(t.a));
      exit_on_cost(pc);
      if (bit(t.a)) load(gp(slot(t.a)), word_of(t.a));
      jump(done);
    }
    compare_words(t.b, t.c);
    prove(t.b, b); /* the slow path comes back without the Ints */
    prove(t.c, c);
    conclude(t, pc, false, by);
    cc.bind(done);
    now.loose = NONE;
    return 1;
  }

  /* The way out of a Float operator whose operands are not both Floats: the helper gives its status, and after the
     result of a Float32 the interpreter goes on. */
  void float_slow(const agc_asm_instr &t, uint32_t pc, const Label &slow, bool two) {
    Cold cold(*this);
    cc.bind(slow);
    helper(o.float_ops[t.op - ASM_FADD], t, two);
    exit_on_status(pc, pc);
    forget(uint32_t(t.a));
    flush(live(pc + 1));
    leave_with(AGC_JIT_EXIT_INTERPRET, pc + 1);
  }

  uint32_t real(const agc_asm_instr &t, uint32_t pc) {
    bool two = t.op != ASM_FNEG, sure = t.tb == ASM_T_FLOAT && (!two || t.tc == ASM_T_FLOAT);
    if (!sure && !f.floats) {
      helper(o.float_ops[t.op - ASM_FADD], t, two);
      exit_on_status(pc, pc);
      define_frame(t, pc);
      return 1;
    }
    if (!sure) {
      Label slow = cc.new_label();
      float_slow(t, pc, slow, two);
      check_two(t, pc, ASM_T_FLOAT, two, slow);
    }
    if (t.op == ASM_FLT || t.op == ASM_FLE) {
      bool fused = fuses(pc);
      Compared by = compare_reals(t);
      return conclude(t, pc, fused, by);
    }
    if (!two) {
      load_bits(s0, word(t.b));
      flip_sign(s0);
      Vec r = bit(t.a) ? real_of(slot(t.a)) : v0;
      load_real(r, s0);
      define(t.a, r);
      return 1;
    }
    uint32_t b = t.b, c = t.c;
    if ((t.op == ASM_FADD || t.op == ASM_FMUL) && c == t.a && b != t.a) {
      b = t.c;
      c = t.b;
    }
    if (t.op == ASM_FDIV && !(now.fixed & bit(c) && constants[slot(c)] << 1)) {
      Vec y = real_register(word(c), v1);
      Label fine = cc.new_label();
      jump_real_zero(y, exit_at(o.division_by_zero, pc), fine);
    }
    Operand x = word(b), y = real_word(c, v1);
    Vec r = bit(t.a) && (t.a == b || t.a != c) ? real_of(slot(t.a)) : v0;
    if (!x.is_vec()) x = real_register(x, r);
    compute_real(agc_asm_op(t.op), r, x.as<Vec>(), y);
    define(t.a, r);
    return 1;
  }

  void to_float(const agc_asm_instr &t, uint32_t pc) {
    if (t.tb != ASM_T_INT) check(t.b, t.tb, ASM_T_INT, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    Operand x = word(t.b);
    Vec r = bit(t.a) ? real_of(slot(t.a)) : v0;
    real_from_int(r, x);
    define(t.a, r);
  }

  uint32_t negated(const agc_asm_instr &t, uint32_t pc) {
    if (t.tb != ASM_T_BOOL) check(t.b, t.tb, ASM_T_BOOL, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    learn(t.b, t.tb, ASM_T_BOOL, live(pc + 1));
    bool fused = fuses(pc);
    compare_zero(word(t.b));
    return conclude(t, pc, fused, {Equal});
  }

  /* Moves and reads of objects. */

  /* A number that nothing reads is not written. */
  bool dead(const agc_asm_instr &t, uint32_t pc) {
    if (!bit(t.a) || live(pc + 1) & bit(t.a)) return false;
    forget(uint32_t(t.a));
    return true;
  }
  void copy(const agc_asm_instr &t, uint32_t pc) {
    if ((t.a == t.b && !t.guard) || dead(t, pc)) return;
    if (!number(t.tb)) {
      if (now.loose != t.b) {
        load(dtag, tag_of(t.b));
        load(dpay, word_of(t.b));
      }
      define_loose(t, pc + 1, t.tb);
    } else if (now.fixed & bit(t.b) && bit(t.a)) fix(t.a, t.tb, constants[slot(t.b)]);
    else if (t.tb == ASM_T_FLOAT) define(t.a, real_register(word(t.b), v0));
    else define(t.a, t.tb, in_register(word(t.b), s0));
  }
  void constant(const agc_asm_instr &t, uint32_t pc) {
    if (dead(t, pc)) return;
    if (bit(t.a) && number(t.result)) {
      fix(t.a, t.result, t.q);
      return;
    }
    set(s0, t.p);
    load_value(s0, 0);
    define_loose(t, pc + 1, t.result);
  }
  void load_value(const Gp &base, int32_t offset) {
    load(dtag, place(base, offset));
    load(dpay, place(base, offset + 8));
  }
  /* The object that R[r] points to, once its tag is TAG. */
  Gp object(uint32_t r, uint8_t known, uint8_t tag, uint32_t status, uint32_t pc) {
    if (known != tag) check(r, known, tag, exit_at(status, pc));
    return pointer(r, s0);
  }
  Gp object(const agc_asm_instr &t, uint8_t tag, uint32_t pc) {
    return object(t.b, t.tb, tag, AGC_JIT_EXIT_INTERPRET, pc);
  }
  void item(const Gp &from, int32_t count, int32_t first, uint32_t index, uint32_t pc) {
    compare32(place(from, count), index);
    jump_if(BelowEqual, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    load_value(from, first + int32_t(index) * 16);
  }
  void field(const agc_asm_instr &t, uint32_t pc) {
    Gp from = object(t, ASM_T_STRUCT, pc);
    Label wrong;
    if (t.x) wrong = exit_at(AGC_JIT_EXIT_INTERPRET, pc);
    for (uint32_t k = 0; k < t.x; k++) {
      uint32_t index = f.code[pc + k].c;
      int32_t offset = o.struct_fields + int32_t(index) * 16;
      compare32(place(from, o.struct_n), index);
      jump_if(BelowEqual, wrong);
      compare32(place(from, offset), ASM_T_STRUCT);
      jump_if(Unequal, wrong);
      load(s0, place(from, offset + 8));
      from = s0;
    }
    item(from, o.struct_n, o.struct_fields, f.code[pc + t.x].c, pc);
    define_loose(t, pc + 1 + t.x);
  }
  uint32_t question(const agc_asm_instr &t, uint32_t pc) {
    bool variant = t.op == ASM_IS_VARIANT;
    uint8_t tag = variant ? ASM_T_ENUM : ASM_T_RESULT;
    if (t.tb != tag) check(t.b, t.tb, tag, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    bool fused = fuses(pc);
    Gp from = pointer(t.b, s0);
    if (variant) compare32(place(from, o.enum_variant), t.c);
    else compare8(place(from, o.result_ok), 0);
    return conclude(t, pc, fused, {variant ? Equal : Unequal});
  }

  void length(const agc_asm_instr &t, uint32_t pc) {
    Gp from = object(t.b, t.tb, uint8_t(t.x), t.status, pc);
    Gp r = bit(t.a) ? gp(slot(t.a)) : s0;
    load(r, place(from, o.list_len));
    define(t.a, ASM_T_INT, r);
  }
  /* An index outside the bytes, where a negative one is above every length as unsigned, fails in the interpreter. */
  void bytes_at(const agc_asm_instr &t, uint32_t pc) {
    Label wrong = exit_at(AGC_JIT_EXIT_INTERPRET, pc);
    check(t.b, t.tb, ASM_T_BYTES, wrong);
    check(t.c, t.tc, ASM_T_INT, wrong);
    Gp from = pointer(t.b, s1), index = in_register(word(t.c), s0);
    compare(index, place(from, o.list_len));
    jump_if(AboveEqual, wrong);
    load8(s0, item_of(from, index, 0, o.bytes_data));
    define(t.a, ASM_T_INT, s0);
  }

  void load_payload(uint32_t k, uint8_t tag, const Mem &word) {
    if (tag == ASM_T_FLOAT) load_real(real_of(k), word);
    else load(gp(k), word);
  }
  /* An item of the tail; one of the trie, a list of Float32s and an index outside the list go through the helper. The
     items of a list of numbers are payloads of 8 bytes, those of any other list whole values. */
  void list_get(const agc_asm_instr &t, uint32_t pc) {
    if (t.tb != ASM_T_LIST || t.tc != ASM_T_INT) {
      Label wrong = exit_at(o.wrong_tag, pc);
      check(t.b, t.tb, ASM_T_LIST, wrong);
      check(t.c, t.tc, ASM_T_INT, wrong);
      learn(t.c, t.tc, ASM_T_INT, live(pc + 1));
    }
    bool typed = t.guard && t.result != ASM_T_BOOL;
    uint32_t k = slot(t.a);
    Label slow = cc.new_label(), loaded = cc.new_label(), packed = cc.new_label();
    Gp from = pointer(t.b, s1), index = in_register(word(t.c), s0);
    Mem kind = place(from, o.list_kind);
    load(s2, place(from, o.list_len));
    compare(index, s2);
    jump_if(AboveEqual, slow);
    decrement(s2);
    and_(s2, ~uint64_t(o.list_mask));
    sub(s0, index, s2);
    jump_if(Below, slow);
    compare32(kind, typed ? t.result : 0);
    jump_if(Unequal, typed ? slow : packed);
    {
      Cold cold(*this);
      if (!typed) {
        cc.bind(packed);
        load32(dtag, kind);
        compare32(dtag, ASM_T_FLOAT32);
        jump_if(Equal, slow);
        load(dpay, item_of(from, s0, 3, o.list_tail));
        jump(loaded);
      }
      cc.bind(slow);
      helper(o.list_get, t, true);
      exit_on_status(pc, pc);
      if (!typed) {
        load(dtag, tag_of(t.a));
        load(dpay, word_of(t.a));
        jump(loaded);
      } else {
        Label other = cc.new_label();
        forget(uint32_t(t.a));
        compare32(tag_of(t.a), t.result);
        jump_if(Unequal, other);
        load_payload(k, t.result, word_of(t.a));
        jump(loaded);
        cc.bind(other);
        leave_guard(t, pc + 1);
      }
    }
    if (typed) {
      load_payload(k, t.result, item_of(from, s0, 3, o.list_tail));
      cc.bind(loaded);
      now.loose = NONE;
      mark(t.a, t.result);
      return;
    }
    lsl(s0, s0, 4);
    load(dtag, item_of(from, s0, 0, o.list_tail));
    load(dpay, item_of(from, s0, 0, o.list_tail + 8));
    cc.bind(loaded);
    define_loose(t, pc + 1);
  }

  uint64_t window(uint32_t at, uint32_t n) const { return from(at) & ~from(at + n); }
  void make(const agc_asm_instr &t, uint32_t pc) {
    bool status = t.flags & ASM_STATUS;
    flush(window(t.at, t.n));
    if (status) before_call(pc);
    address(s1, t.a);
    if (t.flags & ASM_WITH_B) address(s2, t.b);
    if (t.flags & ASM_WITH_VM) call(t.p, vm, s1, s2, t.flags & ASM_WITH_Q ? t.q : uint64_t(t.x));
    else if (!(t.flags & ASM_WITH_B)) call(t.p, s1, uint64_t(t.x), t.q);
    else if (t.flags & ASM_Q_FIRST) call(t.p, s1, s2, t.q, uint64_t(t.x));
    else call(t.p, s1, s2, uint64_t(t.x), t.q);
    if (status && f.counted) load(left, next_stop());
    forget(uint32_t(t.a));
    if (status) exit_on_status(pc, pc + 1);
    define_frame(t, pc);
  }

  /* Builtins. */

  void plain(const agc_asm_instr &t, uint32_t pc) {
    bool one_char = t.flags & ASM_ONE_CHAR;
    flush(window(t.at, t.n));
    bool first = t.tb != ASM_T_VOID && proved(t.a) != t.tb, second = t.tc != ASM_T_VOID && proved(t.a + 1u) != t.tc;
    Label wrong;
    if (first || second || one_char) wrong = exit_at(AGC_JIT_EXIT_INTERPRET, pc);
    for (uint32_t k = 0; k < 2; k++) {
      uint8_t tag = k ? t.tc : t.tb;
      if (!(k ? second : first)) continue;
      compare32(tag_of(t.a + k), tag);
      jump_if(Unequal, wrong);
    }
    if (one_char) {
      load(s0, word_of(t.a));
      compare(place(s0, o.string_chars), Imm(1));
      jump_if(Unequal, wrong);
    }
    call(o.call_plain, vm, address(s1, t.a), t.p, t.q);
    define_frame(t, pc);
  }
  /* A leaf at native depth 0 takes the INTERPRET exit: with no native call to unwind, run_compiled's own call of it
     costs less than the catch. */
  void builtin(const agc_asm_instr &t, uint32_t pc) {
    if (t.op == ASM_LEAF) {
      jump_zero(depth, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    }
    before_call(pc);
    call(t.op == ASM_LEAF ? o.call_leaf : o.call_builtin, vm, address(s1, t.a), t.p, t.q);
    after_call(pc);
    exit_on_status(pc, pc + 1);
    define_frame(t, pc);
  }

  /* Calls of compiled code. */

  static FuncSignature code_signature() {
    FuncSignature signature(CallConvId::kCDecl);
    signature.set_ret(TypeId::kUInt64);
    for (int k = 0; k < 4; k++) signature.add_arg(TypeId::kUInt64);
    return signature;
  }
  /* Calls CODE with its registers at R[first]: its exit word lands in `out`, and the second result in `val`. */
  void invoke_code(const Gp &code, uint32_t first) {
    address(s1, first);
    address_of(s2, place(depth, 1));
    lsl(s2, s2, 32);
    if (f.synchronize) synchronize_fetch();
    InvokeNode *node = nullptr;
    if (cc.invoke(Out(node), code, code_signature()) != Error::kOk) return;
    node->detail().ret(1).init_reg(RegType::kGp64, SECOND, TypeId::kUInt64);
    node->set_arg(0, vm);
    node->set_arg(1, s1);
    node->set_arg(3, s2);
    node->set_ret(0, out);
    node->set_ret(1, val);
    now.loose = NONE;
  }
  /* What is not RETURNED comes to OTHER: a tail call is run, to go on at AGAIN, and any other exit goes up, with the
     registers that live after instruction PC in the frame. */
  void take_other(const Label &other, const Label &again, uint32_t first, uint32_t pc) {
    Cold cold(*this);
    Label up = cc.new_label();
    cc.bind(other);
    compare32(out, AGC_JIT_EXIT_TAILED);
    jump_if(Unequal, up);
    invoke_code(val, first);
    jump(again);
    cc.bind(up);
    flush(live(pc + 1));
    go();
  }
  /* Calls CODE and gives R[a] what it returns. */
  void call_code(const agc_asm_instr &t, uint32_t pc, const Gp &code, uint32_t first) {
    Label again = cc.new_label(), other = cc.new_label();
    invoke_code(code, first);
    cc.bind(again);
    after_call(pc);
    if (!t.guard) {
      compare8(out, AGC_JIT_EXIT_RETURNED);
      jump_if(Unequal, other);
      take_other(other, again, first, pc);
      lsr32(dtag, out, 8);
      move(dpay, val);
      define_loose(t, pc + 1);
      return;
    }
    Label odd = cc.new_label();
    compare32(out, AGC_JIT_EXIT_RETURNED | uint32_t(t.result) << 8);
    jump_if(Unequal, odd);
    {
      Cold cold(*this);
      cc.bind(odd);
      compare8(out, AGC_JIT_EXIT_RETURNED);
      jump_if(Unequal, other);
      store_returned(t.a);
      leave_guard(t, pc + 1);
    }
    take_other(other, again, first, pc);
    load_slot(slot(t.a), t.result, val);
    mark(t.a, t.result);
  }
  void store_returned(uint32_t a) {
    lsr32(out, out, 8);
    store(tag_of(a), out);
    store(word_of(a), val);
  }
  void need_depth(uint32_t status, uint32_t pc) {
    compare(depth, Imm(AGC_JIT_NATIVE_DEPTH));
    jump_if(AboveEqual, exit_at(status, pc));
  }
  /* s0 = &frames[frame_count] of the task in s1; the frame on top is the one before it. */
  void frames_end() {
    load32(s0, place(s1, o.frame_count));
    lsl(s0, s0, 5);
    add(s0, s0, place(s1, o.frames));
  }
  /* REGISTERS from R[first] on must not pass the end of the register file, for the task in s1. */
  void need_registers(uint32_t first, uint64_t registers, const Label &wrong) {
    load(s2, place(s1, o.reg_capacity));
    lsl(s2, s2, 4);
    add(s2, s2, place(s1, o.regs));
    address_of(s3, place(R, int32_t((first + registers) * 16)));
    compare(s3, s2);
    jump_if(Above, wrong);
  }
  /* val = the code of the function whose slot is SLOT, else to WRONG. */
  void load_code(uint64_t slot_, const Label &wrong) {
    set(val, slot_);
    load_acquire(val, val);
    jump_zero(val, wrong);
  }

  /* CALL: a native one when the callee has code and the task has room for its frame, its registers and one more depth
     without growing an array or failing, so that no pointer of a compiled caller moves. The frame is written as
     push_frame writes it. */
  void call_function(const agc_asm_instr &t, uint32_t pc) {
    need_depth(AGC_JIT_EXIT_CALL, pc);
    before_call(pc);
    Label wrong = exit_at(AGC_JIT_EXIT_CALL, pc);
    load_code(t.p, wrong);
    load(s1, place(vm, o.task));
    need_registers(t.a, t.q, wrong);
    load32(s0, place(s1, o.frame_count));
    compare32(s0, place(s1, o.frame_capacity));
    jump_if(AboveEqual, wrong);
    compare32(place(s1, o.depth), f.max_depth);
    jump_if(AboveEqual, wrong);
    lsl(s0, s0, 5);
    add(s0, s0, place(s1, o.frames));
    store32(place(s0, o.pc - 32), pc + 1);
    load32(s2, place(s0, o.base - 32));
    if (t.a) add32(s2, t.a);
    store32(place(s0, o.base), s2);
    store32(place(s0, o.ret), s2);
    store32(place(s0, o.function), t.x);
    store32(place(s0, o.pc), 0);
    store8(place(s0, o.tail), 0);
    store(place(s0, o.native), 0);
    increment32(place(s1, o.frame_count));
    increment32(place(s1, o.depth));
    call_code(t, pc, val, t.a);
  }
  /* agc_jit_call_value checks the value and the room and pushes the frame, or answers NULL with nothing changed. */
  void call_value(const agc_asm_instr &t, uint32_t pc) {
    need_depth(AGC_JIT_EXIT_CALL_VALUE, pc);
    before_call(pc);
    call(o.call_value, vm, address(s1, t.a), uint64_t(t.x), uint64_t(pc));
    jump_zero(s0, exit_at(AGC_JIT_EXIT_CALL_VALUE, pc));
    call_code(t, pc, s0, t.a + 1u);
  }
  /* A builtin that calls a block for each item: agc_jit_block_start and agc_jit_block_next each answer the code of the
     block to call, 0 when the call is over, or an exit. */
  void block(const agc_asm_instr &t, uint32_t pc) {
    Label dispatch = cc.new_label(), again = cc.new_label(), other = cc.new_label(), ended = cc.new_label(),
          done = cc.new_label();
    need_depth(AGC_JIT_EXIT_INTERPRET, pc);
    before_call(pc);
    call(o.block_start, vm, address(s1, t.a), t.p, t.q);
    forget(from(t.a));
    cc.bind(dispatch);
    compare(s0, Imm(AGC_JIT_BLOCK_CODE));
    jump_if(Below, ended);
    invoke_code(s0, t.a + 1u);
    cc.bind(again);
    compare8(out, AGC_JIT_EXIT_RETURNED);
    jump_if(Unequal, other);
    take_other(other, again, t.a + 1u, pc);
    store_returned(t.a);
    call(o.block_next, vm);
    jump(dispatch);
    {
      Cold cold(*this);
      Label restarts = cc.new_label();
      cc.bind(ended);
      jump_zero32(s0, done);
      flush(live(pc + 1));
      compare32(s0, AGC_JIT_BLOCK_RESTART);
      jump_if(Equal, restarts);
      set(s1, exit_word(0, pc));
      move32(out, s0);
      or_(out, out, s1);
      go();
      cc.bind(restarts);
      leave_after_c(AGC_JIT_EXIT_YIELD, AGC_JIT_PC_RESTART);
    }
    cc.bind(done);
    after_call(pc);
    define_frame(t, pc);
  }

  /* A tail call replaces the frame on top in place, as replace_frame does. The arguments go down one register at a
     time, which is right as R[k] is never above R[a + k]. */
  void move_arguments(const agc_asm_instr &t) {
    for (uint32_t k = 0; k < t.n; k++) {
      uint32_t r = t.at + k, s = slot(r);
      if (now.dirty & bit(r)) {
        store(tag_of(k), now.tags[s]);
        if (!(now.held & bit(r))) {
          set(s2, constants[s]);
          store(word_of(k), s2);
        } else if (now.tags[s] == ASM_T_FLOAT) store_real(word_of(k), real_of(s));
        else store(word_of(k), gp(s));
      } else if (t.at) {
        load(s2, tag_of(r));
        load(s3, word_of(r));
        store(tag_of(k), s2);
        store(word_of(k), s3);
      }
    }
  }
  Label tail_exit(const agc_asm_instr &t, uint32_t pc) {
    Label l = cc.new_label();
    Cold cold(*this);
    cc.bind(l);
    flush(live(pc));
    if (f.counter) call(o.count_tail, f.counter, t.p);
    leave_with(AGC_JIT_EXIT_TAIL_CALL, pc);
    return l;
  }
  void tail_call(const agc_asm_instr &t, uint32_t pc) {
    bool self = t.op == ASM_TAIL_SELF;
    reachable = false;
    if (t.n > AGC_JIT_TAIL_PARAMS) {
      jump(tail_exit(t, pc));
      return;
    }
    if (f.exact) flush(~uint64_t(0));
    if (self) flush(live(0) & from(t.n));
    else {
      Label wrong = tail_exit(t, pc);
      load_code(t.p, wrong);
      load(s1, place(vm, o.task));
      need_registers(0, t.q, wrong);
    }
    move_arguments(t);
    if (f.counted) store(next_stop(), left);
    load(s1, place(vm, o.task));
    frames_end();
    store32(place(s0, o.pc - 32), 0);
    store8(place(s0, o.tail - 32), 1);
    if (self) {
      climbs += height();
      jump(restart);
      return;
    }
    store32(place(s0, o.function - 32), t.x);
    set(out, exit_word(AGC_JIT_EXIT_TAILED, AGC_JIT_PC_RESTART));
    cc.ret(out, val);
  }

  /* RETURN R[a]: under a native call it pops the frame and answers RETURNED with the value. Else agc_jit_block_return
     first: when the frame returns to a block call that calls the same function again, the frame starts over. */
  void return_value(const agc_asm_instr &t, uint32_t pc) {
    Label outer = cc.new_label(), over = cc.new_label(), yields = cc.new_label();
    reachable = false;
    if (f.exact) flush(~uint64_t(0));
    if (f.counted) store(next_stop(), left);
    jump_zero(depth, outer);
    {
      Cold cold(*this);
      cc.bind(outer);
      flush(bit(t.a));
      call(o.block_return, vm, address(s1, t.a));
      jump_zero(s0, over);
      move(R, s0);
      compare8(place(vm, o.yield), 0);
      jump_if(Unequal, yields);
      climbs += height();
      jump(restart);
      cc.bind(over);
      leave_after_c(AGC_JIT_EXIT_RETURN, pc);
      cc.bind(yields);
      leave_after_c(AGC_JIT_EXIT_YIELD, AGC_JIT_PC_RESTART);
    }
    Gp x = in_register(word(t.a), val);
    if (t.tb != ASM_T_UNKNOWN) set32(out, AGC_JIT_EXIT_RETURNED | uint32_t(t.tb) << 8);
    else {
      if (now.loose == t.a) move32(out, dtag);
      else load32(out, tag_of(t.a));
      lsl32(out, out, 8);
      or32(out, AGC_JIT_EXIT_RETURNED);
    }
    load(s1, place(vm, o.task));
    decrement32(place(s1, o.frame_count));
    decrement32(place(s1, o.depth));
    cc.ret(out, x);
  }

  /* Jumps. */

  void branch(const agc_asm_instr &t, uint32_t pc) {
    if (t.tb != ASM_T_BOOL) check(t.a, t.tb, ASM_T_BOOL, exit_at(o.wrong_tag, pc));
    learn(t.a, t.tb, ASM_T_BOOL, live(pc + 1) | live(t.x));
    settle(t.x);
    compare_zero(word(t.a)); /* a constant too: both ways stay, as drop_unreached counts on */
    jump_when({Unequal}, t.flags & ASM_WHEN, labels[t.x]);
  }
  /* One unsigned compare for each run of variants with the same target. They beat an indirect jump, which some cores
     miss on a short pattern of variants. */
  void jump_variant(const agc_asm_instr &t, uint32_t pc) {
    const uint32_t *targets = f.targets + pc;
    if (t.tb != ASM_T_ENUM) check(t.a, t.tb, ASM_T_ENUM, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    for (uint32_t k = 0; k < t.c; k++) settle(targets[k]);
    passed += t.c;
    settle(t.x);
    Gp from = pointer(t.a, s0);
    load32(s0, place(from, o.enum_variant));
    if (t.b) sub32(s0, t.b);
    for (uint32_t k = 0; k < t.c; k++) {
      if (k + 1u < t.c && targets[k + 1] == targets[k]) continue;
      compare32(s0, k);
      jump_if(BelowEqual, labels[targets[k]]);
    }
    jump(labels[t.x]);
    reachable = false;
  }

  /* A STEP that the turn or the batch may not hold gives its steps back, and the interpreter runs it. */
  void step(const agc_asm_instr &t, uint32_t pc) {
    Label slow = cc.new_label();
    if (f.counted) sub(left, left, Imm(t.x));
    else subtract(next_stop(), t.x);
    jump_if(LessEqual, slow);
    Cold cold(*this);
    cc.bind(slow);
    if (f.counted) add(left, left, Imm(t.x));
    else add_back(next_stop(), t.x);
    flush(live(pc));
    leave_with(AGC_JIT_EXIT_STEP, pc);
  }

  /* The code of the instruction at PC; answers how many it took. */
  uint32_t instruction(uint32_t pc) {
    const agc_asm_instr &t = f.code[pc];
    agree(t);
    switch (t.op) {
      case ASM_SKIP: break;
      case ASM_LEAVE:
        jump(exit_at(t.status, pc));
        forget(from(t.a));
        reachable = false;
        break;
      case ASM_STEP: step(t, pc); break;
      case ASM_MOVE: copy(t, pc); break;
      case ASM_CONST: constant(t, pc); break;
      case ASM_GLOBAL:
        /* A slot is never written after the entry function; one never set holds Void. */
        set(s0, t.p);
        compare32(place(s0, 0), ASM_T_VOID);
        jump_if(Equal, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
        load_value(s0, 0);
        define_loose(t, pc + 1);
        break;
      case ASM_ADD:
      case ASM_SUB:
      case ASM_MUL: arithmetic(t, pc); break;
      case ASM_DIV:
      case ASM_MOD: division(t, pc); break;
      case ASM_NEG: negation(t, pc); break;
      case ASM_LT:
      case ASM_LE: return less(t, pc);
      case ASM_EQ:
      case ASM_NE: return equal(t, pc);
      case ASM_FADD:
      case ASM_FSUB:
      case ASM_FMUL:
      case ASM_FDIV:
      case ASM_FNEG:
      case ASM_FLT:
      case ASM_FLE: return real(t, pc);
      case ASM_TO_FLOAT: to_float(t, pc); break;
      case ASM_NOT: return negated(t, pc);
      case ASM_IS_VARIANT:
      case ASM_IS_OK: return question(t, pc);
      case ASM_LENGTH: length(t, pc); break;
      case ASM_BYTES_AT: bytes_at(t, pc); break;
      case ASM_LIST_GET: list_get(t, pc); break;
      case ASM_FIELD: field(t, pc); break;
      case ASM_PAYLOAD:
        item(object(t, ASM_T_ENUM, pc), o.enum_n, o.enum_payload, t.c, pc);
        define_loose(t, pc + 1);
        break;
      case ASM_RESULT_VALUE:
      case ASM_TRY: {
        Gp from = object(t, ASM_T_RESULT, pc);
        if (t.op == ASM_TRY) {
          compare8(place(from, o.result_ok), 0);
          jump_if(Equal, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
        }
        load_value(from, o.result_value);
        define_loose(t, pc + 1);
        break;
      }
      case ASM_HELPER:
        helper(t.p, t, t.flags & ASM_TWO);
        exit_on_status(pc, pc);
        forget(uint32_t(t.a));
        if (t.flags & ASM_CHARGED) exit_on_cost(pc);
        define_frame(t, pc);
        break;
      case ASM_MAKE: make(t, pc); break;
      case ASM_PLAIN: plain(t, pc); break;
      case ASM_BUILTIN:
      case ASM_LEAF: builtin(t, pc); break;
      case ASM_BLOCK: block(t, pc); break;
      case ASM_CALL: call_function(t, pc); break;
      case ASM_CALL_VALUE: call_value(t, pc); break;
      case ASM_TAIL_CALL:
      case ASM_TAIL_SELF: tail_call(t, pc); break;
      case ASM_JUMP:
        settle(t.x);
        jump(labels[t.x]);
        reachable = false;
        break;
      case ASM_BRANCH: branch(t, pc); break;
      case ASM_JUMP_VARIANT: jump_variant(t, pc); break;
      default: return_value(t, pc); break;
    }
    return 1;
  }

  void write_table(const Label &table) {
    uint32_t zero = 0;
    cc.align(AlignMode::kZero, 4);
    cc.bind(table);
    cc.embed_data_array(TypeId::kUInt32, &zero, 1, f.count);
  }
  /* The jump of a start at another pc than 0, through TABLE: for each pc, how far its stub is from the table. */
  void dispatch(const Label &elsewhere, const Label &table) {
    Cold cold(*this);
    cc.bind(elsewhere);
    JumpAnnotation *places = cc.new_jump_annotation();
    if (!places) return;
    places->add_label(missed);
    for (uint32_t pc = 0; pc < f.count; pc++)
      if (f.code[pc].entry) places->add_label(stubs[pc]);
    if (jump_by_table(table, at, places)) write_table(table);
    else table_after = true;
    cc.bind(missed);
    lsl(out, at, 32);
    or_(out, out, Imm(AGC_JIT_EXIT_INTERPRET));
    go();
  }

  /* The function, its registers and its labels; the cold code starts after the hot code. */
  bool begin() {
    FuncNode *function = cc.add_func(code_signature());
    if (!function) return false;
    function->detail().ret(1).init_reg(RegType::kGp64, SECOND, TypeId::kUInt64);
    for (Gp *r : {&vm, &R, &at, &depth, &left, &out, &val, &dtag, &dpay}) *r = cc.new_gp64();
    make_scratch();
    function->set_arg(0, vm);
    function->set_arg(1, R);
    function->set_arg(3, at);
    for (Label *l : {&restart, &leave, &missed}) *l = cc.new_label();
    for (uint32_t pc = 0; pc < f.count; pc++) {
      if (f.code[pc].target || f.code[pc].entry) labels[pc] = cc.new_label();
      if (f.code[pc].entry) stubs[pc] = cc.new_label();
    }
    BaseNode *hot = cc.cursor();
    cc.bind(cc.new_label());
    cold_end = cc.set_cursor(hot);
    return true;
  }
  /* Looks now and then whether the function is too much, and what its compile costs. */
  void weigh() {
    uint64_t nodes = cc._builder_arena.usage().used_size(), joins = 2 * climbed;
    if (nodes > MOST_NODES) refused = "nodes";
    if (joins > MOST_JOINS) refused = "joins";
    work = (nodes >> 12) + (refused ? 0 : joins / 2500); /* a refused one never gets to the dominators */
  }
  /* The whole function; TABLE is where its table of entries goes. False when it is `refused`. */
  bool generate(const Label &table) {
    Label elsewhere = cc.new_label(), wrong = cc.new_label();
    uint32_t looked = 0;
    if (!begin()) return false;
    lsr(depth, at, 32);
    jump_not_zero32(at, elsewhere);
    dispatch(elsewhere, table);
    cc.bind(restart);
    if (f.counted) load(left, next_stop());
    uint64_t known = numbers(0);
    each(known, [&](uint32_t k) {
      compare32(tag_of(f.registers[k]), tag_at(0, k));
      jump_if(Unequal, wrong);
      load_slot(k, tag_at(0, k), word_of(f.registers[k]));
    });
    if (known) {
      Cold cold(*this);
      cc.bind(wrong);
      leave_with(AGC_JIT_EXIT_INTERPRET, 0);
    }
    for (uint32_t pc = 0; pc < f.count;) {
      if (pc >= looked + 256) {
        looked = pc;
        weigh();
      }
      if (refused) return false;
      if (f.code[pc].target || f.code[pc].entry) label(pc);
      uint32_t width = reachable ? instruction(pc) : 1;
      pc += width;
      passed += width;
    }
    weigh();
    if (refused) return false;
    if (reachable) leave_with(AGC_JIT_EXIT_INTERPRET, f.count);
    cc.set_cursor(cold_end);
    cc.bind(leave);
    cc.ret(out);
    cc.end_func();
    if (table_after) write_table(table);
    return true;
  }
};

/* agc_asm_emit once. Answers FAR when it takes `far` jumps. */
constexpr size_t FAR = SIZE_MAX;
size_t write(const agc_asm_function *f, const agc_asm_layout *layout, uint8_t *(*place)(void *to, size_t size), void *to,
             agc_asm_report *report, bool far) {
  Failed failed;
  CodeHolder code; /* for any processor: asking for the features of this one is a data race between schedulers */
  if (code.init(Environment::host()) != Error::kOk) return 0;
  code.set_error_handler(&failed);
  Label *labels = static_cast<Label *>(malloc(size_t(f->count) * (2 * sizeof(Label) + sizeof(uint32_t))));
  if (!labels) return 0;
  for (size_t k = 0; k < 2 * size_t(f->count); k++) labels[k] = Label();
  memset(static_cast<void *>(labels + 2 * size_t(f->count)), 0xff, size_t(f->count) * sizeof(uint32_t));
  size_t size = 0;
  Generator g(*f, *layout, labels);
  g.far = far;
  /* Not Compiler(&code), which hides the error of this and then crashes in finalize. */
  if (code.attach(&g.cc) != Error::kOk) {
    free(labels);
    return 0;
  }
  Label table = g.cc.new_label();
  bool written = g.generate(table);
  report->work += g.work;
  if (!written) {
    if (g.refused) report->why = g.refused;
    free(labels);
    return 0;
  }
  if (failed.first == Error::kOk && g.cc.finalize() == Error::kOk && code.flatten() == Error::kOk &&
      code.resolve_cross_section_fixups() == Error::kOk && !code.has_unresolved_fixups() && !code.has_reloc_entries())
    size = code.code_size();
  if (Machine::SHORT_JUMPS && !far && failed.first == Error::kInvalidDisplacement) {
    free(labels);
    return FAR;
  }
  uint8_t *bytes = size ? place(to, size) : nullptr;
  if (size && !bytes) report->why = "size";
  if (!bytes || code.copy_flattened_data(bytes, size) != Error::kOk) size = 0;
  if (size) {
    uint64_t base = code.label_offset(table);
    for (uint32_t pc = 0; pc < f->count; pc++) {
      int32_t distance = int32_t(int64_t(code.label_offset(f->code[pc].entry ? g.stubs[pc] : g.missed) - base));
      memcpy(bytes + base + size_t(pc) * 4, &distance, 4);
    }
  }
  free(labels);
  return size;
}

}  // namespace

size_t agc_asm_emit(const agc_asm_function *f, const agc_asm_layout *layout, uint8_t *(*place)(void *to, size_t size),
                void *to, agc_asm_report *report) {
  *report = {"error", 0};
  size_t size = write(f, layout, place, to, report, false);
  return size == FAR ? write(f, layout, place, to, report, true) : size;
}
