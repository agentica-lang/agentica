## Which marked functions of a lowered program have only what the translation to C takes: numbers, Bools, control flow,
## Task.pass and calls between such functions. The others stay bytecode, each with its reason.

import Ir from "../lower/ir"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Marks from "marks"

## The most registers that a function in C has: they are its C locals, on the stack of the thread that runs it.
MAX_REGISTERS = 128

## Why a function stays bytecode: its index and name as written, the index of its file in Program.sources, the place in
## that file and the reason, the end of a sentence that starts with the name. root is the whole sentence of the
## function that the reason comes from: this one, or one that it calls, at any depth.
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

def fit(program: Ir.Program, marks: Marks.Marks) -> Fit
  return Fit(fits: [], refused: []) if marks.marked.empty?

  marked = (0...program.functions.size).to_a.select do |index| marks.marked.include?(program.functions[index].name) end

  found = without_bad_calls(program, reached(program, marks, marked))
  refused = marked.flat_map do |index| refusals_of(found[index]) end
  Fit(fits: fitting(found, marked), refused: refused)
end

private

PASS = "Task.pass"

TO_FLOAT = "Float.from_int"

# Why an instruction has no C, by its op. The ops in neither this table nor COMPILED get OTHER_REASON.
REASONS = {
  "global": "reads a module constant that is not one literal", "concat": "builds a String",
  "to-text": "builds a String", "inspect": "builds a String", "list": "uses a List", "list-len": "uses a List",
  "list-get": "uses a List", "map": "uses a Map", "map-get": "uses a Map", "struct": "uses a struct",
  "field": "uses a struct", "struct-with": "uses a struct", "enum": "uses an enum or an Optional",
  "is-variant": "uses an enum or an Optional", "payload": "uses an enum or an Optional",
  "jump-variant": "uses an enum or an Optional", "try": "uses a Result", "try-step": "uses a Result",
  "is-ok": "uses a Result", "result-value": "uses a Result", "closure": "uses a function value",
  "call-value": "uses a function value", "range": "uses a Range value", "range-bounds": "uses a Range value",
}

OTHER_REASON = "uses an operation that has no C"

COMPILED = Set.new([
  "label", "step", "move", "add-i", "sub-i", "mul-i", "div-i", "mod-i", "neg-i", "lt-i", "le-i", "add-f", "sub-f",
  "mul-f", "div-f", "neg-f", "lt-f", "le-f", "eq", "ne", "same", "not", "jump", "jump-if-false", "jump-if-true",
  "call", "tail-call", "return", "no-match",
])

SCALARS = Set.new(["Int", "Float", "Bool"])

enum Verdict
  Fits(Candidate)
  Refused(Refusal)
end

# A function with nothing of its own against it. calls has its calls of functions, itself included unless the call is
# in the last place, which is a jump.
struct Candidate
  calls: List[Call]
  passes: Bool
end

struct Call
  function: Int
  span: Source.Span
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
      callers = callers.put(call.function, callers.get(call.function, []).push(Call(function: index, span: call.span)))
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
    Verdict.Fits(_) -> refusal(caller.function, function, caller.span, "calls #{name}, which calls Task.pass")
    Verdict.Refused(why) ->
      reason = "calls #{name}, which stays bytecode: #{why.root}"
      refusal(caller.function, function, caller.span, reason).with(root: why.root)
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
  function = program.functions[index]
  reason = signature_reason(marks, function)
  return Verdict.Refused(refusal(index, function, function.span, reason.unwrap!)) if reason.some?

  for instr in function.body
    bad = instr_reason(instr)
    return Verdict.Refused(refusal(index, function, instr.spans[0], bad.unwrap!)) if bad.some?
  end

  Verdict.Fits(candidate_of(index, function))
end

def signature_reason(marks: Marks.Marks, function: Ir.Function) -> Optional[String]
  return some("is not a function of the program") if !marks.params.has_key?(function.name)

  for param in marks.params[function.name]
    if !SCALARS.include?(Types.tag(param.type))
      return some("has a parameter that is not an Int, a Float or a Bool: #{param.name}")
    end
  end

  if function.slots > MAX_REGISTERS
    return some("needs #{function.slots} registers, more than the #{MAX_REGISTERS} that C code can have")
  end

  none
end

def instr_reason(instr: Ir.Instr) -> Optional[String]
  op = instr.op
  return none if COMPILED.include?(op)
  return const_reason(instr.imm) if op == "const"

  if op == "call-builtin"
    return none if instr.name == PASS or instr.name == TO_FLOAT

    return some("calls a builtin that has no C")
  end

  some(REASONS.get(op, OTHER_REASON))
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
    Ir.Imm.Bytes(_) -> some("uses Bytes")
    Ir.Imm.Type(_) -> some(OTHER_REASON)
  end
end

def candidate_of(index: Int, function: Ir.Function) -> Candidate
  calls: List[Call] = []
  passes = false
  for instr in function.body
    if instr.op == "call" or (instr.op == "tail-call" and instr.args[1] != index)
      calls = calls.push(Call(function: instr.args[1], span: instr.spans[0]))
    elsif instr.name == PASS
      passes = true
    end
  end

  Candidate(calls: calls, passes: passes)
end

def refusal(index: Int, function: Ir.Function, span: Source.Span, reason: String) -> Refusal
  name = Types.display_name(function.name)
  Refusal(function: index, name: name, file: function.file, span: span, reason: reason, root: "#{name} #{reason}")
end

def refusals_of(verdict: Verdict) -> List[Refusal]
  case verdict
    Verdict.Fits(_) -> []
    Verdict.Refused(found) -> [found]
  end
end
