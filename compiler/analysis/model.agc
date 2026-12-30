## The answers of the semantic queries (docs/grammar/06b-builtins.md) as plain data: structs of Strings, Ints,
## Bools and lists, with no enum. They are the shapes of the `--json` forms, so the command line prints exactly what
## `std/analysis` returns (the printers in query/ take these structs). An absent value is the empty text, or an empty
## list for a value that is a struct; the JSON form writes `null` for the empty text of `doc`, `alias` and `default`.
## Open sets, such as a `kind`, are Strings: a client accepts a value it does not know. Every answer has a `version`; a
## field may be added within a version, and one that changes meaning gets a new version.

import Diagnostics from "../diagnostics/diagnostic_model"

## The place a question asked about.
struct Place
  file: String
  line: Int
  column: Int
end

## One parameter of a function: its name, its type as written and the source text of its default value ("" for none).
struct Parameter
  name: String
  type: String
  default: String
end

## One field of a struct, with the source text of its default value ("" for none), its doc ("" for none) and the range
## of its name.
struct Field
  name: String
  name_range: Diagnostics.Region
  type: String
  default: String
  doc: String
end

## One variant of an enum, with the types of its payload as written, its doc ("" for none) and the range of its name.
struct Variant
  name: String
  name_range: Diagnostics.Region
  payload: List[String]
  doc: String
end

## One top-level declaration. `kind` is "function", "struct", "enum", "alias", "resource", "constant" or "module";
## `range` is the whole declaration, and `name_range` the name alone. `doc` is the whole text of the
## `##` block ("" for none) and `summary` its first paragraph on one line. A function has `parameters` and `result`, a
## struct its `fields`, an enum its `variants` and a module block the `items` it declares; the other lists are empty.
## A struct lists its public fields only, and `private_range` holds the range of its `private` line when it has private
## fields (empty otherwise). `reexport` is `Alias.name` for the item of a re-export (`export Alias.name`) and ""
## otherwise; the text form of `outline` prints it as written. `derived` holds the methods that a struct's `@Derive`
## gives it, found when the file links (empty otherwise).
struct Item
  kind: String
  name: String
  name_range: Diagnostics.Region
  exported: Bool
  signature: String
  summary: String
  doc: String
  range: Diagnostics.Region
  parameters: List[Parameter]
  result: String
  fields: List[Field]
  variants: List[Variant]
  items: List[Item]
  private_range: List[Diagnostics.Region] = []
  reexport: String = ""
  derived: List[Derived] = []
end

## A method that a struct derives: its name, `kind` `value` (called on a value, `user.to_row`) or `type` (called on
## the struct's name, `User.row_schema`), the group as the attribute writes it (`Orm.row`, `key`) and the signature of
## the function that gives it.
struct Derived
  name: String
  kind: String
  group: String
  signature: String
end

## One name of an import list: `name` in the module, `local` in the file.
struct ImportName
  name: String
  local: String
  range: Diagnostics.Region
end

## One import. `alias` is "" for an import with a list of names, and `names` is empty for one with an alias.
struct Import
  path: String
  alias: String
  names: List[ImportName]
  range: Diagnostics.Region
end

## What a file declares: its doc ("" for none), its imports and its other declarations, private ones too, in source
## order. Every range is in `file`.
struct Outline
  version: Int
  file: String
  doc: String
  imports: List[Import]
  items: List[Item]
end

## The declaration of what an expression names, or the binding of a local. `kind` is `function`, `struct`, `enum`,
## `variant`, `field` or `constant`; `parameter`, `local`, `loop` or `pattern` for a local. `range` is the whole
## declaration and `name_range` its name, in `file`. `signature` is the one line `agentica doc` gives it, and `doc` the
## whole `##` text ("" for none).
struct Definition
  kind: String
  name: String
  file: String
  range: Diagnostics.Region
  name_range: Diagnostics.Region
  signature: String
  doc: String
end

## What a position is on. `kind` is `builtin` for the name of a builtin, `type` for the name of a type in an annotation
## or a type argument, `name` for another name and `expression` otherwise; `range` is the whole expression, in
## `position.file`; `text` is its source text and `type` its type as the file writes it (the written name for a
## `type`). `definition` holds the declaration of what the expression names, and is empty when it names none.
## `help` is the object of `agentica help NAME --json` for a builtin (JSON null otherwise), and `signatures` holds the
## signature of each form of that builtin. `partial` is true for an answer from a program that does not check
## (docs/grammar/06b-builtins.md): `diagnostics` are its problems, and `type` is "" when the answer is known
## from the link alone, such as a name in a function that did not check. A complete answer has `partial` false and no
## diagnostics.
struct TypeAt
  version: Int
  position: Place
  kind: String
  text: String
  type: String
  range: Diagnostics.Region
  definition: List[Definition]
  help: JSON.Value
  signatures: List[String]
  partial: Bool
  diagnostics: List[Diagnostics.Diagnostic]
end

## The answer of `check`: `passed` is true when the program has no problem (`ok` is a reserved name, so a field cannot
## have it). The stages stop at the first problem, so `diagnostics` holds at most one.
struct Checked
  version: Int
  file: String
  passed: Bool
  diagnostics: List[Diagnostics.Diagnostic]
end

## The answer of `lint`: the suggestions of the style guide for the file, in source order, each with a LINT- code. A
## suggestion does not mean that the program is wrong.
struct Linted
  version: Int
  file: String
  suggestions: List[Diagnostics.Diagnostic]
end

## One declaration that `symbol` found. `kind` is `function`, `struct`, `enum`, `alias`, `constant`, `field`,
## `variant` or `builtin`; `name` is the name alone and `owner` the struct or enum of a field or a variant ("" for
## others). `module` is the file of the declaration, and `range` and `name_range` are in it; a builtin has no place, so
## its `module` is "". `exported` is the flag of the declaration, or of the struct or enum of a member, and `doc` the
## whole `##` text ("" for none). A field has its `type`, a variant its `payload`; a builtin has `help` (the object of
## `agentica help NAME --json`, JSON null for the others) and the signature of each of its forms in `signatures`.
struct Symbol
  kind: String
  name: String
  owner: String
  module: String
  exported: Bool
  signature: String
  doc: String
  range: Diagnostics.Region
  name_range: Diagnostics.Region
  type: String
  payload: List[String]
  help: JSON.Value
  signatures: List[String]
end

## A file of a `symbol` query that was left out, with the first problem it hit.
struct Skipped
  file: String
  diagnostic: Diagnostics.Diagnostic
end

## The answer of `symbol` for `query`: the matches, in the order the modules were linked and then in source order (the
## builtin last), and the files left out.
struct Symbols
  version: Int
  query: String
  matches: List[Symbol]
  skipped: List[Skipped]
end

## One use of a declaration: its `kind` (`call`, `value`, `type`, `construct`, `read`, `pattern`, `binding`,
## `argument`, `qualifier`, `import` or `export`), the `function` it is in ("" at the top level), and the `range`
## of the name in `file`.
struct Reference
  kind: String
  function: String
  file: String
  range: Diagnostics.Region
end

## The answer of `refs` for `query` (`FILE:LINE:COL` or the name, as asked). `definition` is the declaration as
## `symbol` lists it (a `Symbol`; its kind is `parameter`, `local`, `loop` or `pattern` for a local) and is empty for a
## builtin, which `builtin` names (`File.read`; "" for anything else). `references` do not include the definition; they
## are in the order of the linked files and, within one file, of the text. `skipped` holds the files left out, as for
## `symbol`. `partial` and `diagnostics` are as for `TypeAt`: the answer of a program that does not check.
struct Refs
  version: Int
  query: String
  definition: List[Symbol]
  builtin: String
  references: List[Reference]
  skipped: List[Skipped]
  partial: Bool
  diagnostics: List[Diagnostics.Diagnostic]
end

## One parameter of a function of a native module: its name and its canonical type, the text the module's function
## table has ("List[Float]", aliases expanded, user types by their bare names).
struct NativeParameter
  name: String
  type: String
end

## One function of an `extern module` block, named as the block writes it (`empty?` included). `mode` is `short` for a
## `def`, `dirty` for a `compute def` and `main` for a `main def`. `signature` is the canonical text of the module's
## function table, "(List[Float]) -> Optional[Summary]". `types_in` and `types_out` are the bare names of the structs,
## enums and resources that the parameters and that the result reach, through the fields and payloads too, each once;
## the block's `types` and `resources` describe them. Each list is in the order of its own walk, which is not a
## subsequence of the block's `types` order: for a parameter `A{b: B}`, `B{c: C}` and a result `C` the block lists
## A, C, B but `types_in` is A, B, C, so do not merge them by position. A type in `types_out` only is made by the
## module and never read, and one in `types_in` only is read and never made. `doc` is the whole `##` text ("" for
## none), `range` the whole declaration, and `name_range` the name alone.
struct NativeFunction
  name: String
  name_range: Diagnostics.Region
  mode: String
  exported: Bool
  doc: String
  range: Diagnostics.Region
  parameters: List[NativeParameter]
  result: String
  signature: String
  types_in: List[String]
  types_out: List[String]
end

## One `resource Name` line of an `extern module` block, with the same fields as a function.
struct NativeResource
  name: String
  name_range: Diagnostics.Region
  exported: Bool
  doc: String
  range: Diagnostics.Region
end

## One field of a struct that crosses, or one variant of an enum: its name and its canonical types (a field has one, a
## variant its payload).
struct NativeMember
  name: String
  types: List[String]
end

## A struct or enum of the program that crosses to the module. `kind` is `struct` or `enum`, `name` its bare name,
## `members` its fields or variants in declared order, and `shape` the exact text that the loader compares with the
## module's type table ("count: Int, mean: Float", "Empty | Number(Float) | Text(String)"), the one the lowering writes
## after `=` in the `{S<index>=...}` or `{E<index>=...}` of a signature. (The index is the place of the type in the
## program's tables, which a generator does not need.)
struct NativeType
  kind: String
  name: String
  members: List[NativeMember]
  shape: String
end

## One `extern module "NAME"` block. `library` is the NAME as written, and `range` runs from the first to the last
## declaration of the block, without its `extern module` line and its `end` (the syntax tree keeps no place for the
## NAME). Blocks of one NAME are one block, so its range may cover another block's declarations and two ranges may
## overlap. `types` are the structs and enums that cross in its functions, each once, in the order the first function
## that reaches them meets them. `api_major` and `api_minor` are the least version of the C API (AN_API_MAJOR and
## AN_API_MINOR of vm/agentica_native.h) that has what the block needs: 1.0 for functions of scalars and collections,
## 1.1 when a struct or enum crosses, 1.2 for a resource, 1.6 for a List of Float32, 1.7 for a `main def` or a
## Native.Waker.
struct NativeBlock
  library: String
  range: Diagnostics.Region
  api_major: Int
  api_minor: Int
  functions: List[NativeFunction]
  resources: List[NativeResource]
  types: List[NativeType]
end

## The answer of `native_modules`: the `extern module` blocks of a file, in source order.
struct NativeModules
  version: Int
  file: String
  blocks: List[NativeBlock]
end

## A resolved type of `bodies`. `kind` is `builtin` (`name` is Int, Bytes, List, Result, Fn, ...), `struct`, `enum`
## or `opaque` (`name` is the linked name, `@N::Name` for one of another file), `var` (a type parameter, `name` as
## written) or `none` (a node that has no value, such as a statement). `args` are the type arguments in order; an `Fn`
## has its parameters, then its result.
struct TypeShape
  kind: String
  name: String
  args: List[TypeShape]
end

## One node of the typed tree of a body. `kind` says what it is, and `children` are its parts in source order:
## - `int`, `float`, `string`, `bool`, `nil`: a literal; `text` is its value (the digits, the text of a string,
##   `true`).
## - `local`: a read of a parameter or local, `text` its name.
## - `let`: `text = child`; `new` is true when it makes a new local, false when it changes a visible one. `discard`:
##   `_ = child`.
## - `call`: `target` is the function or builtin the checker resolved (`window`, `@2::helper`, `Int.shift_left`,
##   `Bytes.length` for `data.size`, `Bytes.at` for `data[i]`, `ok`, `some`); the children are the arguments, the
##   receiver of a method first, in the order they run, which is the order written: the positional ones fill the
##   parameters from the left, each `name: value` is a `named` node (`text` the parameter, the value its child), and in
##   a call with named arguments a trailing block is a `named` node too. A parameter that no argument fills takes its
##   default: a function of the file has it in its `params`, a builtin in the `parameters` of `agentica help NAME
##   --json`.
##   `type_args` are the types a call of a generic function or builtin binds: for a function, one per type parameter in
##   order (its `generics`); for a builtin, one per type variable of its row, in the order they first appear in its
##   parameters, then its result (`List.map` is `[A, B]`). A type the call leaves open has the kind `none`. On any
##   other node `type_args` is an empty list.
##   A builtin written in Agentica (`List.map`) has in `prelude` the linked name of the function of the compiler
##   prelude that runs it for these types, found in `Bodies.prelude`; "" for any other call.
## - `index`: `target[index]` on a List or Map; the children are the target and the index.
## - `op`: a binary operator, `text` as written (`+`, `-`, `<=`, `==`, `!=`, ...); the two children carry their own
##   types. `and`, `or`, `not` (`text` `!`) and `neg` (`text` `-`) are their own kinds. A minus before a number literal
##   that only fits under it (`-9223372036854775808`) is one `int` node.
## - `try`: its operand. `return`: its value, if any.
## - `interpolation`: `string` nodes and the typed expressions between them.
## - `if`: one `branch` (the condition, then a `block`) per `if` and `elsif`, then a `block` for `else` when written.
## - `case`: the value, then one `arm` each: its pattern, a `guard` (holding the condition) when written, then a
##   `block`. A case that gives a value has its type, and the last node of each arm's block is that arm's value.
## - Patterns: `wildcard`; `literal` (`text` as for a literal); `variant`, whose `target` is `Enum.Variant` (the linked
##   enum name), `ok`, `error`, `some` or `none`, and whose children are its slots: `bind` (`text` the name), `skip`
##   (`_`) or a nested pattern. A pattern's type is the type it matches.
## - `block`: the statements of a body.
## - `while`: the condition, then a `block`. `for`: `text` the variable, its type the variable's, then the iterable and
##   a `block`. `next` and `break` have no children.
## - `list`: the elements. `map`: one `entry` each, its key then its value. `range`: `text` `..` or `...`, its ends.
## - `struct`: `target` the linked struct name, then one `named` node per `name: value` as written (`text` the name,
##   the value its child). `with`: the struct, then its `named` nodes. `variant` (as a value): `target` as for a
##   pattern, then its arguments, and `named` nodes for named ones.
## - `field`: `text` the field, the child its struct. `method`: a method every type has that is not a builtin row
##   (`to_s`, `inspect` of a struct, `T.members`), `text` its name, the receiver then the arguments.
## - `function`: `&name`, `target` the function or builtin; `prelude` as for a `call` (a builtin's reference is a
##   prelude function that calls it). `invoke`: a call of a function value (`f.call(x)`, `text`
##   `call`, the value then the arguments) or of an Fn field (`h.run(x)`, `text` the field, the struct then the
##   arguments).
## - `lambda`: a block (`text` `block`) or a lambda (`text` `lambda`): one `param` node per parameter (`text` its
##   name, with its type), then a `block`.
## - `type`: a type as a value (`T.members`), `text` its name. `constant`: a read of a module constant, `text` its
##   linked name. `regex`: `text` `/body/flags`, its child the call that builds it. `template`: its child the call that
##   builds its text.
## `range` is the place of the node. Some are coarse: a `string` part of an interpolation has the range of the
## interpolation, a `skip` slot that of its variant, and an `if` or `case` statement runs to the start of the next
## line. A `block` runs from its first statement to its last (an empty one is empty, at the start of its owner).
struct Node
  kind: String
  type: TypeShape
  range: Diagnostics.Region
  text: String
  target: String
  new: Bool
  children: List[Node]
  prelude: String = ""
  type_args: List[TypeShape] = []
end

## One parameter of a function of `bodies`, with its resolved type and its default value (one node, or none), which a
## call that fills no argument for it takes.
struct BodyParam
  name: String
  type: TypeShape
  range: Diagnostics.Region
  default: List[Node]
end

## A module of the linked program: `prefix` is the `@N::` that the linked names of its declarations start with ("" for
## none), and `file` its name as the other answers give it (`std/NAME.agc` for a `std/` module).
struct BodyModule
  prefix: String
  file: String
end

## Why a function of `bodies` is not pure: the `effect` of the call (a builtin's effect such as `filesystem`, `native`
## for a function of an `extern module`, `function-value` for a call that may run a function value, `unresolved` for a
## call the checker did not resolve), what it calls (a builtin, a linked function name, or `call`) and its `range`.
## `through` is the chain of linked function names from the first one the function calls to the one that makes the
## call, which is in the file of its prefix; empty when the function makes it itself.
struct Reason
  effect: String
  call: String
  range: Diagnostics.Region
  through: List[String]
end

## One function of `bodies`: `name` as written, `linked` the name a `call` node targets, `file` the file it is in,
## `generics` its type parameters, the resolved types of its parameters and result, and its body as a list of statement
## nodes. It is `pure` when no call it makes, through every function it calls, has an effect; `impure` gives each
## reason once, by the shortest chain. A builtin that can halt (`+`, `b[i]`, `unwrap!`) is pure.
struct Body
  name: String
  linked: String
  file: String
  exported: Bool
  range: Diagnostics.Region
  name_range: Diagnostics.Region
  generics: List[String]
  params: List[BodyParam]
  result: TypeShape
  body: List[Node]
  pure: Bool
  impure: List[Reason]
end

## The answer of `bodies` (experimental): every function of a file with a body, private ones too, in source order, and
## the functions of the compiler prelude that their calls run (`prelude` of a `call` node), each once.
struct Bodies
  version: Int
  file: String
  modules: List[BodyModule]
  functions: List[Body]
  prelude: List[Body]
end
