## The type checker: takes a linked program and gives the type of every expression and the
## resolution of every method call, or the first problem. The declarations are registered first (enums, structs,
## variants, functions, main), then the module constants are ordered and checked, then each function is checked in
## program order, file by file.

import {ENUMS, RECORDS, record_defaults} from "../catalog/builtins"
import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Env from "../modules/link_env"
import CheckCache from "../modules/check_cache"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import T from "../syntax/types"
import Constants from "check_const"
import DefaultChecks from "check_defaults"
import Expr from "check_expr"
import Help from "check_help"
import Hosts from "check_host"
import Natives from "check_native"
import Marks from "native_marks"
import Register from "check_register"
import State from "check_state"
import Statements from "check_stmt"
import CheckTypes from "check_types"
import Reuse from "check_reuse"
import Comptime from "comptime"
import Templates from "comptime_templates"
import Prelude from "prelude_files"

## What checking learned: the type of each expression and block, in a list indexed by node id (Unknown for a node that
## has none: node ids are dense, so a list is faster than a Map to write and read), what each method call or field
## access resolved to, by node id (the lowering reads them), and the linked names of the module constants in
## initialization order (the lowering reads that too, and does not order them again). prelude is the files of the
## compiler prelude that the program calls (prelude_files.agc), checked with it: the lowering adds them to the files of
## the program. bodies is the prelude function each call of a prelude builtin runs, by id of the call. step_tries is
## the id of each `try` in the block of a Lazy method (State.St.step), and flat_safe the id of each `&.` whose member
## is an Optional (State.St.flat_safe). bound is the types that each name binding
## introduced, by node id (State.record_bound), for `agentica type-at` and `Analysis.bodies`, and the result type of
## each function at the id of its result annotation, for `Analysis.bodies`. type_args is the type arguments of each
## call of a generic function or builtin, by id of the call (State.record_type_args), for `Analysis.bodies`.
## constant_types is the type of each constant
## by linked name (a later check of the same program takes them with the entries of the modules it does not check
## again). program is what the lowering reads in place of the linked modules: the templates left out, their checked
## instances added in copies of the modules of their templates, and each `comptime for` and `comptime if` replaced by
## its checked copies (Comptime.expand). built holds the checked copies of each `T.build`, expanded the same way, by
## its id (State.St.built), which the lowering turns into the struct. templates are the linked names of the templates,
## called the instances of each template by its linked name, and instance_at the instance each call or reference of a
## template names, by its id (comptime_templates.agc). needy are the linked names of the generic functions that need
## something of their type arguments (Cx.json_needs, Cx.field_needs). reaches has the functions that reach each
## instance (State.St.reaches).
struct Checked
  types: List[T.Type]
  resolved: Map[Int, State.Resolved]
  constants: List[String]
  constant_types: Map[String, T.Type]
  prelude: List[Linker.LinkedModule]
  bodies: Map[Int, String]
  step_tries: Set[Int]
  flat_safe: Set[Int]
  bound: Map[Int, List[T.Type]]
  slots: Map[Int, List[Int]] = {}
  type_args: Map[Int, List[T.Type]] = {}
  program: List[Linker.LinkedModule] = []
  built: Map[Int, State.Built] = {}
  templates: List[String] = []
  called: Map[String, List[String]] = {}
  instance_at: Map[Int, String] = {}
  needy: List[String] = []
  reaches: Map[String, State.Reach] = {}
end

## What `check_recovering` learned: the types of the functions that passed, and the problems of those that did not with
## their linked names (`failed`, in the same order). `passed` has the linked name of every function whose body was
## checked in this run and passed, and `unfit` the templates with an instance that failed or was not checked: that is a
## problem of whoever asked for the instance as much as of the template.
struct Recovered
  checked: Checked
  problems: List[Failure.Problem]
  failed: List[String]
  passed: Set[String]
  unfit: Set[String]
end

## The result of `check_recovering`: the program as far as it checks, or the one failure that leaves nothing to
## answer from.
enum Recovering
  Done(Recovered)
  Failed(Failure.Problem)
end

## The result of checking: the types, or the first problem.
enum Checking
  Done(Checked)
  Failed(Failure.Problem)
end

## A program that checked and the result, for a check of the same program after some edits.
struct Earlier
  linked: Linker.Linked
  checked: Checked
end

## What a check may take from an earlier one: the modules of `clean` are those of the new program that read the same
## texts as in `earlier`, with everything they import (analysis/cache.agc finds them). The checker takes the entries
## of those that `earlier.linked` has with the same ids, and does not check them again.
struct Reusing
  earlier: Earlier
  clean: Set[String]
end

## The result of `check_query_reusing` and the number of modules it did not check again: those of `Reusing.clean` that
## the earlier program also has with the same ids and constants (the others are checked, so this may be less).
struct Rechecked
  checking: Checking
  taken: Int
end

## Checks a linked program. The settings tell where the files of the prelude are read.
def check(linked: Linker.Linked, settings: Env.Settings) -> Checking
  finished(run(linked, settings, true, false, taking(linked, none)))
end

## Checks a linked program as `check_query` does, but a function whose body fails to check does not stop the run: its
## problem is kept and the other functions are checked. `checked` holds the types of the functions that passed (those
## of a failed function stay Unknown), so a query can answer about the rest; `problems` are the failures in program
## order, and the first is the one `check_query` gives. A failure of the registration of the declarations, of the main
## rule or of the module constants leaves no part that passes, so it is the failure, as for `check_query`.
def check_recovering(linked: Linker.Linked, settings: Env.Settings) -> Recovering
  recovered(run(linked, settings, false, true, taking(linked, none)))
end

## `check_recovering`, taking from an earlier check what `reusing` says is unchanged. The answer is the one of
## `check_recovering` without it.
def check_recovering_reusing(linked: Linker.Linked, settings: Env.Settings, reusing: Reusing) -> Recovering
  recovered(run(linked, settings, false, true, taking(linked, some(reusing))))
end

## Checks a linked program as `check` does, without the rule that it declares a main (CHECK-MAIN): `agentica check` and
## a query about a position (`agentica type-at`) take a library file as well as a program. A main that is declared must
## still be `main() -> Void`, and every other rule holds.
def check_query(linked: Linker.Linked, settings: Env.Settings) -> Checking
  finished(run(linked, settings, false, false, taking(linked, none)))
end

## `check_query`, taking from an earlier check what `reusing` says is unchanged. The answer is the one of `check_query`
## without it, and so is the first problem.
def check_query_reusing(linked: Linker.Linked, settings: Env.Settings, reusing: Reusing) -> Rechecked
  taken = taking(linked, some(reusing))
  Rechecked(checking: finished(run(linked, settings, false, false, taken)), taken: taken.clean.size)
end

## Checks a linked program as `check_query` does, except that the modules of `clean` are not checked: not their
## function bodies, constants or field defaults. The type of each of their constants is in `constants`, by linked name,
## as a module that was checked leaves it (analysis/front.agc takes both from the cache of checked modules, modules/
## check_cache.agc, which vouches for them). The first problem is the one `check_query` gives; the types of the nodes
## of a clean module are not known (Unknown).
def check_query_taking(
  linked: Linker.Linked,
  settings: Env.Settings,
  clean: Set[String],
  constants: Map[String, T.Type],
) -> Checking
  finished(run(linked, settings, false, false, taking_clean(linked, clean, constants)))
end

## Checks a linked program as `check` does, for a compile that has the code of the modules of `clean` from an earlier
## one: they are not checked, as in `check_query_taking`, but for their defaults, whose types the lowering of a caller
## reads. The first problem is the one of `check`.
def check_kept(
  linked: Linker.Linked,
  settings: Env.Settings,
  clean: Set[String],
  constants: Map[String, T.Type],
  lowered: Reuse.Lowered,
) -> Checking
  finished(run(linked, settings, true, false, taking_clean(linked, clean, constants).with(lowered: some(lowered))))
end

## `check_recovering`, with the modules of `clean` taken as `check_query_taking` takes them.
def check_recovering_taking(
  linked: Linker.Linked,
  settings: Env.Settings,
  clean: Set[String],
  constants: Map[String, T.Type],
) -> Recovering
  recovered(run(linked, settings, false, true, taking_clean(linked, clean, constants)))
end

private

# A call or a reference of the generic function callee in the body of the generic function caller, with the type
# arguments it binds.
struct JsonPass
  caller: String
  callee: String
  found: Map[String, T.Type]
end

# What the generic functions need of their type arguments: Cx.json_needs and Cx.field_needs.
struct Needs
  json: Map[String, List[T.Type]]
  fields: Map[String, List[T.Type]]
end

def taking_clean(linked: Linker.Linked, clean: Set[String], constants: Map[String, T.Type]) -> Reuse.Taken
  Reuse.Taken(st: State.fresh().with(types: State.no_types(ids_of(linked))), constants: constants, clean: clean)
end

def recovered(result: Result[Recovered]) -> Recovering
  return Recovering.Done(result.unwrap!) if result.ok?

  Recovering.Failed(Failure.unpack(result.message))
end

def finished(result: Result[Recovered]) -> Checking
  return Checking.Done(result.unwrap!.checked) if result.ok?

  Checking.Failed(Failure.unpack(result.message))
end

# The context of the run: the builtin records and enums, the tables built once, and the text of each file.
def start(linked: Linker.Linked) -> State.Cx
  texts: Map[String, String] = {}
  sites: Map[String, State.ConstSite] = {}
  for module in linked.modules
    texts = texts.put(module.file, module.text)
    for decl in module.declarations
      case decl
        Ast.Decl.Constant(node) ->
          cut = blanked?(module.stubbed, module.text, node)
          site = State.ConstSite(file: module.file, value: node.value, blanked: cut)
          sites = sites.put(node.name, site)
        _ -> sites = sites
      end
    end
  end

  State.Cx(
    help: Help.tables(),
    structs: RECORDS,
    struct_params: {},
    field_sites: {},
    field_defaults: record_defaults(),
    enums: ENUMS,
    aliases: {},
    resources: Set.new([]),
    c_structs: Set.new([]),
    callbacks: {},
    natives: Set.new([]),
    functions: {},
    constants: {},
    const_sites: sites,
    type_params: [],
    file: linked.modules[0].file,
    prefix: linked.modules[0].prefix,
    homes: homes(linked.modules),
    texts: texts,
    expression: &Expr.check_expression,
    prelude: false,
    json_needs: {},
    lenient: Set.new([]),
    std: std_prefixes(linked.modules),
    modules: linked.modules,
    copies_from: copies_from(linked),
  )
end

# Where the ids of the copies of `comptime for` bodies may start: past the parser's ids and the room for the
# receivers that the linker gives the id of a call plus the parser's ids (Rewrite.type_receiver), which Linked.ids
# counts only when a file declares a constant.
def copies_from(linked: Linker.Linked) -> Int
  return linked.ids if linked.receivers >= 0

  linked.ids * 2
end

# The prefixes of the modules of the standard library, which CHECK-UNUSED-VARIABLE does not count as the program's own
# functions (State.Cx.std).
def std_prefixes(modules: List[Linker.LinkedModule]) -> Set[String]
  found: List[String] = []
  for module in modules
    if module.key.start_with?("std/")
      found = found.push(module.prefix)
    end
  end

  Set.new(found)
end

# The prefix of the file that holds each module block, by the prefix of the block (State.Cx.homes).
def homes(modules: List[Linker.LinkedModule]) -> Map[String, String]
  prefixes: Map[String, String] = {}
  for module in modules
    prefixes = prefixes.put(module.key, module.prefix)
  end

  found: Map[String, String] = {}
  for module in modules
    if module.block != ""
      found = found.put(module.prefix, prefixes.get(Linker.home_key(module), module.prefix))
    end
  end

  found
end

# Whether the value of a constant is the 0 of a stub: the module is a stub and the value is a 0 that the cache cut
# (check_cache.agc: the stub holds `(0`, blanks and `)` over a value of ELIDE_FROM characters or more). The text of the
# value is not looked at: the whole text may have a 0 at the same place. A short 0 that the cache did not cut, with a
# long comment after it, can read as cut; the answer is then the one of the whole text, which is the right one.
def blanked?(stubbed: Bool, text: String, node: Ast.ConstDecl) -> Bool
  return false if !stubbed

  case node.value
    Ast.Expr.Literal(lit) ->
      case lit.value
        Ast.LitValue.Whole(number) ->
          # The length the cache measured (value_cut) runs from the `(` of the stub.
          length = node.span.stop.offset - stub_open(text, lit.span.start.offset)
          number == 0 and length >= CheckCache.ELIDE_FROM
        _ -> false
      end

    _ -> false
  end
end

# The offset where the value of a stub starts, given the offset of its `0`. The stub has the offsets of the text, which
# is what `text` holds. The `0` follows the `(` at the start of the value, or, when the first line of the value is too
# short for both (a lone `[`, `{` or `(`, check_cache.agc, zero_line), it is on a later line with only blanks and line
# breaks between. The start is then the opener in the text before those blanks. Anything else before the blanks (a `=`
# followed by many blanks, then a real 0) is not the start of a value that was cut, so the `0` is one character after
# it, as in the common case.
def stub_open(text: String, zero: Int) -> Int
  at = zero
  while at > 0 and " \t\r\n".include?(text.slice(at - 1, 1))
    at -= 1
  end

  return at - 1 if at > 0 and at < zero and "[{(".include?(text.slice(at - 1, 1))

  zero - 1
end

# The files whose unused names are no error: the roots of a query (`settings.unused` false), as for an unused import.
def lenient_files(linked: Linker.Linked, settings: Env.Settings) -> Set[String]
  files: List[String] = []
  if !settings.unused
    for module in linked.modules
      if linked.roots.include?(module.key)
        files = files.push(module.file)
      end
    end
  end

  Set.new(files)
end

# `check_all`, with the re-exported std/ types in each problem written as the file of the problem writes them.
def run(
  linked: Linker.Linked,
  settings: Env.Settings,
  main_required: Bool,
  recover: Bool,
  taken: Reuse.Taken,
) -> Result[Recovered]
  result = check_all(linked, settings, main_required, recover, taken)
  return error(Failure.pack(settled([Failure.unpack(result.message)], linked)[0])) if !result.ok?

  done = result.unwrap!
  ok(done.with(problems: settled(done.problems, linked)))
end

# The problems with the re-exported std/ names of each written as its file writes them, computed once for each file.
def settled(problems: List[Failure.Problem], linked: Linker.Linked) -> List[Failure.Problem]
  names: Map[String, Map[String, String]] = {}
  out: List[Failure.Problem] = []
  for found in problems
    if mentions_std?(found)
      if !names.has_key?(found.file)
        names = names.put(found.file, std_names(linked, found.file))
      end

      out = out.push(renamed(found, names[found.file]))
    else
      out = out.push(found)
    end
  end

  out
end

def renamed(found: Failure.Problem, names: Map[String, String]) -> Failure.Problem
  return found if names.size == 0

  help = found.help
  case found.help
    Diag.Help.Hint(text) -> help = Diag.Help.Hint(T.replaced_names(text, names, false))
    Diag.Help.NoHelp -> help = found.help
  end

  found.with(
    message: T.replaced_names(found.message, names, false),
    help: help,
    expected: T.replaced_names(found.expected, names, false),
    actual: T.replaced_names(found.actual, names, false),
    callee: T.replaced_names(found.callee, names, false),
    signature: T.replaced_names(found.signature, names, false),
    labels: found.labels.map do |label: Failure.Label|
      label.with(text: T.replaced_names(label.text, names, false))
    end,
  )
end

# What a message prints for each re-exported std/ type (`HTTP.Request`), to what the file writes (Linker.std_written).
def std_names(linked: Linker.Linked, file: String) -> Map[String, String]
  written = Linker.std_written(linked.modules, file)
  names: Map[String, String] = {}
  for original in T.REEXPORTED_TYPES.keys
    text = T.to_text_as(T.Type.Struct(original, []), written)
    if text != T.REEXPORTED_TYPES[original]
      names = names.put(T.REEXPORTED_TYPES[original], text)
    end
  end

  names
end

# Whether a text of the problem holds a re-exported std/ type as a message prints it.
def mentions_std?(found: Failure.Problem) -> Bool
  hint = ""
  case found.help
    Diag.Help.Hint(text) -> hint = text
    Diag.Help.NoHelp -> hint = ""
  end

  texts = [found.message, found.expected, found.actual, found.callee, found.signature, hint]
  texts = texts.concat(found.labels.map do |label: Failure.Label| label.text end)
  texts.any? do |text: String| T.REEXPORTED_TYPES.values.any? do |canonical: String| text.include?(canonical) end end
end

# `recover` keeps the problem of a function body and goes on with the next function; without it the first problem ends
# the run.
def check_all(
  linked: Linker.Linked,
  settings: Env.Settings,
  main_required: Bool,
  recover: Bool,
  taken: Reuse.Taken,
) -> Result[Recovered]
  base = start(linked).with(lenient: lenient_files(linked, settings))
  cx = try Register.register(base, linked.modules)
  try Register.check_main(cx, linked.modules, linked.roots, linked.root.span, main_required)
  cx = cx.with(constants: taken.constants)
  done = try Constants.check_all(cx, taken.st, linked.modules, taken)
  cx = done.cx
  st = done.st
  # Like a constant, the default of a field belongs to no function, so a failure of one is the failure of the run.
  for module in linked.modules
    next if taken.clean.include?(module.key) and taken.lowered.none?

    for decl in module.declarations
      case decl
        Ast.Decl.Struct(node) ->
          st = try DefaultChecks.check_field_types(State.within(cx, module.file, module.prefix), st, node)
        _ -> st = st
      end
    end
  end

  st = try Natives.check_all(cx, st, linked.modules, taken.clean)
  st = try Hosts.check_all(cx, st, linked.modules, taken.clean)
  templates = Templates.find(linked.modules, cx.groups)
  for name in templates.keys
    cx = cx.with(templates: cx.templates.put(name, templates[name].decl))
  end

  try Marks.check(cx, st, linked.modules, taken.clean)

  needs = json_needs(cx, st, linked.modules)
  cx = cx.with(json_needs: needs.json, field_needs: needs.fields)
  problems: List[Failure.Problem] = []
  failed: List[String] = []
  passed: List[String] = []
  for module in linked.modules
    if taken.clean.include?(module.key)
      st = parameter_types(cx, st, module)
      if taken.lowered.some?
        st = try default_types(State.within(cx, module.file, module.prefix), st, module)
      end

      next
    end

    here = State.within(cx, module.file, module.prefix)
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) ->
          step = Statements.check_function(here.with(template: cx.templates.has_key?(node.name)), st, node)
          if step.ok?
            st = step.unwrap!
            passed = passed.push(node.name)
          elsif recover
            problems = problems.push(Failure.unpack(step.message))
            failed = failed.push(node.name)
          else
            return error(step.message)
          end

        _ -> st = st
      end
    end
  end

  expanded = try Templates.expand_all(cx, st, templates, recover, failed, &Statements.check_function)
  st = expanded.st
  problems = problems.concat(expanded.problems)
  failed = failed.concat(expanded.failed)
  # The node ids of the prelude functions start after the ids of the program. With modules taken from an earlier check
  # they can differ from a cold check; no answer reads them, so nothing may rely on them.
  more = taken.lowered.map { |found: Reuse.Lowered| found.prelude }.unwrap_or([])
  attached = try Prelude.attach(settings, base, st, more)
  unrolled = attached.st.unrolled
  checked = Checked(
    types: attached.st.types,
    resolved: attached.st.resolved,
    constants: done.order,
    constant_types: cx.constants,
    prelude: attached.modules,
    bodies: attached.st.bodies,
    step_tries: attached.st.step_tries,
    flat_safe: attached.st.flat_safe,
    bound: attached.st.bound,
    slots: attached.st.slots,
    type_args: attached.st.type_args,
    program: Comptime.expand(Templates.without(linked.modules, templates.keys).concat(expanded.modules), unrolled),
    built: Comptime.expand_built(attached.st.built, unrolled),
    templates: templates.keys,
    called: Templates.called(attached.st.instances),
    instance_at: attached.st.instance_at,
    needy: Set.new(cx.json_needs.keys.concat(cx.field_needs.keys)).to_a,
    reaches: attached.st.reaches,
  )

  ok(Recovered(checked: checked, problems: problems, failed: failed, passed: Set.new(passed), unfit: expanded.unfit))
end

# The parameter types of the functions of a module whose bodies are not checked (a clean module), as the check of a
# body records them (State.record_bound): a named argument of a call names a parameter, and `agentica type-at` gives
# its type (query/named_args.agc). An extern function has no body, and its check records none (check_function_body):
# it is left out here too, so the answer is the one of a check from the start.
def parameter_types(cx: State.Cx, st: State.St, module: Linker.LinkedModule) -> State.St
  out = st
  for decl in module.declarations
    case decl
      Ast.Decl.Function(node) ->
        next if node.native.some? or node.host.some?

        case cx.functions.get(node.name)
          some(signature) ->
            index = 0
            while index < node.params.size and index < signature.params.size
              out = State.record_bound(out, node.params[index].id, [signature.params[index]])
              index += 1
            end

          none -> out = out
        end

      _ -> out = out
    end
  end

  out
end

# The types of the defaults of the parameters of a clean module, which the lowering reads at each call.
def default_types(cx: State.Cx, st: State.St, module: Linker.LinkedModule) -> Result[State.St]
  out = st
  for decl in module.declarations
    case decl
      Ast.Decl.Function(node) ->
        signature = cx.functions.get(node.name)
        if signature.some? and node.params.any? { |param: Ast.Param| param.default.some? }
          out = try DefaultChecks.check_types(cx, out, node, signature.unwrap!.params)
        end

      _ -> next
    end
  end

  ok(out)
end

# Cx.json_needs and Cx.field_needs: the body of each generic function of every module (a template with its comptime
# forms left out) is checked once with no needs known, which gives what its own JSON.encode and JSON.from calls need
# and the generic functions it calls (a template with comptime forms of its own needs the fields of every type
# parameter); then a callee's needs, bound by each call, become the caller's until nothing changes. A body that fails
# is left out here: the check of the
# bodies reports it. A need is a variable of the function or an Optional, JSON.Field or Map key of one, so a function
# has a few at most and the loop ends.
def json_needs(cx: State.Cx, st: State.St, modules: List[Linker.LinkedModule]) -> Needs
  needs: Map[String, List[T.Type]] = {}
  fields: Map[String, List[T.Type]] = {}
  passes: List[JsonPass] = []
  for module in modules
    # A body with a name nobody reads still has its needs; the check of the bodies reports the name.
    here = State.within(cx, module.file, module.prefix).with(lenient: Set.new([module.file]), needs_only: true)
    for decl in module.declarations
      case decl
        Ast.Decl.Function(node) if node.type_parameters.size > 0 ->
          # A template with comptime forms of its own needs the fields of every type parameter: its instances read and
          # build them. One that only calls templates or derived methods gets their needs through its calls.
          if cx.templates.has_key?(node.name) and Templates.own_forms?(node)
            for name in node.type_parameters
              fields = add_json_need(fields, node.name, T.Type.Var(name))
            end
          end

          template = here.with(template: cx.templates.has_key?(node.name))
          step = Statements.check_function(template, st.with(json_uses: []), node)
          if step.ok?
            for use in step.unwrap!.json_uses
              case use
                State.JsonUse.Need(type) -> needs = add_json_need(needs, node.name, type)
                State.JsonUse.Pass(callee, found) ->
                  passes = passes.push(JsonPass(caller: node.name, callee: callee, found: found))
              end
            end
          end

        _ -> needs = needs
      end
    end
  end

  changed = true
  while changed
    changed = false
    for pass in passes
      for need in needs.get(pass.callee).unwrap_or([])
        bound = CheckTypes.encode_needs(cx, CheckTypes.substitute(need, pass.found))
        for inherited in bound.unwrap_or([])
          grown = add_json_need(needs, pass.caller, inherited)
          if grown[pass.caller].size != needs.get(pass.caller).unwrap_or([]).size
            needs = grown
            changed = true
          end
        end
      end

      # The caller's module checks the parts of a bound field need that it fixes; its variables pass on.
      for need in fields.get(pass.callee).unwrap_or([])
        for name in CheckTypes.variable_names(CheckTypes.substitute(need, pass.found))
          grown = add_json_need(fields, pass.caller, T.Type.Var(name))
          if grown[pass.caller].size != fields.get(pass.caller).unwrap_or([]).size
            fields = grown
            changed = true
          end
        end
      end
    end
  end

  Needs(json: needs, fields: fields)
end

def add_json_need(needs: Map[String, List[T.Type]], name: String, need: T.Type) -> Map[String, List[T.Type]]
  needs.put(name, CheckTypes.add_need(needs.get(name).unwrap_or([]), need))
end

# What the run starts from: nothing, or the entries of the unchanged modules of the earlier check.
def taking(linked: Linker.Linked, reusing: Optional[Reusing]) -> Reuse.Taken
  case reusing
    some(found) ->
      before = found.earlier
      old = State.fresh().with(
        types: before.checked.types,
        resolved: before.checked.resolved,
        bound: before.checked.bound,
        bodies: before.checked.bodies,
        step_tries: before.checked.step_tries,
        flat_safe: before.checked.flat_safe,
        slots: before.checked.slots,
        type_args: before.checked.type_args,
      )

      Reuse.take(linked, before.linked, old, before.checked.constant_types, found.clean)
    none ->
      st = State.fresh().with(types: State.no_types(ids_of(linked)))
      nothing_clean: Set[String] = Set.new([])
      Reuse.Taken(st: st, constants: {}, clean: nothing_clean)
  end
end

# The number of node ids of the program, with the room the linker took for the receivers of constants (Linked.ids).
def ids_of(linked: Linker.Linked) -> Int = linked.ids
