## Writes the functions marked `@Native(pure)` as one C file, from the lowered program. Each bytecode instruction
## becomes one statement on C locals that stand for the registers, so the state at a saved point is the interpreter's.
## vm/agentica_aot.h has the contract with the VM and the operators that the C calls.
##
## Functions that tail-call each other in a circle are one C function, in which such a call is a goto, since the
## bytecode uses no depth for it either.
##
## A name of the program is in the C only as letters and digits in the name of a function. No other text of the program
## is, comments included.

import Ir from "../lower/ir"
import Types from "../syntax/types"
import Fingerprint from "fingerprint"
import Fit from "fit"
import Graph from "graph"
import Kernel from "kernel"
import Marks from "marks"

## The C of a program, "" when there is nothing to build. All lists are in the order of the function table. entered has
## the marked functions that bytecode enters: those with a loop or a recursion, their own or of what they call. idle
## has the other marked ones that fit, when no entered one calls them: C would save nothing.
struct Output
  c: String
  entered: List[Int]
  idle: List[Int]
  refused: List[Fit.Refusal]
end

## The functions that fit, what each one calls, and Output.entered.
struct Plan
  kernels: Map[Int, Kernel.Kernel]
  edges: Map[Int, List[Int]]
  marked: List[Int]
  entered: List[Int]
end

## The plan of the functions `fits` (Fit.fit).
def plan(program: Ir.Program, marks: Marks.Marks, fits: List[Int]) -> Plan
  kernels: Map[Int, Kernel.Kernel] = {}
  edges: Map[Int, List[Int]] = {}
  for index in fits
    kernel = Kernel.of(program, index)
    kernels = kernels.put(index, kernel)
    edges = edges.put(index, callees(kernel))
  end

  marked = fits.select do |index| marks.marked.include?(program.functions[index].name) end
  Plan(kernels: kernels, edges: edges, marked: marked, entered: entered_of(marked, edges, kernels))
end

## version is the Agentica version that the header of the .agcb file names.
def emit(program: Ir.Program, marks: Marks.Marks, version: String) -> Output
  found = Fit.fit(program, marks)
  planned = plan(program, marks, found.fits)
  kernels = planned.kernels
  edges = planned.edges
  marked = planned.marked
  entered = planned.entered
  used = Graph.reached(edges, entered)
  idle = marked.select do |index| !used.include?(index) end
  return Output(c: "", entered: [], idle: idle, refused: found.refused) if entered.empty?

  head = head_text(Fingerprint.of(program, kernels, entered, version), Fingerprint.keys(program, entered))
  text = file_text(numbered(found.fits.select do |index| used.include?(index) end, kernels, entered), head)
  Output(c: text, entered: entered, idle: idle, refused: found.refused)
end

private

# The value of AGC_AOT_VERSION that this file writes C for.
CONTRACT = 5

# The C operator of each opcode with a result and two operands, or one.
BINARY = {
  "add-i": "add_i", "sub-i": "sub_i", "mul-i": "mul_i", "div-i": "div_i", "mod-i": "mod_i", "lt-i": "lt_i",
  "le-i": "le_i", "add-f": "add_f", "sub-f": "sub_f", "mul-f": "mul_f", "div-f": "div_f", "lt-f": "lt_f",
  "le-f": "le_f", "eq": "eq", "ne": "ne", "same": "same", "list-get": "list_get",
}

UNARY = {"neg-i": "neg_i", "neg-f": "neg_f", "not": "not", "list-len": "list_size"}

NAME_LIMIT = 40

NAME_CHARACTERS = Set.new("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789".split(""))

CALLS = Set.new(["call", "tail-call"])

LEAST_INT = -9_223_372_036_854_775_807 - 1

HEAD = <<~C
  #define AGC_AOT_GENERATED
  #include "agentica_aot.h"

  _Static_assert(AGC_AOT_VERSION == #{CONTRACT} && AGC_AOT_REGISTERS == #{Fit.MAX_REGISTERS}, "another contract");
C

# Before a result that keeps what the C did: the steps must be paid.
SETTLE = "  if (AGC_AOT_RARE(left < 0) && !agc_aot_more(call, &left)) goto give_up;"

# What the C is written from: the kernels by their place in it, which is the number that all of the C uses, so that a
# function that another file gains does not change it. entered has the places of the functions that bytecode enters.
struct Numbered
  kernels: Map[Int, Kernel.Kernel]
  entered: List[Int]
end

# One C function: the functions that tail-call each other in a circle, nearly always one alone. slots and params are
# the most of any member.
struct Unit
  name: String
  members: List[Kernel.Kernel]
  slots: Int
  params: Int
end

# The marked functions that have a loop or a recursion, or call one that has. A direct call of a function without a
# mark stays bytecode, which gives turns to other tasks.
def entered_of(marked: List[Int], edges: Map[Int, List[Int]], kernels: Map[Int, Kernel.Kernel]) -> List[Int]
  group = Graph.groups(kernels.keys, edges)
  sizes = group.values.tally
  repeating = kernels.keys.select do |index|
    kernel = kernels[index]
    kernel.heads.size > 0 or kernel.calls.include?(index) or sizes[group[index]] > 1
  end

  worth = Graph.reached(Graph.reversed(kernels.keys, edges), repeating)
  marked.select do |index| worth.include?(index) end
end

def numbered(used: List[Int], kernels: Map[Int, Kernel.Kernel], entered: List[Int]) -> Numbered
  places: Map[Int, Int] = {}
  for index in used
    places = places.put(index, places.size)
  end

  found: Map[Int, Kernel.Kernel] = {}
  for index in used
    kernel = kernels[index]
    code = kernel.code.map do |placed: Kernel.Placed|
      if CALLS.include?(placed.instr.op) and placed.unwraps.none?
        args = placed.instr.args
        placed.with(instr: placed.instr.with(args: args.set(1, places[args[1]])))
      else
        placed
      end
    end

    kernel = kernel.with(
      index: places[index],
      code: code,
      calls: kernel.calls.map { |callee: Int| places[callee] },
      tail_calls: kernel.tail_calls.map { |callee: Int| places[callee] },
    )

    found = found.put(kernel.index, kernel)
  end

  Numbered(kernels: found, entered: entered.map { |index: Int| places[index] })
end

def callees(kernel: Kernel.Kernel) -> List[Int] = kernel.calls.concat(kernel.tail_calls)

# The C function of each function. The start of a member of a circle is a loop head.
def units_of(indexes: List[Int], kernels: Map[Int, Kernel.Kernel]) -> Map[Int, Unit]
  edges: Map[Int, List[Int]] = {}
  for index in indexes
    edges = edges.put(index, kernels[index].tail_calls)
  end

  group = Graph.groups(indexes, edges)
  circles = indexes.group_by do |index| group[index] end
  units: Map[Int, Unit] = {}
  for circle in circles.values
    members = circle.map do |index| kernels[index] end
    if members.size > 1
      members = members.map do |kernel| kernel.with(heads: kernel.heads.add(0), targets: kernel.targets.add(0)) end
    end

    unit = Unit(
      name: c_name(members[0]),
      members: members,
      slots: members.map { |kernel| kernel.function.slots }.max.unwrap!,
      params: members.map { |kernel| kernel.function.params }.max.unwrap!,
    )

    for index in circle
      units = units.put(index, unit)
    end
  end

  units
end

# head is the text of the agc_aot_library.
def file_text(from: Numbered, head: String) -> String
  units = units_of(from.kernels.keys, from.kernels)
  entered = from.entered
  own = units.keys.sort.select do |index| units[index].members[0].index == index end
  declared = own.map do |index| "#{signature(units[index])};\n" end
  parts = [HEAD, declared.join("")]
  for index in own
    parts = parts.push(function_text(units, units[index]))
  end

  for index in entered
    parts = parts.push(entry_text(units[index], index))
  end

  parts.push(head).push(table_text(units, entered)).join("\n")
end

# The C name of a function: its number makes it one of a kind, and the start of its name is for a person who reads it.
def c_name(kernel: Kernel.Kernel) -> String
  shown = ""
  for character in Types.display_name(kernel.function.name).split("").take(NAME_LIMIT)
    if NAME_CHARACTERS.include?(character)
      shown += character
    else
      shown += "_"
    end
  end

  "f#{kernel.index}_#{shown}"
end

def circle?(unit: Unit) -> Bool = unit.members.size > 1

def signature(unit: Unit) -> String
  own = "agc_aot_call *call, uint32_t depth, agc_aot_value *frame, agc_aot_value *result"
  if circle?(unit)
    own += ", uint32_t entry"
  end

  params = registers(0, unit.params).map do |register| ", agc_aot_value #{register}" end
  "static agc_aot_status #{unit.name}(#{own}#{params.join("")})"
end

# A C call of the function `index` with these arguments.
def call_text(unit: Unit, index: Int, own: String, args: List[String]) -> String
  if circle?(unit)
    own += ", #{index}"
  end

  absent = (args.size...unit.params).to_a.map do |_at| "agc_aot_void()" end
  "#{unit.name}(#{[own].concat(args).concat(absent).join(", ")})"
end

def registers(from: Int, to: Int) -> List[String] = (from...to).to_a.map do |at| "r#{at}" end

def function_text(units: Map[Int, Unit], unit: Unit) -> String
  lines = ["#{signature(unit)} {", "  int64_t left = call->left;"]
  for register in registers(unit.params, unit.slots)
    lines = lines.push("  agc_aot_value #{register} = agc_aot_void();")
  end

  if tails?(unit)
    lines = lines.push("  bool tail = call->tail;")
  end

  unused = ["depth", "frame"].concat(registers(0, unit.slots)).map do |name| "(void)#{name};" end
  lines = lines.push("  #{unused.join(" ")}")
  if circle?(unit)
    starts = unit.members.map do |kernel| "    case #{kernel.index}: goto #{label(kernel, 0)};" end
    lines = lines.push("  switch (entry) {").concat(starts).concat(["    default: goto give_up;", "  }"])
  end

  for kernel in unit.members
    lines = lines.concat(kernel_lines(units, unit, kernel))
  end

  lines.concat(["give_up:", "  return AGC_AOT_GIVE_UP;", "}", ""]).join("\n")
end

def label(kernel: Kernel.Kernel, pc: Int) -> String = "L#{kernel.index}_#{pc}"

def tails?(unit: Unit) -> Bool = circle?(unit) or unit.members[0].tails_itself

def kernel_lines(units: Map[Int, Unit], unit: Unit, kernel: Kernel.Kernel) -> List[String]
  lines: List[String] = []
  if Kernel.points(kernel).size > 1
    lines = resume_lines(kernel)
  end

  for placed in kernel.code
    if kernel.heads.include?(placed.pc)
      lines = lines.concat(Kernel.started(kernel, placed.pc).map do |at| "  agc_aot_hide(&r#{at});" end)
    end

    if kernel.targets.include?(placed.pc)
      lines = lines.push("#{label(kernel, placed.pc)}:;")
    end

    if kernel.heads.include?(placed.pc)
      lines = lines.concat(head_lines(unit, kernel, placed.pc))
    end

    lines = lines.concat(instr_lines(units, unit, kernel, placed))
  end

  lines
end

# The jump to the place after the pass where the function stopped.
def resume_lines(kernel: Kernel.Kernel) -> List[String]
  load = (0...kernel.function.slots).to_a.map do |at| "r#{at} = frame[#{at}];" end
  lines = ["  if (call->pc != 0) {", "    #{load.join(" ")}", "    switch (call->pc) {"]
  for pc in Kernel.points(kernel).drop(1)
    lines = lines.push("      case #{pc}: goto P#{pc};")
  end

  lines.concat(["      default: goto give_up;", "    }", "  }"])
end

# The poll at a loop head, which makes it the saved point when a window of steps ended and the frame is of this
# function. A window that ended elsewhere, in a callee or another member of the circle, is seen by `due`.
def head_lines(unit: Unit, kernel: Kernel.Kernel, pc: Int) -> List[String]
  own = "frame"
  if circle?(unit)
    own = "frame && entry == #{kernel.index}"
  end

  due = "left <= 0"
  if circle?(unit) or callees(kernel).size > 0
    due = "left <= 0 || (#{own} && call->due)"
  end

  [
    "  if (AGC_AOT_RARE(#{due})) {",
    "    if (!agc_aot_more(call, &left)) goto give_up;",
    "    if (#{own}) {",
    "      #{save(unit, kernel, pc)}",
    "    }",
    "  }",
  ]
end

def save(unit: Unit, kernel: Kernel.Kernel, pc: Int) -> String
  tail = "call->tail"
  if tails?(unit)
    tail = "tail"
  end

  stores = (0...kernel.function.slots).to_a.map do |at| "frame[#{at}] = r#{at};" end
  "#{stores.join(" ")} agc_aot_save(call, #{pc}, left, #{tail});"
end

def instr_lines(units: Map[Int, Unit], unit: Unit, kernel: Kernel.Kernel, placed: Kernel.Placed) -> List[String]
  instr = placed.instr
  op = instr.op
  args = instr.args
  return unwrap_lines(instr, placed.unwraps.unwrap!) if placed.unwraps.some?

  if BINARY.has_key?(op)
    return ["  if (!agc_aot_#{BINARY[op]}(&r#{args[0]}, r#{args[1]}, r#{args[2]})) goto give_up;"]
  elsif UNARY.has_key?(op)
    return ["  if (!agc_aot_#{UNARY[op]}(&r#{args[0]}, r#{args[1]})) goto give_up;"]
  end

  case op
    "step" -> ["  left -= #{placed.count};"]
    "const" -> ["  r#{args[0]} = #{constant(instr.imm)};"]
    "move" -> ["  r#{args[0]} = r#{args[1]};"]
    "jump" -> ["  goto #{label(kernel, kernel.labels[args[0]])};"]
    "jump-if-false" -> ["  if (!r#{args[0]}.as.b) goto #{label(kernel, kernel.labels[args[1]])};"]
    "jump-if-true" -> ["  if (r#{args[0]}.as.b) goto #{label(kernel, kernel.labels[args[1]])};"]
    "return" -> [SETTLE, "  call->left = left;", "  *result = r#{args[0]};", "  return AGC_AOT_RETURN;"]
    "call" -> call_lines(units[args[1]], args[1], args[0])
    "tail-call" -> tail_lines(units, unit, args[1], args[0])
    "call-builtin" -> builtin_lines(unit, kernel, placed)
    # no-match: only a checker bug gets there, and the bytecode reports it.
    _ -> ["  goto give_up;"]
  end
end

# The unwrap! of a builtin that gave the item itself: only what else the bytecode counts, a call and its steps.
def unwrap_lines(instr: Ir.Instr, steps: Int) -> List[String]
  return [] if instr.op != "call"

  ["  if (depth == 0) goto give_up;", "  left -= #{steps};"]
end

# A callee gets no frame: only the function that the VM entered saves, and one that gives up makes this one give up.
def call_lines(unit: Unit, index: Int, window: Int) -> List[String]
  called = call_text(unit, index, "call, depth - 1, NULL, &value", arguments(unit, index, window))
  [
    "  if (depth == 0) goto give_up;",
    "  call->left = left;",
    "  {",
    "    agc_aot_value value = agc_aot_void();",
    "    if (#{called} != AGC_AOT_RETURN) goto give_up;",
    "    r#{window} = value;",
    "  }",
    "  left = call->left;",
  ]
end

def arguments(unit: Unit, index: Int, window: Int) -> List[String]
  registers(window, window + member(unit, index).function.params)
end

def tail_lines(units: Map[Int, Unit], unit: Unit, index: Int, window: Int) -> List[String]
  callee = units[index]
  args = arguments(callee, index, window)
  if callee.name == unit.name
    # Upwards, as the window is above the parameters. In a member without parameters it starts at the first register,
    # so all is in place.
    moved = (0...args.size).to_a.select do |at| args[at] != "r#{at}" end
    moves = moved.map do |at| "r#{at} = #{args[at]};" end

    return ["  #{moves.push("tail = true;").join(" ")}", "  goto L#{index}_0;"]
  end

  # No circle, so the depth that this takes and the bytecode does not is at most the length of a chain of functions.
  [
    "  if (depth == 0) goto give_up;",
    "  call->left = left;",
    "  return #{call_text(callee, index, "call, depth - 1, NULL, result", args)};",
  ]
end

def builtin_lines(unit: Unit, kernel: Kernel.Kernel, placed: Kernel.Placed) -> List[String]
  window = placed.instr.args[0]
  register = "r#{window}"
  if placed.instr.name != Kernel.PASS
    args = registers(window, window + placed.instr.args[1]).join(", ")
    if Kernel.UNWRAPPED.has_key?(placed.instr.name)
      operator = Kernel.UNWRAPPED[placed.instr.name]
      return ["  if (!agc_aot_#{operator}(&#{register}, #{args}, call, &left)) goto give_up;"]
    end

    return ["  if (!agc_aot_#{Kernel.OPERATORS[placed.instr.name]}(&#{register}, #{args})) goto give_up;"]
  end

  after = placed.pc + 1
  [
    SETTLE,
    "  #{register} = agc_aot_void();",
    "  #{save(unit, kernel, after)}",
    "  call->left = left;",
    "  return AGC_AOT_PASS;",
    "P#{after}:;",
  ]
end

def constant(imm: Ir.Imm) -> String
  case imm
    Ir.Imm.Bool(flag) -> "agc_aot_bool(#{flag})"
    Ir.Imm.Int(number) -> "agc_aot_int(#{int_text(number)})"
    Ir.Imm.Float(number) -> "agc_aot_float_bits(UINT64_C(#{Float.to_bits(number)}))"
    # Fit lets no other constant through.
    _ -> "agc_aot_void()"
  end
end

# C has no literal of the least Int: its digits do not fit before the minus sign.
def int_text(number: Int) -> String
  return "INT64_MIN" if number == LEAST_INT

  "INT64_C(#{number})"
end

# What the VM calls: the arguments are in the first registers of the frame.
def entry_text(unit: Unit, index: Int) -> String
  kernel = member(unit, index)
  points = Kernel.points(kernel).map do |pc| pc.to_s end
  args = (0...kernel.function.params).to_a.map do |at| "frame[#{at}]" end
  lines = ["static agc_aot_status enter#{index}(agc_aot_call *call, agc_aot_value *frame) {"]
  if points.size == 1
    lines = lines.push("  if (call->pc != 0) return AGC_AOT_GIVE_UP;")
  end

  (
    lines.concat([
      "  return #{call_text(unit, index, "call, call->depth, frame, &call->result", args)};",
      "}",
      "",
      "static const uint32_t points#{index}[] = {#{points.join(", ")}};",
      "",
    ])
      .join("\n")
  )
end

def member(unit: Unit, index: Int) -> Kernel.Kernel = unit.members.select { |kernel| kernel.index == index }.first

def head_text(code: Bytes, keys: List[Fingerprint.Key]) -> String
  bytes = code.to_a.map do |byte| "#{byte}" end
  found = keys.map do |key| "    {#{key.name}u, #{key.skipped}}," end
  (
    [
      "AGC_AOT_EXPORT const agc_aot_library agentica_aot = {",
      "  AGC_AOT_VERSION, sizeof(agc_aot_value), #{keys.size},",
      "  {#{bytes.join(", ")}},",
      "  {",
    ]
      .concat(found)
      .concat(["  },", "};", ""])
      .join("\n")
  )
end

def table_text(units: Map[Int, Unit], entered: List[Int]) -> String
  lines = [
    "AGC_AOT_EXPORT void agentica_aot_fill(agc_aot_function *to, uint32_t count) {",
    "  if (count != #{entered.size}) return;",
  ]

  for at in 0...entered.size
    index = entered[at]
    points = "points#{index}, #{Kernel.points(member(units[index], index)).size}"
    lines = lines.push("  agc_aot_row(&to[#{at}], #{points}, enter#{index});")
  end

  lines.concat(["}", ""]).join("\n")
end
