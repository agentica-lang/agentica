## A function that can be C (fit.agc), with its instructions numbered as in the bytecode.

import Coding from "../bytecode/bytecode_function"
import Builtins from "../catalog/builtins"
import Ir from "../lower/ir"

## The builtins that have C, by the name that a `call-builtin` has: Task.pass, those that are one operator of
## vm/agentica_aot.h, and those that have C only with the unwrap! of their result right after them. The operator of
## such a pair gives the item, so no register ever holds an Optional or a Result.
PASS = "Task.pass"

OPERATORS = {
  "Float.from_int": "to_f", "List.size": "list_size", "List.at": "list_get", "Bytes.length": "bytes_length",
  "Bytes.at": "bytes_at",
}

UNWRAPPED = {"Bytes.index": "bytes_index", "Bytes.to_i": "bytes_to_i"}

# The operations whose result a C compiler may work out, and those that write no register.
STARTS = Set.new(["const", "move", "add-i", "sub-i", "mul-i", "div-i", "mod-i", "neg-i"])

NO_RESULT = Set.new(["step", "jump", "jump-if-false", "jump-if-true", "return", "tail-call", "no-match"])

## One instruction with its number in the bytecode. count is the size of a run of steps. unwraps is the steps of the
## unwrap! when the instruction is that of a builtin of UNWRAPPED.
struct Placed
  pc: Int
  instr: Ir.Instr
  count: Int
  unwraps: Optional[Int]
end

## index is the one of the program. labels has the pc of each label, targets the pcs that a jump goes to and heads
## those that a backward jump, or a tail call of the function to itself, goes to. calls has the functions that it
## calls, itself included unless the call is a tail call, and tail_calls the other functions that it tail-calls.
struct Kernel
  index: Int
  function: Ir.Function
  code: List[Placed]
  labels: Map[Int, Int]
  targets: Set[Int]
  heads: Set[Int]
  calls: List[Int]
  tail_calls: List[Int]
  tails_itself: Bool
end

## The function as the writer numbers it (bytecode_function.encode).
def of(program: Ir.Program, index: Int) -> Kernel
  function = program.functions[index]
  body = Coding.gather_steps(function.body)
  labels = Coding.label_pcs(body)
  code: List[Placed] = []
  targets: Set[Int] = Set.new([])
  heads: Set[Int] = Set.new([])
  calls: List[Int] = []
  tail_calls: List[Int] = []
  tails_itself = false
  at = 0
  while at < body.size
    instr = body[at]
    op = instr.op
    pc = code.size
    count = 1
    unwraps = unwrap_steps(program, body, at)
    if op == "label"
      at += 1
      next
    elsif op == "step"
      count = Coding.step_run_end(body, at) - at
    elsif op.start_with?("jump") and op != "jump-variant"
      target = labels[instr.args[instr.args.size - 1]]
      targets = targets.add(target)
      if target <= pc
        heads = heads.add(target)
      end
    elsif op == "call" and unwraps.none?
      calls = calls.push(instr.args[1])
    elsif op == "tail-call" and instr.args[1] == index
      tails_itself = true
      heads = heads.add(0)
    elsif op == "tail-call"
      tail_calls = tail_calls.push(instr.args[1])
    end

    code = code.push(Placed(pc: pc, instr: instr, count: count, unwraps: unwraps))
    at += count
  end

  Kernel(
    index: index,
    function: function,
    code: code,
    labels: labels,
    targets: targets.union(heads),
    heads: heads,
    calls: calls,
    tail_calls: tail_calls,
    tails_itself: tails_itself,
  )
end

## The steps that unwrap! takes to give the item, when the instruction at that place of a body is the unwrap! of the
## builtin of UNWRAPPED right before it. That of an Optional is a call of a function of the prelude, and that of a
## Result a builtin.
def unwrap_steps(program: Ir.Program, body: List[Ir.Instr], at: Int) -> Optional[Int]
  return none if at == 0 or body[at - 1].op != "call-builtin" or !UNWRAPPED.has_key?(body[at - 1].name)

  instr = body[at]
  return none if instr.args.empty? or instr.args[0] != body[at - 1].args[0]
  return some(0) if instr.op == "call-builtin" and instr.name == "Result.unwrap!"
  return none if instr.op != "call"

  unwrap = program.functions[instr.args[1]]
  return none if Builtins.by_prelude_function(unwrap.name).unwrap_or("") != "Optional.unwrap!"

  # An item is the first case.
  given = unwrap.body.take_while do |step| step.op != "return" end
  some(given.count do |step| step.op == "step" end)
end

## The registers that the loop with this head changes and starts with a value that clang may work out: the last write
## before the loop is one of STARTS. With such a value clang follows the first 100 turns once for each way out of the
## loop, minutes for hundreds of sums (#2469), so the C hides it. clang does not know a parameter.
def started(kernel: Kernel, head: Int) -> List[Int]
  ends = kernel.code.select do |placed| placed.pc >= head and jumps_to?(kernel, placed.instr, head) end
  return [] if ends.empty?

  before: Map[Int, String] = {}
  changed: Set[Int] = Set.new([])
  for placed in kernel.code.take(ends[ends.size - 1].pc)
    next if NO_RESULT.include?(placed.instr.op)

    if placed.pc < head
      before = before.put(placed.instr.args[0], placed.instr.op)
    else
      changed = changed.add(placed.instr.args[0])
    end
  end

  changed.to_a.sort.select do |register| STARTS.include?(before.get(register, "")) end
end

## The instructions that read an item of a list.
def list_reads(kernel: Kernel) -> Int
  kernel.code.count do |placed| placed.instr.op == "list-get" or placed.instr.name == "List.at" end
end

## The registers that the C writes to the frame, over all places that save.
def stores(kernel: Kernel) -> Int = kernel.function.slots * (kernel.heads.size + points(kernel).size - 1)

## The pcs where bytecode enters the kernel: the start and the place after each pass.
def points(kernel: Kernel) -> List[Int]
  found = [0]
  for placed in kernel.code
    if placed.instr.name == PASS
      found = found.push(placed.pc + 1)
    end
  end

  found
end

private

def jumps_to?(kernel: Kernel, instr: Ir.Instr, pc: Int) -> Bool
  instr.op.start_with?("jump") and kernel.labels[instr.args[instr.args.size - 1]] == pc
end
