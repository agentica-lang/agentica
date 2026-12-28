## The syntax tree of the Agentica parser: the nodes as structs and enums.
##
## Every node has an Int id and a span. The parser numbers the nodes in post-order: a node's children have smaller ids
## than the node, siblings are numbered in source order, the first id is the one given to the parser (0 for a single
## file), there are no gaps, and the Program has the last one. To number the modules of one program without
## renumbering, parse the next file from next_free_id of the previous Program. The checker keys its types by id,
## because Agentica has no object identity.
##
## Docs (`##` comments) are a field of the declaration, field or variant they document, not a table keyed by span.
##
## A function, struct, enum, type alias, constant, field and variant also keep the span of its name (`name_span`), as
## do a field access, a method call, a parameter, a block parameter and a binding; a `for` variable keeps
## `variable_span` and a name in a pattern the span in its Slot. They serve the commands that point at a name
## (`agentica outline`, `agentica type-at`). parse_text.agc does not print any of them.

import Source from "source"
import Types from "types"

## The names that the expansion of an `<<~EAG` template gives its locals (eag.agc): the list of text pieces and the
## parameter of the block that holds it, and the escaper when the template names one. They have a `#`, which no
## identifier has, so a template can neither write nor read them; the checker tells them from user names to explain an
## error of a template.
EAG_PIECES = "eag#t"
EAG_SEED = "eag#n"
EAG_ESCAPER = "eag#e"

## The attribute that marks code as pure, to be compiled ahead of time: `@Native(pure)` above a def, and
## `@Native(pure, file)` as the first lines of a file (Program.file_mark).
NATIVE_MARK = "Native"

## The value of a literal or of a literal pattern. Huge keeps an integer that does not fit an Int as its decimal digits
## (a hex, binary or octal literal far past 2^64 keeps its prefix and digits instead, `0x1ff...`), with a leading -
## when a pattern negates it. Real keeps the Float and the decimal text it was written as (no `_`, a leading - when a
## pattern negates it), which a Float32 is rounded from.
enum LitValue
  Whole(Int)
  Huge(String)
  Real(Float, String)
  Text(String)
  Flag(Bool)
  Nothing
end

## A type written in the source, such as List[Int] or Mod.Type.
struct TypeRef
  id: Int
  name: String
  args: List[TypeRef]
  span: Source.Span
end

## The root of a parsed file. It has the last id of the tree. private_mark is the file's `private` line, if any, and
## file_mark the `@Native(pure, file)` line that starts the file; the checker checks its name and words.
struct Program
  id: Int
  declarations: List[Decl]
  module_doc: Optional[String]
  span: Source.Span
  private_mark: Optional[PrivateMark] = none
  file_mark: Optional[Attribute] = none
end

## The `private` line of a file or a module block (docs/grammar/05b-modules.md): index is the number of declarations
## before it. The parser has wrapped each declaration before it (every one in a scope with no `private`) in an
## ExportDecl (or set ConstDecl.exported), and the ones after it stay private, so every reader of the exports reads the
## same tree; `export` on a declaration is refused. The wrap keeps the declaration's own doc, and the ExportDecl has
## its span. In a struct body (StructDecl.private_mark) index is the number of fields before it, and nothing is
## wrapped.
struct PrivateMark
  index: Int
  span: Source.Span
end

## A top-level declaration.
enum Decl
  Import(ImportDecl)
  Reexport(ReexportDecl)
  Export(ExportDecl)
  Function(FunctionDecl)
  Struct(StructDecl)
  Enum(EnumDecl)
  TypeAlias(TypeAliasDecl)
  Resource(ResourceDecl)
  Constant(ConstDecl)
  Module(ModuleDecl)
end

## An import: import Alias from "path" (alias is `some`, names is empty), or import {A, B as C} from "path" (alias is
## `none`, names has at least one entry).
struct ImportDecl
  id: Int
  path: String
  alias: Optional[String]
  names: List[ImportName]
  span: Source.Span
end

## One entry of an import list: the exported name, the name this file binds (the same without `as`), and the span of
## each (equal without `as`). It has no id: it is part of its ImportDecl.
struct ImportName
  name: String
  local: String
  span: Source.Span
  local_span: Source.Span
end

## A re-export: `export Alias.name` or `export Alias.TypeName` passes on a name that the file imports under `alias`.
## The spans are of the whole line, of the alias and of the name.
struct ReexportDecl
  id: Int
  alias: String
  name: String
  alias_span: Source.Span
  name_span: Source.Span
  span: Source.Span
end

## A public declaration, wrapped by the parser (it is above `private`, or the scope has none); its doc is the doc of
## the declaration.
struct ExportDecl
  id: Int
  declaration: Decl
  doc: Optional[String]
  span: Source.Span
end

## A module block: `module Name ... end` at the top level of a file, a namespace for the declarations inside it
## (docs/grammar/05b-modules.md). A block above `private` is wrapped in an ExportDecl. The linker makes a module of
## its own of the declarations.
struct ModuleDecl
  id: Int
  name: String
  name_span: Source.Span
  declarations: List[Decl]
  doc: Optional[String]
  span: Source.Span
  private_mark: Optional[PrivateMark] = none
  host: Bool = false
end

## A module constant: NAME[: Type] = value (docs/grammar/06-semantics.md). Unlike the other declarations
## it is not wrapped by an ExportDecl: exported says whether the constant is public (above `private`). The linker
## clears exported.
struct ConstDecl
  id: Int
  name: String
  name_span: Source.Span
  type: Optional[TypeRef]
  value: Expr
  exported: Bool
  doc: Optional[String]
  span: Source.Span
end

## def name(params) -> Result with its body. A function of an `extern "library"` block has native `some` and no body;
## its parameter and result types are already the Agentica types of the C types it was written with.
## type_parameters are the names of a generic function (def first_or[T](...)) and type_parameter_spans their spans, in
## the same order; both are empty for any other function, and always for an extern one.
struct FunctionDecl
  id: Int
  name: String
  name_span: Source.Span
  type_parameters: List[String]
  type_parameter_spans: List[Source.Span]
  params: List[Param]
  result: TypeRef
  body: List[Stmt]
  doc: Optional[String]
  native: Optional[Native]
  span: Source.Span
  # Written `def name() -> Type = value`: the body is the one `return value`, and the formatter keeps the form.
  expression: Bool = false
  # Host module function key (`"Module.name"`), `none` for any other function.
  host: Optional[String] = none
  # The `@Name(...)` lines above the function (`@Derivation(group)`), in the written order.
  attributes: List[Attribute] = []
end

## The C side of an extern function: the library it is in, as written, its C name (the def's name or the string after
## `=`; the linker renames the function, never this), the codes of its C types, the result's first and then one per
## parameter (i C.Int32, l C.Int64, g C.Int8, h C.Int16, u C.UInt8, w C.UInt16, j C.UInt32, n C.Long, d C.Double, f
## C.Float, b C.Bool, s C.String, p C.Pointer, y C.Bytes, r a resource of the block, v Void; an `out` parameter has the
## capital of its code (I, L, G, H, U, W, J, N, D, F, B, P or R), and a variadic function has a `.` where its `...` is,
## before the codes of its variadic part; a C.Function first parameter, the address of the function to call, is c, and
## a C.Function last parameter, the free function of the resource the call makes (or the sole one of a def that returns
## such a resource), is e: neither goes to C, and the C name of a call through a pointer is only shown; a struct of the
## block, passed or returned by value, is its layout code: { then the code of each field in order (an integer code, d,
## f, b, p or a nested struct's layout code), then }), and in `mode` the word written before its def: "" for none,
## "compute" for a call that runs on the VM's compute pool while the task waits, or "main" (only in a native module's
## block) for one that runs on the process's main thread meanwhile.
## A function that returns a resource has the resource's name as written and the C name of its free function (or
## "C.Function"; &NAME for a free_ref: resource); both are "" otherwise. outs holds the same for each out resource,
## in order. A function with out parameters has none of them in its params: it returns its record
## (StructDecl.record_of), with the C result first. with_types is true when the block of the function declares a
## resource or a struct, which puts all its functions with the types in the declaration order.
## module is true for a function of an `extern module "NAME"` block, a function of a native module's table: library is
## then the module's NAME as written, symbol the def's name (`?` and `!` included), and codes, resource, free and outs
## are empty; its parameter and result types stay the Agentica types as written.
struct Native
  library: String
  symbol: String
  codes: String
  mode: String
  resource: String
  free: String
  outs: List[NativeResource]
  with_types: Bool
  module: Bool
end

## A resource that an out parameter of an extern function gives: its name as written and the C name of its free
## function.
struct NativeResource
  name: String
  free: String
end

## One parameter of a function, with its default value when `NAME: type = expression` gave one. The default is an
## ordinary expression of the file; the checker accepts only a constant (CHECK-DEFAULT-VALUE), and the linker resolves
## its names in the file that declares the function.
struct Param
  id: Int
  name: String
  name_span: Source.Span
  type: TypeRef
  default: Optional[Expr]
  span: Source.Span
end

## A struct and its fields. record_of is "" for a struct written in the program, and for the record that the parser
## makes for an extern function with `out` parameters the name of that function: a field `result` with the C result
## (none for Void), then one field per out parameter, named after it. The record has the function's span and name
## span, and comes right after the function. layout is "" for every struct but a C struct of an extern block, which has
## its layout code (Native.codes): { then the code of each field in order, then }. type_parameters are the names of
## a generic struct (struct Box[T]); empty for any other, and always for a record or a C struct. private_mark is the
## `private` line of the body: the fields from its index on are private to the module that declares the struct
## (CHECK-PRIVATE-FIELD). attributes are the `@Name(...)` lines above the struct, in the written order; the span of
## the struct starts at `struct`.
struct StructDecl
  id: Int
  name: String
  name_span: Source.Span
  type_parameters: List[String]
  fields: List[FieldDecl]
  doc: Optional[String]
  record_of: String
  layout: String
  span: Source.Span
  private_mark: Optional[PrivateMark] = none
  attributes: List[Attribute] = []
end

## An attribute above a struct or a def, `@Derive(to_map, key)`: its name and the names in its parentheses. The linker
## sets the linked name of each argument of a `Derive` (the std/derive function of that name); it is "" before.
struct Attribute
  name: String
  name_span: Source.Span
  args: List[AttributeArg]
  span: Source.Span
end

## One name in the parentheses of an attribute, as written: bare (`key`) or after an import alias (`Orm.row`), whose
## span covers both. linked is the linked name of the group that the linker found for it.
struct AttributeArg
  name: String
  span: Source.Span
  linked: String = ""
end

## One field of a struct, with its default value when `name: Type = expression` gave one. Like a parameter default, it
## is an ordinary expression of the file; the checker accepts only a constant (CHECK-DEFAULT-VALUE), the linker
## resolves its names in the file that declares the struct, and a constructor that leaves the field out gets the value.
struct FieldDecl
  id: Int
  name: String
  name_span: Source.Span
  type: TypeRef
  default: Optional[Expr]
  doc: Optional[String]
  span: Source.Span
end

## An enum with its type parameters and variants.
struct EnumDecl
  id: Int
  name: String
  name_span: Source.Span
  type_parameters: List[String]
  variants: List[EnumVariant]
  doc: Optional[String]
  span: Source.Span
end

## A type alias, with the type parameters of a generic one (type Matrix[T] = List[List[T]]; empty for type Grid = ...).
struct TypeAliasDecl
  id: Int
  name: String
  name_span: Source.Span
  type_parameters: List[String]
  target: TypeRef
  doc: Optional[String]
  span: Source.Span
end

## A resource of an extern block (`resource Db, free: db_close`): a nominal type for the C pointers that the block's
## functions return, and the C name of the function of the same library that frees one, or "C.Function" when each
## value has its own free function, a C function pointer that the call which makes it takes. by_ref is true for
## `free_ref: db_close`, a free function that takes the address of the pointer (void f(T **)). A callback of the block
## (`callback Compare(a: C.Int32) -> C.Int32`) is a resource too, made by Native.callback and freed by the VM: free
## is "" and callback holds its C function type; it is `none` for every other resource. A resource of an
## `extern module "NAME"` block (`resource Db`) has module NAME, the library as written, and free "": the module's
## resource table frees it; module is "" for every other resource.
struct ResourceDecl
  id: Int
  name: String
  name_span: Source.Span
  free: String
  by_ref: Bool
  callback: Optional[Callback]
  module: String
  doc: Optional[String]
  span: Source.Span
  host: Bool = false
end

## The C function type of a callback of an extern block: its parameters and result with the Agentica types that the
## function given to Native.callback takes and returns (C.Int32 is Int, Void stays Void), and the codes of the C
## types, the result's first, as in Native.codes (an integer code, d, f, b, p, s for a parameter, v for a result).
struct Callback
  params: List[Param]
  result: TypeRef
  codes: String
end

## One variant of an enum, with the types of its payload.
struct EnumVariant
  id: Int
  name: String
  name_span: Source.Span
  payload_types: List[TypeRef]
  doc: Optional[String]
  span: Source.Span
end

## A statement.
enum Stmt
  Binding(Binding)
  Return(Return)
  Expression(ExprStmt)
  If(IfStmt)
  While(WhileStmt)
  For(ForStmt)
  Control(LoopControl)
  Case(CaseStmt)
end

## name = value, name: Type = value, or the desugared name += value. `name_span` is the name on the left.
struct Binding
  id: Int
  name: String
  name_span: Source.Span
  type: Optional[TypeRef]
  value: Expr
  span: Source.Span
end

## return with an optional value. `implicit` is true for the last expression of a def that gives its value, written
## with no `return` (tail_returns); its span is the expression's.
struct Return
  id: Int
  value: Optional[Expr]
  span: Source.Span
  implicit: Bool = false
end

## An expression used as a statement.
struct ExprStmt
  id: Int
  value: Expr
  span: Source.Span
end

## The if or elsif part of an if statement: a condition and a body.
struct IfBranch
  id: Int
  condition: Expr
  body: List[Stmt]
  span: Source.Span
end

## if with its elsif branches. else_body is `some` when the else keyword is written, even for an empty body. `guard` is
## true for a guard, `return x if c`, `break if c` or `next if c`: one branch whose body is that one statement, which
## checks and lowers as the `if` written out, and which the formatter writes back as a guard. compile_time is true for
## `comptime if`, whose conditions are facts about the field of a `comptime for` and whose chosen branch alone is
## checked (docs/grammar/06-semantics.md); its span starts at `comptime`.
struct IfStmt
  id: Int
  branches: List[IfBranch]
  else_body: Optional[List[Stmt]]
  guard: Bool
  span: Source.Span
  compile_time: Bool = false
end

## while condition ... end.
struct WhileStmt
  id: Int
  condition: Expr
  body: List[Stmt]
  span: Source.Span
end

## for variable in iterable ... end. compile_time is true for `comptime for field in Type.members`, whose body the
## checker copies once per field of the struct (docs/grammar/06-semantics.md); its span starts at `comptime`.
struct ForStmt
  id: Int
  variable: String
  variable_span: Source.Span
  iterable: Expr
  body: List[Stmt]
  span: Source.Span
  compile_time: Bool = false
end

## break or next; kind is that word.
struct LoopControl
  id: Int
  kind: String
  span: Source.Span
end

## case value ... end with its arms. A statement, or an expression (`Expr.Case`) on the right side of an assignment or
## after `return`: each arm of a case that gives a value ends with an expression, which is the arm's value.
struct CaseStmt
  id: Int
  value: Expr
  arms: List[CaseArm]
  span: Source.Span
end

## One arm of a case: a pattern, an optional guard (`pattern if condition ->`) and a body. The guard is a Bool
## expression that may read the names the pattern binds.
struct CaseArm
  id: Int
  pattern: Pattern
  guard: Optional[Expr]
  body: List[Stmt]
  span: Source.Span
end

## The pattern of a case arm.
enum Pattern
  Wildcard(WildcardPattern)
  Literal(LiteralPattern)
  Variant(VariantPattern)
  Or(OrPattern)
end

## Several patterns of one case arm, `"ex", "px" ->`: the arm matches when one of them does. Only the top of an arm
## has one, and its patterns bind no names.
struct OrPattern
  id: Int
  patterns: List[Pattern]
  span: Source.Span
end

## The pattern _.
struct WildcardPattern
  id: Int
  span: Source.Span
end

## A literal pattern: a number (possibly negative), a string, true, false or nil.
struct LiteralPattern
  id: Int
  value: LitValue
  span: Source.Span
end

## An enum variant pattern, or ok(...) and error(...) as Result variants, with one slot for each payload position.
struct VariantPattern
  id: Int
  enum_name: String
  variant_name: String
  slots: List[Slot]
  span: Source.Span
end

## One payload position of a variant pattern: a name that binds the value (with the span of the name), `_` that drops
## it, or a nested pattern (a literal, or another variant, to any depth). A name and `_` have no node id of their own,
## so a pattern with no nested part numbers the nodes of the tree as it did before nested patterns existed.
enum Slot
  Bind(String, Source.Span)
  Skip
  Nested(Pattern)
end

## An expression.
enum Expr
  Literal(Literal)
  Name(NameRef)
  Call(Call)
  EnumConstructor(EnumConstructor)
  FunctionRef(FunctionRef)
  Invoke(Invoke)
  Construct(Construct)
  Update(StructUpdate)
  ListLit(ListLit)
  MapLit(MapLit)
  FieldAccess(FieldAccess)
  MethodCall(MethodCall)
  Interpolation(Interpolation)
  BlockLit(BlockLit)
  Index(IndexAccess)
  Try(TryExpr)
  Unary(Unary)
  Binary(Binary)
  TypeName(TypeName)
  Typed(TypedTarget)
  ConstRef(ConstRef)
  RegexLit(RegexLit)
  EagLit(EagLit)
  Case(CaseStmt)
end

## A number, string, true, false or nil.
struct Literal
  id: Int
  value: LitValue
  span: Source.Span
end

## A variable name.
struct NameRef
  id: Int
  name: String
  span: Source.Span
end

## A call by name, with the piped value as first argument after |>. parenthesized records whether the source had
## parentheses; only such a call may be the target of |>. named holds the `name: value` arguments after the positional
## ones: the parameters they fill, or in error(...) and Result.Err(...) the fields of the Error it builds. slots is
## empty from the parser. The checker and the lowering set it on a call with named arguments, whose args then hold
## every argument in source order (Defaults.arguments): the parameter each one fills. entry is true on a
## Native.load of a `[native]` entry (modules/rewrite.agc), which lowers to the VM's Native.load_declared: a run of a
## .agcb warns about that library alone when it does not open.
struct Call
  id: Int
  name: String
  args: List[Expr]
  piped: Bool
  parenthesized: Bool
  span: Source.Span
  named: List[NamedArg] = []
  slots: List[Int] = []
  entry: Bool = false
end

## Enum.Variant(args), also through a module alias. named is empty from the parser. The linker fills it, and leaves
## args empty, for a call written with names such as Enum.Variant(x: 1), which the parser reads as a Construct; the
## checker refuses it (variants take positional arguments).
struct EnumConstructor
  id: Int
  enum_name: String
  variant_name: String
  args: List[Expr]
  named: List[NamedArg]
  span: Source.Span
end

## &name or &Alias.name.
struct FunctionRef
  id: Int
  name: String
  span: Source.Span
end

## target.call(args): a call of a function value.
struct Invoke
  id: Int
  target: Expr
  args: List[Expr]
  span: Source.Span
end

## name: value in a struct construction.
struct NamedArg
  id: Int
  name: String
  value: Expr
  span: Source.Span
end

## Type(name: value, ...): a struct construction.
struct Construct
  id: Int
  type_name: String
  args: List[NamedArg]
  span: Source.Span
end

## target.with(name: value, ...): a copy of a struct with the named fields changed. There is at least one argument.
## visible is `none` from the parser. The linker sets it to the sorted linked names of the user structs that the file
## of the update may build: its own and the exported ones of the files it imports (a builtin record is always allowed,
## so it is not listed). The checker refuses an update of any other user struct (CHECK-IMPORT-NAME). It is data in the
## node, not a predicate.
struct StructUpdate
  id: Int
  target: Expr
  args: List[NamedArg]
  visible: Optional[List[String]]
  span: Source.Span
end

## [a, b, c].
struct ListLit
  id: Int
  elements: List[Expr]
  span: Source.Span
end

## key: value in a map literal.
struct MapEntry
  id: Int
  key: Expr
  value: Expr
  span: Source.Span
end

## {key: value, ...}.
struct MapLit
  id: Int
  entries: List[MapEntry]
  span: Source.Span
end

## target.name without parentheses. `name_span` is the span of the name after the dot. `safe` is the span of the `&.`
## of target&.name, which reads the member of the value inside an Optional target.
struct FieldAccess
  id: Int
  target: Expr
  name: String
  name_span: Source.Span
  span: Source.Span
  safe: Optional[Source.Span] = none
end

## target.name(args), with a trailing block as the last argument. `name_span` is the span of the name after the dot.
## named holds the `name: value` arguments after the positional ones. `safe` is the span of the `&.` of
## target&.name(args).
struct MethodCall
  id: Int
  target: Expr
  name: String
  name_span: Source.Span
  args: List[Expr]
  span: Source.Span
  named: List[NamedArg] = []
  safe: Optional[Source.Span] = none
end

## One part of an interpolated string: text, or an expression.
enum Part
  Text(String)
  Code(Expr)
end

## A string with #{...} parts; empty text parts are left out.
struct Interpolation
  id: Int
  parts: List[Part]
  span: Source.Span
end

## do |params| body end, { |params| body } after a call without arguments (`braces`), or a lambda ->(params) { body }
## (`lambda`): the same function value without a call.
struct BlockLit
  id: Int
  params: List[BlockParam]
  body: List[Stmt]
  lambda: Bool
  braces: Bool
  span: Source.Span
end

## One parameter of a block, with an optional type.
struct BlockParam
  id: Int
  name: String
  name_span: Source.Span
  type: Optional[TypeRef]
  span: Source.Span
end

## target[index].
struct IndexAccess
  id: Int
  target: Expr
  index: Expr
  span: Source.Span
end

## try operand.
struct TryExpr
  id: Int
  operand: Expr
  span: Source.Span
end

## - or not applied to an operand; op is the token kind (minus or not).
struct Unary
  id: Int
  op: String
  op_span: Source.Span
  operand: Expr
  span: Source.Span
end

## A binary operator; op is the token kind (plus, and, equal, dot-dot, ...), and a compound assignment is desugared to
## plus, minus, multiply, divide or modulo.
struct Binary
  id: Int
  op: String
  op_span: Source.Span
  left: Expr
  right: Expr
  span: Source.Span
end

## A type name in expression position: Foo or Mod.Foo, or List[T] and Map[K, V] as a JSON.decode target, whose type
## arguments are in args (empty for any other name).
struct TypeName
  id: Int
  name: String
  args: List[TypeRef]
  span: Source.Span
end

## The read of a module constant, made by the linker from NAME (name is the linked name), and the receiver of a
## rewritten NAME.method(...) or NAME.field. A receiver made from a call has the id total + the id of the call, where
## total is the number of ids of the program, so it does not clash with a node of the parser (see Linker.Linked.ids).
struct ConstRef
  id: Int
  name: String
  span: Source.Span
end

## A regex literal /body/flags (docs/grammar/04-lexical.md): the body as written and the flags (`i`, `m`). call is
## `compile(pattern).unwrap!` of std/regex, which builds the value: the parser makes it with the name "" and the
## pattern (the body after `(?i)`, `(?s)` or `(?is)` for the flags), and the linker names the function when the file
## imports std/regex. Its nodes take the ids before the literal's own.
struct RegexLit
  id: Int
  body: String
  flags: String
  call: Expr
  span: Source.Span
end

## An `<<~EAG` template (docs/grammar/04-lexical.md): `call` is the expression that builds its text, which the parser
## makes from the body (eag.agc) with tokens that keep their places in the template. The literal stands for it in the
## tree so that the linker can ask for the import of std/eag and the formatter can print the template as written.
## `span` is the opener. The nodes of `call` take the ids before the literal's own.
struct EagLit
  id: Int
  call: Expr
  span: Source.Span
end

## The receiver of a method call that the checker has already checked, with its type, so the builtin rule of the method
## checks it as the first argument without checking it twice. The parser never makes it. id
## and span are those of the receiver.
struct TypedTarget
  id: Int
  target: Expr
  type: Types.Type
  span: Source.Span
end

## The names that take a block only after parentheses (`loop() do ... end`): Ruby's lambda, proc and loop, and the
## foreign keywords, whose parser errors explain them better than the checker can.
def block_word?(name: String) -> Bool = name == "lambda" or name == "proc" or name == "loop" or foreign_keyword?(name)

## The keywords of other languages and the loop controls, which the parser names in its errors: let, var, val, const,
## match, break, continue and next.
def foreign_keyword?(name: String) -> Bool
  (
    name == "let" or
    name == "var" or
    name == "val" or
    name == "const" or
    name == "match" or
    name == "break" or
    name == "continue" or
    name == "next"
  )
end

## The id of an expression node.
def expr_id(expr: Expr) -> Int
  case expr
    Expr.Literal(node) -> node.id
    Expr.Name(node) -> node.id
    Expr.Call(node) -> node.id
    Expr.EnumConstructor(node) -> node.id
    Expr.FunctionRef(node) -> node.id
    Expr.Invoke(node) -> node.id
    Expr.Construct(node) -> node.id
    Expr.Update(node) -> node.id
    Expr.ListLit(node) -> node.id
    Expr.MapLit(node) -> node.id
    Expr.FieldAccess(node) -> node.id
    Expr.MethodCall(node) -> node.id
    Expr.Interpolation(node) -> node.id
    Expr.BlockLit(node) -> node.id
    Expr.Index(node) -> node.id
    Expr.Try(node) -> node.id
    Expr.Unary(node) -> node.id
    Expr.Binary(node) -> node.id
    Expr.TypeName(node) -> node.id
    Expr.Typed(node) -> node.id
    Expr.ConstRef(node) -> node.id
    Expr.RegexLit(node) -> node.id
    Expr.EagLit(node) -> node.id
    Expr.Case(node) -> node.id
  end
end

## The span of an expression node.
def expr_span(expr: Expr) -> Source.Span
  case expr
    Expr.Literal(node) -> node.span
    Expr.Name(node) -> node.span
    Expr.Call(node) -> node.span
    Expr.EnumConstructor(node) -> node.span
    Expr.FunctionRef(node) -> node.span
    Expr.Invoke(node) -> node.span
    Expr.Construct(node) -> node.span
    Expr.Update(node) -> node.span
    Expr.ListLit(node) -> node.span
    Expr.MapLit(node) -> node.span
    Expr.FieldAccess(node) -> node.span
    Expr.MethodCall(node) -> node.span
    Expr.Interpolation(node) -> node.span
    Expr.BlockLit(node) -> node.span
    Expr.Index(node) -> node.span
    Expr.Try(node) -> node.span
    Expr.Unary(node) -> node.span
    Expr.Binary(node) -> node.span
    Expr.TypeName(node) -> node.span
    Expr.Typed(node) -> node.span
    Expr.ConstRef(node) -> node.span
    Expr.RegexLit(node) -> node.span
    Expr.EagLit(node) -> node.span
    Expr.Case(node) -> node.span
  end
end

## The span of a pattern node.
def pattern_span(pattern: Pattern) -> Source.Span
  case pattern
    Pattern.Wildcard(node) -> node.span
    Pattern.Literal(node) -> node.span
    Pattern.Variant(node) -> node.span
    Pattern.Or(node) -> node.span
  end
end

## The patterns a case arm tries in order: those of an or-pattern, or the pattern alone.
def alternatives(pattern: Pattern) -> List[Pattern]
  case pattern
    Pattern.Or(node) -> node.patterns
    _ -> [pattern]
  end
end

## Whether a pattern binds a name anywhere in it.
def binds?(pattern: Pattern) -> Bool
  case pattern
    Pattern.Variant(node) -> node.slots.any? do |slot: Slot| slot_binds?(slot) end
    Pattern.Or(node) -> node.patterns.any? do |inner: Pattern| binds?(inner) end
    _ -> false
  end
end

## The body of a def or a block with its last expression made the value: an expression statement at the end becomes a
## `return` marked implicit, which checks and lowers as the `return` written out. The rule goes into the branches of a
## last `if` that has an `else` and into the arms of a last `case`, at any depth. An `if` without `else` gives no value
## on one path, so it stays a statement: a def then fails with CHECK-MISSING-RETURN as when nothing gives the value.
## So does a `try` at the end of a def, which gives the ok value and not the Result the def returns; at the end of a
## block (`block`) its value is the block's.
def tail_returns(statements: List[Stmt], block: Bool) -> List[Stmt]
  return statements if statements.empty?

  last = statements.size - 1
  statements.set(last, tail_return(statements[last], block))
end

## Whether every arm of the case ends with an expression, so the case can be a value.
def arms_end_with_values?(node: CaseStmt) -> Bool
  node.arms.all? do |arm: CaseArm| !arm.body.empty? and expression?(arm.body[arm.body.size - 1]) end
end

## The span of a statement node.
def stmt_span(stmt: Stmt) -> Source.Span
  case stmt
    Stmt.Binding(node) -> node.span
    Stmt.Return(node) -> node.span
    Stmt.Expression(node) -> node.span
    Stmt.If(node) -> node.span
    Stmt.While(node) -> node.span
    Stmt.For(node) -> node.span
    Stmt.Control(node) -> node.span
    Stmt.Case(node) -> node.span
  end
end

## The span of a top-level declaration (of the whole export, for an exported one).
def decl_span(decl: Decl) -> Source.Span
  case decl
    Decl.Import(node) -> node.span
    Decl.Reexport(node) -> node.span
    Decl.Export(node) -> node.span
    Decl.Function(node) -> node.span
    Decl.Struct(node) -> node.span
    Decl.Enum(node) -> node.span
    Decl.TypeAlias(node) -> node.span
    Decl.Resource(node) -> node.span
    Decl.Constant(node) -> node.span
    Decl.Module(node) -> node.span
  end
end

## The span of a declaration from its first line: the first attribute above a struct or a function (in an export
## wrapper too), else decl_span. The formatter places comments and blank lines by it.
def outline_span(decl: Decl) -> Source.Span
  case decl
    Decl.Export(node) -> with_attributes(node.span, node.declaration)
    _ -> with_attributes(decl_span(decl), decl)
  end
end

def with_attributes(span: Source.Span, decl: Decl) -> Source.Span
  case decl
    Decl.Struct(node) -> from_first(span, node.attributes)
    Decl.Function(node) -> from_first(span, node.attributes)
    _ -> span
  end
end

def from_first(span: Source.Span, attributes: List[Attribute]) -> Source.Span
  return span if attributes.empty?

  span.with(start: attributes[0].span.start)
end

## The `##` doc of a top-level declaration; none for an import or a re-export.
def doc_of(decl: Decl) -> Optional[String]
  case decl
    Decl.Export(node) -> node.doc
    Decl.Function(node) -> node.doc
    Decl.Struct(node) -> node.doc
    Decl.Enum(node) -> node.doc
    Decl.TypeAlias(node) -> node.doc
    Decl.Resource(node) -> node.doc
    Decl.Constant(node) -> node.doc
    Decl.Module(node) -> node.doc
    _ -> none
  end
end

## The first id the next file can use: one more than the id of the Program.
def next_free_id(program: Program) -> Int = program.id + 1

## True when the last argument of a call is a block (do ... end) or a lambda, which picks the block form of a builtin
## (File.open): a lambda in the place of the block means the same as the block.
def block_call?(call: Call) -> Bool
  return false if call.args.size == 0

  case call.args[call.args.size - 1]
    Expr.BlockLit(_) -> true
    _ -> false
  end
end

private

def expression?(statement: Stmt) -> Bool
  case statement
    Stmt.Expression(_) -> true
    _ -> false
  end
end

def tail_return(statement: Stmt, block: Bool) -> Stmt
  case statement
    Stmt.Expression(node) ->
      case node.value
        Expr.Try(_) if !block -> statement
        _ ->
          span = expr_span(node.value)
          Stmt.Return(Return(id: node.id, value: some(node.value), span: span, implicit: true))
      end

    Stmt.If(node) ->
      case node.else_body
        some(body) ->
          branches = node.branches.map do |branch: IfBranch| branch.with(body: tail_returns(branch.body, block)) end
          Stmt.If(node.with(branches: branches, else_body: some(tail_returns(body, block))))
        none -> statement
      end

    Stmt.Case(node) ->
      arms = node.arms.map do |arm: CaseArm| arm.with(body: tail_returns(arm.body, block)) end
      Stmt.Case(node.with(arms: arms))
    _ -> statement
  end
end

def slot_binds?(slot: Slot) -> Bool
  case slot
    Slot.Bind(_, _) -> true
    Slot.Skip -> false
    Slot.Nested(inner) -> binds?(inner)
  end
end
