/* Spike (vm/jit/asmjit_tier.h): the machine code of a function, with AsmJit's Compiler. A register of the bytecode is one
   virtual register for each type that it holds. Failed checks and the end of a turn write the live ones back to the frame
   and leave at that pc. */
#include "asmjit_tier.h"

#include <asmjit/x86.h>

#include <cstdio>
#include <cstdlib>
#include <new>

using namespace asmjit;
using x86::CondCode;

namespace {

enum : uint32_t { STATUS_RETURN, STATUS_PASS, STATUS_GIVE_UP };

/* An array on malloc in place of std::vector, so that the binary needs no C++ runtime. The items are plain data. */
template<typename T> struct Array {
  T *items = nullptr;
  size_t count = 0, room = 0;
  explicit Array(size_t n = 0) { while (count < n) push_back(T()); }
  Array(const Array &) = delete;
  ~Array() { free(items); }
  void push_back(const T &item) {
    if (count == room) {
      room = room ? 2 * room : 32;
      items = static_cast<T *>(realloc(static_cast<void *>(items), room * sizeof(T)));
      if (!items) abort();
    }
    new (&items[count++]) T(item);
  }
  T &operator[](size_t k) { return items[k]; }
  T &back() { return items[count - 1]; }
  T *begin() { return items; }
  T *end() { return items + count; }
};

struct Failed : ErrorHandler {
  bool any = false;
  static void operator delete(void *) {} /* never on the heap */
  void handle_error(Error, const char *, BaseEmitter *) override { any = true; }
};

/* An exit at PC with the live registers of LIVE. Before it, REDO puts back the operand that an instruction overwrote. */
struct Exit {
  Label label;
  uint32_t pc, status;
  int32_t steps;
  const tier_instr *redo;
};

struct Tier {
  const tier_function &f;
  x86::Compiler cc;
  x86::Gp call, frame, left, status, at;
  Array<x86::Gp> ints;
  Array<x86::Vec> floats;
  Array<Label> labels;
  Array<Exit> exits;
  Label leave;
  int32_t steps = 0;       /* counted by the STEPs of this block and not yet taken from `left` */
  const tier_instr *held = nullptr; /* the CONST before this instruction, when it is an operand and nothing more */

  Tier(const tier_function &function, CodeHolder *code) : f(function), cc(code), ints(f.registers), floats(f.registers) {}

  x86::Gp &gp(uint32_t r) {
    if (!ints[r].is_valid()) {
      ints[r] = cc.new_gp64();
      if (f.in_memory) cc.mov(ints[r], slot(r, 8));
    }
    return ints[r];
  }
  x86::Vec &xmm(uint32_t r) {
    if (!floats[r].is_valid()) {
      floats[r] = cc.new_xmm_sd();
      if (f.in_memory) cc.movsd(floats[r], slot(r, 8));
    }
    return floats[r];
  }
  x86::Mem slot(uint32_t r, int at) { return x86::qword_ptr(frame, int32_t(r * 16) + at); }

  Label exit(uint32_t pc, uint32_t status, const tier_instr *redo = nullptr) {
    exits.push_back({cc.new_label(), held ? pc - 1 : pc, status, steps, redo});
    return exits.back().label;
  }

  void flush() {
    if (steps) cc.sub(left, steps);
    steps = 0;
  }

  void load(uint32_t pc, const Label &wrong) {
    const tier_instr &t = f.code[pc];
    for (uint32_t r = 0; r < f.registers; r++) {
      if (!(t.live_in >> r & 1)) continue;
      cc.cmp(x86::dword_ptr(frame, int32_t(r * 16)), t.types[r]);
      cc.jne(wrong);
      if (f.in_memory) continue;
      if (t.types[r] == TIER_FLOAT) cc.movsd(xmm(r), slot(r, 8));
      else if (t.types[r] == TIER_BOOL) cc.movzx(gp(r).r32(), x86::byte_ptr(frame, int32_t(r * 16 + 8)));
      else cc.mov(gp(r), slot(r, 8));
    }
  }

  void store(const Exit &e) {
    cc.bind(e.label);
    if (e.redo && !f.in_memory) {
      cc.emit(e.redo->op == TIER_ADD ? x86::Inst::kIdSub : x86::Inst::kIdAdd, gp(e.redo->d), operand(*e.redo));
    }
    const tier_instr &t = f.code[e.pc];
    for (uint32_t r = 0; r < f.registers; r++) {
      if (!(t.live_in >> r & 1)) continue;
      cc.mov(slot(r, 0), int(t.types[r]));
      if (f.in_memory) continue;
      if (t.types[r] == TIER_FLOAT) cc.movsd(slot(r, 8), xmm(r));
      else cc.mov(slot(r, 8), gp(r));
    }
    if (e.steps) cc.sub(left, e.steps);
    cc.mov(at, e.pc);
    cc.mov(status, e.status);
    cc.jmp(leave);
  }

  /* The second operand of T: the constant before it, or its register. */
  const tier_instr *constant(const tier_instr &t) const {
    return &t > f.code && t.op != TIER_DEAD && holds(&t - f.code - 1) ? &t - 1 : nullptr;
  }
  Operand operand(const tier_instr &t) {
    const tier_instr *k = constant(t);
    if (k && t.type == TIER_FLOAT) return cc.new_int64_const(ConstPoolScope::kLocal, int64_t(k->imm));
    if (k) return Imm(int64_t(k->imm));
    if (t.type == TIER_FLOAT) return xmm(t.b);
    return gp(t.b);
  }

  /* Whether the CONST at PC is only the second operand of the next instruction, so that it needs no register. */
  bool holds(size_t pc) const {
    if (pc + 1 >= f.count) return false;
    const tier_instr &k = f.code[pc], &t = f.code[pc + 1];
    if (k.op != TIER_CONST || t.target || t.head || t.op < TIER_ADD || t.op > TIER_NE || t.op == TIER_NEG ||
        t.op == TIER_NOT || t.b != k.d || t.a == k.d || (t.d != k.d && (t.live_out >> k.d & 1)))
      return false;
    int64_t v = int64_t(k.imm);
    if (t.type == TIER_FLOAT) return t.op != TIER_DIV || (k.imm << 1) != 0;
    if (t.op == TIER_DIV || t.op == TIER_MOD) return false;
    return v == int32_t(v);
  }

  void float_binary(const tier_instr &t, uint32_t pc) {
    InstId id = t.op == TIER_ADD ? x86::Inst::kIdAddsd : t.op == TIER_SUB ? x86::Inst::kIdSubsd
              : t.op == TIER_MUL ? x86::Inst::kIdMulsd : x86::Inst::kIdDivsd;
    bool commutes = t.op == TIER_ADD || t.op == TIER_MUL;
    if (t.op == TIER_DIV && !held) {
      Label fine = cc.new_label();
      x86::Vec zero = cc.new_xmm_sd();
      cc.xorps(zero, zero);
      cc.ucomisd(xmm(t.b), zero);
      cc.jne(fine);
      cc.jnp(exit(pc, STATUS_GIVE_UP));
      cc.bind(fine);
    }
    Operand b = operand(t);
    if (t.d == t.a) cc.emit(id, xmm(t.d), b);
    else if (t.d == t.b && !held && commutes) cc.emit(id, xmm(t.d), xmm(t.a));
    else {
      x86::Vec r = t.d == t.b && !held ? cc.new_xmm_sd() : xmm(t.d);
      cc.movapd(r, xmm(t.a));
      cc.emit(id, r, b);
      if (t.d == t.b && !held) cc.movapd(xmm(t.d), r);
    }
  }

  void int_binary(const tier_instr &t, uint32_t pc) {
    InstId id = t.op == TIER_ADD ? x86::Inst::kIdAdd : t.op == TIER_SUB ? x86::Inst::kIdSub : x86::Inst::kIdImul;
    bool distinct = held || t.b != t.d;
    if (t.d == t.a && distinct && t.op != TIER_MUL) {
      cc.emit(id, gp(t.d), operand(t));
      cc.jo(exit(pc, STATUS_GIVE_UP, &t));
      return;
    }
    bool direct = t.d != t.a && distinct;
    x86::Gp r = direct ? gp(t.d) : cc.new_gp64();
    if (held && t.op == TIER_MUL) cc.imul(r, gp(t.a), Imm(int64_t(held->imm)));
    else {
      cc.mov(r, gp(t.a));
      cc.emit(id, r, operand(t));
    }
    cc.jo(exit(pc, STATUS_GIVE_UP));
    if (!direct) cc.mov(gp(t.d), r);
  }

  void divide(const tier_instr &t, uint32_t pc) {
    const tier_instr *k = pc && f.code[pc - 1].op == TIER_CONST && !t.target && f.code[pc - 1].d == t.b ? &t - 1 : nullptr;
    bool plain = k && int64_t(k->imm) != 0 && int64_t(k->imm) != -1;
    if (plain && !f.only_idiv && int64_t(k->imm) > 1 && !(k->imm & (k->imm - 1))) {
      int shift = __builtin_ctzll(k->imm);
      x86::Gp r = cc.new_gp64();
      cc.mov(r, gp(t.a));
      cc.sar(r, 63);
      cc.shr(r, 64 - shift);
      cc.add(r, gp(t.a));
      if (t.op == TIER_DIV) {
        cc.sar(r, shift);
        cc.mov(gp(t.d), r);
      } else {
        x86::Gp rest = cc.new_gp64();
        cc.shr(r, shift);
        cc.shl(r, shift);
        cc.mov(rest, gp(t.a));
        cc.sub(rest, r);
        cc.mov(gp(t.d), rest);
      }
      return;
    }
    Label done = cc.new_label(), minus = cc.new_label();
    x86::Gp low = cc.new_gp64(), high = cc.new_gp64();
    gp(t.a); /* loaded before the paths part, with `in_memory` */
    if (!plain) {
      cc.test(gp(t.b), gp(t.b));
      cc.jz(exit(pc, STATUS_GIVE_UP));
      cc.cmp(gp(t.b), -1);
      cc.je(minus);
    }
    cc.mov(low, gp(t.a));
    cc.cqo(high, low);
    cc.idiv(high, low, gp(t.b));
    cc.mov(gp(t.d), t.op == TIER_DIV ? low : high);
    if (plain) return;
    cc.jmp(done);
    cc.bind(minus);
    if (t.op == TIER_DIV) {
      x86::Gp r = cc.new_gp64();
      cc.mov(r, gp(t.a));
      cc.neg(r);
      cc.jo(exit(pc, STATUS_GIVE_UP));
      cc.mov(gp(t.d), r);
    } else cc.xor_(gp(t.d).r32(), gp(t.d).r32());
    cc.bind(done);
  }

  /* The flags of a compare and the condition that is true for it; a Float is compared so that a NaN is false. */
  CondCode compare(const tier_instr &t) {
    if (t.type != TIER_FLOAT) {
      cc.emit(x86::Inst::kIdCmp, gp(t.a), operand(t));
      return t.op == TIER_LT ? CondCode::kL : t.op == TIER_LE ? CondCode::kLE
           : t.op == TIER_EQ ? CondCode::kE : CondCode::kNE;
    }
    if (t.op == TIER_LT || t.op == TIER_LE) {
      x86::Vec b;
      if (held) {
        b = cc.new_xmm_sd();
        cc.emit(x86::Inst::kIdMovsd, b, operand(t));
      } else b = xmm(t.b);
      cc.ucomisd(b, xmm(t.a));
      return t.op == TIER_LT ? CondCode::kA : CondCode::kAE;
    }
    cc.emit(x86::Inst::kIdUcomisd, xmm(t.a), operand(t));
    return t.op == TIER_EQ ? CondCode::kE : CondCode::kNE;
  }

  void branch(const tier_instr &t, CondCode yes, bool parity, bool when) {
    Label to = labels[t.to];
    if (!parity) cc.j(when ? yes : x86::negate_cond(yes), to);
    else if ((yes == CondCode::kNE) == when) {
      cc.jne(to);
      cc.jp(to);
    } else {
      Label no = cc.new_label();
      cc.jp(no);
      cc.je(to);
      cc.bind(no);
    }
  }

  bool fuses(uint32_t pc) const {
    if (pc + 1 >= f.count) return false;
    const tier_instr &t = f.code[pc], &j = f.code[pc + 1];
    return (j.op == TIER_JUMP_FALSE || j.op == TIER_JUMP_TRUE) && !j.target && !j.head && j.d == t.d &&
           !(j.live_out >> t.d & 1);
  }

  void set(const tier_instr &t, CondCode yes, bool parity) {
    x86::Gp r = cc.new_gp32();
    cc.set(yes, r.r8());
    if (parity) {
      x86::Gp p = cc.new_gp32();
      cc.set(yes == CondCode::kE ? CondCode::kNP : CondCode::kP, p.r8());
      if (yes == CondCode::kE) cc.and_(r.r8(), p.r8());
      else cc.or_(r.r8(), p.r8());
    }
    cc.movzx(gp(t.d).r32(), r.r8());
  }

  /* Writes the result of T to the frame, and forgets which virtual registers hold what. */
  void spill(const tier_instr &t) {
    bool real = floats[t.d].is_valid() && (t.op == TIER_TO_FLOAT || (t.type == TIER_FLOAT && t.op < TIER_NOT));
    if (t.op >= TIER_MOVE && t.op < TIER_JUMP && t.op != TIER_STEP) {
      if (real) cc.movsd(slot(t.d, 8), floats[t.d]);
      else if (ints[t.d].is_valid()) cc.mov(slot(t.d, 8), ints[t.d]);
    }
    for (x86::Gp &r : ints) r.reset();
    for (x86::Vec &r : floats) r.reset();
  }

  /* The instruction at PC; answers how many it took. */
  uint32_t instruction(uint32_t pc) {
    const tier_instr &t = f.code[pc];
    bool real = t.type == TIER_FLOAT;
    switch (t.op) {
      case TIER_STEP: steps += t.steps; break;
      case TIER_MOVE:
        if (t.d == t.a) break;
        if (real) cc.movapd(xmm(t.d), xmm(t.a));
        else cc.mov(gp(t.d), gp(t.a));
        break;
      case TIER_CONST:
        if (holds(pc)) {
          held = &t;
          break;
        }
        if (real && t.imm) cc.movsd(xmm(t.d), cc.new_int64_const(ConstPoolScope::kLocal, int64_t(t.imm)));
        else if (real) cc.xorps(xmm(t.d), xmm(t.d));
        else cc.mov(gp(t.d), t.imm);
        break;
      case TIER_ADD: case TIER_SUB: case TIER_MUL:
        if (real) float_binary(t, pc);
        else int_binary(t, pc);
        break;
      case TIER_DIV: case TIER_MOD:
        if (real) float_binary(t, pc);
        else divide(t, pc);
        break;
      case TIER_NEG:
        if (real) {
          x86::Gp bits = cc.new_gp64();
          cc.movq(bits, xmm(t.a));
          cc.btc(bits, 63);
          cc.movq(xmm(t.d), bits);
        } else {
          x86::Gp r = cc.new_gp64();
          cc.mov(r, gp(t.a));
          cc.neg(r);
          cc.jo(exit(pc, STATUS_GIVE_UP));
          cc.mov(gp(t.d), r);
        }
        break;
      case TIER_NOT:
        if (t.d != t.a) cc.mov(gp(t.d), gp(t.a));
        cc.xor_(gp(t.d), 1);
        break;
      case TIER_TO_FLOAT:
        cc.xorps(xmm(t.d), xmm(t.d));
        cc.cvtsi2sd(xmm(t.d), gp(t.a));
        break;
      case TIER_LT: case TIER_LE: case TIER_EQ: case TIER_NE: {
        bool parity = real && t.op >= TIER_EQ, fused = fuses(pc);
        if (fused) flush();
        CondCode yes = compare(t);
        if (!fused) {
          set(t, yes, parity);
          break;
        }
        branch(f.code[pc + 1], yes, parity, f.code[pc + 1].op == TIER_JUMP_TRUE);
        return 2;
      }
      case TIER_JUMP:
        flush();
        cc.jmp(labels[t.to]);
        break;
      case TIER_JUMP_FALSE: case TIER_JUMP_TRUE:
        flush();
        cc.test(gp(t.d).r32(), gp(t.d).r32());
        cc.j(t.op == TIER_JUMP_TRUE ? CondCode::kNE : CondCode::kE, labels[t.to]);
        break;
      case TIER_RETURN: {
        x86::Mem result = x86::qword_ptr(call, int32_t(f.call_result));
        flush();
        cc.mov(result, int(t.type));
        result.add_offset(8);
        if (real) cc.movsd(result, xmm(t.d));
        else cc.mov(result, gp(t.d));
        cc.mov(x86::qword_ptr(call, int32_t(f.call_left)), left);
        cc.mov(status, int(STATUS_RETURN));
        cc.ret(status);
        break;
      }
      default: break;
    }
    return 1;
  }

  void function() {
    FuncNode *node = cc.add_func(FuncSignature::build<uint32_t, void *, void *>());
    call = cc.new_gp64();
    frame = cc.new_gp64();
    left = cc.new_gp64();
    at = cc.new_gp32();
    status = cc.new_gp32();
    node->set_arg(0, call);
    node->set_arg(1, frame);
    leave = cc.new_label();
    Label wrong = cc.new_label();
    Array<Label> heads(f.count);
    for (uint32_t pc = 0; pc < f.count; pc++) labels.push_back(cc.new_label());
    cc.mov(left, x86::qword_ptr(call, int32_t(f.call_left)));
    for (uint32_t pc = 1; pc < f.count; pc++) {
      if (!f.code[pc].head || f.code[pc].op == TIER_DEAD) continue;
      heads[pc] = cc.new_label();
      cc.cmp(x86::dword_ptr(call, int32_t(f.call_pc)), pc);
      cc.je(heads[pc]);
    }
    load(0, wrong);
    for (uint32_t pc = 0; pc < f.count;) {
      const tier_instr &t = f.code[pc];
      if (t.op == TIER_DEAD) {
        pc++;
        continue;
      }
      if (t.head || t.target) flush();
      cc.bind(labels[pc]);
      if (pc == 0 || t.head) {
        cc.cmp(left, f.bound[pc]);
        cc.jl(exit(pc, STATUS_PASS));
      }
      bool holding = held;
      uint32_t took = instruction(pc);
      if (f.in_memory && took == 1 && !(held && t.op == TIER_CONST)) spill(t);
      else if (f.in_memory) spill(f.code[pc + 1]);
      pc += took;
      if (holding) held = nullptr;
    }
    for (uint32_t pc = 1; pc < f.count; pc++) {
      if (!heads[pc].is_valid()) continue;
      cc.bind(heads[pc]);
      load(pc, wrong);
      cc.jmp(labels[pc]);
    }
    held = nullptr;
    for (const Exit &e : exits) store(e);
    cc.bind(wrong);
    cc.mov(at, x86::dword_ptr(call, int32_t(f.call_pc)));
    cc.mov(status, int(STATUS_GIVE_UP));
    cc.bind(leave);
    cc.mov(x86::dword_ptr(call, int32_t(f.call_pc)), at);
    cc.mov(x86::qword_ptr(call, int32_t(f.call_left)), left);
    cc.mov(x86::qword_ptr(call, int32_t(f.call_kept)), left);
    cc.ret(status);
    cc.end_func();
  }
};

void release(CodeHolder *code) {
  code->~CodeHolder();
  free(code);
}

}  // namespace

size_t agc_tier_emit(const tier_function *f, void **emitted) {
  void *memory = malloc(sizeof(CodeHolder));
  if (!memory) return 0;
  auto *code = new (memory) CodeHolder;
  Failed failed;
  size_t size = 0;
  if (code->init(Environment::host(), CpuInfo::host().features()) == Error::kOk) {
    code->set_error_handler(&failed);
    Tier tier(*f, code);
    tier.function();
    if (tier.cc.finalize() == Error::kOk && !failed.any && code->flatten() == Error::kOk &&
        code->resolve_cross_section_fixups() == Error::kOk && !code->has_unresolved_fixups())
      size = code->code_size();
  }
  code->set_error_handler(nullptr);
  *emitted = code;
  if (!size) release(code);
  return size;
}

bool agc_tier_copy(void *emitted, void *place, size_t size) {
  auto *code = static_cast<CodeHolder *>(emitted);
  bool done = code->relocate_to_base(uint64_t(uintptr_t(place))) == Error::kOk &&
              code->copy_flattened_data(place, size) == Error::kOk;
  release(code);
  if (const char *path = getenv("AGENTICA_ASMJIT_DUMP"))
    if (FILE *out = fopen(path, "ab")) {
      fwrite(place, 1, size, out);
      fclose(out);
    }
  return done;
}
