/*
 * The machine code of the JIT (docs/vm/05-values-execution-builtins.md §6.4), for x86-64 and System V, with AsmJit. The
 * one C++ file of the VM: no exceptions, no RTTI and no C++ library, behind asmjit_emit.h.
 *
 * Every function is one function of x86::Compiler, which allocates the registers. What that decides:
 * - The code of a function is an ordinary C function, `exit code(vm, R, K, at)`, called for the frame on top. `at` is
 *   the pc to start at, with the depth of native calls in its high half. The Compiler owns the prologue, so there are
 *   no entries at fixed offsets: a start at another pc than 0 goes through a table of entry stubs, and only the pcs
 *   where an exit comes back have one. Any other pc answers INTERPRET, and the interpreter runs that one instruction.
 * - A native CALL is an invoke, and a RETURN to it gives RETURNED and the tag in eax and the payload in rdx.
 * - The Compiler cannot jump from one function into another. A TAIL_CALL of another function replaces the frame and
 *   returns TAILED with the code to run in rdx, to a loop at the call (or in run_compiled), so the C stack does not
 *   grow, but each one costs a return and an indirect call where a jump would do.
 * - Known numbers live in virtual registers and are written to the frame at an exit or where C reads them (`dirty`).
 *   Pointers stay in the frame, which the collector scans. The frames move only when the register file grows, which
 *   compiled code leaves to the interpreter.
 * - Exits and slow paths go to the end of the function, written at once with a second cursor, so each is made from the
 *   state of its moment. Scratch registers are few and used again: the allocator's sets grow with their number.
 */
#include "asmjit_emit.h"

#include <asmjit/x86.h>
#include <stdlib.h>
#include <string.h>

using namespace asmjit;
using x86::CondCode;
using x86::Gp;
using x86::Mem;
using x86::Vec;

namespace {

struct Failed : ErrorHandler {
  bool any = false;
  void handle_error(Error, const char *, BaseEmitter *) override { any = true; }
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
   with the square of the size of code made for it: this much takes about a second. A label where paths join counts all
   labels and instructions, which stand for the blocks. All exits join at `leave`, and there each counts twice the
   blocks between it and the entry before it, when another entry comes later (`rise`). */
constexpr uint64_t MOST_JOINS = 500000000;

constexpr uint64_t exit_word(uint32_t status, uint32_t pc) { return (uint64_t(pc) << 32) | status; }

struct Generator {
  const agc_asm_function &f;
  const agc_asm_layout &o;
  x86::Compiler cc;
  Gp vm, R, at, depth, left, out, val, dtag, dpay, s0, s1, s2, s3;
  Vec v0, v1;
  Gp ints[AGC_ASM_TRACKED];
  Vec floats[AGC_ASM_TRACKED];
  uint64_t constants[AGC_ASM_TRACKED];
  Label *labels, *stubs; /* of each instruction, invalid without one */
  Label restart, leave, missed;
  BaseNode *cold_end = nullptr;
  State now;
  bool reachable = true;
  const char *refused = nullptr;
  uint64_t work = 0;
  /* For MOST_JOINS: the instructions so far; `blocks()` at the last start of the code (an entry); the height of each
     label over it, from the jumps so far; and the climbs of the exits since then, and of those before. */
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

  Mem tag_of(uint32_t r) { return x86::dword_ptr(R, int32_t(r) * 16); }
  Mem tag_word(uint32_t r) { return x86::qword_ptr(R, int32_t(r) * 16); }
  Mem word_of(uint32_t r) { return x86::qword_ptr(R, int32_t(r) * 16 + 8); }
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
  Vec &xmm(uint32_t k) {
    if (!floats[k].is_valid()) floats[k] = cc.new_xmm_sd();
    return floats[k];
  }
  void load_slot(uint32_t k, uint8_t tag, const Operand &word) {
    if (tag != ASM_T_FLOAT) cc.emit(x86::Inst::kIdMov, gp(k), word);
    else if (word.is_reg()) cc.movq(xmm(k), word.as<Gp>());
    else cc.movsd(xmm(k), word.as<Mem>());
    now.tags[k] = now.known[k] = tag;
    now.held |= uint64_t(1) << k;
    now.fixed &= ~(uint64_t(1) << k);
  }
  /* A constant of the state gets its machine register. */
  void settle_constant(uint32_t k) {
    if (now.tags[k] != ASM_T_FLOAT) cc.mov(gp(k), Imm(int64_t(constants[k])));
    else if (constants[k]) cc.movsd(xmm(k), cc.new_uint64_const(ConstPoolScope::kLocal, constants[k]));
    else cc.xorps(xmm(k), xmm(k));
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
      cc.mov(tag_word(r), Imm(now.tags[k]));
      if (!(now.held >> k & 1)) {
        int64_t v = int64_t(constants[k]);
        if (v == int32_t(v)) cc.mov(word_of(r), Imm(v));
        else {
          cc.mov(s3, Imm(v));
          cc.mov(word_of(r), s3);
        }
      } else if (now.tags[k] == ASM_T_FLOAT) cc.movsd(word_of(r), xmm(k));
      else cc.mov(word_of(r), gp(k));
    });
    now.dirty &= ~set;
  }

  /* Exits. */

  Mem next_stop() { return x86::qword_ptr(vm, o.next_stop); }
  void go() {
    climbs += height();
    cc.jmp(leave);
  }
  void leave_with(uint32_t status, uint32_t pc) {
    if (f.counted) cc.mov(next_stop(), left);
    leave_after_c(status, pc);
  }
  /* The same after C that may have changed next_stop, for example to end the turn: `left` is older than memory. */
  void leave_after_c(uint32_t status, uint32_t pc) {
    cc.mov(out, Imm(int64_t(exit_word(status, pc))));
    go();
  }
  /* The place of the exit STATUS at PC. The registers that live before instruction LIVES go to the frame first; UNDO,
     when given, is the ADD or SUB of X and Y to take back before that. */
  Label exit(uint32_t status, uint32_t pc, uint32_t lives, InstId undo = 0, const Gp *x = nullptr,
             const Operand *y = nullptr) {
    Label l = cc.new_label();
    Cold cold(*this);
    cc.bind(l);
    if (undo) cc.emit(undo, *x, *y);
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
    cc.test(s0.r32(), s0.r32());
    cc.jnz(l);
    Cold cold(*this);
    cc.bind(l);
    flush(live(lives));
    if (f.counted) cc.mov(next_stop(), left);
    cc.mov(s1, Imm(int64_t(exit_word(0, pc))));
    cc.mov(out.r32(), s0.r32());
    cc.or_(out, s1);
    go();
  }
  /* A turn cost that a helper left is applied by the interpreter. */
  void exit_on_cost(uint32_t pc) {
    cc.mov(s0, x86::qword_ptr(vm, o.task));
    cc.cmp(x86::qword_ptr(s0, o.turn_cost), 0);
    cc.jne(exit_after(AGC_JIT_EXIT_COST, pc));
  }

  /* Calls of C, whose answer lands in s0. */

  static void set_arg(InvokeNode *call, uint32_t k, const Gp &x) { call->set_arg(k, x); }
  static void set_arg(InvokeNode *call, uint32_t k, uint64_t x) { call->set_arg(k, Imm(int64_t(x))); }
  template <typename... Args> void call(uint64_t fn, const Args &...args) {
    FuncSignature signature(CallConvId::kCDecl);
    signature.set_ret(TypeId::kUInt64);
    for (size_t k = 0; k < sizeof...(args); k++) signature.add_arg(TypeId::kUInt64);
    InvokeNode *node = nullptr;
    cc.mov(s0, Imm(int64_t(fn)));
    if (cc.invoke(Out(node), s0, signature) != Error::kOk) return;
    uint32_t k = 0;
    (set_arg(node, k++, args), ...);
    node->set_ret(0, s0);
    now.loose = NONE;
  }
  Gp &address(Gp &to, uint32_t r) {
    cc.lea(to, tag_word(r));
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
    if (f.counted) cc.mov(next_stop(), left);
  }
  void after_call(uint32_t pc) {
    forget(from(f.code[pc].a));
    now.loose = NONE;
    if (f.counted) cc.mov(left, next_stop());
  }

  /* Reading registers. */

  /* The payload of R[r] as an operand: a constant that fits an instruction, a machine register or the frame. */
  Operand word(uint32_t r) {
    uint32_t k = slot(r);
    if (k < AGC_ASM_TRACKED) {
      bool real = now.tags[k] == ASM_T_FLOAT;
      if (now.fixed >> k & 1 && !real) {
        int64_t constant = int64_t(constants[k]);
        if (constant == int32_t(constant)) return Imm(constant);
      }
      if (now.fixed >> k & 1 && !(now.held >> k & 1)) settle_constant(k);
      if (now.held >> k & 1) return real ? Operand(xmm(k)) : Operand(gp(k));
    }
    if (now.loose == r) return dpay;
    return word_of(r);
  }
  Gp in_register(const Operand &x, Gp &scratch) {
    if (x.is_gp()) return x.as<Gp>();
    if (x.is_vec()) cc.movq(scratch, x.as<Vec>());
    else cc.emit(x86::Inst::kIdMov, scratch, x);
    return scratch;
  }
  Gp pointer(uint32_t r, Gp &scratch) { return in_register(word(r), scratch); }
  Vec real_register(const Operand &x, Vec &scratch) {
    if (x.is_vec()) return x.as<Vec>();
    if (x.is_gp()) cc.movq(scratch, x.as<Gp>());
    else cc.movsd(scratch, x.as<Mem>());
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
    if (now.loose == r) cc.cmp(dtag.r32(), Imm(tag));
    else cc.cmp(tag_of(r), Imm(tag));
    cc.jne(wrong);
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
      if (x.id() != gp(slot(a)).id()) cc.mov(gp(slot(a)), x);
      mark(a, tag);
      return;
    }
    cc.mov(tag_word(a), Imm(tag));
    cc.mov(word_of(a), x);
    if (now.loose == a) now.loose = NONE;
  }
  void define(uint32_t a, const Vec &x) {
    if (bit(a)) {
      if (x.id() != xmm(slot(a)).id()) cc.movaps(xmm(slot(a)), x);
      mark(a, ASM_T_FLOAT);
      return;
    }
    cc.mov(tag_word(a), Imm(ASM_T_FLOAT));
    cc.movsd(word_of(a), x);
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
    cc.mov(tag_word(a), dtag);
    cc.mov(word_of(a), dpay);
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
    cc.cmp(dtag.r32(), Imm(t.result));
    cc.jne(other);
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
      cc.cmp(tag_of(t.a), Imm(t.result));
      cc.jne(other);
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
      cc.cmp(tag_of(r), Imm(now.known[k]));
      cc.jne(missed);
      if (!(now.fixed >> k & 1)) return;
      cc.mov(s0, Imm(int64_t(constants[k])));
      cc.cmp(word_of(r), s0);
      cc.jne(missed);
    });
    each(now.held, [&](uint32_t k) { load_slot(k, now.tags[k], word_of(f.registers[k])); });
    if (now.loose != NONE) {
      cc.mov(dtag, tag_word(now.loose));
      cc.mov(dpay, word_of(now.loose));
    }
    if (f.counted) cc.mov(left, next_stop());
    cc.jmp(labels[pc]);
  }
  /* The next code is TO blocks over an entry. When that is lower than the code before it, each exit of that code has its
     own way up from `leave`; else they all are on one. */
  void rise(uint64_t to) {
    if (to >= height()) return;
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
      if (t.entry) rise(0);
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
    if (t.op != ASM_SUB && b != t.a && (c == t.a || word(b).is_imm())) {
      b = t.c;
      c = t.b;
    }
    Operand x = word(b), y = word(c);
    Gp r = room(t);
    if (t.op == ASM_MUL && y.is_imm() && !x.is_imm()) {
      cc.emit(x86::Inst::kIdImul, r, x, y);
      cc.jo(exit_at(o.overflow, pc));
    } else {
      InstId id = t.op == ASM_ADD ? x86::Inst::kIdAdd : t.op == ASM_SUB ? x86::Inst::kIdSub : x86::Inst::kIdImul;
      if (t.op != ASM_MUL && b == t.a && b != c && bit(b) && x.is_gp() && x.id() == gp(slot(b)).id()) {
        r = x.as<Gp>();
        cc.emit(id, r, y);
        cc.jo(exit(o.overflow, pc, pc, t.op == ASM_ADD ? x86::Inst::kIdSub : x86::Inst::kIdAdd, &r, &y));
      } else {
        cc.emit(x86::Inst::kIdMov, r, x);
        cc.emit(id, r, y);
        cc.jo(exit_at(o.overflow, pc));
      }
    }
    define(t.a, ASM_T_INT, r);
  }

  void negate(const agc_asm_instr &t, uint32_t pc) {
    need_ints(t, pc, false);
    Gp r = room(t, false);
    cc.emit(x86::Inst::kIdMov, r, word(t.b));
    cc.neg(r);
    cc.jo(exit_at(o.overflow, pc));
    define(t.a, ASM_T_INT, r);
  }

  /* x / 2^SHIFT or its rest, rounded to zero. */
  void divide_by_power(const agc_asm_instr &t, int shift) {
    Gp x = in_register(word(t.b), s1);
    cc.mov(s0, x);
    cc.sar(s0, 63);
    cc.shr(s0, 64 - shift);
    cc.add(s0, x);
    if (t.op == ASM_DIV) {
      cc.sar(s0, shift);
      define(t.a, ASM_T_INT, s0);
      return;
    }
    cc.shr(s0, shift);
    cc.shl(s0, shift);
    cc.mov(s2, x);
    cc.sub(s2, s0);
    define(t.a, ASM_T_INT, s2);
  }
  /* DIV and MOD, which round to zero. idiv traps on the smallest Int by -1: the quotient is then the negation, which
     overflows, and the rest 0. */
  void divide(const agc_asm_instr &t, uint32_t pc) {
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
    if (!fixed) {
      cc.test(y, y);
      cc.jz(exit_at(o.division_by_zero, pc));
    }
    cc.emit(x86::Inst::kIdMov, s0, word(t.b));
    if (!fixed) {
      cc.cmp(y, -1);
      cc.je(minus);
      Cold cold(*this);
      cc.bind(minus);
      if (mod) cc.xor_(s0.r32(), s0.r32());
      else {
        cc.neg(s0);
        cc.jo(exit_at(o.overflow, pc));
      }
      cc.jmp(done);
    }
    cc.cqo(s1, s0);
    cc.idiv(s1, s0, y);
    if (mod) cc.mov(s0, s1);
    cc.bind(done);
    define(t.a, ASM_T_INT, s0);
  }

  /* The condition of a compare. With `parity` a NaN, which sets the parity flag, makes E false and NE true. */
  struct Compared {
    CondCode yes;
    bool parity;
  };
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
    bool equal = by.yes == CondCode::kE;
    if (!fused) {
      cc.set(by.yes, s0.r8());
      if (by.parity) {
        cc.set(equal ? CondCode::kNP : CondCode::kP, s1.r8());
        cc.emit(equal ? x86::Inst::kIdAnd : x86::Inst::kIdOr, s0.r8(), s1.r8());
      }
      cc.movzx(s0.r32(), s0.r8());
      define(t.a, ASM_T_BOOL, s0);
      return 1;
    }
    const agc_asm_instr &j = f.code[pc + 1];
    bool when = j.flags & ASM_WHEN;
    Label to = labels[j.x];
    if (!by.parity) cc.j(when ? by.yes : x86::negate_cond(by.yes), to);
    else if (equal != when) {
      cc.jne(to);
      cc.jp(to);
    } else {
      Label no = cc.new_label();
      cc.jp(no);
      cc.je(to);
      cc.bind(no);
    }
    forget(uint32_t(t.a));
    return 2;
  }
  void compare_words(uint32_t b, uint32_t c) {
    Operand x = word(b), y = word(c);
    if (x.is_imm() || (x.is_mem() && y.is_mem())) x = in_register(x, s0);
    cc.emit(x86::Inst::kIdCmp, x, y);
  }
  /* x < y is asked as y > x, since a NaN sets the carry. */
  Compared compare_reals(const agc_asm_instr &t) {
    bool order = t.op == ASM_FLT || t.op == ASM_FLE;
    Vec x = real_register(word(order ? t.c : t.b), v0);
    cc.emit(x86::Inst::kIdUcomisd, x, real_word(order ? t.b : t.c, v1));
    if (order) return {t.op == ASM_FLT ? CondCode::kA : CondCode::kAE, false};
    return {t.op == ASM_EQ ? CondCode::kE : CondCode::kNE, true};
  }

  uint32_t less(const agc_asm_instr &t, uint32_t pc) {
    need_ints(t, pc, true);
    bool fused = fuses(pc);
    compare_words(t.b, t.c);
    return conclude(t, pc, fused, {t.op == ASM_LT ? CondCode::kL : CondCode::kLE, false});
  }

  uint32_t equal(const agc_asm_instr &t, uint32_t pc) {
    Compared by = {t.op == ASM_EQ ? CondCode::kE : CondCode::kNE, false};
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
      if (bit(t.a)) cc.mov(gp(slot(t.a)), word_of(t.a));
      cc.jmp(done);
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
      Operand x = word(t.b);
      if (x.is_vec()) cc.movq(s0, x.as<Vec>());
      else cc.emit(x86::Inst::kIdMov, s0, x);
      cc.btc(s0, 63);
      Vec r = bit(t.a) ? xmm(slot(t.a)) : v0;
      cc.movq(r, s0);
      define(t.a, r);
      return 1;
    }
    static constexpr InstId ids[] = {x86::Inst::kIdAddsd, x86::Inst::kIdSubsd, x86::Inst::kIdMulsd,
                                     x86::Inst::kIdDivsd};
    uint32_t b = t.b, c = t.c;
    if ((t.op == ASM_FADD || t.op == ASM_FMUL) && c == t.a && b != t.a) {
      b = t.c;
      c = t.b;
    }
    if (t.op == ASM_FDIV && !(now.fixed & bit(c) && constants[slot(c)] << 1)) {
      Vec y = real_register(word(c), v1);
      Label fine = cc.new_label();
      cc.xorps(v0, v0);
      cc.ucomisd(y, v0);
      cc.jne(fine);
      cc.jnp(exit_at(o.division_by_zero, pc));
      cc.bind(fine);
    }
    Operand x = word(b), y = real_word(c, v1);
    Vec r = bit(t.a) && (t.a == b || t.a != c) ? xmm(slot(t.a)) : v0;
    if (!x.is_vec()) real_register(x, r);
    else if (x.id() != r.id()) cc.movaps(r, x.as<Vec>());
    cc.emit(ids[t.op - ASM_FADD], r, y);
    define(t.a, r);
    return 1;
  }

  void to_float(const agc_asm_instr &t, uint32_t pc) {
    if (t.tb != ASM_T_INT) check(t.b, t.tb, ASM_T_INT, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    Operand x = word(t.b);
    if (x.is_imm()) x = in_register(x, s0);
    Vec r = bit(t.a) ? xmm(slot(t.a)) : v0;
    cc.xorps(r, r);
    cc.emit(x86::Inst::kIdCvtsi2sd, r, x);
    define(t.a, r);
  }

  uint32_t negated(const agc_asm_instr &t, uint32_t pc) {
    if (t.tb != ASM_T_BOOL) check(t.b, t.tb, ASM_T_BOOL, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    learn(t.b, t.tb, ASM_T_BOOL, live(pc + 1));
    bool fused = fuses(pc);
    Operand x = word(t.b);
    if (x.is_mem()) cc.cmp(x.as<Mem>(), 0);
    else {
      Gp r = in_register(x, s0);
      cc.test(r, r);
    }
    return conclude(t, pc, fused, {CondCode::kE, false});
  }

  /* Moves and reads of objects. */

  /* A number that nothing reads is not written. */
  bool dead(const agc_asm_instr &t, uint32_t pc) {
    if (!bit(t.a) || live(pc + 1) & bit(t.a)) return false;
    forget(uint32_t(t.a));
    return true;
  }
  void move(const agc_asm_instr &t, uint32_t pc) {
    if ((t.a == t.b && !t.guard) || dead(t, pc)) return;
    if (!number(t.tb)) {
      if (now.loose != t.b) {
        cc.mov(dtag, tag_word(t.b));
        cc.mov(dpay, word_of(t.b));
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
    cc.mov(s0, Imm(int64_t(t.p)));
    load_value(s0, 0);
    define_loose(t, pc + 1, t.result);
  }
  void load_value(const Gp &base, int32_t offset) {
    cc.mov(dtag, x86::qword_ptr(base, offset));
    cc.mov(dpay, x86::qword_ptr(base, offset + 8));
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
    cc.cmp(x86::dword_ptr(from, count), Imm(index));
    cc.jbe(exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    load_value(from, first + int32_t(index) * 16);
  }
  void field(const agc_asm_instr &t, uint32_t pc) {
    Gp from = object(t, ASM_T_STRUCT, pc);
    Label wrong;
    if (t.x) wrong = exit_at(AGC_JIT_EXIT_INTERPRET, pc);
    for (uint32_t k = 0; k < t.x; k++) {
      uint32_t index = f.code[pc + k].c;
      int32_t offset = o.struct_fields + int32_t(index) * 16;
      cc.cmp(x86::dword_ptr(from, o.struct_n), Imm(index));
      cc.jbe(wrong);
      cc.cmp(x86::dword_ptr(from, offset), Imm(ASM_T_STRUCT));
      cc.jne(wrong);
      cc.mov(s0, x86::qword_ptr(from, offset + 8));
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
    if (variant) cc.cmp(x86::dword_ptr(from, o.enum_variant), Imm(t.c));
    else cc.cmp(x86::byte_ptr(from, o.result_ok), 0);
    return conclude(t, pc, fused, {variant ? CondCode::kE : CondCode::kNE, false});
  }

  void length(const agc_asm_instr &t, uint32_t pc) {
    Gp from = object(t.b, t.tb, uint8_t(t.x), t.status, pc);
    Gp r = bit(t.a) ? gp(slot(t.a)) : s0;
    cc.mov(r, x86::qword_ptr(from, o.list_len));
    define(t.a, ASM_T_INT, r);
  }
  /* An index outside the bytes, where a negative one is above every length as unsigned, fails in the interpreter. */
  void bytes_at(const agc_asm_instr &t, uint32_t pc) {
    Label wrong = exit_at(AGC_JIT_EXIT_INTERPRET, pc);
    check(t.b, t.tb, ASM_T_BYTES, wrong);
    check(t.c, t.tc, ASM_T_INT, wrong);
    Gp from = pointer(t.b, s1), index = in_register(word(t.c), s0);
    cc.cmp(index, x86::qword_ptr(from, o.list_len));
    cc.jae(wrong);
    cc.movzx(s0.r32(), x86::byte_ptr(from, index, 0, o.bytes_data));
    define(t.a, ASM_T_INT, s0);
  }

  void load_payload(uint32_t k, uint8_t tag, const Mem &word) {
    if (tag == ASM_T_FLOAT) cc.movsd(xmm(k), word);
    else cc.mov(gp(k), word);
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
    Mem kind = x86::dword_ptr(from, o.list_kind);
    cc.mov(s2, x86::qword_ptr(from, o.list_len));
    cc.cmp(index, s2);
    cc.jae(slow);
    cc.dec(s2);
    cc.and_(s2, Imm(~int64_t(o.list_mask)));
    if (index.id() != s0.id()) cc.mov(s0, index);
    cc.sub(s0, s2);
    cc.jb(slow);
    cc.cmp(kind, Imm(typed ? t.result : 0));
    cc.jne(typed ? slow : packed);
    {
      Cold cold(*this);
      if (!typed) {
        cc.bind(packed);
        cc.mov(dtag.r32(), kind);
        cc.cmp(dtag.r32(), Imm(ASM_T_FLOAT32));
        cc.je(slow);
        cc.mov(dpay, x86::qword_ptr(from, s0, 3, o.list_tail));
        cc.jmp(loaded);
      }
      cc.bind(slow);
      helper(o.list_get, t, true);
      exit_on_status(pc, pc);
      if (!typed) {
        cc.mov(dtag, tag_word(t.a));
        cc.mov(dpay, word_of(t.a));
        cc.jmp(loaded);
      } else {
        Label other = cc.new_label();
        forget(uint32_t(t.a));
        cc.cmp(tag_of(t.a), Imm(t.result));
        cc.jne(other);
        load_payload(k, t.result, word_of(t.a));
        cc.jmp(loaded);
        cc.bind(other);
        leave_guard(t, pc + 1);
      }
    }
    if (typed) {
      load_payload(k, t.result, x86::qword_ptr(from, s0, 3, o.list_tail));
      cc.bind(loaded);
      now.loose = NONE;
      mark(t.a, t.result);
      return;
    }
    cc.shl(s0, 4);
    cc.mov(dtag, x86::qword_ptr(from, s0, 0, o.list_tail));
    cc.mov(dpay, x86::qword_ptr(from, s0, 0, o.list_tail + 8));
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
    if (status && f.counted) cc.mov(left, next_stop());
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
      cc.cmp(tag_of(t.a + k), Imm(tag));
      cc.jne(wrong);
    }
    if (one_char) {
      cc.mov(s0, word_of(t.a));
      cc.cmp(x86::qword_ptr(s0, o.string_chars), 1);
      cc.jne(wrong);
    }
    call(o.call_plain, vm, address(s1, t.a), t.p, t.q);
    define_frame(t, pc);
  }
  /* A leaf at native depth 0 takes the INTERPRET exit: with no native call to unwind, run_compiled's own call of it
     costs less than the catch. */
  void builtin(const agc_asm_instr &t, uint32_t pc) {
    if (t.op == ASM_LEAF) {
      cc.test(depth, depth);
      cc.jz(exit_at(AGC_JIT_EXIT_INTERPRET, pc));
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
  /* Calls CODE with its registers at R[first]: its exit word lands in `out`, and what it has in rdx in `val`. */
  void invoke_code(const Gp &code, uint32_t first) {
    address(s1, first);
    cc.lea(s2, x86::ptr(depth, 1));
    cc.shl(s2, 32);
    InvokeNode *node = nullptr;
    if (cc.invoke(Out(node), code, code_signature()) != Error::kOk) return;
    node->detail().ret(1).init_reg(RegType::kGp64, Gp::kIdDx, TypeId::kUInt64);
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
    cc.cmp(out.r32(), Imm(AGC_JIT_EXIT_TAILED));
    cc.jne(up);
    invoke_code(val, first);
    cc.jmp(again);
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
      cc.cmp(out.r8(), Imm(AGC_JIT_EXIT_RETURNED));
      cc.jne(other);
      take_other(other, again, first, pc);
      cc.mov(dtag.r32(), out.r32());
      cc.shr(dtag.r32(), 8);
      cc.mov(dpay, val);
      define_loose(t, pc + 1);
      return;
    }
    Label odd = cc.new_label();
    cc.cmp(out.r32(), Imm(AGC_JIT_EXIT_RETURNED | uint32_t(t.result) << 8));
    cc.jne(odd);
    {
      Cold cold(*this);
      cc.bind(odd);
      cc.cmp(out.r8(), Imm(AGC_JIT_EXIT_RETURNED));
      cc.jne(other);
      store_returned(t.a);
      leave_guard(t, pc + 1);
    }
    take_other(other, again, first, pc);
    load_slot(slot(t.a), t.result, val);
    mark(t.a, t.result);
  }
  void store_returned(uint32_t a) {
    cc.shr(out.r32(), 8);
    cc.mov(tag_word(a), out);
    cc.mov(word_of(a), val);
  }
  void need_depth(uint32_t status, uint32_t pc) {
    cc.cmp(depth, Imm(AGC_JIT_NATIVE_DEPTH));
    cc.jae(exit_at(status, pc));
  }
  /* s0 = &frames[frame_count] of the task in s1; the frame on top is the one before it. */
  void frames_end() {
    cc.mov(s0.r32(), x86::dword_ptr(s1, o.frame_count));
    cc.shl(s0, 5);
    cc.add(s0, x86::qword_ptr(s1, o.frames));
  }
  /* REGISTERS from R[first] on must not pass the end of the register file, for the task in s1. */
  void need_registers(uint32_t first, uint64_t registers, const Label &wrong) {
    cc.mov(s2, x86::qword_ptr(s1, o.reg_capacity));
    cc.shl(s2, 4);
    cc.add(s2, x86::qword_ptr(s1, o.regs));
    cc.lea(s3, x86::ptr(R, int32_t((first + registers) * 16)));
    cc.cmp(s3, s2);
    cc.ja(wrong);
  }
  /* val = the code of the function whose slot is SLOT, else to WRONG. */
  void load_code(uint64_t slot_, const Label &wrong) {
    cc.mov(val, Imm(int64_t(slot_)));
    cc.mov(val, x86::qword_ptr(val));
    cc.test(val, val);
    cc.jz(wrong);
  }

  /* CALL: a native one when the callee has code and the task has room for its frame, its registers and one more depth
     without growing an array or failing, so that no pointer of a compiled caller moves. The frame is written as
     push_frame writes it. */
  void call_function(const agc_asm_instr &t, uint32_t pc) {
    need_depth(AGC_JIT_EXIT_CALL, pc);
    before_call(pc);
    Label wrong = exit_at(AGC_JIT_EXIT_CALL, pc);
    load_code(t.p, wrong);
    cc.mov(s1, x86::qword_ptr(vm, o.task));
    need_registers(t.a, t.q, wrong);
    cc.mov(s0.r32(), x86::dword_ptr(s1, o.frame_count));
    cc.cmp(s0.r32(), x86::dword_ptr(s1, o.frame_capacity));
    cc.jae(wrong);
    cc.cmp(x86::dword_ptr(s1, o.depth), Imm(f.max_depth));
    cc.jae(wrong);
    cc.shl(s0, 5);
    cc.add(s0, x86::qword_ptr(s1, o.frames));
    cc.mov(x86::dword_ptr(s0, o.pc - 32), Imm(pc + 1));
    cc.mov(s2.r32(), x86::dword_ptr(s0, o.base - 32));
    if (t.a) cc.add(s2.r32(), Imm(t.a));
    cc.mov(x86::dword_ptr(s0, o.base), s2.r32());
    cc.mov(x86::dword_ptr(s0, o.ret), s2.r32());
    cc.mov(x86::dword_ptr(s0, o.function), Imm(t.x));
    cc.mov(x86::dword_ptr(s0, o.pc), 0);
    cc.mov(x86::byte_ptr(s0, o.tail), 0);
    cc.mov(x86::qword_ptr(s0, o.native), 0);
    cc.inc(x86::dword_ptr(s1, o.frame_count));
    cc.inc(x86::dword_ptr(s1, o.depth));
    call_code(t, pc, val, t.a);
  }
  /* agc_jit_call_value checks the value and the room and pushes the frame, or answers NULL with nothing changed. */
  void call_value(const agc_asm_instr &t, uint32_t pc) {
    need_depth(AGC_JIT_EXIT_CALL_VALUE, pc);
    before_call(pc);
    call(o.call_value, vm, address(s1, t.a), uint64_t(t.x), uint64_t(pc));
    cc.test(s0, s0);
    cc.jz(exit_at(AGC_JIT_EXIT_CALL_VALUE, pc));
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
    cc.cmp(s0, Imm(AGC_JIT_BLOCK_CODE));
    cc.jb(ended);
    invoke_code(s0, t.a + 1u);
    cc.bind(again);
    cc.cmp(out.r8(), Imm(AGC_JIT_EXIT_RETURNED));
    cc.jne(other);
    take_other(other, again, t.a + 1u, pc);
    store_returned(t.a);
    call(o.block_next, vm);
    cc.jmp(dispatch);
    {
      Cold cold(*this);
      Label restarts = cc.new_label();
      cc.bind(ended);
      cc.test(s0.r32(), s0.r32());
      cc.jz(done);
      flush(live(pc + 1));
      cc.cmp(s0.r32(), Imm(AGC_JIT_BLOCK_RESTART));
      cc.je(restarts);
      cc.mov(s1, Imm(int64_t(exit_word(0, pc))));
      cc.mov(out.r32(), s0.r32());
      cc.or_(out, s1);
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
        cc.mov(tag_word(k), Imm(now.tags[s]));
        if (!(now.held & bit(r))) {
          cc.mov(s2, Imm(int64_t(constants[s])));
          cc.mov(word_of(k), s2);
        } else if (now.tags[s] == ASM_T_FLOAT) cc.movsd(word_of(k), xmm(s));
        else cc.mov(word_of(k), gp(s));
      } else if (t.at) {
        cc.mov(s2, tag_word(r));
        cc.mov(s3, word_of(r));
        cc.mov(tag_word(k), s2);
        cc.mov(word_of(k), s3);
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
      cc.jmp(tail_exit(t, pc));
      return;
    }
    if (f.exact) flush(~uint64_t(0));
    if (self) flush(live(0) & from(t.n));
    else {
      Label wrong = tail_exit(t, pc);
      load_code(t.p, wrong);
      cc.mov(s1, x86::qword_ptr(vm, o.task));
      need_registers(0, t.q, wrong);
    }
    move_arguments(t);
    if (f.counted) cc.mov(next_stop(), left);
    cc.mov(s1, x86::qword_ptr(vm, o.task));
    frames_end();
    cc.mov(x86::dword_ptr(s0, o.pc - 32), 0);
    cc.mov(x86::byte_ptr(s0, o.tail - 32), 1);
    if (self) {
      cc.jmp(restart);
      return;
    }
    cc.mov(x86::dword_ptr(s0, o.function - 32), Imm(t.x));
    cc.mov(out, Imm(int64_t(exit_word(AGC_JIT_EXIT_TAILED, AGC_JIT_PC_RESTART))));
    cc.ret(out, val);
  }

  /* RETURN R[a]: under a native call it pops the frame and answers RETURNED with the value. Else agc_jit_block_return
     first: when the frame returns to a block call that calls the same function again, the frame starts over. */
  void return_value(const agc_asm_instr &t, uint32_t pc) {
    Label outer = cc.new_label(), over = cc.new_label(), yields = cc.new_label();
    reachable = false;
    if (f.exact) flush(~uint64_t(0));
    if (f.counted) cc.mov(next_stop(), left);
    cc.test(depth, depth);
    cc.jz(outer);
    {
      Cold cold(*this);
      cc.bind(outer);
      flush(bit(t.a));
      call(o.block_return, vm, address(s1, t.a));
      cc.test(s0, s0);
      cc.jz(over);
      cc.mov(R, s0);
      cc.cmp(x86::byte_ptr(vm, o.yield), 0);
      cc.jne(yields);
      cc.jmp(restart);
      cc.bind(over);
      leave_after_c(AGC_JIT_EXIT_RETURN, pc);
      cc.bind(yields);
      leave_after_c(AGC_JIT_EXIT_YIELD, AGC_JIT_PC_RESTART);
    }
    Gp x = in_register(word(t.a), val);
    if (t.tb != ASM_T_UNKNOWN) cc.mov(out.r32(), Imm(AGC_JIT_EXIT_RETURNED | uint32_t(t.tb) << 8));
    else {
      if (now.loose == t.a) cc.mov(out.r32(), dtag.r32());
      else cc.mov(out.r32(), tag_of(t.a));
      cc.shl(out.r32(), 8);
      cc.or_(out.r32(), Imm(AGC_JIT_EXIT_RETURNED));
    }
    cc.mov(s1, x86::qword_ptr(vm, o.task));
    cc.dec(x86::dword_ptr(s1, o.frame_count));
    cc.dec(x86::dword_ptr(s1, o.depth));
    cc.ret(out, x);
  }

  /* Jumps. */

  void branch(const agc_asm_instr &t, uint32_t pc) {
    if (t.tb != ASM_T_BOOL) check(t.a, t.tb, ASM_T_BOOL, exit_at(o.wrong_tag, pc));
    learn(t.a, t.tb, ASM_T_BOOL, live(pc + 1) | live(t.x));
    settle(t.x);
    Operand x = word(t.a);
    bool when = t.flags & ASM_WHEN;
    if (x.is_imm()) x = in_register(x, s0); /* both ways stay, as drop_unreached counts on */
    if (x.is_gp()) cc.test(x.as<Gp>(), x.as<Gp>());
    else cc.cmp(x.as<Mem>(), 0);
    cc.j(when ? CondCode::kNE : CondCode::kE, labels[t.x]);
  }
  /* One unsigned compare for each run of variants with the same target. They beat an indirect jump, which some cores
     miss on a short pattern of variants. */
  void jump_variant(const agc_asm_instr &t, uint32_t pc) {
    const uint32_t *targets = f.targets + pc;
    if (t.tb != ASM_T_ENUM) check(t.a, t.tb, ASM_T_ENUM, exit_at(AGC_JIT_EXIT_INTERPRET, pc));
    for (uint32_t k = 0; k < t.c; k++) settle(targets[k]);
    settle(t.x);
    Gp from = pointer(t.a, s0);
    cc.mov(s0.r32(), x86::dword_ptr(from, o.enum_variant));
    if (t.b) cc.sub(s0.r32(), Imm(t.b));
    for (uint32_t k = 0; k < t.c; k++) {
      if (k + 1u < t.c && targets[k + 1] == targets[k]) continue;
      cc.cmp(s0.r32(), Imm(k));
      cc.jbe(labels[targets[k]]);
    }
    cc.jmp(labels[t.x]);
    reachable = false;
  }

  /* A STEP that the turn or the batch may not hold gives its steps back, and the interpreter runs it. */
  void step(const agc_asm_instr &t, uint32_t pc) {
    Label slow = cc.new_label();
    if (f.counted) cc.sub(left, Imm(t.x));
    else cc.sub(next_stop(), Imm(t.x));
    cc.jle(slow);
    Cold cold(*this);
    cc.bind(slow);
    if (f.counted) cc.add(left, Imm(t.x));
    else cc.add(next_stop(), Imm(t.x));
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
        cc.jmp(exit_at(t.status, pc));
        forget(from(t.a));
        reachable = false;
        break;
      case ASM_STEP: step(t, pc); break;
      case ASM_MOVE: move(t, pc); break;
      case ASM_CONST: constant(t, pc); break;
      case ASM_GLOBAL:
        /* A slot is never written after the entry function; one never set holds Void. */
        cc.mov(s0, Imm(int64_t(t.p)));
        cc.cmp(x86::dword_ptr(s0), Imm(ASM_T_VOID));
        cc.je(exit_at(AGC_JIT_EXIT_INTERPRET, pc));
        load_value(s0, 0);
        define_loose(t, pc + 1);
        break;
      case ASM_ADD:
      case ASM_SUB:
      case ASM_MUL: arithmetic(t, pc); break;
      case ASM_DIV:
      case ASM_MOD: divide(t, pc); break;
      case ASM_NEG: negate(t, pc); break;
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
          cc.cmp(x86::byte_ptr(from, o.result_ok), 0);
          cc.je(exit_at(AGC_JIT_EXIT_INTERPRET, pc));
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
        cc.jmp(labels[t.x]);
        reachable = false;
        break;
      case ASM_BRANCH: branch(t, pc); break;
      case ASM_JUMP_VARIANT: jump_variant(t, pc); break;
      default: return_value(t, pc); break;
    }
    return 1;
  }

  /* The jump of a start at another pc than 0, through TABLE: for each pc, how far its stub is from the table. */
  void dispatch(const Label &elsewhere, const Label &table) {
    Cold cold(*this);
    cc.bind(elsewhere);
    cc.lea(s0, x86::ptr(table));
    cc.mov(s1.r32(), at.r32());
    cc.movsxd(s1, x86::dword_ptr(s0, s1, 2));
    cc.add(s1, s0);
    JumpAnnotation *places = cc.new_jump_annotation();
    if (!places) return;
    places->add_label(missed);
    for (uint32_t pc = 0; pc < f.count; pc++)
      if (f.code[pc].entry) places->add_label(stubs[pc]);
    cc.jmp(s1, places);
    cc.bind(missed);
    cc.mov(out, at);
    cc.shl(out, 32);
    cc.or_(out, Imm(AGC_JIT_EXIT_INTERPRET));
    go();
  }

  /* The function, its registers and its labels; the cold code starts after the hot code. */
  bool begin() {
    FuncNode *function = cc.add_func(code_signature());
    if (!function) return false;
    function->detail().ret(1).init_reg(RegType::kGp64, Gp::kIdDx, TypeId::kUInt64);
    for (Gp *r : {&vm, &R, &at, &depth, &left, &out, &val, &dtag, &dpay, &s0, &s1, &s2, &s3}) *r = cc.new_gp64();
    v0 = cc.new_xmm_sd();
    v1 = cc.new_xmm_sd();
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
  void weigh(uint64_t joins) {
    uint64_t nodes = cc._builder_arena.usage().used_size();
    joins = joins * (uint64_t(cc.code()->label_count()) + f.count) + 2 * climbed;
    if (nodes > MOST_NODES) refused = "nodes";
    if (joins > MOST_JOINS) refused = "joins";
    work = (nodes >> 12) + (refused ? 0 : joins / 5000); /* a refused one never gets to the dominators */
  }
  /* The whole function; TABLE is where its table of entries goes, after the code. False when it is `refused`. */
  bool generate(const Label &table) {
    Label elsewhere = cc.new_label(), wrong = cc.new_label();
    uint32_t looked = 0, joins = 0;
    if (!begin()) return false;
    cc.mov(depth, at);
    cc.shr(depth, 32);
    cc.test(at.r32(), at.r32());
    cc.jnz(elsewhere);
    dispatch(elsewhere, table);
    cc.bind(restart);
    if (f.counted) cc.mov(left, next_stop());
    uint64_t known = numbers(0);
    each(known, [&](uint32_t k) {
      cc.cmp(tag_of(f.registers[k]), Imm(tag_at(0, k)));
      cc.jne(wrong);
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
        weigh(joins);
      }
      if (refused) return false;
      passed = pc;
      if (f.code[pc].target || f.code[pc].entry) {
        label(pc);
        joins++;
      }
      pc += reachable ? instruction(pc) : 1;
    }
    weigh(joins);
    if (refused) return false;
    if (reachable) leave_with(AGC_JIT_EXIT_INTERPRET, f.count);
    cc.set_cursor(cold_end);
    cc.bind(leave);
    cc.ret(out);
    cc.end_func();
    return true;
  }
};

}  // namespace

size_t agc_asm_emit(const agc_asm_function *f, const agc_asm_layout *layout, uint8_t *(*place)(void *to, size_t size),
                void *to, agc_asm_report *report) {
  Failed failed;
  *report = {"error", 0};
  CodeHolder code; /* for any x86-64: asking for the features of this one is a data race between schedulers */
  if (code.init(Environment::host()) != Error::kOk) return 0;
  code.set_error_handler(&failed);
  Label *labels = static_cast<Label *>(malloc(size_t(f->count) * (2 * sizeof(Label) + sizeof(uint32_t))));
  if (!labels) return 0;
  for (size_t k = 0; k < 2 * size_t(f->count); k++) labels[k] = Label();
  memset(static_cast<void *>(labels + 2 * size_t(f->count)), 0xff, size_t(f->count) * sizeof(uint32_t));
  size_t size = 0;
  Generator g(*f, *layout, labels);
  /* Not Compiler(&code), which hides the error of this and then crashes in finalize. */
  if (code.attach(&g.cc) != Error::kOk) {
    free(labels);
    return 0;
  }
  Label table = g.cc.new_label();
  uint32_t zero = 0;
  bool written = g.generate(table);
  report->work = g.work;
  if (!written) {
    if (g.refused) report->why = g.refused;
    free(labels);
    return 0;
  }
  g.cc.align(AlignMode::kZero, 4);
  g.cc.bind(table);
  g.cc.embed_data_array(TypeId::kUInt32, &zero, 1, f->count);
  if (!failed.any && g.cc.finalize() == Error::kOk && code.flatten() == Error::kOk &&
      code.resolve_cross_section_fixups() == Error::kOk && !code.has_unresolved_fixups() && !code.has_reloc_entries())
    size = code.code_size();
  uint8_t *bytes = size ? place(to, size) : nullptr;
  if (size && !bytes) report->why = "size";
  if (!bytes || code.copy_flattened_data(bytes, size) != Error::kOk) size = 0;
  if (size) {
    uint64_t base = code.label_offset(table);
    for (uint32_t pc = 0; pc < f->count; pc++) {
      int32_t far = int32_t(int64_t(code.label_offset(f->code[pc].entry ? g.stubs[pc] : g.missed) - base));
      memcpy(bytes + base + size_t(pc) * 4, &far, 4);
    }
  }
  free(labels);
  return size;
}
