# Language rule notes

What the checker enforces and the VM keeps for each core language area: Result
and `try`, collections, ranges, file modules, methods, interpolation, blocks,
hints, enums. VM internals are in `references/vm.md`. Read the
section for the area you are changing.

## Result, propagation, and runtime bounds

- `Result[T]` is builtin, with contextual `ok`/`error` typing (the error is an
  `Error`: `docs/grammar/06-semantics.md`). Forward expected types through the
  shared call path; do not add global inference or dummy payload types. Untyped
  errors are `CHECK-RESULT-TYPE`.
- `Optional[T]` is `Types.Type.Optional`, checked like `Result` (`some` and
  `none` are the catalog rules `OptionalSome` and `OptionalNone`; an untyped
  `none` is `CHECK-OPTIONAL-TYPE`). At run time it is a value of the builtin
  enum `Optional` (`lower_program.agc` `OPTIONAL`: `None`, `Some`), which the VM
  prints as `none` and `some(x)`; `==` calls the VM builtin `Optional.equal`.
  Its methods are prelude bodies (`stdlib/prelude/optional.agc`).
- `==` on a list, map, set, Result, struct or enum is the VM builtin
  `Value.equal` (`lower_deep_equality`), the deep walk of `vm/equal.c` that
  `Test.eq` shares; two `JSON.Value`s compare as JSON there (keys in any order,
  numbers by value). The checker's `CheckTypes.equality?` is `data?`;
  `equality_gap` names the field or variant for the message.
- `try` is a unary expression node. It requires a Result-returning function
  (`CHECK-TRY-CONTEXT` otherwise), unwraps successes, and returns errors through
  the current function's escape. It does not guarantee a return.
- `--max-steps` counts every expression/statement entry, including loop
  conditions, per run. The CLI validates the input; check never executes. This
  is not a blocking-I/O timeout.

## Collections and builtins

- `List.map/select/reduce` infer input element types from exact callback
  signatures, including empty lists. Reduce is a left fold with accumulator
  first; its callback result must equal its accumulator type and supplies
  context for the initial value. Map rejects Void results.
- `List.sort/sort_by` (rules: the List library page): the checker allows only
  Int, Float or String elements/keys; sort_by calls the key once per element,
  and the key callback's parameter type types an empty input list.
- `Float` works as a builtin module prefix because catalog names are full
  dotted strings (`Float.to_i`: `docs/vm/02-reference-behavior.md` §2).
- Random: seeding and the generator per task are in
  `docs/vm/05-values-execution-builtins.md` §7.4. `agentica --seed N test`
  passes the seed to the runner, each scenario VM and each program under test.
- Generic rules propagate expected types into list construction/updates,
  `List.concat` (it can infer an empty first list from the second) and
  `Map.get`. Keep false/nil lookup payloads distinct from absent keys.
  `Map.delete` updates both the hash and insertion-order keys.

## Ranges and sets

- `a..b` / `a...b` are `Binary` nodes with the operator kinds `dot-dot` /
  `dot-dot-dot`; ranges bind looser than `or` and do not chain. The checker type
  is `Type.Range` (a reserved type name, printable, `==` allowed, not
  encodable). `Range` and `Int` are method modules, so `r.size` is
  `Range.size(r)` and `3.times` is `Int.times(3, f)`. VM:
  `references/vm-lowering.md`.
- `Set[T]` is `Type.Set(T)` with `T` `Int` or `String`
  (`CHECK-SET-ELEMENT-TYPE`; `Set` is a reserved type name). Printable, not
  encodable; `==` and `Test.eq` compare it in any order. `Set` is a method
  module (`method_modules` in `check_tables.agc`). The catalog rows carry
  `set-*` rules because their generic types need the expected type:
  `Set.new([])` with none is `CHECK-EMPTY-SET-TYPE`. `for x in set` lowers to
  `Set.to_a` into the hidden list slot and then the list loop
  (`compiler/lower/lower_stmt.agc`). The VM keeps a set as an `agc_map` with nil
  values under `AGC_T_SET`.

## Bytes

- `Type.Bytes` is its own variant (a reserved type name), not an `Opaque`. It
  is a Map, ATS or Set key (`key_type?`), and not JSON (`CHECK-NOT-ENCODABLE`;
  `bytes_inside?` picks the Base64 help). `each` and `empty?` are prelude rows
  (`stdlib/prelude/bytes.agc`).
- The VM's `eq`, `ne`, `concat`, `list-get` and `list-len` do not take a Bytes,
  so lowering calls builtins: `a + b` is `Bytes.plus`, `==` is `Bytes.equal`
  (`!=` adds `not`), `b[i]` and the element read of `for` are `Bytes.at`, and
  the length of `for` is `Bytes.length` (`lower_bytes_operator`, `bytes_reads`).
  These have no catalog row; their keys are in `VM_BUILTINS`.

## File modules

- The linker (`compiler/modules/declarations.agc`, called by `modules.agc`)
  checks the declaration order of each file (`CHECK-DECL-ORDER`) when it visits
  it, before linking, so the root, imported files, `std/` modules and BDD files
  all follow it. The checker never sees it: the linked program has lost the file
  boundaries. `compiler/` files and every new `.agc` keep the order.
- The linker (`modules.agc`, `resolve.agc`, `rewrite.agc`) links parsed files
  before checking: canonical paths deduplicate imports and detect cycles;
  aliases resolve only exported declarations. Dependencies get unique internal
  identities while root names stay stable for CLI entrypoints. Preserve every
  original span when rewriting nodes; never restart evaluation for imported
  calls or tasks. Imports resolve relative to their source, not cwd. An import
  path has no extension: `module_file` (`import_file.agc`) appends `.agc`, so
  module keys, std/ registry keys and span source names stay real file names;
  `CHECK-IMPORT-PATH` covers a path ending in `.agc`, an empty path, a trailing
  `/` or a dot in the last part.
- Imported types get an internal `@N::Name` identity; human text (printing,
  `to_s`/`inspect`, checker messages through the type printer, the VM tables)
  shows `display_name` (`compiler/syntax/types.agc`), so `Point` from any module
  prints `Point`; `did_you_mean` keeps only candidates with the same `@N::`
  prefix (builtins are shared). `JSON.schema` names the types of `$defs` as
  declared too, and numbers those of one name (`Point`, `Point-2`;
  `docs/vm/02-reference-behavior.md` §2.7).
  Alias/declaration collisions and builtin-name redefinitions are rejected
  before renaming. `as` is contextual, `import`/`export` are keywords.
- CLI check/run/dump/compile and the BDD driver's step program share this
  resolver. Exported signatures may mention private types;
  importers cannot name or construct them. `std/` reads the sources embedded in
  the binary (`stdlib/MODULES`, `gen-embedded.sh`), with virtual source names
  and no filesystem fallback; add shipped modules to `stdlib/MODULES`. `pkg/`
  search order: `programming` skill `references/modules.md`; the Windows rules
  are in `library_roots` (`resolve_import.agc`). Skip missing candidates before
  normalizing the path (it fails for absent parent directories); validate
  namespace components and canonical symlink containment. Other paths stay
  source-relative, unless their first part is a package name the importing file
  declares (`package_import.agc`): the files then come from `deps/<name>/`
  beside `agentica.toml`, hashed once per build, and a package file may not
  import outside its package.
- Unknown dotted calls without a matching import alias pass to the checker so
  misspelled builtin calls keep `CHECK-UNKNOWN-NAME`; unknown qualified type
  aliases stay `CHECK-IMPORT-NAME`.

## Methods on builtin types

- The parser makes `MethodCall` for `x.name(args)` (except `.call(`, which
  stays `Invoke`, and `.with(`, which is the `StructUpdate` node) and
  `FieldAccess` for `x.name`.
- A `MethodCall` on a struct whose field of that name is an `Fn` is the call of
  the field: the checker records `Resolved.FieldCall` (arguments by
  `Methods.apply_function`, shared with `Invoke`), and `lower_field_call` emits
  `field` then `call-value`.
- The checker resolves methods by the receiver's static type (`check_names.agc`,
  with the tables of `check_tables.agc`). A catalog function is a method only
  when its first parameter has the receiver's type head. Resolution builds a
  synthetic call whose first argument is a `TypedTarget` (the receiver plus its
  already-known type, so chains are checked once) and stores it in
  `Checked.resolved` by node id; `to_s` on String stores the `TypedTarget`
  itself. Lowering lowers only the resolved node; a `TypedTarget` does not count
  a step. Builtin diagnostics keep working because they read the argument spans
  from the synthetic call.
- `value.with(f: x)` is checked in `check_call.agc` with the field rules of
  construction: a receiver that is not a struct is `CHECK-UNKNOWN-METHOD`, a
  struct hidden from the importing module is `CHECK-IMPORT-NAME` (the linker
  sets the node's `visible` list: own structs plus the exported structs of
  directly imported modules), and a field of `Fn` type named `with` is
  `CHECK-REDEFINED-NAME` because the update would hide it.
- Field access on anything but a struct is a zero-argument method.
- `CHECK-UNUSED-VALUE`: an expression statement whose (resolved) call is a
  builtin with no effects, a non-`!` name and a non-Void result. The
  `FieldAccess` and `MethodCall` nodes have an auto `resolved` field that the
  parser leaves absent and the linker and checker fill.

## String interpolation

- The lexer pushes a `#` frame on `delimiters` at `#{`; the `}` that meets it
  resumes string scanning, and the resumed token starts at that `}` so parse
  errors point at it. Newlines and EOF inside an open frame are
  `LEX-UNTERMINATED-STRING` at the string start. `\#` escapes `#`.
- The checker checks each interpolated expression with no context (Void is
  rejected, and `ensure_printable` rejects types without `to_s`: functions,
  tasks, handles); the VM inserts each value in its `to_s` form (strings raw,
  `JSON.Value` as JSON text, others in the inspect form).
- `puts`/`print`/`IO.puts`/`IO.print`/`IO.warn` take `T` with the `show` rule
  tag, which only calls `ensure_printable`; the VM writes the `to_s` form.
  `x.to_s` resolves through the method tables for String/Int/Float; for any
  other printable type the checker records a one-part `Interpolation` node, so
  `x.to_s`, `"#{x}"` and `puts(x)` share one text form. The printable check
  requires printable type arguments and checks each struct or enum declaration
  once by name (type variables count as printable), so non-regular recursive
  enums terminate. Only `.to_s` (a resolved interpolation) is
  `CHECK-UNUSED-VALUE` as a statement; a written `"#{x}"` statement is not. A
  struct field named `to_s` stays a field. `x.inspect` follows the same path but
  records an inspection (`State.Resolved.Inspect`), which prints the inspect
  form; a struct field named `inspect` also stays a field.

## Blocks and closures

- Lexer: `def struct enum if while for do` push a keyword frame on
  `delimiters` and `end` pops it, so NL is emitted when the stack is empty or
  its top is a keyword frame (statement newlines inside a block written within
  `(...)`). Keyword frames left open at EOF are the parser's
  `PARSE-UNCLOSED-BLOCK`; a `)` that meets one is `LEX-UNMATCHED-DELIMITER`.
- Parser: `parse_postfix` turns `do` after a `Call`, `MethodCall` or bare
  `FieldAccess` into a `BlockLit` appended as the last argument. `allow_blocks`
  is off while parsing a `case` scrutinee, a `while` condition and a `for`
  iterable, and back on inside `(...)`, `[...]` and argument lists. Only the
  direct statements of a block body may end at `end` instead of NL, which
  allows `do |x| x * 2 end`. A block that meets a non-`Fn` last parameter is
  `CHECK-BLOCK-TARGET` (`check_builtin_call` in `check_rules.agc`), before any
  rule runs.
- Checker: `check_block_body` takes known parameter types and result (or none);
  with none, the first `return` or the last expression fixes it. Assigning to a
  name found below the block's scope depth is `CHECK-CAPTURED-ASSIGNMENT`. List
  callback rules check the list first when the callback is a block, then the
  block with the element type.
- A parameter with no annotation and no type from the context gets one from its
  uses in the body (`check_infer.agc`, called by `block_parameter_type`): each
  use gives no constraint or the complete set of types it allows, and the sets
  must meet in one type. A new receiver kind goes in `METHOD_KINDS`
  (`check_names.agc`), which keeps the method sets complete.

## Hints for foreign habits

- `foreign_names` and `foreign_methods` (`check_tables.agc`) map names from
  other languages to a help text. They win over did-you-mean for
  `CHECK-UNKNOWN-NAME` (names and calls), `CHECK-UNKNOWN-METHOD` and a bare type
  name such as `None`. `Help.conversion` (`check_help.agc`) explains a
  `Result[T]` found where `T` is expected. `foreign_kind_methods` maps a
  (receiver kind, method name) pair to a help text. Other habits (`'`, `//`,
  `elif`, `let`, `match`, `lambda do`, `loop do`) are hints in the lexer and
  parser (`rg 'bail' compiler/syntax/`; `bail` takes a help). Tests assert the
  code and a regexp on the help, never the full text. For an unknown plain name
  the checker prefers did-you-mean over `foreign_names`, so `next` near a
  visible `nexts` still suggests `nexts`.
- `break`/`next` are contextual: the parser makes a `LoopControl` node only when
  the name is followed by NL, `end` or EOF. The checker's loop depth is reset
  per function and per block, so they cannot cross a block.
- Two spellings for Result: the parser turns `Result.Ok(...)`/`Result.Err(...)`
  into `ok`/`error` calls (in `parse_base.agc`/`parser.agc`), and the patterns
  `ok(v)`/`error(m)` into a `VariantPattern` of `Result` (the case arm lookahead
  knows them). `gets`/`gets!` without `(` parse as zero-argument calls. A
  two-part `Enum.Variant` with no parentheses is a `TypeName` until the linker's
  rewrite turns it into an `EnumConstructor` when the first part is a local
  enum; three parts (`M.Enum.Variant`) parse directly. Programs checked without
  linking keep `CHECK-TYPE-MISMATCH` for `Enum.Variant`.
- A case arm may hold one simple statement on the arrow line (parsed at block
  depth 0, so it needs its NL); the arm lookahead needs the pattern followed by
  `->`, or by `if` and a guard that reaches a `->` on the same line (iterative,
  so a deep pattern costs no stack).
- A `case` that gives a value is `Expr.Case(CaseStmt)`, parsed by `parse_value`
  after `=`, `+=` and `return` only. A `case` on the last line of a block stays
  a `Stmt.Case`, as a last `if` with `else` stays a `Stmt.If`: in the checker
  `final_branches` puts an implicit `return` in each branch (`Ast.tail_returns`),
  as the parser does for a def, and records the type by node id, which is how
  lowering knows that the node gives the value. A block that may be `Void` (not
  `value_required?`; a call that refuses a `Void` block passes `required`) is
  checked with `Slot.Open`, which collects what the branches give: only the
  last branch tells whether the block is `Void`. The type of an earlier branch
  is a hint there and not a rule: a value that fails with it is checked again
  without it (`open_value`). While a value has that second check to come, the
  values in its blocks get none (`State.St.retried`), so nested blocks do not
  double the checks. Lowering reaches a value `case` through `Cx.case_value`.

## Enums and pattern matching

- `VariantPattern.slots` is a `List[Slot]`: `Bind(name)`, `Skip` (`_`) or
  `Nested(pattern)`. Names and `_` have no node ids, so a program without nested
  patterns numbers its nodes as before; a nested pattern node gets its id before
  its parent variant (post-order), and `CaseArm.guard` is parsed after the
  pattern ids and before the body. The lowering tests a nested slot by
  reading the payload into a temporary register (`read_payload`) and testing
  that, then binds; the guard is lowered after the bindings with a
  `jump-if-false` to the same skip label as a failed test.
- Generic type variables exist only while resolving an enum's payload or a
  struct's field declarations. Preserve those names while the module linker
  rewrites type references (`rewrite_payload`); otherwise `T` becomes a
  module-qualified ordinary type and generic registration fails.
- Nullary enum construction with `Option.None()` is parsed as a general
  `Construct` node; module linking, checking and lowering must recognize the
  enum prefix. Imported nullary calls have three segments and must be rewritten
  before ordinary struct constructor resolution.
- Checker enum types are nominal and retain their enum name plus resolved type
  arguments; type variables are inferred structurally from payload types, seeded
  by a matching expected enum type. Case patterns on `Result[T]` use the tags
  `Result.Ok` and `Result.Err`; `Result[Void]` can only discard its Ok payload
  with `_`.
- Generic structs follow the enum path. The type is `Type.Struct(name, args)`
  and `Cx.struct_params` holds the parameters. `CheckTypes.fields_of` gives the
  fields with the arguments put in (field access, `with`, JSON encode);
  `Type.members` lists the declared types instead. A construction infers like a
  variant (`check_named_fields` and `finish_struct` in `check_call.agc`); a
  plain struct takes the old path. `decodable?` refuses every instance with
  arguments. `debug_text` keeps `Struct(Name)` for no arguments (the goldens).
  `vm_type?` takes a `Var` as a VM value, because the default of a field
  (`items: List[T] = []`) is typed with the parameter. No VM or bytecode change.
- Generic functions: `FunctionDecl.type_parameters`,
  `State.Signature.type_parameters`. A signature keeps `Type.Var`; a call
  (`check_generic_call` in `check_call.agc`) never substitutes a type that holds
  a variable of the caller again: `Types.open_variables?` asks of the template
  (the callee's own variables), not of the substituted type. `Types.learn` is
  the matching that cannot fail, for the expected type and `&f`. The body is
  checked once with `Cx.type_params` set; there `data?` refuses a `Var` (only
  `Cx.prelude` accepts it). The linker keeps the names in
  `Resolve.Context.type_parameters`. `vm_type?` already takes a `Var`.
- Exhaustiveness is in `docs/grammar/06-semantics.md`. Exhaustive case
  branches participate in all-path return analysis.
