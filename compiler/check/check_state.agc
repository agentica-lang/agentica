## The state of the checker (a state that is passed and returned, not mutated): what is fixed for the run
## (Cx), what changes while the tree is walked (St), and the small operations on them that every part of the checker
## uses. A check function takes Cx and St and returns the new St with its result (Out for an expression), or fails with
## a packed Problem (diagnostics/problem.agc), so `try` stops at the first diagnostic.

import Model from "../catalog/builtin_model"
import {CALLABLE_NAMES} from "../catalog/builtins"
import Diag from "../diagnostics/diagnostic"
import Failure from "../diagnostics/problem"
import Linker from "../modules/linker"
import Ast from "../syntax/ast"
import Source from "../syntax/source"
import Types from "../syntax/types"
import Help from "check_help"
import Defaults from "defaults"

## A name in scope: its type, whether it cannot be assigned (a for variable), and how many scopes were open when it was
## introduced (a block cannot assign a name from outside it, so the level tells which side a name is on).
## slot is the key of the name in `St.locals` (the offset where it is introduced) when CHECK-UNUSED-VARIABLE watches
## it, and -1 for a parameter of a function, which is never watched.
struct Binding
  type: Types.Type
  immutable: Bool
  level: Int
  slot: Int
end

## How a watched name was introduced: an assignment, a `for` variable, the parameter of a block or a name of a `case`
## pattern. The help of CHECK-UNUSED-VARIABLE depends on it.
enum Origin
  Variable
  ForVariable
  BlockParameter
  PatternBinding
end

## A name that has to be read before the function ends (CHECK-UNUSED-VARIABLE): where it is introduced (`span`), how,
## its type, and the value it is set to (the iterable of a `for`), none for a parameter or a pattern name. `tryable` is
## whether `try` is allowed where the name is introduced (try_allowed?), which its help depends on.
struct Local
  name: String
  span: Source.Span
  origin: Origin
  type: Types.Type
  value: Optional[Ast.Expr]
  tryable: Bool
end

## The result type of the function or block being checked. Infer is a block whose result is not known yet: the first
## return or the last expression gives it. InferResult is a block that must give a Result of a type not known yet (the
## block of Task.map): the first return or the last expression gives the whole type, which must be a Result, and
## `try` works in it, since the outer type is a Result whatever the inner one is. Open is an Infer block that may be
## Void, while the `if` or `case` that ends it is checked: only its last branch tells whether the block gives a value.
enum Slot
  Infer
  InferResult
  Open(Branches)
  Known(Types.Type)
end

## What the branches of a last `if` or `case` gave so far (Slot.Open): the type of the first one with a value (Unknown
## before it), each last expression with its own type, the span of the first one that is Void, and the problem of the
## first one of another type. A Void branch makes the block Void: then the last expressions are dropped values, and the
## problem does not count.
struct Branches
  type: Types.Type = Types.Type.Unknown
  values: List[Given] = []
  void_at: Optional[Source.Span] = none
  clash: Optional[String] = none
end

## The last expression of a branch and its type.
struct Given
  value: Ast.Expr
  type: Types.Type
end

## The block being checked and the scope depth at its start, for CHECK-CAPTURED-ASSIGNMENT. each_receiver is the list
## of a List.each call, which the help text names. required is true when the call refuses a block that gives no value
## (List.map), which matters while the result is not known (Slot.Infer).
struct Capture
  boundary: Int
  params: List[Ast.BlockParam]
  each_receiver: Optional[Ast.Expr]
  required: Bool
end

## What a method call, or a field access that names a method, resolved to: the receiver stays as it is (Self, for to_s
## on a String), it is printed (Text, to_s) or inspected (Inspect), or it is the first argument of the builtin Call.
## Each holds the type of the receiver. Members is Type.members on a struct type: the fields of the struct. Codec is
## Type.codec: the linked name of the type and its fields (none for an enum). FieldCall is `receiver.name(args)` where
## name is an Fn field of the struct: the call of the function the field holds. VariantName is `value.name` on an enum
## value. Values is `E.values`: the linked name of the enum and its variants in declaration order. Parse is
## `E.parse(text)`: the linked name of the enum and its first variant. FieldName is `field.name` in a copy of a
## `comptime for` body: the name of that field. Field is `value[field]` there: a read of the field of that name.
## TypeCall is `User.from_map(map)`: the call of the std/derive function with the arguments alone, and the struct.
enum Resolved
  Self(Types.Type)
  Text(Types.Type)
  Inspect(Types.Type)
  Call(String, Types.Type)
  TypeCall(String, Types.Type)
  Members(List[Model.Named])
  Codec(String, List[Model.Named])
  FieldCall
  VariantName
  Values(String, List[String])
  Parse(String, String)
  FieldName(String)
  Field(String)
end

## The field that the name of a `comptime for` stands for in one copy of the body: the linked name of the struct, the
## field's name and its type (with the struct's type arguments put in, when the struct is a bound type parameter).
struct ComptimeField
  owner: String
  name: String
  type: Types.Type
end

## An instance of a template (a generic function with comptime forms, comptime_templates.agc) that a call asks for:
## its name (`template[User]`), the template, the types bound to its type parameters in order, the structs and enums
## whose private fields it may read (the ones in the types its JSON and field needs bind, which every call that asked
## for it was allowed to read), and where it was first asked for (the file and the span of the call).
struct Instance
  name: String
  template: String
  types: List[Types.Type]
  opened: List[String]
  file: String
  span: Source.Span
end

## What an instance adds to each function that reaches it (Comptime.reach): its size in nodes (its template's, then
## its comptime copies' too once it is checked), the instances it asks for, and the functions that reach it.
struct Reach
  size: Int
  asks: List[String]
  roots: List[String]
end

## What one function reaches: the nodes of its comptime copies and of every instance it reaches, through other
## instances too, and those instances, each counted once; and where it is reported when it goes past the budget (its
## file, the span of its name and its signature).
struct Charge
  nodes: Int
  reached: Set[String]
  file: String
  span: Source.Span
  signature: String
end

## The parameter types and the result type of a function, and how many arguments a call takes (Defaults.Shape). A
## generic function lists its type parameters; its types have them as type variables. names are the parameter names,
## which a call may give its arguments with.
struct Signature
  type_parameters: List[String]
  params: List[Types.Type]
  result: Types.Type
  shape: Defaults.Shape
  names: List[String]
end

## Where a module constant is declared and what it is set to: the value is how a default that names the constant is
## judged (CHECK-DEFAULT-VALUE), and the file is the one a problem about a blanked value is reported in. blanked is
## true when the value is the 0 that the check cache leaves in the stub of a long constant (checker.agc, blanked?).
struct ConstSite
  file: String
  value: Ast.Expr
  blanked: Bool
end

## Where the fields of a struct are declared: the file, and the span of each field in declaration order (the same
## order as Cx.structs). A diagnostic that points at a field of a struct from another file leaves the note out, because
## a note holds a span and no file.
## hidden holds the private fields, the ones after the `private` line of the struct (CHECK-PRIVATE-FIELD).
struct FieldSite
  file: String
  spans: List[Source.Span]
  hidden: List[String] = []
end

## What a derived method (`@Derive(...)`) is called on: a value of the struct (`user.key`) or the struct's name
## (`User.from_map(map)`).
enum DerivedOn
  Value
  Type
end

## A method that `@Derive(...)` gives a struct: the linked name of the function of its derivation and what it is
## called on.
struct Derived
  template: String
  on: DerivedOn
end

## What is fixed while the declarations are checked. structs and enums hold the builtin ones and the program's;
## struct_params the type parameters of each generic struct (a plain struct has no entry); field_sites where the fields
## of each struct of the program are declared (a builtin record has none); c_structs the C structs of the extern blocks
## (Ast.StructDecl.layout), by linked name; callbacks the Fn type that the function of each callback of the extern
## blocks takes (Ast.Callback), by linked name; natives the functions of the extern blocks, by linked name;
## field_defaults the names of the fields that have a default value, by struct; functions the program's; constants the
## type of each module constant by linked name, which grows as the initializers are checked in order; const_sites where
## each module constant is declared and its value, by linked name. type_params are the type parameters in scope (while
## the fields of a generic struct, the variants of a generic enum or the signature and body of a generic function are
## checked). file is the file of the declaration being checked, prefix the prefix of the linked names of its module
## (Linker.LinkedModule.prefix: "" for the root file), which tells whether a private field of a struct is visible
## (private_fields), homes the prefix of the file of each module block by the prefix of the block, texts the source of
## every file by name. expression checks an expression: the cycle between expressions and statements goes through this
## field (check_expr.agc puts its own function here), because a module cannot import one that imports it. prelude is
## true while the files of the compiler prelude are checked (check_prelude.agc): their type variables are opaque types,
## and a Map key or Set element may be one. json_needs holds, by linked name, what each generic function needs of its
## type arguments for the JSON.encode and JSON.from calls of its body and of the generic functions it calls
## (checker.agc computes it before the bodies are checked): each is a type variable, or an Optional, JSON.Field or Map
## key of one, that must be encodable once the variables are bound. field_needs holds, the same way, the types whose
## fields a template reads and builds (every type parameter of a template), directly or through the generic functions
## it calls: the private fields of every struct in them must be visible where the variables are bound. lenient is the
## files in which a name that nothing reads is no error (CHECK-UNUSED-VARIABLE): the roots of a query, as for an unused
## import. std is the prefixes of the modules of the standard library. modules are the linked modules (for
## Linker.std_written). comptime_fields holds, by the name of each `comptime for` around the code being checked, the
## field that its copy stands for, and copies_from the first id a copy of its body may take (Checker.copies_from).
## templates holds each template by linked name; while an instance is checked, bound_types holds the type bound to each
## type parameter of its template and opened the structs whose private fields it may read (State.Instance.opened).
## template is true while the body of a template is checked once for any type, where its comptime forms are left to the
## instances. quiet is true in the plain code of an instance, which that check already covered: a dropped value or a
## name that nothing reads is no error there (State.introduce_local, check_unused.agc). holder is the instance being
## checked, "" in a function of the program. derived holds the methods of each struct with a `@Derive(...)`, by name,
## and groups the methods of each `@Derivation(name)` group of the program, by its linked name (derivations.agc).
## needs_only is true while a body is read only for its needs (Checker.json_needs), where the value of a constant that
## the check cache blanked is no failure: the body passed its check, or is checked again after.
struct Cx
  help: Help.Tables
  structs: Map[String, List[Model.Named]]
  struct_params: Map[String, List[String]]
  field_sites: Map[String, FieldSite]
  field_defaults: Map[String, Set[String]]
  enums: Map[String, Model.EnumDef]
  aliases: Map[String, Ast.TypeAliasDecl]
  resources: Set[String]
  c_structs: Set[String]
  callbacks: Map[String, Types.Type]
  natives: Set[String]
  functions: Map[String, Signature]
  constants: Map[String, Types.Type]
  const_sites: Map[String, ConstSite]
  type_params: List[String]
  file: String
  prefix: String
  homes: Map[String, String]
  texts: Map[String, String]
  expression: Fn[Cx, St, Ast.Expr, Types.Type, Bool, Result[Out]]
  prelude: Bool
  json_needs: Map[String, List[Types.Type]]
  lenient: Set[String]
  std: Set[String]
  modules: List[Linker.LinkedModule]
  host_resources: Map[String, Bool] = {}
  comptime_fields: Map[String, ComptimeField] = {}
  copies_from: Int = 0
  templates: Map[String, Ast.FunctionDecl] = {}
  bound_types: Map[String, Types.Type] = {}
  opened: List[String] = []
  field_needs: Map[String, List[Types.Type]] = {}
  template: Bool = false
  quiet: Bool = false
  holder: String = ""
  derived: Map[String, Map[String, Derived]] = {}
  groups: Map[String, Map[String, Derived]] = {}
  needs_only: Bool = false
end

## A field of the struct that a `T.build` makes: its name, the statements of its checked copy of the block, the last
## of which gives the value, and whether that value is a Result of the field's type rather than the field's type.
struct BuiltField
  name: String
  body: List[Ast.Stmt]
  result: Bool
end

## What a `T.build` makes: the linked name of the struct and a BuiltField for each field, in declaration order.
struct Built
  owner: String
  fields: List[BuiltField]
end

## What the body of a generic function does with JSON that its callers must know: Need is a JSON.encode or JSON.from
## of a value whose type has type variables, with what it needs (CheckTypes.encode_needs); Pass is a call or a
## reference of a generic function, with the type arguments it binds, which may hold the variables of the body.
enum JsonUse
  Need(Types.Type)
  Pass(String, Map[String, Types.Type])
end

## What changes while a function is checked: the type of each node in a list indexed by id (set once the run starts,
## with one slot per node id of the program) and the resolution of the nodes that have one in a Map, the names in
## scope, how many scopes are open, the result type, the loop depth, the block being checked, the nodes of the range
## chain being checked, the signature of the function (for the diagnostics) and the nesting depth (CHECK-TOO-DEEP). The
## names in scope are one persistent Map: a scope is a snapshot of it, so closing a scope puts the snapshot back and
## nothing is ever deleted. bodies is the function of the prelude that each call of a prelude builtin runs, by the id
## of the call (the lowering reads it). step is true inside the block of a Lazy method, where a failed `try` ends the
## pipeline instead of returning from the block, and step_tries holds the id of each such `try` (the lowering emits
## try-step for them). flat_safe holds the id of each `o&.member` whose member is an Optional itself, so the result
## is that Optional and not one more level (the lowering wraps in `some` the others). bound holds what each name
## binding introduced, by the id of its node (see record_bound); it is
## for the queries (`agentica type-at`), and the lowering never reads it. probe is true while a block is checked only
## to learn its result type (Stmt.check_block_in): an error(...) with no expected type then has the type
## Result[Unknown] and does not fix the result of the block, and nothing checked in that run is kept. json_uses holds
## the JsonUse of the body in order; only the run that computes Cx.json_needs reads it. locals are the names that the
## function introduced and must read (by the offset of their span), reads the ones a read has reached, writes the ones
## that an assignment set again, and assigning the ones whose assignment is being checked, where a read of the name
## itself is no use of it (check_variables.agc). slots holds, by the id of each call with named arguments, the
## parameter each of its arguments fills in source order (Ast.Call.slots), which the lowering reads. type_args holds
## the type arguments of each call of a generic function or builtin, by the id of the call (see record_type_args).
## unrolled holds, by the id of each `comptime for`, the statements of its checked copies in order (comptime.agc), and
## built, by the id of each `T.build`, the checked copy of its block for each field (Built). expansions counts the
## nodes of the comptime copies of the instance being checked; root is the function (or constant) of the program being
## checked, reaches holds each instance by name and charges each function by name (Comptime.reach), most is the most
## that a function reaching the instance being checked has spent, sizes the nodes of each template and iterated its
## iterated type parameters (Templates.iterated_parameters), both by template.
## instance_at holds the name of the instance each call of a template calls, by the id of the call, and instances the
## instances asked for, in the order of the first call (comptime_templates.agc). known holds, by the prefix of a module
## or the name of an instance, the sorted names of the structs that a use of an untyped block parameter may mean
## (check_infer.agc, with_known). hinted is the id of the expression whose expected type is only a hint (expr_hinted),
## -1 for none. retried is true while a value is checked with such a hint and is checked again without it when it fails
## (Stmt.open_value): a value inside it is then not checked again, so nested blocks do not double the checks.
struct St
  types: List[Types.Type]
  resolved: Map[Int, Resolved]
  vars: Map[String, Binding]
  depth: Int
  result: Slot
  loops: Int
  capture: Optional[Capture]
  range_chain: List[Int]
  signature: String
  nest: Int
  bodies: Map[Int, String]
  step: Bool
  step_tries: Set[Int]
  flat_safe: Set[Int]
  bound: Map[Int, List[Types.Type]]
  probe: Bool
  json_uses: List[JsonUse]
  locals: Map[Int, Local]
  reads: Set[Int]
  writes: Set[Int]
  assigning: Set[Int]
  slots: Map[Int, List[Int]] = {}
  type_args: Map[Int, List[Types.Type]] = {}
  unrolled: Map[Int, List[Ast.Stmt]] = {}
  built: Map[Int, Built] = {}
  expansions: Int = 0
  root: String = ""
  reaches: Map[String, Reach] = {}
  charges: Map[String, Charge] = {}
  most: Int = 0
  sizes: Map[String, Int] = {}
  iterated: Map[String, Set[String]] = {}
  instance_at: Map[Int, String] = {}
  instances: List[Instance] = []
  known: Map[String, List[String]] = {}
  hinted: Int = -1
  retried: Bool = false
end

## A call of a builtin that has its own rule: the call, its arguments, the form of the builtin that takes that many
## arguments, and the type the context expects (Unknown when none).
struct Site
  node: Ast.Call
  args: List[Ast.Expr]
  selected: Model.Builtin
  expected: Types.Type
end

## The result of checking an expression: the new state and the type.
struct Out
  st: St
  type: Types.Type
end

## The deepest nesting of expressions and statements the checker accepts (CHECK-TOO-DEEP beyond it).
def nesting_limit() -> Int = 1000

## A list of `count` slots with no type, built from repeats of at most MAX_REPEAT, so no runtime error escapes for a
## huge program.
def no_types(count: Int) -> List[Types.Type]
  types: List[Types.Type] = []
  left = count
  while left > 0
    size = MAX_REPEAT
    if left < MAX_REPEAT
      size = left
    end

    types = types.concat(List.repeat(Types.Type.Unknown, size))
    left -= size
  end

  types
end

## The state with a slot with no type for every id below `next_id`, for a copy whose ids end there. The slots are
## pushed one by one: a concat would build the whole list again for each copy.
def grow_types(st: St, next_id: Int) -> St
  types = st.types
  while types.size < next_id
    types = types.push(Types.Type.Unknown)
  end

  st.with(types: types)
end

## The state with what the check of a copy learned about each node (its type, resolution and bound names) put on the
## node of the original too, by `ids` (AstCopy.BodyCopy.ids): the queries read the tree as written, and a `comptime
## for` body there answers as the copy for the first field. The lowering never reads the original.
def mirror(st: St, ids: Map[Int, Int]) -> St
  types = st.types
  resolved = st.resolved
  bound = st.bound
  for original in ids.keys
    copy = ids[original]
    types = types.set(original, st.types[copy])
    found = st.resolved.get(copy)
    if found.some?
      resolved = resolved.put(original, found.unwrap!)
    end

    names = st.bound.get(copy)
    if names.some?
      bound = bound.put(original, names.unwrap!)
    end
  end

  st.with(types: types, resolved: resolved, bound: bound)
end

## The state at the start of a function: no names, no types.
def fresh() -> St
  no_tries: Set[Int] = Set.new([])
  no_flat: Set[Int] = Set.new([])
  no_reads: Set[Int] = Set.new([])
  no_writes: Set[Int] = Set.new([])
  no_assigning: Set[Int] = Set.new([])
  St(
    types: [],
    resolved: {},
    vars: {},
    depth: 0,
    result: Slot.Known(Types.Type.Void),
    loops: 0,
    capture: none,
    range_chain: [],
    signature: "",
    nest: 0,
    bodies: {},
    step: false,
    step_tries: no_tries,
    flat_safe: no_flat,
    bound: {},
    probe: false,
    json_uses: [],
    locals: {},
    reads: no_reads,
    writes: no_writes,
    assigning: no_assigning,
  )
end

## The state with one more JsonUse of the body.
def use_json(st: St, use: JsonUse) -> St = st.with(json_uses: st.json_uses.push(use))

## The failure of a diagnostic with a help text.
def fail_help(cx: Cx, st: St, code: String, message: String, span: Source.Span, help: String) -> String
  Failure.pack(Failure.problem(cx.file, st.signature, code, message, span, Diag.Help.Hint(help)))
end

## The failure of a diagnostic with no help.
def fail(cx: Cx, st: St, code: String, message: String, span: Source.Span) -> String
  Failure.pack(Failure.problem(cx.file, st.signature, code, message, span, Diag.Help.NoHelp))
end

## The failure of a diagnostic whose help may be absent ("" is no help).
def fail_maybe(cx: Cx, st: St, code: String, message: String, span: Source.Span, help: String) -> String
  return fail(cx, st, code, message, span) if help == ""

  fail_help(cx, st, code, message, span, help)
end

## The failure of a diagnostic with the signature of the callee as a note.
def fail_callee(cx: Cx, st: St, code: String, message: String, span: Source.Span, callee: String) -> String
  base = Failure.problem(cx.file, st.signature, code, message, span, Diag.Help.NoHelp)
  Failure.pack(base.with(callee: callee))
end

## The failure of a type mismatch: "expected T, found U" with the types as notes and the conversion help.
def mismatch(cx: Cx, st: St, expected: Types.Type, actual: Types.Type, span: Source.Span) -> String
  base = Failure.problem(
    cx.file,
    st.signature,
    "CHECK-TYPE-MISMATCH",
    "expected #{Types.to_text(expected)}, found #{Types.to_text(actual)}",
    span,
    hint_of(Help.conversion(expected, actual)),
  )

  Failure.pack(base.with(expected: Types.to_text(expected), actual: Types.to_text(actual)))
end

## actual, or the failure of a mismatch when there is an expected type and it differs.
def ensure(cx: Cx, st: St, actual: Types.Type, expected: Types.Type, span: Source.Span) -> Result[Types.Type]
  if !Types.unknown?(expected) and !Types.same?(actual, expected)
    return error(mismatch(cx, st, expected, actual, span))
  end

  ok(actual)
end

## Checks an expression through the hook, where a Void value is an error.
def expr(cx: Cx, st: St, node: Ast.Expr, expected: Types.Type) -> Result[Out]
  cx.expression.call(cx, st, node, expected, false)
end

## Checks an expression where a Void value is allowed (a statement, a completion).
def expr_completion(cx: Cx, st: St, node: Ast.Expr, expected: Types.Type) -> Result[Out]
  cx.expression.call(cx, st, node, expected, true)
end

## Checks an expression where a Void value is allowed only when completion is true.
def expr_completion_if(cx: Cx, st: St, node: Ast.Expr, expected: Types.Type, completion: Bool) -> Result[Out]
  cx.expression.call(cx, st, node, expected, completion)
end

## Checks an expression whose expected type is a hint, for a `none` or an empty list: the type in the result is its
## own, also when it is another one or Void.
def expr_hinted(cx: Cx, st: St, node: Ast.Expr, hint: Types.Type) -> Result[Out]
  out = try cx.expression.call(cx, st.with(hinted: Ast.expr_id(node)), node, hint, true)
  ok(out.with(st: out.st.with(hinted: -1)))
end

## The state with the type of a node recorded.
def record_type(st: St, id: Int, type: Types.Type) -> St = st.with(types: st.types.set(id, type))

## The state with the types that a node introduced as names recorded: one for a parameter, a block parameter, a binding
## or a `for` statement (the type of its variable), and one for each payload position of a variant pattern (the type of
## the name there, if the slot has one). The result annotation of a function has its result type, for
## Analysis.bodies. They are kept apart from `types`, which holds expressions only, so a type that
## only a binding names does not reach the lowering.
def record_bound(st: St, id: Int, types: List[Types.Type]) -> St = st.with(bound: st.bound.put(id, types))

## The state with the slots of a call with named arguments recorded.
def record_slots(st: St, id: Int, slots: List[Int]) -> St = st.with(slots: st.slots.put(id, slots))

## The state with the type arguments of a generic call recorded: those of a function in the order of its type
## parameters, those of a builtin in the order its type variables first appear in its catalog row (parameters, then
## result), Unknown for one the call leaves open. For Analysis.bodies; the lowering never reads them.
def record_type_args(st: St, id: Int, types: List[Types.Type]) -> St = st.with(type_args: st.type_args.put(id, types))

## The state with the resolution of a node recorded.
def record_resolved(st: St, id: Int, resolved: Resolved) -> St = st.with(resolved: st.resolved.put(id, resolved))

## Whether the node `id` was resolved to a call of an `Fn` field (`store.put(a, b)`).
def field_call?(resolved: Map[Int, Resolved], id: Int) -> Bool
  found = resolved.get(id)
  return false if found.none?

  case found.unwrap!
    Resolved.FieldCall -> true
    _ -> false
  end
end

## The binding of a name, or none when the name is not in scope.
def lookup(st: St, name: String) -> Optional[Binding] = st.vars.get(name)

## Opens a scope: the state to give back to leave when it is closed.
def enter(st: St) -> St = st.with(depth: st.depth + 1)

## Closes the scope opened from before: the names, the depth and nothing else go back; types and resolutions stay.
def leave(st: St, before: St) -> St = st.with(vars: before.vars, depth: before.depth)

## Whether `try` is allowed in the function or block being checked: it returns a Result (a block with an inferred
## result qualifies only when it must give a Result), or it is the block of a Lazy method, where a failed `try` ends
## the pipeline.
def try_allowed?(st: St) -> Bool
  return true if st.step

  case st.result
    Slot.Known(type) -> Types.is?(type, "Result")
    Slot.InferResult -> true
    Slot.Infer -> false
    Slot.Open(_) -> false
  end
end

## Introduces a name (a parameter, a binding, a pattern variable, a for variable) in the scope: no builtin constructor
## or function name, and no shadowing. `_` binds nothing: it can repeat and it is never in scope to be read. The name
## is not watched by CHECK-UNUSED-VARIABLE (a parameter of a function).
def introduce(cx: Cx, st: St, name: String, type: Types.Type, span: Source.Span, immutable: Bool) -> Result[St]
  introduce_slot(cx, st, name, type, span, immutable, -1)
end

## `introduce` for a name that CHECK-UNUSED-VARIABLE watches: it must be read before the function ends, unless it
## starts with `_`. `span` is where a clash is reported; `shown` is where the name is introduced, which an unused
## name is reported at, and its offset is the name's key. `value` is what the name is set to, if anything.
def introduce_local(
  cx: Cx,
  st: St,
  name: String,
  type: Types.Type,
  span: Source.Span,
  immutable: Bool,
  origin: Origin,
  shown: Source.Span,
  value: Optional[Ast.Expr],
) -> Result[St]
  return introduce_slot(cx, st, name, type, span, immutable, -1) if name.start_with?("_") or cx.quiet

  key = shown.start.offset
  introduced = try introduce_slot(cx, st, name, type, span, immutable, key)
  local = Local(name: name, span: shown, origin: origin, type: type, value: value, tryable: try_allowed?(introduced))
  ok(introduced.with(locals: introduced.locals.put(key, local)))
end

## CHECK-NOT-CONSTRUCTIBLE for a construction, a .with or a T.build of a builtin record that only its builtins build,
## so that each value is valid (a Time.Date is a real day).
def not_constructible(cx: Cx, st: St, name: String, span: Source.Span) -> String
  fail_help(
    cx,
    st,
    "CHECK-NOT-CONSTRUCTIBLE",
    "#{Types.display_name(name)} is built only by its builtins",
    span,
    "use #{Types.display_name(name)}.new(...), which checks the fields and returns a Result",
  )
end

## The state at the start of the check of `root`, a function or constant of the program in `file`, named at `span`.
def start_root(st: St, root: String, file: String, span: Source.Span, signature: String) -> St
  charge = Charge(nodes: 0, reached: Set.new([]), file: file, span: span, signature: signature)
  st.with(root: root, charges: st.charges.put(root, charge))
end

## The state after the name of `binding` was read, unless it is the name that is being assigned.
def read(st: St, binding: Binding) -> St
  return st if binding.slot < 0 or st.reads.include?(binding.slot) or st.assigning.include?(binding.slot)

  st.with(reads: st.reads.add(binding.slot))
end

## The state at the start of the assignment to `binding`: it is set again, and a read of it in the value is no use.
def assigning(st: St, binding: Binding) -> St
  return st if binding.slot < 0

  st.with(writes: st.writes.add(binding.slot), assigning: st.assigning.add(binding.slot))
end

## The state at the end of the assignment to `binding`.
def assigned(st: St, binding: Binding) -> St
  return st if binding.slot < 0

  st.with(assigning: st.assigning.delete(binding.slot))
end

## The state with no name to watch: the start of a function or of a constant.
def forget_locals(st: St) -> St
  no_reads: Set[Int] = Set.new([])
  st.with(locals: {}, reads: no_reads, writes: no_reads, assigning: no_reads)
end

## CHECK-REDEFINED-NAME for ok, error, some and none, which are builtin constructors.
def reserve_constructor(cx: Cx, st: St, name: String, span: Source.Span) -> Result[Bool]
  if name == "ok" or name == "error" or name == "some" or name == "none"
    return error(fail(cx, st, "CHECK-REDEFINED-NAME", "\"#{name}\" is a builtin constructor", span))
  end

  ok(true)
end

## CHECK-REDEFINED-NAME for the names a local may not take: ok, error, some, none, puts, print, gets and gets!.
def reserve_local(cx: Cx, st: St, name: String, span: Source.Span) -> Result[Bool]
  try reserve_constructor(cx, st, name, span)
  if name == "puts" or name == "print" or name == "gets" or name == "gets!"
    return error(
      fail_help(
        cx,
        st,
        "CHECK-REDEFINED-NAME",
        "\"#{name}\" is a builtin function",
        span,
        "choose another name, such as line or text",
      ),
    )
  end

  ok(true)
end

## The names a program may use as a value or a call, for the did-you-mean help: names in scope, functions, public
## builtins.
def visible_names(cx: Cx, st: St) -> List[String] = st.vars.keys.concat(cx.functions.keys).concat(CALLABLE_NAMES)

## A Diag.Help for a help text that may be absent ("" is absent).
def hint_of(text: String) -> Diag.Help
  return Diag.Help.NoHelp if text == ""

  Diag.Help.Hint(text)
end

## The context for a declaration of the module with that file and prefix (Linker.LinkedModule).
def within(cx: Cx, file: String, prefix: String) -> Cx = cx.with(file: file, prefix: prefix)

## The private fields of the struct `name` that the module being checked may not name: none in the module that declares
## the struct (its linked name has that module's prefix), in a module block of the file that declares it at its top
## level (a block sees the file's private names), and for a builtin record. A struct declared in a block keeps its
## private fields from the rest of the file.
def private_fields(cx: Cx, name: String) -> List[String]
  site = cx.field_sites.get(name)
  return [] if site.none? or site.unwrap!.hidden.size == 0

  declared = name.slice(0, name.length - Types.display_name(name).length)
  return [] if cx.opened.include?(name) or declared == cx.prefix or declared == cx.homes.get(cx.prefix, cx.prefix)

  site.unwrap!.hidden
end

## The fields of the struct `name` that a help may show here: the private ones are left out outside the struct's
## module.
def shown_fields(cx: Cx, name: String, fields: List[Model.Named]) -> List[Model.Named]
  hidden = private_fields(cx, name)
  return fields if hidden.size == 0

  fields.select do |field: Model.Named| !hidden.include?(field.name) end
end

## CHECK-PRIVATE-FIELD at `span`, for the private field `field` of the struct `name` named outside its module.
def private_field(cx: Cx, st: St, name: String, field: String, span: Source.Span) -> String
  struct_name = Types.written_type(name)
  fail_help(
    cx,
    st,
    "CHECK-PRIVATE-FIELD",
    "the field \"#{field}\" of \"#{struct_name}\" is private to the module that declares it",
    span,
    "only that module reads, sets or gives a private field; call one of its functions instead",
  )
end

## CODE in the file of a blanked constant, whose value the stub does not hold: the front end drops an answer that a
## stub gave and checks the whole text again (analysis/front.agc, stand_in?), so a cached check answers as a full one.
def blanked_failure(cx: Cx, st: St, site: ConstSite, code: String) -> String
  fail(cx.with(file: site.file), st, code, "the value of a long constant is not known here", Ast.expr_span(site.value))
end

private

# List.repeat halts above this count (RUNTIME-INVALID-COUNT), and a program of about 5.7 MB of source has more node
# ids.
MAX_REPEAT = 1_048_576

def introduce_slot(
  cx: Cx,
  st: St,
  name: String,
  type: Types.Type,
  span: Source.Span,
  immutable: Bool,
  slot: Int,
) -> Result[St]
  return ok(st) if name == "_"

  try reserve_local(cx, st, name, span)
  if cx.comptime_fields.has_key?(name)
    return error(
      fail_help(
        cx,
        st,
        "CHECK-SHADOWED-NAME",
        "\"#{name}\" is the field of a comptime for or T.build here; Agentica does not allow shadowing",
        span,
        "choose another name",
      ),
    )
  end

  existing = st.vars.get(name)
  if existing.some?
    if existing.unwrap!.immutable
      return error(
        fail_help(
          cx,
          st,
          "CHECK-SHADOWED-NAME",
          "\"#{name}\" is already visible; Agentica does not allow shadowing",
          span,
          "choose another name",
        ),
      )
    end

    return error(
      fail_help(
        cx,
        st,
        "CHECK-SHADOWED-NAME",
        "\"#{name}\" is already visible; Agentica does not allow shadowing",
        span,
        "assign to it with \"#{name} = value\" instead of introducing it again, or choose another name",
      ),
    )
  end

  binding = Binding(type: type, immutable: immutable, level: st.depth, slot: slot)
  ok(st.with(vars: st.vars.put(name, binding)))
end
