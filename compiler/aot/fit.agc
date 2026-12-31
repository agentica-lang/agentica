## Which marked functions of a lowered program have only what the translation to C takes: numbers, Bools, reads of
## lists of numbers and of Bytes, control flow, Task.pass and calls between such functions. The others stay bytecode,
## each with its reason.

import Builtins from "../catalog/builtins"
import RubyForm from "../check/ruby_form"
import Ir from "../lower/ir"
import {prelude_name} from "../syntax/prelude_name"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Graph from "graph"
import Kernel from "kernel"
import Marks from "marks"

## The most registers that a function in C has (AGC_AOT_REGISTERS in vm/agentica_aot.h): they are its C locals, on the
## stack of the thread that runs it.
MAX_REGISTERS = 128

# The time of a C compiler grows faster than the C function. gcc -O1 takes 8 s for 5,500 instructions and
# 42 s for 11,000, and as long for the saved registers alone: 5 to 8 s for 5,300, 18 s for 10,400 and 46 s for 41,300.
MAX_INSTRUCTIONS = 4000

# What a read of a list counts as, for its C is that much longer: gcc -O2 takes 5 s for 250 reads and clang 8 s, and
# both take 90 s or more for 800, past the KERNEL_TIMEOUT_MS that all the C of a program has (io/native_build.agc).
LIST_READ_SIZE = 16

MAX_STORES = 5000

## Why a function stays bytecode: its index and name as written, the place (a span and the index of its file in
## Program.sources, which for a default value is where the default is declared) and the reason, the end of a sentence
## that starts with the name. root is the whole sentence of the function that the reason comes from: this one, or one
## that it calls, at any depth.
struct Refusal
  function: Int
  name: String
  file: Int
  span: Source.Span
  reason: String
  root: String
end

## The indexes of the functions that fit, marked or called from a marked one that does, and the refusals of the marked
## ones. Both are in the order of the function table.
struct Fit
  fits: List[Int]
  refused: List[Refusal]
end

## One thing of a function that has no C, with its place (as in Refusal).
struct Reason
  text: String
  file: Int
  span: Source.Span
end

## A function with nothing of its own against it. calls has its calls of functions, itself included unless the call is
## in the last place, which is a jump.
struct Candidate
  calls: List[Call]
  passes: Bool
end

struct Call
  function: Int
  file: Int
  span: Source.Span
end

def fit(program: Ir.Program, marks: Marks.Marks) -> Fit
  return Fit(fits: [], refused: []) if marks.marked.empty?

  marked = (0...program.functions.size).to_a.select do |index| marks.marked.include?(program.functions[index].name) end

  found = without_bad_calls(program, without_large_ones(program, reached(program, marks, marked)))
  refused = marked.flat_map do |index| refusals_of(found[index]) end
  Fit(fits: fitting(found, marked), refused: refused)
end

## The first `limit` different reasons of a function itself, its calls of other functions aside. An instruction that
## reads a parameter of a type that has no C is no other reason than the parameter.
def own_reasons(program: Ir.Program, marks: Marks.Marks, index: Int, limit: Int) -> List[Reason]
  function = program.functions[index]
  body = function.body
  found = signature_reasons(marks, function)
  known = Set.new(found.map do |reason| reason.text end)
  untaken = marks.against.get(function.name, []).map do |against| against.register end
  results = body.select do |instr| instr.op == "call-builtin" and RESULTS.include?(instr.name) end
  for at in 0...body.size
    return found.take(limit) if found.size >= limit

    instr = body[at]
    bad = instr_reason(program, body, at)
    next if bad.none? or reads?(body, at, untaken)

    reason = Reason(text: bad.unwrap!, file: instr.file, span: instr.spans[0])
    result = result_around(results, instr)
    if result.some?
      reason = reason.with(text: RESULT_REASON, span: result.unwrap!)
    end

    next if known.include?(reason.text)

    known = known.add(reason.text)
    found = found.push(reason)
  end

  found.take(limit)
end

## Whether the C function would be too long for a C compiler.
def too_large?(program: Ir.Program, index: Int) -> Bool = size_reason([Kernel.of(program, index)]).some?

## The calls of a function, and whether it calls Task.pass.
def candidate_of(program: Ir.Program, index: Int) -> Candidate
  function = program.functions[index]
  calls: List[Call] = []
  passes = false
  for at in 0...function.body.size
    instr = function.body[at]
    next if Kernel.unwrap_steps(program, function.body, at).some?

    if instr.op == "call" or (instr.op == "tail-call" and instr.args[1] != index)
      calls = calls.push(Call(function: instr.args[1], file: instr.file, span: instr.spans[0]))
    elsif instr.name == Kernel.PASS
      passes = true
    end
  end

  Candidate(calls: calls, passes: passes)
end

private

# Why an instruction has no C, by its op. The ops in neither this table nor COMPILED get OTHER_REASON.
REASONS = {
  "global": "reads a module constant that is not one literal", "concat": "builds a String",
  "to-text": "builds a String", "inspect": "builds a String", "list": "builds a List", "map": "uses a Map",
  "map-get": "uses a Map", "struct": "uses a struct", "field": "uses a struct", "struct-with": "uses a struct",
  "enum": "uses an enum or an Optional", "is-variant": "uses an enum or an Optional",
  "payload": "uses an enum or an Optional", "jump-variant": "uses an enum or an Optional", "try": "uses a Result",
  "try-step": "uses a Result", "is-ok": "uses a Result", "result-value": "uses a Result",
  "closure": "uses a function value", "call-value": "uses a function value", "range": "uses a Range value",
  "range-bounds": "uses a Range value", "add-u": "uses a UInt64", "sub-u": "uses a UInt64", "mul-u": "uses a UInt64",
  "div-u": "uses a UInt64", "mod-u": "uses a UInt64", "lt-u": "uses a UInt64", "le-u": "uses a UInt64",
}

# The operand that an operation of REASONS reads, by its place in Instr.args. The operations of WINDOWS read their
# first one from the first register of a window, where a move puts it.
READS = {
  "field": 1, "map-get": 1, "is-variant": 1, "payload": 1, "is-ok": 1, "result-value": 1, "range-bounds": 1,
  "jump-variant": 0,
}

WINDOWS = Set.new(["call-builtin", "call-value", "call", "tail-call"])

OTHER_REASON = "uses an operation that has no C"

RESULT_REASON = "uses a Result"

# The builtins that make a Result. The others take one, so they come after one of these or after a refused call.
RESULTS = Set.new(["ok", "error"])

# The number types that the name of a builtin may have in it, in small letters. The unsigned ones are first: `uint8`
# has `int8` in it.
SIZED = {
  "uint8": "a UInt8", "uint16": "a UInt16", "uint32": "a UInt32", "uint64": "a UInt64", "int8": "an Int8",
  "int16": "an Int16", "int32": "an Int32", "float32": "a Float32",
}

COMPILED = Set.new([
  "label", "step", "move", "add-i", "sub-i", "mul-i", "div-i", "mod-i", "neg-i", "lt-i", "le-i", "add-f", "sub-f",
  "mul-f", "div-f", "neg-f", "lt-f", "le-f", "eq", "ne", "same", "not", "jump", "jump-if-false", "jump-if-true",
  "call", "tail-call", "return", "no-match", "list-len", "list-get",
])

enum Verdict
  Fits(Candidate)
  Refused(Refusal)
end

# The verdict of each marked function and of each one that a function that fits calls, by index, before its callees are
# looked at.
def reached(program: Ir.Program, marks: Marks.Marks, marked: List[Int]) -> Map[Int, Verdict]
  found: Map[Int, Verdict] = {}
  waiting = marked
  at = 0
  while at < waiting.size
    index = waiting[at]
    at += 1
    next if found.has_key?(index)

    verdict = judge(program, marks, index)
    found = found.put(index, verdict)
    waiting = waiting.concat(calls_of(verdict).map do |call| call.function end)
  end

  found
end

# The verdicts with every function refused whose C function would keep a C compiler busy for too long.
# The functions that tail-call each other in a circle are one C function, so their sum counts.
def without_large_ones(program: Ir.Program, first: Map[Int, Verdict]) -> Map[Int, Verdict]
  kernels: Map[Int, Kernel.Kernel] = {}
  for index in first.keys
    next if refused?(first[index])

    kernels = kernels.put(index, Kernel.of(program, index))
  end

  edges: Map[Int, List[Int]] = {}
  for index in kernels.keys
    edges = edges.put(index, kernels[index].tail_calls.select do |callee| kernels.has_key?(callee) end)
  end

  group = Graph.groups(kernels.keys, edges)
  circles = kernels.keys.group_by do |index| group[index] end
  found = first
  for circle in circles.values
    reason = size_reason(circle.map do |index| kernels[index] end)
    next if reason.none?

    for index in circle
      function = program.functions[index]
      why = refusal(index, function, function.file, function.span, reason.unwrap!)
      found = found.put(index, Verdict.Refused(why))
    end
  end

  found
end

def size_reason(circle: List[Kernel.Kernel]) -> Optional[String]
  has = "has"
  if circle.size > 1
    has = "is one of #{circle.size} functions that tail-call each other and together have"
    # The start of a member is a loop head (units_of in emit.agc).
    circle = circle.map do |kernel| kernel.with(heads: kernel.heads.add(0)) end
  end

  reads = circle.map { |kernel| Kernel.list_reads(kernel) }.sum
  size = circle.map { |kernel| kernel.code.size }.sum + reads * (LIST_READ_SIZE - 1)
  if size > MAX_INSTRUCTIONS
    counted = ""
    if reads > 0
      counted = " (each of the #{reads} reads of a list counts as #{LIST_READ_SIZE})"
    end

    return some("#{has} #{size} instructions#{counted}, more than the #{MAX_INSTRUCTIONS} that C code can have")
  end

  stores = circle.map { |kernel| Kernel.stores(kernel) }.sum
  return none if stores <= MAX_STORES

  some("#{has} #{stores} registers to save at its loops and passes, more than the #{MAX_STORES} of C code")
end

# The verdicts with every function refused that calls one that is refused or passes, at any depth. A pass gives the
# turn back to the VM, which cannot be done under a C call.
def without_bad_calls(program: Ir.Program, first: Map[Int, Verdict]) -> Map[Int, Verdict]
  found = first
  callers = callers_of(first)
  bad = first.keys.select do |index| bad?(first[index]) end
  at = 0
  while at < bad.size
    callee = bad[at]
    at += 1
    verdict = found[callee]
    for caller in callers.get(callee, [])
      next if refused?(found[caller.function])

      if !bad?(found[caller.function])
        bad = bad.push(caller.function)
      end

      found = found.put(caller.function, Verdict.Refused(call_refusal(program, caller, callee, verdict)))
    end
  end

  found
end

# For each callee the functions that call it, each with the place of its call.
def callers_of(found: Map[Int, Verdict]) -> Map[Int, List[Call]]
  callers: Map[Int, List[Call]] = {}
  for index in found.keys
    for call in calls_of(found[index])
      callers = callers.put(call.function, callers.get(call.function, []).push(call.with(function: index)))
    end
  end

  callers
end

def bad?(verdict: Verdict) -> Bool
  case verdict
    Verdict.Fits(candidate) -> candidate.passes
    Verdict.Refused(_) -> true
  end
end

def refused?(verdict: Verdict) -> Bool
  case verdict
    Verdict.Fits(_) -> false
    Verdict.Refused(_) -> true
  end
end

def calls_of(verdict: Verdict) -> List[Call]
  case verdict
    Verdict.Fits(candidate) -> candidate.calls
    Verdict.Refused(_) -> []
  end
end

def call_refusal(program: Ir.Program, caller: Call, callee: Int, verdict: Verdict) -> Refusal
  name = Types.display_name(program.functions[callee].name)
  function = program.functions[caller.function]
  case verdict
    Verdict.Refused(why) ->
      reason = "calls #{name}, which stays bytecode: #{why.root}"
      refusal(caller.function, function, caller.file, caller.span, reason).with(root: why.root)
    Verdict.Fits(_) ->
      reason = "calls #{name}, which calls Task.pass"
      if caller.function == callee
        reason = "calls Task.pass, so it can call itself only as the last thing it does: return #{name}(...)"
      end

      refusal(caller.function, function, caller.file, caller.span, reason)
  end
end

# The marked functions that fit and those that they call, at any depth.
def fitting(found: Map[Int, Verdict], marked: List[Int]) -> List[Int]
  seen: Set[Int] = Set.new([])
  waiting = marked.select do |index| !refused?(found[index]) end
  at = 0
  while at < waiting.size
    index = waiting[at]
    at += 1
    next if seen.include?(index)

    seen = seen.add(index)
    waiting = waiting.concat(calls_of(found[index]).map do |call| call.function end)
  end

  seen.to_a.sort
end

def judge(program: Ir.Program, marks: Marks.Marks, index: Int) -> Verdict
  reasons = own_reasons(program, marks, index, 1)
  return Verdict.Fits(candidate_of(program, index)) if reasons.empty?

  Verdict.Refused(refusal(index, program.functions[index], reasons[0].file, reasons[0].span, reasons[0].text))
end

# Whether the instruction reads one of `registers`, or a field of one, as its first operand.
def reads?(body: List[Ir.Instr], at: Int, registers: List[Int]) -> Bool
  instr = body[at]
  return false if registers.empty? or (!READS.has_key?(instr.op) and !WINDOWS.include?(instr.op))

  operand = instr.args[READS.get(instr.op, 0)]
  return true if registers.include?(operand)

  before = at - 1
  while before >= 0 and body[before].op != "label"
    step = body[before]
    if step.op != "jump-variant" and !Kernel.NO_RESULT.include?(step.op) and step.args[0] == operand
      return registers.include?(step.args[1]) if step.op == "move"

      return instr.op == "field" and step.op == "field" and reads?(body, before, registers)
    end

    before -= 1
  end

  false
end

# The place of the `ok(...)` or `error(...)` that the instruction is an argument of: the message of an error is
# a String, but the Result is what cannot be.
def result_around(results: List[Ir.Instr], instr: Ir.Instr) -> Optional[Source.Span]
  inner = instr.spans[0]
  for other in results
    next if other.file != instr.file

    outer = other.spans[0]
    return some(outer) if in_order?(outer.start, inner.start) and in_order?(inner.stop, outer.stop)
  end

  none
end

# By line and column: a body that was read from its code (bodies.agc) has no offsets.
def in_order?(first: Source.Position, second: Source.Position) -> Bool
  first.line < second.line or (first.line == second.line and first.column <= second.column)
end

def signature_reasons(marks: Marks.Marks, function: Ir.Function) -> List[Reason]
  place = Reason(text: "is a native function", file: function.file, span: function.span)
  unfit = marks.unfit.get(function.name)
  return [place] if unfit.none?

  found = marks.against
    .get(function.name, [])
    .map do |against| place.with(text: against.reason, span: against.span) end

  return [place.with(text: unfit.unwrap!.unwrap!)] if unfit.unwrap!.some? and found.empty?

  if function.slots > MAX_REGISTERS
    text = "needs #{function.slots} registers, more than the #{MAX_REGISTERS} that C code can have"
    found = found.push(place.with(text: text))
  end

  found
end

def instr_reason(program: Ir.Program, body: List[Ir.Instr], at: Int) -> Optional[String]
  return none if Kernel.unwrap_steps(program, body, at).some?

  instr = body[at]
  op = instr.op
  return prelude_reason(program.functions[instr.args[1]].name) if op == "call" or op == "tail-call"
  return none if COMPILED.include?(op)
  return const_reason(instr.imm) if op == "const"

  if op == "call-builtin"
    return none if instr.name == Kernel.PASS or Kernel.OPERATORS.has_key?(instr.name)

    if Kernel.UNWRAPPED.has_key?(instr.name)
      return none if at + 1 < body.size and Kernel.unwrap_steps(program, body, at + 1).some?

      return some("calls #{RubyForm.shown(instr.name)}, which has C only with an unwrap! right after it")
    end

    return some(builtin_reason(instr.name))
  end

  some(REASONS.get(op, OTHER_REASON))
end

# A builtin of the prelude is a function of the program with an internal name, so it is told as the builtin it is.
def prelude_reason(function: String) -> Optional[String]
  return none if !function.start_with?(prelude_name(""))

  case Builtins.by_prelude_function(function)
    some(name) -> some(no_c(name))
    none -> some(OTHER_REASON)
  end
end

def no_c(builtin: String) -> String = "calls #{RubyForm.shown(builtin)}, which has no C"

# The lowering writes some builtins where the program has no call: `ok` at the end of a function, and the check of a
# narrow integer after each operator. Those are told by their type.
def builtin_reason(name: String) -> String
  return RESULT_REASON if RESULTS.include?(name)
  return "builds a String" if name == "String.interpolated.bytes"
  return "compares two values that are not an Int, a Float or a Bool" if name.end_with?(".equal")

  lower = name.downcase
  for type in SIZED.keys
    return "uses #{SIZED[type]}" if lower.include?(type)
  end

  return "uses a narrow integer" if name.end_with?(".from_narrow")

  case Builtins.by_implementation(name)
    some(row) -> no_c(row.name)
    none -> OTHER_REASON
  end
end

def const_reason(imm: Ir.Imm) -> Optional[String]
  case imm
    Ir.Imm.Void -> none
    Ir.Imm.Bool(_) -> none
    Ir.Imm.Int(_) -> none
    Ir.Imm.Float(_) -> none
    Ir.Imm.Nil -> some("uses an enum or an Optional")
    Ir.Imm.UInt64(_) -> some("uses a UInt64")
    Ir.Imm.Float32(_) -> some("uses a Float32")
    Ir.Imm.Text(_) -> some("uses a String")
    Ir.Imm.Bytes(_) -> some("has a Bytes literal")
    Ir.Imm.Type(_) -> some(OTHER_REASON)
  end
end

def refusal(index: Int, function: Ir.Function, file: Int, span: Source.Span, reason: String) -> Refusal
  name = Types.display_name(function.name)
  Refusal(function: index, name: name, file: file, span: span, reason: reason, root: "#{name} #{reason}")
end

def refusals_of(verdict: Verdict) -> List[Refusal]
  case verdict
    Verdict.Fits(_) -> []
    Verdict.Refused(found) -> [found]
  end
end
