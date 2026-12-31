## `agentica lint --aot`: the functions with no mark that are worth a `@Native(pure)`, and those with one single reason
## against it. The rules are those of the C itself (compiler/aot/), so this needs the lowered program. A function that
## fits is not always faster: the time of its loop decides.

import Emit from "../aot/emit"
import Fit from "../aot/fit"
import Graph from "../aot/graph"
import Kernel from "../aot/kernel"
import Marks from "../aot/marks"
import Diag from "../diagnostics/diagnostic"
import Problems from "../diagnostics/problem"
import Ir from "../lower/ir"
import {prelude_name} from "../syntax/prelude_name"
import Source from "../syntax/source"
import Types from "../syntax/types"

## A function without a mark that fits and has a loop or a recursion, its own or of what it calls.
FITS = "LINT-AOT-FITS"

## A function with a loop or a recursion of its own and one single reason against the mark.
NEARLY = "LINT-AOT-NEARLY"

## The suggestions for the functions that `asked` has without a mark, in source order within each file.
def suggestions(program: Ir.Program, asked: Marks.Asked) -> List[Problems.Problem]
  found = Fit.fit(program, asked.marks)
  planned = Emit.plan(program, asked.marks, found.fits)
  told: List[Problems.Problem] = []
  for index in outermost(program, planned)
    function = program.functions[index]
    next if !asked.unmarked.include?(function.name)

    message = "#{Types.display_name(function.name)} fits @Native(pure): mark it, measure, and keep the mark if it pays"
    told = told.push(suggestion(program, FITS, message, function.file, function.span))
  end

  calls = calls_of(program)
  group = Graph.groups(calls.keys, calls)
  sizes = group.values.tally
  for refusal in found.refused
    function = program.functions[refusal.function]
    next if !asked.unmarked.include?(function.name)
    next if sizes[group[refusal.function]] == 1 and !repeats?(program, refusal.function)
    next if !lone?(program, asked.marks, calls, refusal.function)

    # The default value of a field or a parameter may be in another file.
    span = function.span
    if refusal.file == function.file
      span = refusal.span
    end

    message = "#{refusal.name} nearly fits @Native(pure), but it #{refusal.reason}"
    told = told.push(suggestion(program, NEARLY, message, function.file, span))
  end

  told.sort_by do |problem| problem.span.start.offset end
end

private

def suggestion(program: Ir.Program, code: String, message: String, file: Int, span: Source.Span) -> Problems.Problem
  Problems.problem(program.sources[file].file, "", code, message, span, Diag.Help.NoHelp)
end

# The entered functions without those that only others of them call: the C of the caller has the callee too, and a mark
# on both would gain nothing more.
def outermost(program: Ir.Program, planned: Emit.Plan) -> List[Int]
  entered = Set.new(planned.entered)
  inner: Set[Int] = Set.new([])
  outside: Set[Int] = Set.new([])
  for index in 0...program.functions.size
    if entered.include?(index)
      inner = inner.union(Set.new(planned.edges[index].select do |callee| callee != index end))
    else
      outside = outside.union(Set.new(named_in(program.functions[index])))
    end
  end

  first = planned.entered.select do |index| outside.include?(index) or !inner.include?(index) end
  # What is left is in a circle that nothing else calls.
  covered = Graph.reached(planned.edges, first)
  for index in planned.entered
    if !covered.include?(index)
      first = first.push(index)
      covered = covered.union(Graph.reached(planned.edges, [index]))
    end
  end

  first
end

def named_in(function: Ir.Function) -> List[Int]
  naming = function.body.select do |instr| ["call", "tail-call", "closure"].include?(instr.op) end
  naming.map do |instr| instr.args[1] end
end

def repeats?(program: Ir.Program, index: Int) -> Bool
  kernel = Kernel.of(program, index)
  !kernel.heads.empty? or kernel.calls.include?(index)
end

# The functions that each function calls, those of the prelude aside: a call of one is a reason of the caller.
def calls_of(program: Ir.Program) -> Map[Int, List[Int]]
  found: Map[Int, List[Int]] = {}
  for index in 0...program.functions.size
    called = Fit.candidate_of(program, index).calls.map { |call| call.function }.uniq
    found = found.put(
      index,
      called.select do |callee| !program.functions[callee].name.start_with?(prelude_name("")) end,
    )
  end

  found
end

# Whether a function that does not fit has one reason, those of all that it calls included. None is the size of a
# circle of tail calls.
def lone?(program: Ir.Program, marks: Marks.Marks, calls: Map[Int, List[Int]], index: Int) -> Bool
  count = 0
  seen: Set[Int] = Set.new([])
  waiting = [index]
  at = 0
  while at < waiting.size
    current = waiting[at]
    at += 1
    next if seen.include?(current)

    seen = seen.add(current)
    count += Fit.own_reasons(program, marks, current, 2).size
    count += calls[current].count do |callee| Fit.candidate_of(program, callee).passes end
    if count < 2 and Fit.too_large?(program, current)
      count += 1
    end

    return false if count > 1

    waiting = waiting.concat(calls[current])
  end

  true
end
