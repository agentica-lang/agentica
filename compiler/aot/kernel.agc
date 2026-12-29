## A function that can be C (fit.agc), with its instructions numbered as in the bytecode.

import Coding from "../bytecode/bytecode_function"
import Ir from "../lower/ir"

## The builtins that have C, by the name that a `call-builtin` has: Task.pass, and those that are one operator of
## vm/agentica_aot.h.
PASS = "Task.pass"

OPERATORS = {
  "Float.from_int": "to_f", "List.size": "list_size", "List.at": "list_get", "Bytes.length": "bytes_length",
  "Bytes.at": "bytes_at",
}

## One instruction with its number in the bytecode. count is the size of a run of steps.
struct Placed
  pc: Int
  instr: Ir.Instr
  count: Int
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
    if op == "label"
      at += 1
      next
    elsif op == "step"
      count = Coding.step_run_end(body, at) - at
    elsif op.start_with?("jump")
      target = labels[instr.args[instr.args.size - 1]]
      targets = targets.add(target)
      if target <= pc
        heads = heads.add(target)
      end
    elsif op == "call"
      calls = calls.push(instr.args[1])
    elsif op == "tail-call" and instr.args[1] == index
      tails_itself = true
      heads = heads.add(0)
    elsif op == "tail-call"
      tail_calls = tail_calls.push(instr.args[1])
    end

    code = code.push(Placed(pc: pc, instr: instr, count: count))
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
