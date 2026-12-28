## The Agentica parser: the tree, the spans and the first diagnostic of a program.
##
## It is a recursive descent parser. Every function takes the context (Env, parse_base.agc), a position and the next
## free node id, and returns a Result: the node, the next position and id, or the packed diagnostic. The grammar
## functions follow the grammar; the notable choices are listed where they are made: precedence climbing
## for the binary operators, ids assigned at construction, and the nesting limit.

import Diag from "../diagnostics/diagnostic"
import Ast from "ast"
import Eag from "eag"
import Base from "parse_base"
import Source from "source"
import Tokens from "token"

## PARSE-PIPE-TARGET; the linker gives it too, for x |> Type.Name.fn() whose head is no builtin family (rewrite.agc).
PIPE_TARGET_CODE = "PARSE-PIPE-TARGET"
PIPE_TARGET_MESSAGE = "the right side of |> must be a call with parentheses, such as f() or Alias.f(a)"
PIPE_TARGET_HINT = (
  "wrap the expression in parentheses and use . on the result, for example (x |> f()).unwrap!, or pipe into the " +
  "method: x |> f() |> unwrap!()"
)

## The help of a library that is not a name or an absolute path, in an extern block and in Native.load.
EXTERN_LIBRARY_HELP = "write a library name such as \"libm.so.6\" or an absolute path such as \"/usr/lib/libx.so\""

## One top-level item of an entry of a session (session/session.agc): a declaration or an import, or else a statement.
## The span covers its tokens.
struct EntryItem
  declaration: Optional[Ast.Decl]
  statement: Optional[Ast.Stmt]
  span: Source.Span
end

## Parses the tokens of the lexer into a Program, or returns the first PARSE- diagnostic. It stops at the first error
## and never fails otherwise. The nodes are numbered in post-order from first_id (see ast.agc), so that the modules of
## one program can share one numbering: start the next file at Ast.next_free_id(program).
def parse(tokens: List[Tokens.Token], first_id: Int) -> Diag.Outcome[Ast.Program]
  case parse_program(Base.make_env(tokens), first_id)
    ok(program) -> Diag.Outcome.Done(program)
    error(text) -> Diag.Outcome.Failed(Base.unpack("#{text}"))
  end
end

## Whether the library of an extern block or of Native.load is a name the system loader searches for or an absolute
## path. A relative path would resolve against the working directory, while imports resolve against the source file:
## until a later phase decides, it is refused.
def library_name?(name: String) -> Bool = name != "" and (!name.include?("/") or name.start_with?("/"))

## Parses the tokens of an entry of a session into its items in order, or gives the first PARSE- diagnostic. Its
## top level holds what a file holds, without the blank line rule, and statements as a function body does.
def parse_entry(tokens: List[Tokens.Token], first_id: Int) -> Diag.Outcome[List[EntryItem]]
  case entry_items(Base.make_env(tokens), first_id)
    ok(items) -> Diag.Outcome.Done(items)
    error(text) -> Diag.Outcome.Failed(Base.unpack("#{text}"))
  end
end

private

LEVELS: Map[String, Int] = {
  "or": 1,
  "and": 2,
  "equal": 3,
  "not-equal": 3,
  "less": 4,
  "less-equal": 4,
  "greater": 4,
  "greater-equal": 4,
  "pipe-forward": 5,
  "plus": 6,
  "minus": 6,
  "multiply": 7,
  "divide": 7,
  "modulo": 7,
}

COMPOUND_OPERATORS: Map[String, String] = {
  "plus-assign": "plus",
  "minus-assign": "minus",
  "multiply-assign": "multiply",
  "divide-assign": "divide",
  "modulo-assign": "modulo",
}

# The C types an extern function may take, with their codes (Ast.Native) and the Agentica types the program sees. The
# integer types are the fixed widths and C.Long, the C long, 32 bits on Windows and 64 elsewhere (vm/ffi.c
# int_type_of); an unsigned 64-bit integer is a C.Int64. C.Function (code c, a C.Pointer to the program) is the address
# of a C function: as the first parameter the function the def calls, as the last (code e) the free function of the
# resource the call makes.
EXTERN_CODES = {
  "C.Int8": "g", "C.Int16": "h", "C.Int32": "i", "C.Int64": "l", "C.UInt8": "u", "C.UInt16": "w", "C.UInt32": "j",
  "C.Long": "n", "C.Double": "d", "C.Float": "f", "C.Bool": "b", "C.String": "s", "C.Pointer": "p", "C.Bytes": "y",
  "C.Function": "c",
}
EXTERN_TYPES = {
  "g": "Int", "h": "Int", "i": "Int", "l": "Int", "u": "Int", "w": "Int", "j": "Int", "n": "Int", "d": "Float",
  "f": "Float", "b": "Bool", "s": "String", "p": "C.Pointer", "y": "Bytes", "v": "Void", "c": "C.Pointer",
  "e": "C.Pointer",
}
# The integer types named in the help texts.
INT_NAMES = "C.Int8, C.Int16, C.Int32, C.Int64, C.UInt8, C.UInt16, C.UInt32, C.Long"
EXTERN_TYPES_HELP = (
  "extern functions take and return #{INT_NAMES}, C.Double, C.Float, C.Bool, C.String, C.Pointer or a struct " +
  "or resource declared above in the same block, take C.Bytes or a C.Function, or return Void"
)
# The C types of a field of a struct of an extern block, with their codes; a field of a struct declared above in the
# block has that struct's layout code ("{" and the codes of its fields, then "}"), so a layout nests.
STRUCT_FIELD_CODES = {
  "C.Int8": "g", "C.Int16": "h", "C.Int32": "i", "C.Int64": "l", "C.UInt8": "u", "C.UInt16": "w", "C.UInt32": "j",
  "C.Long": "n", "C.Double": "d", "C.Float": "f", "C.Bool": "b", "C.Pointer": "p",
}
STRUCT_FIELD_HELP = (
  "a field of a C struct is #{INT_NAMES}, C.Double, C.Float, C.Bool, C.Pointer or a struct declared above in " +
  "the block; declare a char * field as C.Pointer and read the text with Native.get_string"
)
STRUCT_OUT_HELP = (
  "pass a struct that C fills as a C.Pointer to a buffer of Native.memory_pointer(Native.size_of(Name)), and read " +
  "it with Native.get_struct"
)
# The most fields of a C struct, nested ones counted, and the deepest nesting (STRUCT_MAX_FIELDS and STRUCT_MAX_DEPTH
# in vm/ffi.c).
STRUCT_MAX_FIELDS = 1024
STRUCT_MAX_DEPTH = 16
EXTERN_OUT_HELP = (
  "an out parameter is #{INT_NAMES}, C.Double, C.Float, C.Bool, C.Pointer or a resource of the block; " +
  "take a char ** or a function pointer as an out C.Pointer"
)
# The type name of a function pointer, and the free word of a resource whose values each have their own free function.
FUNCTION_TYPE = "C.Function"
# The word of a resource whose free function takes the address of the pointer: resource Db, free_ref: db_close.
FREE_REF = "free_ref"
FUNCTION_HELP = (
  "a C.Function parameter is first, the function the def calls, or last, the free function of the resource of a " +
  "free: C.Function kind that the call makes"
)
FUNCTION_RESULT_HELP = "declare a function that returns a function pointer -> C.Pointer"
# The help of a C type name that is not one, said in its place. C.Int was the name of C.Int32 before the widths became
# explicit; it is refused, with no alias. An unsigned type with no name of its own is the signed one of its width.
TYPE_NAME_HELP = {
  "C.Int": "write C.Int32 (a 32-bit int), C.Long (a long) or C.Int64 (a 64-bit integer) instead of C.Int",
  "C.UInt64": "write C.Int64: it carries the same 64 bits, and a value above 2^63 - 1 reads as negative",
  "C.ULong": "write C.Long: it carries the same bits, and a value above the largest long reads as negative",
}

EXTERN_SYMBOL_HELP = "write the C name as a plain string of letters, digits and _, such as = \"fcntl\""
# The help of a one-line def that cannot be one: a Void function, or a `case` or an `if` after `=`.
ONE_LINE_DEF_HELP = "write a function with a body: def name() -> Type, then its statements, then end"
# The types that C's default argument promotions leave as they are, which the variadic part of an extern function
# takes: C.Bool, C.Int8, C.Int16, C.UInt8 and C.UInt16 (promoted to int) and C.Float (promoted to double) are not.
VARIADIC_CODES = Set.new(["i", "l", "j", "n", "d", "s", "p", "y", "r", "o"])
# The code that marks where the variadic part starts in Ast.Native.codes.
VARIADIC_MARK = "."
DIGITS = Set.new("0123456789".split(""))
C_NAME_CHARS = Set.new("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789".split(""))
VARIADIC_HELP = (
  "after ... a parameter is C.Int32, C.Int64, C.UInt32, C.Long, C.Double, C.String, C.Pointer, C.Bytes or a " +
  "resource, and not an out parameter; pass a C.Bool or an integer narrower than an int there as C.Int32 and a " +
  "C.Float as C.Double"
)
# The types of a function of a native module (CHECK-NATIVE-TYPE in the checker).
MODULE_TYPES_HELP = (
  "write an Agentica type: Int, Float, Bool, String, Bytes, Void as the result, a List, Map, Optional or Result of " +
  "them, or a struct or enum of the program"
)
# The most parameters an extern function takes (AGC_FFI_MAX_PARAMS in vm/ffi_os.h).
EXTERN_MAX_PARAMS = 64
# The codes of the C types of a callback: what C passes in and the Agentica function returns must cross by value, so a
# C.String is a parameter only (C keeps the memory), Void a result only, and C.Bytes (no length), C.Function, structs,
# resources and callbacks are refused.
CALLBACK_PARAM_CODES = Set.new(["g", "h", "i", "l", "u", "w", "j", "n", "d", "f", "b", "s", "p"])
CALLBACK_RESULT_CODES = Set.new(["g", "h", "i", "l", "u", "w", "j", "n", "d", "f", "b", "p", "v"])
CALLBACK_TYPES_HELP = (
  "a callback takes #{INT_NAMES}, C.Double, C.Float, C.Bool, C.String or C.Pointer, and returns one of them but " +
  "C.String, or Void; take anything else as a C.Pointer"
)

# A declaration with the next position and the next free node id.
struct DeclAt
  node: Ast.Decl
  pos: Int
  ids: Int
end

struct DocAt
  doc: Optional[String]
  pos: Int
end

struct ImportNameAt
  node: Ast.ImportName
  pos: Int
end

struct ImportNamesAt
  nodes: List[Ast.ImportName]
  pos: Int
end

struct BlockParamsAt
  params: List[Ast.BlockParam]
  pos: Int
  ids: Int
end

struct NamedArgsAt
  nodes: List[Ast.NamedArg]
  pos: Int
  ids: Int
end

# The arguments of a call: the positional ones, then the named ones, with pos after the ")".
struct CallArgsAt
  args: List[Ast.Expr]
  named: List[Ast.NamedArg]
  pos: Int
  ids: Int
end

struct MapEntryAt
  node: Ast.MapEntry
  pos: Int
  ids: Int
end

struct IfBranchAt
  node: Ast.IfBranch
  pos: Int
  ids: Int
end

struct GuardAt
  node: Optional[Ast.Expr]
  pos: Int
  ids: Int
end

# A case with its arms, up to and with its end. The node takes the id after the arms; ids is the next free one.
struct CaseAt
  node: Ast.CaseStmt
  pos: Int
  ids: Int
end

# The parameters, whether each is an `out` parameter of an extern function, the number of parameters before the `...`
# of a variadic extern function (-1 without one) and the position of that `...`, the next position and the next free
# id.
struct ParamsAt
  nodes: List[Ast.Param]
  outs: List[Bool]
  fixed: Int
  mark: Int
  pos: Int
  ids: Int
end

# The declarations of a file, or of a module block (`nested`) up to its `end`, and the module doc of a file.
struct BodyAt
  declarations: List[Ast.Decl]
  module_doc: Optional[String]
  pos: Int
  ids: Int
  private_mark: Optional[Ast.PrivateMark]
end

struct DeclsAt
  nodes: List[Ast.Decl]
  pos: Int
  ids: Int
end

# A type of an extern signature: its code, the type as the program sees it, and the next free node id.
struct ExternType
  code: String
  type: Ast.TypeRef
  ids: Int
end

# A member of an extern block and the block with it, and the record of a function with out parameters (none or one).
struct MemberAt
  decl: DeclAt
  block: ExternBlock
  records: List[Ast.Decl]
end

# A struct of an extern block and its layout code (ExternBlock.structs).
struct ExternStructAt
  decl: DeclAt
  layout: String
end

# An extern function, its C name ("" for a call through a function pointer) and its record (none or one), with the
# next position and the next free node id.
struct ExternAt
  decl: DeclAt
  symbol: String
  records: List[Ast.Decl]
end

# What the members of an extern block see of the block: its library, the free function of each resource declared so
# far, by name, the layout code of each struct declared so far, by name, the callbacks declared so far, the C names of
# the functions declared so far, whether the block declares a resource, a callback or a struct anywhere
# (Ast.Native.with_types), and whether it is an `extern module "NAME"` block (Ast.Native.module).
struct ExternBlock
  library: String
  resources: Map[String, String]
  structs: Map[String, String]
  callbacks: Set[String]
  symbols: Set[String]
  with_types: Bool
  module: Bool
end

struct StructAt
  node: Ast.StructDecl
  pos: Int
  ids: Int
end

struct AttributesAt
  nodes: List[Ast.Attribute]
  pos: Int
end

struct FileMarkAt
  node: Optional[Ast.Attribute]
  pos: Int
end

struct AttributeAt
  node: Ast.Attribute
  pos: Int
end

struct FieldAt
  node: Ast.FieldDecl
  pos: Int
  ids: Int
end

struct VariantAt
  node: Ast.EnumVariant
  pos: Int
  ids: Int
end

struct TypeParametersAt
  names: List[String]
  spans: List[Source.Span]
  pos: Int
end

# The signature of a def up to its return type, for parse_one_line_def.
struct FunctionShape
  type_parameters: TypeParametersAt
  params: ParamsAt
  result: Base.TypeAt
end

def brace_help(form: String) -> String = "blocks have no braces: write \"#{form}\" ... \"end\""

# The help for a `{` that ends a head or a guard condition. After a name it may be the block of a plain name, which a
# head takes only inside parentheses (a method call takes it anywhere, a condition takes a `do` block after one too).
def head_brace_help(e: Base.Env, pos: Int, form: String) -> String
  return brace_help(form) if pos == 0 or e.tokens[pos - 1].kind != "name"

  call = e.tokens[pos - 1].lexeme
  "write \"#{form}\" ... \"end\"; a plain name in a head takes a brace block only in parentheses: (#{call} { ... })"
end

# The newline that ends the head of a def, if, case, while or for. A `{` here gets the help that blocks have no braces.
def expect_head_end(e: Base.Env, pos: Int, description: String, form: String) -> Result[Int]
  if e.tokens[pos].kind == "left-brace"
    message = "expected #{description}, found #{Base.describe(e.tokens[pos])}"
    return error(Base.unexpected_help(e, pos, message, head_brace_help(e, pos, form)))
  end

  Base.expect(e, pos, "NL", description, false)
end

# Inside a do block body a statement may also end at `end` on the same line, and inside a lambda body at `}`; the
# closer is not consumed (expect_statement_end).
def statement_end?(e: Base.Env, pos: Int) -> Bool
  kind = e.tokens[pos].kind
  kind == "NL" or body_closer?(e, kind)
end

# Whether a token of kind `kind` closes the body being parsed on the line of its last statement: `end` in a do block
# body (depth 1), `}` in a lambda body (depth 2).
def body_closer?(e: Base.Env, kind: String) -> Bool
  (e.depth == 1 and kind == "end") or (e.depth == 2 and kind == "right-brace")
end

def expect_statement_end(e: Base.Env, pos: Int, description: String) -> Result[Int]
  token = e.tokens[pos]
  if token.kind == "if" or token.kind == "while"
    return error(
      Base.unexpected_help(
        e,
        pos,
        "expected a newline after the statement, found #{Base.describe(token)}",
        modifier_help(token.lexeme),
      ),
    )
  end

  if unless_at?(e, pos)
    return error(unless_help(e, pos, "there is no unless: put the statement inside if not c ... end"))
  end

  return ok(pos) if body_closer?(e, token.kind)

  Base.expect(e, pos, "NL", description, false)
end

def unless_at?(e: Base.Env, pos: Int) -> Bool = e.tokens[pos].kind == "name" and e.tokens[pos].lexeme == "unless"

# PARSE-UNEXPECTED-TOKEN at an `unless` after a statement; `help` shows a guard after return, break and next.
def unless_help(e: Base.Env, pos: Int, help: String) -> String
  Base.unexpected_help(e, pos, "expected a newline after the statement, found \"unless\"", help)
end

# Only return, break and next take an `if` modifier (parse_statement_guard); no statement takes a `while` one.
def modifier_help(keyword: String) -> String
  return "only return, break and next take an if modifier: put the statement inside if cond ... end" if keyword == "if"

  "there are no #{keyword} modifiers: put the statement inside #{keyword} cond ... end"
end

# `end = 1` or `end: Int` closes the block before it, so the reserved word is named here.
def expect_end(e: Base.Env, pos: Int) -> Result[Int]
  kind = e.tokens[pos].kind
  return error(Base.reserved_name(e, pos, "a name")) if kind == "end" and Base.reserved_name_at?(e, pos)

  return ok(pos + 1) if kind == "end"

  if kind == "EOF"
    return error(Base.bail(e, pos, "PARSE-UNCLOSED-BLOCK", "unclosed block, expected \"end\"", Diag.Help.NoHelp))
  end

  error(Base.found(e, pos, "\"end\""))
end

# ->(params) { body }: a lambda, a block that no call takes. Its parameters are a block's, in parentheses, and a
# lambda without parameters has no parentheses (-> { ... }). The body is a block body (depth 2) that ends at the `}`,
# which may follow a statement on its line.
def parse_lambda(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  cursor = pos + 1
  params: List[Ast.BlockParam] = []
  next_id = ids
  kind = e.tokens[cursor].kind
  if kind == "left-paren" and Base.kind_at(e, cursor + 1) == "right-paren"
    return error(Base.unexpected_help(e, cursor, "a lambda without parameters has no parentheses", "write -> { ... }"))
  elsif kind == "left-paren"
    parsed = try parse_block_params(e, cursor + 1, next_id, "right-paren", "\")\" after the lambda parameters")
    params = parsed.params
    cursor = parsed.pos
    next_id = parsed.ids
  elsif kind == "name"
    return error(
      Base.unexpected_help(
        e,
        cursor,
        "the parameters of a lambda are in parentheses",
        "write ->(#{e.tokens[cursor].lexeme}) { ... }",
      ),
    )
  end

  if e.tokens[cursor].kind == "do"
    return error(
      Base.unexpected_help(
        e,
        cursor,
        "the body of a lambda is in braces, found \"do\"",
        "write ->(x) { ... }, over several lines if needed; do ... end follows a call",
      ),
    )
  end

  if e.tokens[cursor].kind != "left-brace"
    return error(
      Base.unexpected_help(
        e,
        cursor,
        "expected \"{\" to start the body of the lambda, found #{Base.describe(e.tokens[cursor])}",
        "a -> where no value ends before it starts a lambda, ->(x) { ... }; the -> of a case arm follows its " +
        "pattern, and the -> of a def follows its parameters, on the same line",
      ),
    )
  end

  open = cursor + 1
  body = try parse_block(Base.with_block_body(e, -1, ""), open, next_id, 2)
  close = try Base.expect(e, body.pos, "right-brace", "\"}\" to end the lambda", false)
  node = Ast.Expr.BlockLit(
    Ast.BlockLit(
      id: body.ids,
      params: params,
      body: body.nodes,
      lambda: true,
      braces: false,
      span: Base.span_from(e, pos, close),
    ),
  )

  expr_at(node, close, body.ids)
end

def expr_at(node: Ast.Expr, pos: Int, ids: Int) -> Result[Base.ExprAt]
  ok(Base.ExprAt(node: node, pos: pos, ids: ids + 1))
end

def call_node(
  e: Base.Env,
  start: Int,
  name: String,
  args: List[Ast.Expr],
  parenthesized: Bool,
  ids: Int,
  cursor: Int,
  named: List[Ast.NamedArg] = [],
) -> Result[Base.ExprAt]
  node = Ast.Expr.Call(
    Ast.Call(
      id: ids,
      name: name,
      args: args,
      piped: false,
      parenthesized: parenthesized,
      span: Base.span_from(e, start, cursor),
      named: named,
    ),
  )

  expr_at(node, cursor, ids)
end

# Ranges bind loosest and do not chain: a range is parsed here, over operands of level 1 and above.
# Every expression counts one level of nesting.
def parse_expression(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  inner = try Base.enter(e, pos)
  left = try parse_climb(inner, pos, ids, 1)
  kind = e.tokens[left.pos].kind
  return ok(left) if kind != "dot-dot" and kind != "dot-dot-dot"

  right = try parse_climb(inner, left.pos + 1, left.ids, 1)
  after = e.tokens[right.pos].kind
  if after == "dot-dot" or after == "dot-dot-dot"
    return error(
      Base.unexpected_help(
        e,
        right.pos,
        "ranges do not chain, found #{Base.describe(e.tokens[right.pos])}",
        "wrap each range in parentheses: (a..b) == (c..d)",
      ),
    )
  end

  node = Ast.Expr.Binary(
    Ast.Binary(
      id: right.ids,
      op: kind,
      op_span: e.tokens[left.pos].span,
      left: left.node,
      right: right.node,
      span: Base.span_from(e, pos, right.pos),
    ),
  )

  expr_at(node, right.pos, right.ids)
end

# x |> f(a) becomes the call f(x, a), keeping the id and span of the call written on the right, so the ids stay in
# post-order: x was parsed first and has smaller ids. A try on the right wraps the call. Only a call written with
# parentheses and not piped yet is a target; `none` gives PARSE-PIPE-TARGET. Family.Member.fn(a), which reads as a
# method call on the type name Family.Member, becomes the call Family.Member.fn(x, a). The parser does not know the
# builtin families, so the linker judges the name: one whose head is no family, such as Color.Red.name(), gets
# PARSE-PIPE-TARGET there (rewrite.agc).
def pipe_insert(left: Ast.Expr, node: Ast.Expr) -> Optional[Ast.Expr]
  case node
    Ast.Expr.Try(wrapper) ->
      case piped_call(left, wrapper.operand)
        some(inserted) -> some(Ast.Expr.Try(Ast.TryExpr(id: wrapper.id, operand: inserted, span: wrapper.span)))
        none -> none
      end

    _ -> piped_call(left, node)
  end
end

def piped_call(left: Ast.Expr, node: Ast.Expr) -> Optional[Ast.Expr]
  case node
    Ast.Expr.Call(call) ->
      return none if call.piped or !call.parenthesized

      # The named arguments stay with the call: "x" |> error(kind: "db") is error("x", kind: "db").
      some(pipe_node(call.id, call.name, List.concat([left], call.args), call.span, call.named))
    Ast.Expr.MethodCall(call) ->
      case call.target
        Ast.Expr.TypeName(type_name) ->
          return none if type_name.name.split(".").size != 2

          some(
            pipe_node(
              call.id,
              "#{type_name.name}.#{call.name}",
              List.concat([left], call.args),
              call.span,
              call.named,
            ),
          )
        _ -> none
      end

    _ -> none
  end
end

def pipe_node(
  id: Int,
  name: String,
  args: List[Ast.Expr],
  span: Source.Span,
  named: List[Ast.NamedArg] = [],
) -> Ast.Expr
  Ast.Expr.Call(Ast.Call(id: id, name: name, args: args, piped: true, parenthesized: false, span: span, named: named))
end

def chained_message(level: Int) -> String
  return "equality does not chain; combine two comparisons with \"and\"" if level == 3

  "comparison does not chain; write \"a < b and b < c\""
end

# Precedence climbing over the binary levels of level_of, the same grammar as the chain of parse-or ...
# One level of binary operators. It parses the operators of level minimum and above, left to right. The
# operand on the right of a level L operator is parsed with minimum L + 1, so operators of one level group to the left.
# Equality and comparison do not chain: a second operator of the same level is PARSE-CHAINED-COMPARISON at that
# operator. Every binary node starts at the first token of the whole expression, as the grammar says.
# Nesting limit: the first parser had one loop per level, and in each loop the right operand of the k-th operator
# starts from the nesting of the loop plus k. Here one loop serves all levels, so run counts the operators of the
# current level in a row (the levels never rise inside the loop, because the right operand of a level L operator takes
# everything above L) and operand_env is the context for the right operand. Equality and comparison do not chain, so
# they add nothing.
def parse_climb(e: Base.Env, pos: Int, ids: Int, minimum: Int) -> Result[Base.ExprAt]
  first = try parse_unary(e, pos, ids)
  left = first.node
  cursor = first.pos
  next_id = first.ids
  run = 0
  run_level = 0
  while true
    kind = e.tokens[cursor].kind
    level = LEVELS.get(kind, 0)
    return ok(Base.ExprAt(node: left, pos: cursor, ids: next_id)) if level == 0 or level < minimum

    operand_env = e
    if level != 3 and level != 4
      if level == run_level
        run += 1
      else
        run = 1
        run_level = level
      end

      operand_env = try Base.deepen(e, cursor, run)
    end

    if level == 5
      right_start = cursor + 1
      right = try parse_climb(operand_env, right_start, next_id, 6)
      case pipe_insert(left, right.node)
        some(node) -> left = node
        none ->
          return error(
            Base.bail_span(
              PIPE_TARGET_CODE,
              PIPE_TARGET_MESSAGE,
              Base.span_from(e, right_start, right.pos),
              Base.hint(PIPE_TARGET_HINT),
            ),
          )
      end

      cursor = right.pos
      next_id = right.ids
    else
      right = try parse_climb(operand_env, cursor + 1, next_id, level + 1)
      following = LEVELS.get(e.tokens[right.pos].kind, 0)
      if following == level and (level == 3 or level == 4)
        return error(Base.bail(e, right.pos, "PARSE-CHAINED-COMPARISON", chained_message(level), Diag.Help.NoHelp))
      end

      left = Ast.Expr.Binary(
        Ast.Binary(
          id: right.ids,
          op: kind,
          op_span: e.tokens[cursor].span,
          left: left,
          right: right.node,
          span: Base.span_from(e, pos, right.pos),
        ),
      )

      cursor = right.pos
      next_id = right.ids + 1
    end
  end

  error(Base.impossible(e, cursor))
end

# try, - and not nest, so each one counts a level.
def parse_unary(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  kind = e.tokens[pos].kind
  if kind == "try"
    inner = try Base.enter(e, pos)
    operand = try parse_unary(inner, pos + 1, ids)
    node = Ast.Expr.Try(Ast.TryExpr(id: operand.ids, operand: operand.node, span: Base.span_from(e, pos, operand.pos)))
    return expr_at(node, operand.pos, operand.ids)
  end

  if kind == "minus" or kind == "not"
    inner = try Base.enter(e, pos)
    operand = try parse_unary(inner, pos + 1, ids)
    node = Ast.Expr.Unary(
      Ast.Unary(
        id: operand.ids,
        op: kind,
        op_span: e.tokens[pos].span,
        operand: operand.node,
        span: Base.span_from(e, pos, operand.pos),
      ),
    )

    return expr_at(node, operand.pos, operand.ids)
  end

  parse_postfix(e, pos, ids)
end

def block_target?(target: Ast.Expr) -> Bool
  case target
    Ast.Expr.Call(_) -> true
    Ast.Expr.MethodCall(_) -> true
    Ast.Expr.FieldAccess(_) -> true
    _ -> false
  end
end

def block_name_help(name: String) -> String
  return "a function value is a lambda: f = ->(x) { ... }" if name == "lambda" or name == "proc"

  return "there is no loop; use while true ... end, or a while condition" if name == "loop"

  return keyword_help(name) if Ast.foreign_keyword?(name)

  "an if condition ends with a newline, not do; a block in a condition follows parentheses: #{name}() do ... end"
end

# Whether a `do` block may follow a plain name: the block makes it a call with no arguments, except in an if condition
# and for block_word? names (lambda, loop, next, match, ...).
def bare_block_name?(e: Base.Env, target: Ast.Expr) -> Bool
  case target
    Ast.Expr.Name(reference) -> e.bare_blocks and !Ast.block_word?(reference.name)
    _ -> false
  end
end

# Whether a `{ ... }` block may follow a target: a call written without arguments (`recv.name`, `name`,
# `Alias.name`). In a head (if, elsif, guard, while, for, case) a method call takes it, since no head has braces of
# its own, but a plain name does not (`gets`, `gets!` and `none` count as plain names). A call with parentheses takes
# only a `do` block.
def brace_target?(e: Base.Env, target: Ast.Expr) -> Bool
  case target
    Ast.Expr.FieldAccess(_) -> true
    Ast.Expr.Call(call) ->
      !call.parenthesized and !call.piped and call.args.size == 0 and (call.name.include?(".") or e.bare_blocks)
    _ -> bare_block_name?(e, target)
  end
end

# A `do` or `{` block after a call, a method call, a field access or a plain name is added as the last argument. The
# node built before is dropped, and it was the last one numbered, so its id is reused: the block is parsed from ids - 1
# and the new node is numbered after the block, which keeps the ids dense and in post-order. A field access becomes a
# method call and a plain name a call, both with no other argument.
def attach_block(e: Base.Env, start: Int, target: Ast.Expr, cursor: Int, ids: Int) -> Result[Base.ExprAt]
  block = try parse_attached_block(e, cursor, ids - 1)
  span = Base.span_from(e, start, block.pos)
  case target
    Ast.Expr.Name(reference) ->
      node = Ast.Expr.Call(
        Ast.Call(
          id: block.ids,
          name: reference.name,
          args: [block.node],
          piped: false,
          parenthesized: false,
          span: span,
        ),
      )

      expr_at(node, block.pos, block.ids)
    Ast.Expr.Call(call) ->
      node = Ast.Expr.Call(call.with(id: block.ids, args: call.args.push(block.node), span: span))

      expr_at(node, block.pos, block.ids)
    Ast.Expr.MethodCall(call) ->
      node = Ast.Expr.MethodCall(call.with(id: block.ids, args: call.args.push(block.node), span: span))

      expr_at(node, block.pos, block.ids)
    Ast.Expr.FieldAccess(access) ->
      node = Ast.Expr.MethodCall(
        Ast.MethodCall(
          id: block.ids,
          target: access.target,
          name: access.name,
          name_span: access.name_span,
          args: [block.node],
          span: span,
          safe: access.safe,
        ),
      )

      expr_at(node, block.pos, block.ids)
    _ -> error(Base.impossible(e, cursor))
  end
end

# A primary followed by .name, .name(args), [index] and `do` blocks. `.call(args)` is an Invoke of a function value. A
# `do` after a plain name is an error with a help text, except where blocks are not allowed (case, while and for
# headers). Each suffix is a link of the nesting limit: what follows the k-th suffix (arguments, index, block) is
# parsed k levels deeper.
def parse_postfix(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  first = try parse_primary(e, pos, ids)
  target = first.node
  cursor = first.pos
  next_id = first.ids
  links = 0
  while true
    kind = e.tokens[cursor].kind
    if kind == "dot" or kind == "safe-dot"
      links += 1
      inner = try Base.deepen(e, cursor, links)
      after_name = try Base.expect_used(e, cursor + 1, "a field or method name")
      name = e.tokens[cursor + 1].lexeme
      safe: Optional[Source.Span] = none
      if kind == "safe-dot"
        safe = some(e.tokens[cursor].span)
      end

      if e.tokens[after_name].kind == "left-paren" and name == "with" and safe.none?
        # `with` is only special before `(` after a dot; `x.with` still reads a field.
        args = try parse_update_arguments(inner, after_name + 1, next_id)
        close = try Base.expect(e, args.pos, "right-paren", "\")\"", false)
        target = Ast.Expr.Update(
          Ast.StructUpdate(
            id: args.ids,
            target: target,
            args: args.nodes,
            visible: none,
            span: Base.span_from(e, pos, close),
          ),
        )

        cursor = close
        next_id = args.ids + 1
      elsif e.tokens[after_name].kind == "left-paren"
        args = try parse_call_arguments(inner, after_name + 1, next_id)
        close = args.pos
        span = Base.span_from(e, pos, close)
        if name == "call" and args.named.size > 0
          return error(
            Base.bail_span(
              "PARSE-UNEXPECTED-TOKEN",
              "a function value takes positional arguments",
              args.named[0].span,
              Base.hint("names are not part of an Fn type: write f.call(1, 2)"),
            ),
          )
        elsif name == "call" and safe.none?
          target = Ast.Expr.Invoke(Ast.Invoke(id: args.ids, target: target, args: args.args, span: span))
        else
          target = Ast.Expr.MethodCall(
            Ast.MethodCall(
              id: args.ids,
              target: target,
              name: name,
              name_span: e.tokens[cursor + 1].span,
              args: args.args,
              span: span,
              named: args.named,
              safe: safe,
            ),
          )
        end

        cursor = close
        next_id = args.ids + 1
      else
        target = Ast.Expr.FieldAccess(
          Ast.FieldAccess(
            id: next_id,
            target: target,
            name: name,
            name_span: e.tokens[cursor + 1].span,
            span: Base.span_from(e, pos, after_name),
            safe: safe,
          ),
        )

        cursor = after_name
        next_id += 1
      end
    elsif kind == "left-bracket"
      links += 1
      inner = try Base.deepen(e, cursor, links)
      index = try parse_expression(Base.with_blocks(inner, true), cursor + 1, next_id)
      close = try Base.expect(e, index.pos, "right-bracket", "\"]\"", false)
      target = Ast.Expr.Index(
        Ast.IndexAccess(id: index.ids, target: target, index: index.node, span: Base.span_from(e, pos, close)),
      )

      cursor = close
      next_id = index.ids + 1
    elsif (
      (kind == "do" and e.allow_blocks and (block_target?(target) or bare_block_name?(e, target))) or
      (kind == "left-brace" and brace_target?(e, target))
    )
      links += 1
      inner = try Base.deepen(e, cursor, links)
      attached = try attach_block(inner, pos, target, cursor, next_id)
      target = attached.node
      cursor = attached.pos
      next_id = attached.ids
    elsif kind == "left-brace" and e.allow_blocks and e.bare_blocks and block_target?(target)
      return error(
        Base.unexpected_help(
          e,
          cursor,
          "a call with parentheses takes a do block, found \"{\"",
          "write recv.name { ... } with no (), or recv.name(args) do ... end",
        ),
      )
    elsif kind == "do" and e.allow_blocks and name_target?(target)
      return error(
        Base.unexpected_help(
          e,
          cursor,
          "a block needs a call before it, found the name \"#{target_name(target)}\"",
          block_name_help(target_name(target)),
        ),
      )
    else
      return ok(Base.ExprAt(node: target, pos: cursor, ids: next_id))
    end
  end

  error(Base.impossible(e, cursor))
end

def name_target?(target: Ast.Expr) -> Bool
  case target
    Ast.Expr.Name(_) -> true
    _ -> false
  end
end

def target_name(target: Ast.Expr) -> String
  case target
    Ast.Expr.Name(reference) -> reference.name
    _ -> ""
  end
end

# The parameters of a do block after the first |, up to and including the closing | (`closer` is "pipe"), or those of a
# lambda after its `(`, up to and including the `)`.
def parse_block_params(e: Base.Env, pos: Int, ids: Int, closer: String, closer_text: String) -> Result[BlockParamsAt]
  params: List[Ast.BlockParam] = []
  cursor = pos
  next_id = ids
  looping = true
  while looping
    after = try Base.expect(e, cursor, "name", "a block parameter name", false)
    name_pos = cursor
    cursor = after
    type: Optional[Ast.TypeRef] = none
    if e.tokens[cursor].kind == "colon"
      parsed = try Base.parse_type(e, cursor + 1, next_id)
      type = some(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
    end

    params = params.push(
      Ast.BlockParam(
        id: next_id,
        name: e.tokens[name_pos].lexeme,
        name_span: e.tokens[name_pos].span,
        type: type,
        span: Base.span_from(e, name_pos, cursor),
      ),
    )

    next_id += 1
    if e.tokens[cursor].kind == "comma"
      cursor += 1
    else
      cursor = try Base.expect(e, cursor, closer, closer_text, false)
      looping = false
    end
  end

  ok(BlockParamsAt(params: params, pos: cursor, ids: next_id))
end

# The block at `pos`: `do ... end`, or `{ ... }` after a call without arguments.
def parse_attached_block(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  return parse_brace_block(e, pos, ids) if e.tokens[pos].kind == "left-brace"

  parse_block_lit(e, pos, ids)
end

# do |params| body end. The body allows blocks again and is a block body (depth 1), where `end` may follow a statement
# on the same line.
def parse_block_lit(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  cursor = pos + 1
  if e.tokens[cursor].kind == "or"
    return error(Base.unexpected(e, cursor, "a block without parameters has no bars; write do ... end"))
  end

  params: List[Ast.BlockParam] = []
  next_id = ids
  if e.tokens[cursor].kind == "pipe"
    parsed = try parse_block_params(e, cursor + 1, next_id, "pipe", "\"|\" after the block parameters")
    params = parsed.params
    cursor = parsed.pos
    next_id = parsed.ids
  end

  brace_at = -1
  form = ""
  if e.tokens[cursor].kind == "left-brace"
    brace_at = cursor
    form = "do"
    if params.size > 0
      names = params.map do |param| param.name end
      form = "do |#{names.join(", ")}|"
    end
  end

  body = try parse_block(Base.with_block_body(e, brace_at, form), cursor, next_id, 1)
  close = try expect_end(e, body.pos)
  node = Ast.Expr.BlockLit(
    Ast.BlockLit(
      id: body.ids,
      params: params,
      body: body.nodes,
      lambda: false,
      braces: false,
      span: Base.span_from(e, pos, close),
    ),
  )

  expr_at(node, close, body.ids)
end

# { |params| body }: a block in braces after a call without arguments. Its body is a lambda's (depth 2), which ends at
# the `}`, also on the line of its last statement.
def parse_brace_block(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  cursor = pos + 1
  key = e.tokens[cursor].kind
  literal = key == "string" or key == "integer" or key == "float" or key == "true" or key == "false" or key == "nil"
  if literal and Base.kind_at(e, cursor + 1) == "colon"
    # `puts {"a": 1}`: a map literal written as an argument without the parentheses of the call.
    return error(
      Base.unexpected_help(
        e,
        pos,
        "a map literal as an argument needs the parentheses of the call",
        "write the call as name({...}) or recv.name({...}); a block in braces holds statements",
      ),
    )
  end

  if e.tokens[cursor].kind == "or"
    return error(Base.unexpected(e, cursor, "a block without parameters has no bars; write { ... }"))
  end

  params: List[Ast.BlockParam] = []
  next_id = ids
  if e.tokens[cursor].kind == "pipe"
    parsed = try parse_block_params(e, cursor + 1, next_id, "pipe", "\"|\" after the block parameters")
    params = parsed.params
    cursor = parsed.pos
    next_id = parsed.ids
  end

  body = try parse_block(Base.with_block_body(e, -1, ""), cursor, next_id, 2)
  close = try Base.expect(e, body.pos, "right-brace", "\"}\" to end the block", false)
  node = Ast.Expr.BlockLit(
    Ast.BlockLit(
      id: body.ids,
      params: params,
      body: body.nodes,
      lambda: false,
      braces: true,
      span: Base.span_from(e, pos, close),
    ),
  )

  expr_at(node, close, body.ids)
end

def parse_expression_list(e: Base.Env, pos: Int, ids: Int, terminator: String) -> Result[Base.ExprsAt]
  nodes: List[Ast.Expr] = []
  return ok(Base.ExprsAt(nodes: nodes, pos: pos, ids: ids)) if e.tokens[pos].kind == terminator

  inner = Base.with_blocks(e, true)
  cursor = pos
  next_id = ids
  looping = true
  while looping
    parsed = try parse_expression(inner, cursor, next_id)
    nodes = nodes.push(parsed.node)
    cursor = parsed.pos
    next_id = parsed.ids
    if e.tokens[cursor].kind == "comma"
      cursor += 1
      if e.tokens[cursor].kind == terminator
        looping = false
      end
    else
      looping = false
    end
  end

  ok(Base.ExprsAt(nodes: nodes, pos: cursor, ids: next_id))
end

def parse_named_arguments(e: Base.Env, pos: Int, ids: Int) -> Result[NamedArgsAt]
  nodes: List[Ast.NamedArg] = []
  return ok(NamedArgsAt(nodes: nodes, pos: pos, ids: ids)) if e.tokens[pos].kind == "right-paren"

  cursor = pos
  next_id = ids
  looping = true
  while looping
    after = try Base.expect(e, cursor, "name", "a field name", false)
    colon = try Base.expect(e, after, "colon", "\":\"", false)
    value = try parse_expression(Base.with_blocks(e, true), colon, next_id)
    nodes = nodes.push(
      Ast.NamedArg(
        id: value.ids,
        name: e.tokens[cursor].lexeme,
        value: value.node,
        span: Base.span_from(e, cursor, value.pos),
      ),
    )

    cursor = value.pos
    next_id = value.ids + 1
    if e.tokens[cursor].kind == "comma"
      cursor += 1
      if e.tokens[cursor].kind == "right-paren"
        looping = false
      end
    else
      looping = false
    end
  end

  ok(NamedArgsAt(nodes: nodes, pos: cursor, ids: next_id))
end

# The arguments of `.with(`: one or more name: value pairs, with `do` blocks allowed as in any call. A positional value
# or an empty list gets a help text, since the parser cannot know which field was meant.
def parse_update_arguments(e: Base.Env, pos: Int, ids: Int) -> Result[NamedArgsAt]
  inner = Base.with_blocks(e, true)
  nodes: List[Ast.NamedArg] = []
  cursor = pos
  next_id = ids
  looping = true
  while looping
    colon = try expect_update_argument(inner, cursor)
    value = try parse_expression(inner, colon, next_id)
    nodes = nodes.push(
      Ast.NamedArg(
        id: value.ids,
        name: inner.tokens[cursor].lexeme,
        value: value.node,
        span: Base.span_from(inner, cursor, value.pos),
      ),
    )

    cursor = value.pos
    next_id = value.ids + 1
    if inner.tokens[cursor].kind == "comma"
      cursor += 1
      if inner.tokens[cursor].kind == "right-paren"
        looping = false
      end
    else
      looping = false
    end
  end

  ok(NamedArgsAt(nodes: nodes, pos: cursor, ids: next_id))
end

# The position of the value after `name:` at pos; PARSE-UNEXPECTED-TOKEN with a help text for anything else.
def expect_update_argument(e: Base.Env, pos: Int) -> Result[Int]
  named = Base.plain_name?(e.tokens[pos])
  return ok(pos + 2) if named and Base.kind_at(e, pos + 1) == "colon"

  help = "name each field to change, as in value.with(age: 31)"
  if named
    return error(
      Base.unexpected_help(
        e,
        pos + 1,
        "expected \":\" after the field name, found #{Base.describe(e.tokens[pos + 1])}",
        help,
      ),
    )
  end

  error(Base.unexpected_help(e, pos, "expected a field name, found #{Base.describe(e.tokens[pos])}", help))
end

def parse_list_literal(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  elements = try parse_expression_list(e, pos + 1, ids, "right-bracket")
  close = try Base.expect(e, elements.pos, "right-bracket", "\"]\"", false)
  node = Ast.Expr.ListLit(Ast.ListLit(id: elements.ids, elements: elements.nodes, span: Base.span_from(e, pos, close)))
  expr_at(node, close, elements.ids)
end

# A key: value pair; inside the braces every block is allowed, as in any brackets.
def parse_map_entry(e: Base.Env, pos: Int, ids: Int, block_form: String) -> Result[MapEntryAt]
  key = try parse_expression(Base.with_blocks(e, true), pos, ids)
  if e.tokens[key.pos].kind != "colon" and block_form != ""
    return error(
      Base.unexpected_help(
        e,
        key.pos,
        "expected \":\", found #{Base.describe(e.tokens[key.pos])}",
        "if \"{\" opens the block: blocks have no braces, write \"#{block_form}\" ... \"end\"",
      ),
    )
  end

  colon = try Base.expect(e, key.pos, "colon", "\":\"", false)
  value = try parse_expression(Base.with_blocks(e, true), colon, key.ids)
  node = Ast.MapEntry(id: value.ids, key: key.node, value: value.node, span: Base.span_from(e, pos, value.pos))
  ok(MapEntryAt(node: node, pos: value.pos, ids: value.ids + 1))
end

def parse_map_literal(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  block_form = ""
  if e.brace_at == pos
    block_form = e.brace_form
  end

  entries: List[Ast.MapEntry] = []
  cursor = pos + 1
  next_id = ids
  if e.tokens[cursor].kind != "right-brace"
    first = try parse_map_entry(e, cursor, next_id, block_form)
    entries = entries.push(first.node)
    cursor = first.pos
    next_id = first.ids
    looping = true
    while looping and e.tokens[cursor].kind == "comma"
      cursor += 1
      if e.tokens[cursor].kind == "right-brace"
        looping = false
      else
        more = try parse_map_entry(e, cursor, next_id, "")
        entries = entries.push(more.node)
        cursor = more.pos
        next_id = more.ids
      end
    end
  end

  close = try Base.expect(e, cursor, "right-brace", "\"}\"", false)
  node = Ast.Expr.MapLit(Ast.MapLit(id: next_id, entries: entries, span: Base.span_from(e, pos, close)))
  expr_at(node, close, next_id)
end

# The parts of "a#{x}b" arrive as one string token, then expressions and string tokens in turn; empty text parts are
# dropped. Inside #{...} every block is allowed, as in brackets.
def parse_interpolation(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  parts: List[Ast.Part] = []
  opening = Base.token_text(e.tokens[pos])
  if opening != ""
    parts = parts.push(Ast.Part.Text(opening))
  end

  cursor = pos + 1
  next_id = ids
  inner = Base.with_blocks(e, true)
  while true
    parsed = try parse_expression(inner, cursor, next_id)
    parts = parts.push(Ast.Part.Code(parsed.node))
    next_id = parsed.ids
    piece = e.tokens[parsed.pos]
    text = Base.token_text(piece)
    if piece.kind == "interp-middle" or piece.kind == "interp-end"
      if text != ""
        parts = parts.push(Ast.Part.Text(text))
      end

      cursor = parsed.pos + 1
      if piece.kind == "interp-end"
        node = Ast.Expr.Interpolation(
          Ast.Interpolation(id: next_id, parts: parts, span: Base.span_from(e, pos, cursor)),
        )

        return expr_at(node, cursor, next_id)
      end
    else
      return error(
        Base.unexpected(e, parsed.pos, "expected \"}\" to close the interpolation, found #{Base.describe(piece)}"),
      )
    end
  end

  error(Base.impossible(e, cursor))
end

def literal_node(token: Tokens.Token, value: Ast.LitValue, ids: Int) -> Ast.Expr
  Ast.Expr.Literal(Ast.Literal(id: ids, value: value, span: token.span))
end

# A regex literal with its call `compile(pattern).unwrap!`, in post-order: the pattern string, the call, the
# unwrap!, then the literal. The flag `m` of the literal is `(?s)` of the pattern (`.` matches a newline, as in Ruby).
def regex_node(token: Tokens.Token, ids: Int) -> Ast.Expr
  body = Base.token_text(token)
  flags = token.lexeme.slice(body.length + 2, token.lexeme.length - body.length - 2)
  # In a fixed order, so /a/mi and /a/im are the same pattern, (?is)a.
  mapped = ""
  if flags.include?("i")
    mapped = "i"
  end

  if flags.include?("m")
    mapped = mapped + "s"
  end

  pattern = body
  if mapped != ""
    pattern = "(?#{mapped})#{body}"
  end

  text = Ast.Expr.Literal(Ast.Literal(id: ids, value: Ast.LitValue.Text(pattern), span: token.span))
  call = Ast.Expr.Call(
    Ast.Call(id: ids + 1, name: "", args: [text], piped: false, parenthesized: true, span: token.span),
  )

  unwrap = Ast.Expr.MethodCall(
    Ast.MethodCall(id: ids + 2, target: call, name: "unwrap!", name_span: token.span, args: [], span: token.span),
  )

  Ast.Expr.RegexLit(Ast.RegexLit(id: ids + 3, body: body, flags: flags, call: unwrap, span: token.span))
end

# An `<<~EAG` template: its body is expanded into the tokens of an expression (eag.agc), parsed on its own, and the
# literal holds that expression. A problem of the expansion or of the code is the first one, with a place in the body.
def parse_eag(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  token = e.tokens[pos]
  case token.value
    Tokens.Value.Eag(body) ->
      case Eag.expand(token, body)
        Diag.Outcome.Failed(problem) ->
          error(Base.bail_span(problem.code, problem.message, problem.span, problem.help))
        Diag.Outcome.Done(tokens) ->
          inner = Base.make_env(tokens).with(nesting: e.nesting)
          parsed = try parse_expression(inner, 0, ids)
          if inner.tokens[parsed.pos].kind != "EOF"
            return error(
              Base.unexpected(
                inner,
                parsed.pos,
                "unexpected #{Base.describe(inner.tokens[parsed.pos])} in a template",
              ),
            )
          end

          node = Ast.Expr.EagLit(Ast.EagLit(id: parsed.ids, call: parsed.node, span: token.span))
          ok(Base.ExprAt(node: node, pos: pos + 1, ids: parsed.ids + 1))
      end

    _ -> error(Base.impossible(e, pos))
  end
end

def parse_function_ref(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  cursor = pos + 1
  name = ""
  if e.tokens[cursor].kind == "type-name"
    dot = try Base.expect(e, cursor + 1, "dot", "a dot", false)
    name = e.tokens[cursor].lexeme
    # &Family.Member.fn: the function of a member of a builtin family (OpenSSL.Digest.sha256); the linker judges it.
    if e.tokens[dot].kind == "type-name" and e.tokens[dot + 1].kind == "dot"
      name = "#{name}.#{e.tokens[dot].lexeme}"
      dot = try Base.expect(e, dot + 1, "dot", "a dot", false)
    end

    stop = try Base.expect_used(e, dot, "a function name")
    name = "#{name}.#{e.tokens[dot].lexeme}"
    cursor = stop
  else
    stop = try Base.expect_used(e, cursor, "a function name")
    name = e.tokens[cursor].lexeme
    cursor = stop
  end

  node = Ast.Expr.FunctionRef(Ast.FunctionRef(id: ids, name: name, span: Base.span_from(e, pos, cursor)))
  expr_at(node, cursor, ids)
end

def lambda_name?(lexeme: String) -> Bool
  lexeme == "fn" or lexeme == "func" or lexeme == "function" or lexeme == "lambda" or lexeme == "proc"
end

# Whether the tokens at `paren` read like typed parameters, `(x: Int`, and not like the arguments of a call.
def lambda_params?(e: Base.Env, paren: Int) -> Bool
  typed = Base.kind_at(e, paren + 1) == "name" and Base.kind_at(e, paren + 2) == "colon"
  e.tokens[paren].kind == "left-paren" and typed
end

# A name, a call name(args), or the bare calls gets, gets! and none. fn(x: Int), lambda(x: Int), lambda { ... } and the
# like are an error whose help shows the lambda ->(x) { ... }.
def parse_name_primary(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  token = e.tokens[pos]
  paren = pos + 1
  if lambda_name?(token.lexeme) and (lambda_params?(e, paren) or e.tokens[paren].kind == "left-brace")
    return error(Base.unexpected_help(e, pos, "a lambda is written with ->", "write ->(x: Int) { ... }"))
  end

  if e.tokens[paren].kind == "left-paren"
    args = try parse_call_arguments(e, paren + 1, ids)
    return call_node(e, pos, token.lexeme, args.args, true, args.ids, args.pos, args.named)
  end

  if token.lexeme == "gets" or token.lexeme == "gets!" or token.lexeme == "none"
    no_args: List[Ast.Expr] = []
    node = Ast.Expr.Call(
      Ast.Call(id: ids, name: token.lexeme, args: no_args, piped: false, parenthesized: false, span: token.span),
    )

    return expr_at(node, paren, ids)
  end

  expr_at(Ast.Expr.Name(Ast.NameRef(id: ids, name: token.lexeme, span: token.span)), paren, ids)
end

# error(...) or Result.Err(...) from `start`, with its "(" at `open`: the named arguments are the fields of the Error
# it builds.
def error_call(e: Base.Env, start: Int, name: String, open: Int, ids: Int) -> Result[Base.ExprAt]
  args = try parse_call_arguments(e, open + 1, ids)
  call_node(e, start, name, args.args, true, args.ids, args.pos, args.named)
end

# The arguments of a call from `pos`, the token after its "(": the positional arguments, then the `name: value` ones,
# up to the ")". A positional argument after a named one is PARSE-UNEXPECTED-TOKEN at that argument.
def parse_call_arguments(e: Base.Env, pos: Int, ids: Int) -> Result[CallArgsAt]
  args: List[Ast.Expr] = []
  named: List[Ast.NamedArg] = []
  inner = Base.with_blocks(e, true)
  cursor = pos
  next_id = ids
  while e.tokens[cursor].kind != "right-paren"
    if named_argument_at?(e, cursor)
      value = try parse_expression(inner, cursor + 2, next_id)
      named = named.push(
        Ast.NamedArg(
          id: value.ids,
          name: e.tokens[cursor].lexeme,
          value: value.node,
          span: Base.span_from(e, cursor, value.pos),
        ),
      )

      cursor = value.pos
      next_id = value.ids + 1
    else
      parsed = try parse_expression(inner, cursor, next_id)
      if named.size > 0
        return error(
          Base.bail_span(
            "PARSE-UNEXPECTED-TOKEN",
            "a positional argument cannot follow a named argument",
            Ast.expr_span(parsed.node),
            Base.hint("write the positional arguments first, then the named ones: f(1, 2, size: 3)"),
          ),
        )
      end

      args = args.push(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
    end

    break if e.tokens[cursor].kind != "comma"

    cursor += 1
  end

  close = try Base.expect(e, cursor, "right-paren", "\")\"", false)
  ok(CallArgsAt(args: args, named: named, pos: close, ids: next_id))
end

def parenthesized_arguments(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprsAt]
  args = try parse_expression_list(e, pos + 1, ids, "right-paren")
  close = try Base.expect(e, args.pos, "right-paren", "\")\"", false)
  ok(Base.ExprsAt(nodes: args.nodes, pos: close, ids: args.ids))
end

def construct_node(
  e: Base.Env,
  start: Int,
  name: String,
  args: List[Ast.NamedArg],
  ids: Int,
  cursor: Int,
) -> Result[Base.ExprAt]
  node = Ast.Expr.Construct(
    Ast.Construct(id: ids, type_name: name, args: args, span: Base.span_from(e, start, cursor)),
  )

  expr_at(node, cursor, ids)
end

# The construct `name(field: value, ...)` from `start`, with its "(" at `open`.
def named_construct(e: Base.Env, start: Int, name: String, open: Int, ids: Int) -> Result[Base.ExprAt]
  named = try parse_named_arguments(e, open + 1, ids)
  close = try Base.expect(e, named.pos, "right-paren", "\")\"", false)
  construct_node(e, start, name, named.nodes, named.ids, close)
end

def enum_constructor_node(
  e: Base.Env,
  start: Int,
  enum_name: String,
  variant_name: String,
  args: Base.ExprsAt,
  cursor: Int,
) -> Result[Base.ExprAt]
  node = Ast.Expr.EnumConstructor(
    Ast.EnumConstructor(
      id: args.ids,
      enum_name: enum_name,
      variant_name: variant_name,
      args: args.nodes,
      named: [],
      span: Base.span_from(e, start, cursor),
    ),
  )

  expr_at(node, cursor, args.ids)
end

# After Type.Name: an enum constructor (A.B.C, A.B(args)), Result.Ok(x) and Result.Err(m), which are the calls ok and
# error, a struct construction through a module alias (A.B(name: v)), or a type name (also a constant through an alias,
# A.NAME, which the linker tells from a type).
def parse_qualified_member(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  name = e.tokens[pos].lexeme
  member_pos = pos + 2
  member = e.tokens[member_pos].lexeme
  qualified = "#{name}.#{member}"
  cursor = member_pos + 1
  kind = e.tokens[cursor].kind
  no_args: List[Ast.Expr] = []
  if kind == "dot" and Base.kind_at(e, cursor + 1) == "name"
    # Alias.NAME.x on an exported constant, or Enum.Variant.x: the postfix loop reads the field or method; the linker
    # decides what A.B is. A type-name after the dot is a variant (Alias.Enum.Variant).
    return expr_at(
      Ast.Expr.TypeName(Ast.TypeName(id: ids, name: qualified, args: [], span: Base.span_from(e, pos, cursor))),
      cursor,
      ids,
    )
  end

  if kind == "dot"
    variant_pos = cursor + 1
    after_variant = try Base.expect(e, variant_pos, "type-name", "an enum variant", false)
    following = e.tokens[after_variant].kind
    if following == "dot" and Base.kind_at(e, after_variant + 1) == "type-name"
      # Alias.Block.Enum.Variant: an enum of a module block that the module under the alias exports.
      qualified = "#{qualified}.#{e.tokens[variant_pos].lexeme}"
      variant_pos = after_variant + 1
      after_variant = variant_pos + 1
      if e.tokens[after_variant].kind == "left-paren" and named_argument_at?(e, after_variant + 1)
        # Alias.Block.Enum.Variant(name: v): a construct, so the checker refuses the names as it does for Block.E.V.
        return named_construct(e, pos, "#{qualified}.#{e.tokens[variant_pos].lexeme}", after_variant, ids)
      end
    elsif following == "left-paren" and named_argument_at?(e, after_variant + 1)
      # Alias.Block.Struct(field: value): a struct of a module block.
      return named_construct(e, pos, "#{qualified}.#{e.tokens[variant_pos].lexeme}", after_variant, ids)
    end

    args = Base.ExprsAt(nodes: no_args, pos: after_variant, ids: ids)
    if e.tokens[after_variant].kind == "left-paren"
      args = try parenthesized_arguments(e, after_variant, ids)
    end

    return enum_constructor_node(e, pos, qualified, e.tokens[variant_pos].lexeme, args, args.pos)
  end

  return error_call(e, pos, "error", cursor, ids) if kind == "left-paren" and name == "Result" and member == "Err"

  if kind == "left-paren" and name == "Result" and member == "Ok"
    args = try parenthesized_arguments(e, cursor, ids)
    return call_node(e, pos, "ok", args.nodes, true, args.ids, args.pos)
  end

  if kind == "left-paren"
    inside = cursor + 1
    if e.tokens[inside].kind == "right-paren"
      no_named: List[Ast.NamedArg] = []
      return construct_node(e, pos, qualified, no_named, ids, inside + 1)
    end

    if named_argument_at?(e, inside)
      named = try parse_named_arguments(e, inside, ids)
      close = try Base.expect(e, named.pos, "right-paren", "\")\"", false)
      return construct_node(e, pos, qualified, named.nodes, named.ids, close)
    end

    args = try parenthesized_arguments(e, cursor, ids)
    return enum_constructor_node(e, pos, name, member, args, args.pos)
  end

  if kind == "left-bracket" and !Base.constant_name?(member)
    # Alias.Box[Int]: the type arguments of a type of a module, as after a bare type name.
    type = try Base.parse_type(e, pos, ids)
    node = Ast.TypeName(id: type.node.id, name: qualified, args: type.node.args, span: type.node.span)
    return ok(Base.ExprAt(node: Ast.Expr.TypeName(node), pos: type.pos, ids: type.ids))
  end

  expr_at(
    Ast.Expr.TypeName(Ast.TypeName(id: ids, name: qualified, args: [], span: Base.span_from(e, pos, cursor))),
    cursor,
    ids,
  )
end

# Whether a named argument (`name:`) starts at `at`.
def named_argument_at?(e: Base.Env, at: Int) -> Bool
  e.tokens[at].kind == "name" and Base.kind_at(e, at + 1) == "colon"
end

# After Alias.name or Type.name: a module function call, with or without parentheses. A call without them may not be
# followed by an argument.
def parse_module_call(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  name = e.tokens[pos].lexeme
  member_pos = pos + 2
  after_member = try Base.expect_used(e, member_pos, "a function name")
  member = e.tokens[member_pos]
  parenthesized = e.tokens[after_member].kind == "left-paren"
  no_named: List[Ast.NamedArg] = []
  args = CallArgsAt(args: [], named: no_named, pos: after_member, ids: ids)
  if parenthesized
    args = try parse_call_arguments(e, after_member + 1, ids)
  else
    following = e.tokens[after_member].kind
    if (
      following == "name" or
      following == "type-name" or
      following == "integer" or
      following == "float" or
      following == "string" or
      following == "interp-start" or
      following == "left-bracket"
    )
      return error(
        Base.unexpected_help(
          e,
          after_member,
          "expected \"(\" or the end of the call, found #{Base.describe(e.tokens[after_member])}",
          "calls need parentheses, as in #{name}.#{member.lexeme}(...)",
        ),
      )
    end
  end

  call_node(e, pos, "#{name}.#{member.lexeme}", args.args, parenthesized, args.ids, args.pos, args.named)
end

# NAME.with(field: x) updates a constant of a struct type: the postfix loop reads the .with. A call has no named
# arguments, so field: after the parenthesis tells it from Alias.with(1), a call of a function called with through an
# alias written in capitals; the linker decides the rest.
def updates_constant?(e: Base.Env, name: Tokens.Token, dot: Int) -> Bool
  member = e.tokens[dot + 1]
  return false if member.kind != "name" or member.lexeme != "with" or e.tokens[dot + 2].kind != "left-paren"

  e.tokens[dot + 3].kind == "name" and e.tokens[dot + 4].kind == "colon" and Base.constant_name?(name.lexeme)
end

def parse_construct(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  name = e.tokens[pos]
  after = pos + 1
  bare = Ast.Expr.TypeName(Ast.TypeName(id: ids, name: name.lexeme, args: [], span: name.span))
  if e.tokens[after].kind == "left-paren"
    named = try parse_named_arguments(e, after + 1, ids)
    close = try Base.expect(e, named.pos, "right-paren", "\")\"", false)
    return construct_node(e, pos, name.lexeme, named.nodes, named.ids, close)
  end

  if e.tokens[after].kind == "dot"
    return expr_at(bare, after, ids) if updates_constant?(e, name, after)

    return parse_qualified_member(e, pos, ids) if e.tokens[after + 1].kind == "type-name"

    return parse_module_call(e, pos, ids)
  end

  if e.tokens[after].kind == "left-bracket" and !Base.constant_name?(name.lexeme)
    # A type name is no value, so the bracket holds its type arguments (a JSON.decode target: List[T], Box[Int]), never
    # an index.
    type = try Base.parse_type(e, pos, ids)
    node = Ast.TypeName(id: type.node.id, name: name.lexeme, args: type.node.args, span: type.node.span)
    return ok(Base.ExprAt(node: Ast.Expr.TypeName(node), pos: type.pos, ids: type.ids))
  end

  expr_at(bare, after, ids)
end

# A call keeps parenthesized: |> accepts only calls that were written with parentheses.
def parse_primary(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  token = e.tokens[pos]
  kind = token.kind
  return parse_name_primary(e, pos, ids) if kind == "name"

  if kind == "integer" or kind == "float" or kind == "string"
    return expr_at(literal_node(token, Base.literal_value(token), ids), pos + 1, ids)
  end

  return ok(Base.ExprAt(node: regex_node(token, ids), pos: pos + 1, ids: ids + 4)) if kind == "regex"

  return parse_eag(e, pos, ids) if kind == "eag"

  if kind == "left-paren"
    inner = try parse_expression(Base.with_blocks(e, true), pos + 1, ids)
    close = try Base.expect(e, inner.pos, "right-paren", "\")\"", false)
    return ok(Base.ExprAt(node: inner.node, pos: close, ids: inner.ids))
  end

  return parse_construct(e, pos, ids) if kind == "type-name"

  return parse_interpolation(e, pos, ids) if kind == "interp-start"

  if kind == "true" or kind == "false"
    return expr_at(literal_node(token, Ast.LitValue.Flag(kind == "true"), ids), pos + 1, ids)
  end

  return expr_at(literal_node(token, Ast.LitValue.Nothing, ids), pos + 1, ids) if kind == "nil"

  return parse_function_ref(e, pos, ids) if kind == "ampersand"

  return parse_list_literal(e, pos, ids) if kind == "left-bracket"

  return parse_map_literal(e, pos, ids) if kind == "left-brace"

  return parse_lambda(e, pos, ids) if kind == "lambda-arrow"

  error(
    Base.bail(
      e,
      pos,
      "PARSE-UNEXPECTED-TOKEN",
      "expected an expression, found #{Base.describe(token)}",
      primary_help(e, pos),
    ),
  )
end

def adjacent?(first: Tokens.Token, second: Tokens.Token) -> Bool = first.span.stop.offset == second.span.start.offset

# Whether a / on this line, at or before pos, reads like the start of a regex after a name: `puts /x/`, a space before
# the / and none after it. The lexer made it division, so the closing / of the pattern found no operand.
def regex_after_name?(e: Base.Env, pos: Int) -> Bool
  at = pos
  while at > 0 and e.tokens[at].kind != "NL"
    token = e.tokens[at]
    before = e.tokens[at - 1]
    if token.kind == "divide" and before.kind == "name" and !adjacent?(before, token)
      return adjacent?(token, e.tokens[at + 1])
    end

    at -= 1
  end

  false
end

# Help for a / or * where an expression should start: // and /* */ are not comments in Agentica. Also for the second <
# of <<, Ruby's push.
def primary_help(e: Base.Env, pos: Int) -> Diag.Help
  token = e.tokens[pos]
  if token.kind == "do"
    return Base.hint("a block must follow a call, as in xs.map do |x| ... end; a function value is ->(x) { ... }")
  end

  if token.kind == "at" and Base.kind_at(e, pos + 1) == "name"
    return Base.hint("there are no instance variables: @ only starts an attribute above a struct; use a local name")
  end

  if token.kind == "less" and pos > 0 and e.tokens[pos - 1].kind == "less" and adjacent?(e.tokens[pos - 1], token)
    return Base.hint("there is no << operator; add to a list with xs = xs.push(x)")
  end

  safe_start = token.kind == "dot" or token.kind == "safe-dot"
  if safe_start and Base.kind_at(e, pos + 1) == "name" and pos > 0 and e.tokens[pos - 1].kind == "NL"
    return Base.hint(
      "a line that starts with .name continues the expression on the line above, which must end in a value; " +
      "a blank line ends it",
    )
  end

  if token.kind == "pipe-forward" and pos > 0 and e.tokens[pos - 1].kind == "NL"
    return Base.hint(
      "a line that starts with |> continues the expression on the line above, which must end in a value; " +
      "a blank line ends it",
    )
  end

  if pos > 0 and e.tokens[pos - 1].kind == "divide" and regex_after_name?(e, pos - 2)
    return Base.hint("a / after a name is division; a call needs parentheses to take a regex, as in puts(/x/)")
  end

  return Diag.Help.NoHelp if token.kind != "divide" and token.kind != "multiply"

  before = ""
  if pos > 0 and adjacent?(e.tokens[pos - 1], token)
    before = e.tokens[pos - 1].kind
  end

  after = ""
  if pos + 1 < e.size and adjacent?(token, e.tokens[pos + 1])
    after = e.tokens[pos + 1].kind
  end

  if token.kind == "divide" and before == "divide"
    return Base.hint(
      "comments start with #, not //; there is no // operator, and / on two Ints already truncates toward zero",
    )
  end

  return Base.hint("comments start with #, not //") if token.kind == "divide" and after == "divide"

  if (token.kind == "divide" and after == "multiply") or (token.kind == "multiply" and before == "divide")
    return Base.hint("comments start with #, not /* */")
  end

  Diag.Help.NoHelp
end

def stmt_at(node: Ast.Stmt, pos: Int, ids: Int) -> Result[Base.StmtAt]
  ok(Base.StmtAt(node: node, pos: pos, ids: ids + 1))
end

# Statements up to end, elsif, else or the end of the file, or up to the `}` of a lambda body. depth is the block depth
# of the body (0, 1 in a do block, 2 in a lambda).
def parse_block(e: Base.Env, pos: Int, ids: Int, depth: Int) -> Result[Base.StmtsAt]
  inner = Base.with_depth(e, depth)
  nodes: List[Ast.Stmt] = []
  cursor = pos
  next_id = ids
  looping = true
  while looping
    cursor = Base.skip_newlines(e, cursor)
    kind = e.tokens[cursor].kind
    if kind == "end" or kind == "elsif" or kind == "else" or kind == "EOF" or (depth == 2 and kind == "right-brace")
      looping = false
    else
      parsed = try parse_statement(inner, cursor, next_id)
      nodes = nodes.push(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
    end
  end

  ok(Base.StmtsAt(nodes: nodes, pos: cursor, ids: next_id))
end

# Every statement counts a level of nesting.
def parse_statement(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  inner = try Base.enter(e, pos)
  kind = e.tokens[pos].kind
  return error(Base.reserved_name(e, pos, "a name")) if Base.reserved_name_at?(e, pos)

  if (
    kind == "name" and
    e.tokens[pos].lexeme == "type" and
    Base.kind_at(e, pos + 1) == "type-name" and
    Base.kind_at(e, pos + 2) == "assign"
  )
    return error(
      Base.bail(
        e,
        pos,
        "PARSE-TOP-LEVEL-STATEMENT",
        "type aliases are only allowed at the top level",
        Diag.Help.NoHelp,
      ),
    )
  end

  return parse_if(inner, pos, ids) if kind == "if"

  return parse_while(inner, pos, ids) if kind == "while"

  return parse_for(inner, pos, ids) if kind == "for"

  return parse_comptime(inner, pos, ids) if kind == "comptime"

  return parse_case(inner, pos, ids) if kind == "case"

  parse_simple_statement(inner, pos, ids)
end

def parse_return(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  cursor = pos + 1
  next_id = ids
  value: Optional[Ast.Expr] = none
  if !statement_end?(e, cursor) and e.tokens[cursor].kind != "if"
    parsed = try parse_value(e, cursor, ids)
    value = some(parsed.node)
    cursor = parsed.pos
    next_id = parsed.ids
  end

  if unless_at?(e, cursor)
    return error(unless_help(e, cursor, "there is no unless: write a guard with not, return x if not c"))
  elsif e.tokens[cursor].kind == "if"
    node = Ast.Return(id: next_id, value: value, span: Base.span_from(e, pos, cursor))
    return parse_statement_guard(e, pos, cursor, Ast.Stmt.Return(node), next_id + 1)
  end

  stop = try expect_statement_end(e, cursor, "a newline after the statement")
  stmt_at(Ast.Stmt.Return(Ast.Return(id: next_id, value: value, span: Base.span_from(e, pos, stop))), stop, next_id)
end

def parse_loop_control(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  node = Ast.Stmt.Control(Ast.LoopControl(id: ids, kind: e.tokens[pos].lexeme, span: e.tokens[pos].span))
  if e.tokens[pos + 1].kind == "if"
    return parse_statement_guard(e, pos, pos + 1, node, ids + 1)
  elsif unless_at?(e, pos + 1)
    return error(
      unless_help(e, pos + 1, "there is no unless: write a guard with not, #{e.tokens[pos].lexeme} if not c"),
    )
  end

  stop = try expect_statement_end(e, pos + 1, "a newline after the statement")
  stmt_at(node, stop, ids)
end

# A guard, `stmt if cond`, where `stmt` (a return, break or next) starts at `pos` and its `if` is at `at`: an if with
# one branch whose body is `stmt`, marked `guard`. The `if` must be on the line where `stmt` starts, so a value that
# spans lines (a `case`, a block) cannot take a guard. The condition is read as an `if` condition (a call with a block
# needs no parentheses), and it is the last thing on the line: no `elsif`, `else` or second `if`.
def parse_statement_guard(e: Base.Env, pos: Int, at: Int, stmt: Ast.Stmt, ids: Int) -> Result[Base.StmtAt]
  keyword = e.tokens[pos].lexeme
  if e.tokens[at].span.start.line != e.tokens[pos].span.start.line
    return error(
      Base.unexpected_help(
        e,
        at,
        "expected a newline after the statement, found \"if\"",
        "a guard fits on the line of its #{keyword}: write if cond, then #{keyword}, then end",
      ),
    )
  end

  condition = try parse_expression(Base.in_condition(e), at + 1, ids)
  following = e.tokens[condition.pos]
  if following.kind == "elsif" or following.kind == "else" or following.kind == "if"
    return error(
      Base.unexpected_help(
        e,
        condition.pos,
        "expected a newline after the condition, found #{Base.describe(following)}",
        "a guard has one condition and no elsif or else: write if cond, then #{keyword}, then else ... end",
      ),
    )
  end

  if following.kind == "left-brace"
    message = "expected a newline after the condition, found \"{\""
    return error(Base.unexpected_help(e, condition.pos, message, head_brace_help(e, condition.pos, "if cond")))
  end

  stop = try expect_statement_end(e, condition.pos, "a newline after the condition")
  branch = Ast.IfBranch(
    id: condition.ids,
    condition: condition.node,
    body: [stmt],
    span: Base.span_from(e, pos, condition.pos),
  )

  node = Ast.IfStmt(
    id: condition.ids + 1,
    branches: [branch],
    else_body: none,
    guard: true,
    span: Base.span_from(e, pos, stop),
  )

  stmt_at(Ast.Stmt.If(node), stop, condition.ids + 1)
end

def parse_binding(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  cursor = try Base.expect(e, pos, "name", "a name", false)
  type: Optional[Ast.TypeRef] = none
  next_id = ids
  if e.tokens[cursor].kind == "colon"
    if e.tokens[pos].lexeme == "_"
      return error(Base.unexpected_help(e, cursor, "a discard \"_\" has no type to declare", "write _ = value"))
    end

    parsed = try Base.parse_type(e, cursor + 1, next_id)
    type = some(parsed.node)
    cursor = parsed.pos
    next_id = parsed.ids
  end

  assign = try Base.expect(e, cursor, "assign", "\"=\"", false)
  value = try parse_value(e, assign, next_id)
  stop = try expect_statement_end(e, value.pos, "a newline after the statement")
  node = Ast.Stmt.Binding(
    Ast.Binding(
      id: value.ids,
      name: e.tokens[pos].lexeme,
      name_span: e.tokens[pos].span,
      type: type,
      value: value.node,
      span: Base.span_from(e, pos, stop),
    ),
  )

  stmt_at(node, stop, value.ids)
end

# x += v is the binding x = x + v. The name node is numbered first so the ids stay in post-order: it is the left child
# of the binary node.
def parse_compound(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  # A name ending in ? or ! is not a variable, so `foo? += 1` fails here.
  try Base.expect(e, pos, "name", "a name", false)
  operator = e.tokens[pos + 1]
  target = Ast.Expr.Name(Ast.NameRef(id: ids, name: e.tokens[pos].lexeme, span: e.tokens[pos].span))
  value = try parse_value(e, pos + 2, ids + 1)
  stop = try expect_statement_end(e, value.pos, "a newline after the statement")
  span = Base.span_from(e, pos, stop)
  combined = Ast.Expr.Binary(
    Ast.Binary(
      id: value.ids,
      op: COMPOUND_OPERATORS.get(operator.kind, ""),
      op_span: operator.span,
      left: target,
      right: value.node,
      span: span,
    ),
  )

  node = Ast.Stmt.Binding(
    Ast.Binding(
      id: value.ids + 1,
      name: e.tokens[pos].lexeme,
      name_span: e.tokens[pos].span,
      type: none,
      value: combined,
      span: span,
    ),
  )

  stmt_at(node, stop, value.ids + 1)
end

def assignment_message(node: Ast.Expr) -> String
  case node
    Ast.Expr.Index(_) ->
      (
        "the core only assigns to a plain name; lists and maps are immutable, build a new value instead (for a map, " +
        "Map.put(map, key, value))"
      )
    _ -> "the core only assigns to a plain name"
  end
end

# A constant written as the target of an assignment inside a function.
def assignment_help(node: Ast.Expr) -> Diag.Help
  case node
    Ast.Expr.TypeName(found) ->
      return Base.hint("constants are set at the top level and never change") if Base.constant_name?(found.name)

      Diag.Help.NoHelp
    _ -> Diag.Help.NoHelp
  end
end

def keyword_message(name: String) -> String
  return "\"#{name}\" stands alone on its line" if name == "break" or name == "next"

  "\"#{name}\" is not a keyword"
end

def keyword_help(name: String) -> String
  case name
    "match" -> "use case value, then arms pattern -> ..., then end"
    "break" -> "#{name} stands alone on its line, or takes an if modifier: #{name} if cond"
    "next" -> "#{name} stands alone on its line, or takes an if modifier: #{name} if cond"
    "continue" -> "write next to skip to the next iteration"
    _ -> "write x = 5, or x: Int = 5 to give a type"
  end
end

# An expression statement. These stops are copied on purpose: an assignment target that is not a name, elif and elseif
# written as names, and a foreign keyword (let, var, match, ...) or a call without parentheses before the end of the
# line, each with its own message.
def parse_expression_statement(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  value = try parse_expression(e, pos, ids)
  following = e.tokens[value.pos].kind
  if following == "assign" or COMPOUND_OPERATORS.get(following, "") != ""
    return error(
      Base.bail(
        e,
        value.pos,
        "PARSE-INVALID-ASSIGNMENT-TARGET",
        assignment_message(value.node),
        assignment_help(value.node),
      ),
    )
  end

  if name_target?(value.node)
    name = target_name(value.node)
    if name == "elif" or name == "elseif"
      return error(
        Base.unexpected_help(e, pos, "\"#{name}\" is not a keyword", "write elsif: if a ... elsif b ... else ... end"),
      )
    end

    if !statement_end?(e, value.pos)
      if Ast.foreign_keyword?(name)
        return error(Base.unexpected_help(e, pos, keyword_message(name), keyword_help(name)))
      end

      return error(
        Base.unexpected(
          e,
          value.pos,
          "expected a newline after the statement; calls need parentheses, as in #{name}(...)",
        ),
      )
    end
  end

  stop = try expect_statement_end(e, value.pos, "a newline after the statement")
  stmt_at(
    Ast.Stmt.Expression(Ast.ExprStmt(id: value.ids, value: value.node, span: Base.span_from(e, pos, stop))),
    stop,
    value.ids,
  )
end

# return, break and next, bindings and compound assignments are told apart by one token of lookahead; anything else is
# an expression.
def parse_simple_statement(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  token = e.tokens[pos]
  return parse_return(e, pos, ids) if token.kind == "return"

  if token.kind == "name"
    following = Base.kind_at(e, pos + 1)
    if (
      (token.lexeme == "break" or token.lexeme == "next") and
      (
        following == "NL" or
        following == "end" or
        following == "EOF" or
        following == "if" or
        unless_at?(e, pos + 1) or
        body_closer?(e, following)
      )
    )
      return parse_loop_control(e, pos, ids)
    end

    return parse_binding(e, pos, ids) if following == "assign" or following == "colon"

    return parse_compound(e, pos, ids) if COMPOUND_OPERATORS.get(following, "") != ""
  end

  parse_expression_statement(e, pos, ids)
end

def parse_if_branch(e: Base.Env, pos: Int, ids: Int) -> Result[IfBranchAt]
  condition = try parse_expression(Base.in_condition(e), pos + 1, ids)
  following = e.tokens[condition.pos]
  if following.kind == "name" and following.lexeme == "then"
    return error(
      Base.unexpected_help(
        e,
        condition.pos,
        "expected a newline after the condition, found \"then\"",
        "there is no then: end the condition with a newline",
      ),
    )
  end

  if following.kind == "do"
    return error(
      Base.unexpected_help(
        e,
        condition.pos,
        "expected a newline after the condition, found do",
        "an if condition ends with a newline, not do",
      ),
    )
  end

  head = try expect_head_end(e, condition.pos, "a newline after the condition", "#{e.tokens[pos].lexeme} cond")
  body = try parse_block(e, head, condition.ids, 0)
  node = Ast.IfBranch(
    id: body.ids,
    condition: condition.node,
    body: body.nodes,
    span: Base.span_from(e, pos, body.pos),
  )

  ok(IfBranchAt(node: node, pos: body.pos, ids: body.ids + 1))
end

def parse_if(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  branches: List[Ast.IfBranch] = []
  cursor = pos
  next_id = ids
  looping = true
  while looping
    branch = try parse_if_branch(e, cursor, next_id)
    branches = branches.push(branch.node)
    cursor = branch.pos
    next_id = branch.ids
    looping = e.tokens[cursor].kind == "elsif"
  end

  else_body: Optional[List[Ast.Stmt]] = none
  if e.tokens[cursor].kind == "else"
    if e.tokens[cursor + 1].kind == "if"
      return error(
        Base.unexpected_help(
          e,
          cursor + 1,
          "expected a newline after else, found \"if\"",
          "write elsif instead of else if",
        ),
      )
    end

    head = try expect_head_end(e, cursor + 1, "a newline after else", "else")
    body = try parse_block(e, head, next_id, 0)
    else_body = some(body.nodes)
    cursor = body.pos
    next_id = body.ids
  end

  close = try expect_end(e, cursor)
  stop = try expect_statement_end(e, close, "a newline after end")
  stmt_at(
    Ast.Stmt.If(
      Ast.IfStmt(
        id: next_id,
        branches: branches,
        else_body: else_body,
        guard: false,
        span: Base.span_from(e, pos, stop),
      ),
    ),
    stop,
    next_id,
  )
end

def parse_while(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  condition = try parse_expression(Base.with_blocks(e, false), pos + 1, ids)
  cursor = condition.pos
  if e.tokens[cursor].kind == "do"
    cursor += 1
  end

  head = try expect_head_end(e, cursor, "a newline after the condition", "while cond")
  body = try parse_block(e, head, condition.ids, 0)
  close = try expect_end(e, body.pos)
  stop = try expect_statement_end(e, close, "a newline after end")
  stmt_at(
    Ast.Stmt.While(
      Ast.WhileStmt(id: body.ids, condition: condition.node, body: body.nodes, span: Base.span_from(e, pos, stop)),
    ),
    stop,
    body.ids,
  )
end

def parse_for(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  after_name = try Base.expect(e, pos + 1, "name", "a loop variable", false)
  after_in = try Base.expect(e, after_name, "in", "\"in\"", false)
  iterable = try parse_expression(Base.with_blocks(e, false), after_in, ids)
  cursor = iterable.pos
  if e.tokens[cursor].kind == "do"
    cursor += 1
  end

  head = try expect_head_end(e, cursor, "a newline after the loop header", "for x in xs")
  body = try parse_block(e, head, iterable.ids, 0)
  close = try expect_end(e, body.pos)
  stop = try expect_statement_end(e, close, "a newline after end")
  stmt_at(
    Ast.Stmt.For(
      Ast.ForStmt(
        id: body.ids,
        variable: e.tokens[pos + 1].lexeme,
        variable_span: e.tokens[pos + 1].span,
        iterable: iterable.node,
        body: body.nodes,
        span: Base.span_from(e, pos, stop),
      ),
    ),
    stop,
    body.ids,
  )
end

# `comptime for`: the loop, flagged, with its span from `comptime`.
def parse_comptime(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  word = Base.kind_at(e, pos + 1)
  if word != "for" and word != "if"
    message = "expected for or if after comptime"
    help = "comptime goes before a for over the fields of a struct (comptime for field in User.members) or an if on "
    help += "that field (comptime if field.type == Int)"
    return error(Base.bail(e, pos, "PARSE-COMPTIME-FORM", message, Base.hint(help)))
  end

  if word == "if"
    chosen = try parse_if(e, pos + 1, ids)
    case chosen.node
      Ast.Stmt.If(node) ->
        flagged = node.with(compile_time: true, span: Base.span_from(e, pos, chosen.pos))
        return ok(chosen.with(node: Ast.Stmt.If(flagged)))
      _ -> return ok(chosen)
    end
  end

  parsed = try parse_for(e, pos + 1, ids)
  case parsed.node
    Ast.Stmt.For(node) ->
      flagged = node.with(compile_time: true, span: Base.span_from(e, pos, parsed.pos))
      ok(parsed.with(node: Ast.Stmt.For(flagged)))
    _ -> ok(parsed)
  end
end

def unclosed_case(e: Base.Env, pos: Int) -> String
  Base.bail(e, pos, "PARSE-UNCLOSED-BLOCK", "unclosed case block, expected end", Diag.Help.NoHelp)
end

# The body of an arm ends at the next arm or at end: arms have no closing token, so case_arm_start? looks ahead for a
# pattern and ->.
def parse_case_body(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtsAt]
  inner = Base.with_depth(e, 0)
  nodes: List[Ast.Stmt] = []
  cursor = pos
  next_id = ids
  looping = true
  while looping
    cursor = Base.skip_newlines(e, cursor)
    if e.tokens[cursor].kind == "end" or Base.case_arm_start?(e, cursor)
      looping = false
    elsif e.tokens[cursor].kind == "EOF"
      return error(unclosed_case(e, cursor))
    else
      parsed = try parse_statement(inner, cursor, next_id)
      nodes = nodes.push(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
    end
  end

  ok(Base.StmtsAt(nodes: nodes, pos: cursor, ids: next_id))
end

def parse_arm_body(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtsAt]
  return parse_case_body(e, pos + 1, ids) if e.tokens[pos].kind == "NL"

  first = try parse_simple_statement(Base.with_depth(e, 0), pos, ids)
  rest = try parse_case_body(e, first.pos, first.ids)
  ok(Base.StmtsAt(nodes: List.concat([first.node], rest.nodes), pos: rest.pos, ids: rest.ids))
end

# The pattern of an arm: one pattern, or several separated by commas as an or-pattern, whose id comes after theirs.
def parse_arm_pattern(e: Base.Env, pos: Int, ids: Int) -> Result[Base.PatternAt]
  first = try Base.parse_pattern(e, pos, ids)
  return ok(first) if e.tokens[first.pos].kind != "comma"

  patterns = [first.node]
  cursor = first.pos
  next_id = first.ids
  while e.tokens[cursor].kind == "comma"
    if e.tokens[cursor + 1].kind == "NL"
      help = "the patterns of an arm stay on its line, as its guard does: join the lines, or write one arm each"
      return error(Base.unexpected_help(e, cursor + 1, "expected a pattern after \",\"", help))
    end

    parsed = try Base.parse_pattern(e, cursor + 1, next_id)
    patterns = patterns.push(parsed.node)
    cursor = parsed.pos
    next_id = parsed.ids
  end

  node = Ast.Pattern.Or(Ast.OrPattern(id: next_id, patterns: patterns, span: Base.span_from(e, pos, cursor)))
  ok(Base.PatternAt(node: node, pos: cursor, ids: next_id + 1))
end

# The optional `if condition` between a pattern and ->. Its ids come after the pattern and before the body.
def parse_guard(e: Base.Env, pos: Int, ids: Int) -> Result[GuardAt]
  return ok(GuardAt(node: none, pos: pos, ids: ids)) if e.tokens[pos].kind != "if"

  condition = try parse_expression(Base.in_condition(e), pos + 1, ids)
  ok(GuardAt(node: some(condition.node), pos: condition.pos, ids: condition.ids))
end

def parse_case_node(e: Base.Env, pos: Int, ids: Int) -> Result[CaseAt]
  value = try parse_expression(Base.with_blocks(e, false), pos + 1, ids)
  cursor = value.pos
  if e.tokens[cursor].kind == "do"
    cursor += 1
  end

  cursor = try expect_head_end(e, cursor, "a newline after the case value", "case value")
  arms: List[Ast.CaseArm] = []
  next_id = value.ids
  looping = true
  while looping
    cursor = Base.skip_newlines(e, cursor)
    kind = e.tokens[cursor].kind
    if kind == "end"
      return error(Base.unexpected(e, cursor, "case requires at least one arm")) if arms.size == 0

      looping = false
    elsif kind == "EOF"
      return error(unclosed_case(e, cursor))
    else
      arm_start = cursor
      pattern = try parse_arm_pattern(e, cursor, next_id)
      guard = try parse_guard(e, pattern.pos, pattern.ids)
      arrow = try Base.expect(e, guard.pos, "arrow", "->", false)
      body = try parse_arm_body(e, arrow, guard.ids)
      arms = arms.push(
        Ast.CaseArm(
          id: body.ids,
          pattern: pattern.node,
          guard: guard.node,
          body: body.nodes,
          span: Base.span_from(e, arm_start, body.pos),
        ),
      )

      cursor = body.pos
      next_id = body.ids + 1
    end
  end

  close = try expect_end(e, cursor)
  node = Ast.CaseStmt(id: next_id, value: value.node, arms: arms, span: Base.span_from(e, pos, close))
  ok(CaseAt(node: node, pos: close, ids: next_id + 1))
end

def parse_case(e: Base.Env, pos: Int, ids: Int) -> Result[Base.StmtAt]
  parsed = try parse_case_node(e, pos, ids)
  stop = try expect_statement_end(e, parsed.pos, "a newline after end")
  ok(
    Base.StmtAt(node: Ast.Stmt.Case(parsed.node.with(span: Base.span_from(e, pos, stop))), pos: stop, ids: parsed.ids),
  )
end

# The value of an assignment or a return: a case, which gives a value here, or an expression. A case is not an
# expression anywhere else, so parse_expression still refuses the word.
def parse_value(e: Base.Env, pos: Int, ids: Int) -> Result[Base.ExprAt]
  return parse_expression(e, pos, ids) if e.tokens[pos].kind != "case"

  parsed = try parse_case_node(e, pos, ids)
  ok(Base.ExprAt(node: Ast.Expr.Case(parsed.node), pos: parsed.pos, ids: parsed.ids))
end

# The parameters of a def up to ")". extern is true in an extern block, where `out NAME: type` marks an out parameter
# and `...` the start of the variadic part; elsewhere those are PARSE-EXTERN-OUT at the word out and
# PARSE-EXTERN-VARIADIC at the `...`.
def parse_parameters(e: Base.Env, pos: Int, ids: Int, extern: Bool) -> Result[ParamsAt]
  nodes: List[Ast.Param] = []
  outs: List[Bool] = []
  fixed = -1
  mark = -1
  if e.tokens[pos].kind == "right-paren"
    return ok(ParamsAt(nodes: nodes, outs: outs, fixed: fixed, mark: mark, pos: pos, ids: ids))
  end

  cursor = pos
  next_id = ids
  looping = true
  while looping
    if e.tokens[cursor].kind == "dot-dot-dot"
      fixed = try variadic_marker(e, cursor, nodes.size, fixed, extern)
      mark = cursor
      cursor += 1
    else
      start = cursor
      out = out_start?(e, cursor)
      if out and !extern
        return error(
          Base.bail(
            e,
            cursor,
            "PARSE-EXTERN-OUT",
            "only a function of an extern block has out parameters",
            Base.hint("return the values in a struct"),
          ),
        )
      end

      if out
        cursor += 1
      end

      outs = outs.push(out)
      after_name = try Base.expect(e, cursor, "name", "a parameter name", false)
      colon = try Base.expect(e, after_name, "colon", "\":\"", false)
      type = try Base.parse_type(e, colon, next_id)
      default: Optional[Ast.Expr] = none
      after_type = type.pos
      param_id = type.ids
      # Any expression is read after "=", so that the checker can say why a default is not a constant. The id of the
      # parameter follows the ids of its default (post-order).
      if e.tokens[after_type].kind == "assign"
        value = try parse_expression(e, after_type + 1, type.ids)
        default = some(value.node)
        after_type = value.pos
        param_id = value.ids
      end

      nodes = nodes.push(
        Ast.Param(
          id: param_id,
          name: e.tokens[cursor].lexeme,
          name_span: e.tokens[cursor].span,
          type: type.node,
          default: default,
          span: Base.span_from(e, start, after_type),
        ),
      )

      cursor = after_type
      next_id = param_id + 1
    end

    if e.tokens[cursor].kind == "comma"
      cursor += 1
      if e.tokens[cursor].kind == "right-paren"
        looping = false
      end
    else
      looping = false
    end
  end

  ok(ParamsAt(nodes: nodes, outs: outs, fixed: fixed, mark: mark, pos: cursor, ids: next_id))
end

# The `...` at `at`, after `count` parameters, gives the number of fixed parameters: PARSE-EXTERN-VARIADIC outside an
# extern block or for a second `...` (fixed is not -1), and PARSE-EXTERN-VARIADIC-FIXED before any parameter, as C
# needs one to find the others.
def variadic_marker(e: Base.Env, at: Int, count: Int, fixed: Int, extern: Bool) -> Result[Int]
  if !extern
    return error(
      Base.bail(
        e,
        at,
        "PARSE-EXTERN-VARIADIC",
        "only a function of an extern block has a variadic part",
        Base.hint("take the values as a List"),
      ),
    )
  end

  if fixed >= 0
    return error(
      Base.bail(
        e,
        at,
        "PARSE-EXTERN-VARIADIC",
        "an extern function has one ... at most",
        Base.hint("declare the variadic arguments after one ..., or declare the function again in another shape"),
      ),
    )
  end

  if count == 0
    return error(
      Base.bail(
        e,
        at,
        "PARSE-EXTERN-VARIADIC-FIXED",
        "a variadic function takes at least one parameter before ...",
        Base.hint("declare the fixed parameters of the C function first, as its header does"),
      ),
    )
  end

  ok(count)
end

# `out` is a plain name: before a parameter name it marks an out parameter.
def out_start?(e: Base.Env, at: Int) -> Bool
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "out" and Base.kind_at(e, at + 1) == "name"
end

def decl_at(node: Ast.Decl, pos: Int, ids: Int) -> Result[DeclAt] = ok(DeclAt(node: node, pos: pos, ids: ids + 1))

def parse_function_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "name", "a function name", true)
  type_parameters = try parse_type_parameters(e, after_name)
  after_open = try Base.expect(e, type_parameters.pos, "left-paren", "\"(\"", false)
  params = try parse_parameters(e, after_open, ids, false)
  after_params = try Base.expect(e, params.pos, "right-paren", "\")\"", false)
  if e.tokens[after_params].kind == "left-brace"
    return error(
      Base.unexpected_help(
        e,
        after_params,
        "expected \"->\", found #{Base.describe(e.tokens[after_params])}",
        brace_help("def name() -> Type"),
      ),
    )
  end

  if e.tokens[after_params].kind == "assign"
    return error(
      Base.unexpected_help(
        e,
        after_params,
        "expected \"->\", found \"=\"",
        "a one-line def has a return type too: def name() -> Type = value",
      ),
    )
  end

  after_arrow = try Base.expect(e, after_params, "arrow", "\"->\"", false)
  result = try Base.parse_type(e, after_arrow, params.ids)
  if e.tokens[result.pos].kind == "assign"
    shape = FunctionShape(type_parameters: type_parameters, params: params, result: result)
    return parse_one_line_def(e, pos, shape, doc)
  end

  head = try expect_head_end(e, result.pos, "a newline after the function signature", "def name() -> Type")
  body = try parse_block(e, head, result.ids, 0)
  close = try expect_end(e, body.pos)
  stop = try expect_statement_end(e, close, "a newline after end")
  statements = body.nodes
  if result.node.name != "Void" or result.node.args.size != 0
    statements = tail_returns(statements)
  end

  node = Ast.Decl.Function(
    Ast.FunctionDecl(
      id: body.ids,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      type_parameters: type_parameters.names,
      type_parameter_spans: type_parameters.spans,
      params: params.nodes,
      result: result.node,
      body: statements,
      doc: doc,
      native: none,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, body.ids)
end

# The body of a def whose result is not written `Void`, with its last expression made the value: an expression
# statement at the end becomes a `return` marked implicit, which checks and lowers as the `return` written out. The
# rule goes into the branches of a last `if` that has an `else` and into the arms of a last `case`, at any depth. An
# `if` without `else` gives no value on one path, and a `try` gives the ok value and not the Result the def returns,
# so both stay statements: the def then fails with CHECK-MISSING-RETURN as when nothing gives the value. The test of
# `Void` reads the written name, so a def whose result is an alias of Void is not one (the checker ignores the value
# there).
def tail_returns(statements: List[Ast.Stmt]) -> List[Ast.Stmt]
  return statements if statements.size == 0

  last = statements.size - 1
  statements.set(last, tail_return(statements[last]))
end

def tail_return(statement: Ast.Stmt) -> Ast.Stmt
  case statement
    Ast.Stmt.Expression(node) ->
      case node.value
        Ast.Expr.Try(_) -> statement
        _ ->
          span = Ast.expr_span(node.value)
          Ast.Stmt.Return(Ast.Return(id: node.id, value: some(node.value), span: span, implicit: true))
      end

    Ast.Stmt.If(node) ->
      case node.else_body
        some(body) ->
          branches = node.branches.map do |branch: Ast.IfBranch| branch.with(body: tail_returns(branch.body)) end
          Ast.Stmt.If(node.with(branches: branches, else_body: some(tail_returns(body))))
        none -> statement
      end

    Ast.Stmt.Case(node) ->
      arms = node.arms.map do |arm: Ast.CaseArm| arm.with(body: tail_returns(arm.body)) end
      Ast.Stmt.Case(node.with(arms: arms))
    _ -> statement
  end
end

# def name(params) -> Type = value NL: a function whose body is the value, an implicit `return` (tail_returns), marked
# `expression` so that the formatter keeps the form. The value starts on the line of `=` and may go on as any
# expression does. A Void function has no value to return, and a `case` or an `if` is a statement: both are written
# in a def with a body. The signature ends at the `=`.
def parse_one_line_def(e: Base.Env, pos: Int, shape: FunctionShape, doc: Optional[String]) -> Result[DeclAt]
  result = shape.result.node
  assign = shape.result.pos
  if result.name == "Void" and result.args.size == 0
    message = "a Void function returns no value to write after ="
    return error(Base.unexpected_help(e, assign, message, ONE_LINE_DEF_HELP))
  end

  at = assign + 1
  kind = e.tokens[at].kind
  if kind == "NL" or kind == "EOF"
    return error(
      Base.unexpected_help(
        e,
        at,
        "expected the value of the function after =, found #{Base.describe(e.tokens[at])}",
        "the value starts on the line of =: def name() -> Type = value",
      ),
    )
  end

  if kind == "case" or kind == "if"
    message = "a one-line def has one expression, found #{Base.describe(e.tokens[at])}"
    return error(Base.unexpected_help(e, at, message, ONE_LINE_DEF_HELP))
  end

  value = try parse_expression(e, at, shape.result.ids)
  stop = try expect_statement_end(e, value.pos, "a newline after the value of the function")
  span = Ast.expr_span(value.node)
  body = [Ast.Stmt.Return(Ast.Return(id: value.ids, value: some(value.node), span: span, implicit: true))]
  node = Ast.Decl.Function(
    Ast.FunctionDecl(
      id: value.ids + 1,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      type_parameters: shape.type_parameters.names,
      type_parameter_spans: shape.type_parameters.spans,
      params: shape.params.nodes,
      result: result,
      body: body,
      doc: doc,
      native: none,
      span: Base.span_from(e, pos, stop),
      expression: true,
    ),
  )

  decl_at(node, stop, value.ids + 1)
end

# extern "library" NL, then [##doc] members, then end. A member is [compute] def, a function with no body
# (Ast.Native), so the later stages see ordinary functions, resource Name, free: c_name, or struct Name ... end, a C
# struct passed by value. A resource or a struct names a type that the members below it may use; no def of the block
# may be the free function of a resource, which the VM alone calls. `extern module "NAME"` declares functions of a
# native module instead (parse_module_member), a main def among them. module is a plain name: it is a word only between
# extern and the string.
def parse_extern_block(e: Base.Env, pos: Int, ids: Int) -> Result[DeclsAt]
  module = module_word?(e, pos + 1)
  library = pos + 1
  if module
    library = pos + 2
  end

  if Base.kind_at(e, library) == "string" and Base.heredoc?(e.tokens[library])
    return error(
      Base.unexpected_help(
        e,
        library,
        "a library name is not a heredoc",
        "write the library as a \"...\" string literal",
      ),
    )
  end

  if Base.kind_at(e, library) == "interp-start"
    return error(
      Base.bail_span(
        "PARSE-EXTERN-LIBRARY",
        "a library name is not an interpolated string",
        Base.span_from(e, library, interpolation_end(e, library) + 1),
        Base.hint(EXTERN_LIBRARY_HELP),
      ),
    )
  end

  after_library = try Base.expect(e, library, "string", "a library name", false)
  name = Base.token_text(e.tokens[library])
  if !library_name?(name)
    return error(
      Base.bail(
        e,
        library,
        "PARSE-EXTERN-LIBRARY",
        "\"#{name}\" is not a library name or an absolute path",
        Base.hint(EXTERN_LIBRARY_HELP),
      ),
    )
  end

  cursor = try Base.expect(e, after_library, "NL", "a newline after the library name", false)
  block = ExternBlock(
    library: name,
    resources: {},
    structs: {},
    callbacks: Set.new([]),
    symbols: Set.new([]),
    with_types: !module and declares_types?(e, cursor),
    module: module,
  )

  nodes: List[Ast.Decl] = []
  next_id = ids
  looping = true
  while looping
    cursor = Base.skip_newlines(e, cursor)
    if e.tokens[cursor].kind == "end"
      looping = false
    else
      taken = try documented(e, cursor, "extern")
      try no_export(e, taken.pos)
      taken_member = try extern_member(e, taken.pos, next_id, taken.doc, block)
      member = taken_member.decl
      block = taken_member.block
      nodes = nodes.push(member.node)
      # The record comes after its function, so a lookup by the name's position finds the function first.
      nodes = nodes.concat(taken_member.records)
      member_ids = member.ids
      cursor = member.pos
      next_id = member_ids
    end
  end

  stop = try expect_statement_end(e, cursor + 1, "a newline after end")
  ok(DeclsAt(nodes: nodes, pos: stop, ids: next_id))
end

# Whether a member of the extern block that starts at pos is a resource, a callback or a struct. Only a struct has an
# `end` of its own, so the first `end` closes the block or comes after a struct.
def declares_types?(e: Base.Env, pos: Int) -> Bool
  at = pos
  while at < e.size and e.tokens[at].kind != "end"
    return true if resource_start?(e, at) or callback_start?(e, at) or e.tokens[at].kind == "struct"

    at += 1
  end

  false
end

# One member of an extern block at pos (after its doc), and the block with it.
def extern_member(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], block: ExternBlock) -> Result[MemberAt]
  if block.module
    member = try parse_module_member(e, pos, ids, doc, block)
    return ok(MemberAt(decl: member, block: block, records: []))
  end

  parse_extern_member(e, pos, ids, doc, block)
end

# One member of an extern block that is not a module block at pos (after its doc), and the block with it.
def parse_extern_member(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], block: ExternBlock) -> Result[MemberAt]
  if resource_start?(e, pos)
    member = try parse_resource(e, pos, ids, doc, block)
    named = block.resources.put(e.tokens[pos + 1].lexeme, kept_free(member.node))
    return ok(MemberAt(decl: member, block: block.with(resources: named), records: []))
  end

  if callback_start?(e, pos)
    member = try parse_callback(e, pos, ids, doc)
    named = block.callbacks.add(e.tokens[pos + 1].lexeme)
    return ok(MemberAt(decl: member, block: block.with(callbacks: named), records: []))
  end

  if e.tokens[pos].kind == "struct"
    made = try parse_extern_struct(e, pos, ids, doc, block)
    laid_out = block.structs.put(e.tokens[pos + 1].lexeme, made.layout)
    return ok(MemberAt(decl: made.decl, block: block.with(structs: laid_out), records: []))
  end

  at = pos
  if compute_start?(e, at)
    at += 1
  end

  if e.tokens[at].kind != "def"
    return error(main_def_failure(e, at)) if main_start?(e, at)

    return error(Base.found(e, at, "def, compute def, resource, callback, struct or end in an extern block"))
  end

  member = try parse_extern_function(e, pos, at, ids, doc, block)
  symbols = block.symbols
  if member.symbol != ""
    symbols = symbols.add(member.symbol)
  end

  ok(MemberAt(decl: member.decl, block: block.with(symbols: symbols), records: member.records))
end

# The free word that the block keeps for a resource, which Native.free and NativeResource.free carry to the lowering:
# the C name or C.Function, with & in front for free_ref:.
def kept_free(decl: Ast.Decl) -> String
  case decl
    Ast.Decl.Resource(node) ->
      # The VM (vm/ffi.c) reads the & and passes the address of the pointer.
      return "&#{node.free}" if node.by_ref

      node.free
    _ -> ""
  end
end

# `resource` is a plain name: inside an extern block, before a type name, it declares a resource.
def resource_start?(e: Base.Env, at: Int) -> Bool
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "resource" and Base.kind_at(e, at + 1) == "type-name"
end

# resource Name, free: c_name NL in an extern block, or free: C.Function, when each value has its own free function,
# which the call that makes it takes, or free_ref: c_name, a function that takes the address of the pointer
# (void f(T **)). pos is the word resource. The C name may start with a capital letter (PQfinish, SSL_free): only a
# dotted type after the colon (C.Function) is read as a type, so a bare name is always a C name, whatever types the
# program declares. A resource has one free function: a second free word after it is PARSE-EXTERN-FREE.
def parse_resource(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], block: ExternBlock) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "type-name", "a resource name", false)
  after_comma = try Base.expect(e, after_name, "comma", "\",\"", false)
  by_ref = free_word?(e, after_comma) and e.tokens[after_comma].lexeme == FREE_REF
  after_word = after_comma + 1
  if !by_ref
    after_word = try expect_word(
      e,
      after_comma,
      "free",
      "write resource Name, free: c_function, or free_ref: c_function when it takes the address of the pointer",
    )
  end

  after_colon = try Base.expect(e, after_word, "colon", "\":\"", false)
  if Base.kind_at(e, after_colon) == "type-name" and Base.kind_at(e, after_colon + 1) == "dot"
    if by_ref
      type = try Base.parse_type(e, after_colon, ids)
      return error(
        Base.bail_span(
          "PARSE-EXTERN-FUNCTION",
          "the free function of free_ref: is a C name, not #{type.node.name}",
          type.node.span,
          Base.hint("write free_ref: c_function, a function that takes the address of the pointer"),
        ),
      )
    end

    return parse_resource_by_pointer(e, pos, ids, doc, after_colon)
  end

  after_free = try expect_c_name(e, after_colon, "the C name of the free function or C.Function")
  free = e.tokens[after_colon].lexeme
  return error(c_name_failure(e, after_colon, free)) if free.end_with?("?") or free.end_with?("!")

  return error(free_failure(e, after_colon, free)) if block.symbols.include?(free)

  try one_free_word(e, after_free)
  stop = try expect_statement_end(e, after_free, "a newline after the resource")
  node = Ast.Decl.Resource(
    Ast.ResourceDecl(
      id: ids,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      free: free,
      by_ref: by_ref,
      callback: none,
      module: "",
      doc: doc,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, ids)
end

# PARSE-EXTERN-FREE at a second free word after the free function of a resource (at is the token after it): a resource
# has one free function.
def one_free_word(e: Base.Env, at: Int) -> Result[Void]
  if Base.kind_at(e, at) == "comma" and free_word?(e, at + 1)
    return error(
      Base.bail(
        e,
        at + 1,
        "PARSE-EXTERN-FREE",
        "a resource has one free function: free: or free_ref:, not both",
        Base.hint("write free: c_function for void f(T *), or free_ref: c_function for void f(T **)"),
      ),
    )
  end

  ok()
end

# Whether the token at pos is free or free_ref, a word that names the free function of a resource.
def free_word?(e: Base.Env, pos: Int) -> Bool
  Base.kind_at(e, pos) == "name" and (e.tokens[pos].lexeme == "free" or e.tokens[pos].lexeme == FREE_REF)
end

# The position after a C name at pos: a name (with a ? or ! left for the caller to reject) or a type-name, which is
# only a name that starts with a capital letter.
def expect_c_name(e: Base.Env, pos: Int, description: String) -> Result[Int]
  return ok(pos + 1) if Base.kind_at(e, pos) == "type-name"

  Base.expect(e, pos, "name", description, true)
end

# The rest of resource Name, free: C.Function from at, the dotted type after the colon: any type but C.Function is
# PARSE-EXTERN-FUNCTION at it.
def parse_resource_by_pointer(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], at: Int) -> Result[DeclAt]
  type = try Base.parse_type(e, at, ids)
  if type.node.name != FUNCTION_TYPE or type.node.args.size > 0
    return error(
      Base.bail_span(
        "PARSE-EXTERN-FUNCTION",
        "the free function of a resource is a C name or C.Function, not #{type.node.name}",
        type.node.span,
        Base.hint("write free: c_function, or free: C.Function when the call that makes the resource takes it"),
      ),
    )
  end

  try one_free_word(e, type.pos)
  stop = try expect_statement_end(e, type.pos, "a newline after the resource")
  node = Ast.Decl.Resource(
    Ast.ResourceDecl(
      id: ids,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      free: FUNCTION_TYPE,
      by_ref: false,
      callback: none,
      module: "",
      doc: doc,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, ids)
end

# `callback` is a plain name: inside an extern block, before a type name, it declares a callback.
def callback_start?(e: Base.Env, at: Int) -> Bool
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "callback" and Base.kind_at(e, at + 1) == "type-name"
end

# callback Name(params) -> result NL in an extern block at pos (the word callback): the type of a C function pointer
# that C calls, Ruby ffi's `callback`. Native.callback(Name, &function) makes one, a resource, and a def of the block
# takes it as a parameter of that type. The parameters and the result are C types of CALLBACK_PARAM_CODES and
# CALLBACK_RESULT_CODES (else PARSE-EXTERN-TYPE), with no default (PARSE-EXTERN-DEFAULT), no out parameter
# (PARSE-EXTERN-OUT), no `...` (PARSE-EXTERN-VARIADIC: libffi cannot make a variadic closure) and at most
# EXTERN_MAX_PARAMS of them (PARSE-EXTERN-ARITY). The tree keeps the Agentica types, which the function must take.
def parse_callback(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "type-name", "a callback name", false)
  after_open = try Base.expect(e, after_name, "left-paren", "\"(\"", false)
  params = try parse_parameters(e, after_open, ids, true)
  after_params = try Base.expect(e, params.pos, "right-paren", "\")\"", false)
  after_arrow = try Base.expect(e, after_params, "arrow", "\"->\"", false)
  result = try Base.parse_type(e, after_arrow, params.ids)
  stop = try expect_statement_end(e, result.pos, "a newline after the callback")
  if params.fixed >= 0
    return error(
      Base.bail(
        e,
        params.mark,
        "PARSE-EXTERN-VARIADIC",
        "a callback has no variadic part",
        Base.hint("declare the arguments that C passes, each with its C type"),
      ),
    )
  end

  if params.nodes.size > EXTERN_MAX_PARAMS
    return error(
      Base.bail_span(
        "PARSE-EXTERN-ARITY",
        "a callback takes at most #{EXTERN_MAX_PARAMS} parameters",
        params.nodes[EXTERN_MAX_PARAMS].span,
        Base.hint("C passes at most #{EXTERN_MAX_PARAMS} arguments to a callback"),
      ),
    )
  end

  returned = try callback_type(result.node, true)
  codes = [returned.code]
  typed: List[Ast.Param] = []
  index = 0
  for param in params.nodes
    if params.outs[index]
      return error(
        Base.bail_span(
          "PARSE-EXTERN-OUT",
          "a callback has no out parameters",
          param.span,
          Base.hint("take a pointer that C passes as a C.Pointer and write through it with Native.put_*"),
        ),
      )
    end

    if param.default.some?
      return error(
        Base.bail_span(
          "PARSE-EXTERN-DEFAULT",
          "the callback parameter \"#{param.name}\" has a default value",
          param.span,
          Base.hint("C passes every argument: write the parameter without = value"),
        ),
      )
    end

    taken = try callback_type(param.type, false)
    codes = codes.push(taken.code)
    typed = typed.push(param.with(type: taken.type))
    index += 1
  end

  node = Ast.Decl.Resource(
    Ast.ResourceDecl(
      id: result.ids,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      free: "",
      by_ref: false,
      callback: some(Ast.Callback(params: typed, result: returned.type, codes: codes.join(""))),
      module: "",
      doc: doc,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, result.ids)
end

# The code and the Agentica type of a C type of a callback, or PARSE-EXTERN-TYPE at it (CALLBACK_PARAM_CODES and
# CALLBACK_RESULT_CODES).
def callback_type(ref: Ast.TypeRef, result: Bool) -> Result[ExternType]
  code = ""
  if ref.args.size == 0
    code = EXTERN_CODES.get(ref.name, "")
    if result and ref.name == "Void"
      code = "v"
    end
  end

  allowed = CALLBACK_PARAM_CODES
  if result
    allowed = CALLBACK_RESULT_CODES
  end

  if !allowed.include?(code)
    help = CALLBACK_TYPES_HELP
    if TYPE_NAME_HELP.has_key?(ref.name) and ref.args.size == 0
      help = TYPE_NAME_HELP[ref.name]
    end

    return error(
      Base.bail_span("PARSE-EXTERN-TYPE", "#{ref.name} is not a C type of a callback", ref.span, Base.hint(help)),
    )
  end

  ok(ExternType(code: code, type: ref.with(name: EXTERN_TYPES[code]), ids: 0))
end

# struct Name NL fields end NL in an extern block at pos: a C struct that extern functions take and return by value,
# an ordinary struct (a record) for the rest of the language. Each field has a C type of STRUCT_FIELD_CODES, or is a
# struct declared above in the block, and the program sees its Agentica type. The layout code lists the codes of the
# fields in their order, which is the order of the record and of the C struct.
def parse_extern_struct(
  e: Base.Env,
  pos: Int,
  ids: Int,
  doc: Optional[String],
  block: ExternBlock,
) -> Result[ExternStructAt]
  parsed = try parse_struct(e, pos, ids, doc, false)
  node = parsed.node
  codes: List[String] = []
  fields: List[Ast.FieldDecl] = []
  for field in node.fields
    code = struct_field_code(field.type, block)
    if code == ""
      help = STRUCT_FIELD_HELP
      if field.type.args.size == 0
        help = TYPE_NAME_HELP.get(field.type.name, help)
      end

      return error(
        Base.bail_span(
          "PARSE-EXTERN-TYPE",
          "#{field.type.name} is not a field type of a C struct",
          field.type.span,
          Base.hint(help),
        ),
      )
    end

    codes = codes.push(code)
    if code.size == 1
      fields = fields.push(field.with(type: field.type.with(name: EXTERN_TYPES[code])))
    else
      fields = fields.push(field)
    end
  end

  layout = "{#{codes.join("")}}"
  try struct_size(node, layout)
  decl = try decl_at(Ast.Decl.Struct(node.with(fields: fields, layout: layout)), parsed.pos, parsed.ids)
  ok(ExternStructAt(decl: decl, layout: layout))
end

# The code of a field of a C struct: of its C type, or the layout code of a struct of the block; "" for any other type.
def struct_field_code(type: Ast.TypeRef, block: ExternBlock) -> String
  return "" if type.args.size > 0

  STRUCT_FIELD_CODES.get(type.name, block.structs.get(type.name, ""))
end

# PARSE-EXTERN-TYPE at the name of a C struct without fields (C has none), and PARSE-EXTERN-ARITY at the name of one
# with more fields than the VM takes, nested ones counted, or nested deeper.
def struct_size(node: Ast.StructDecl, layout: String) -> Result[Void]
  if node.fields.size == 0
    return error(
      Base.bail_span(
        "PARSE-EXTERN-TYPE",
        "the C struct #{node.name} has no fields",
        node.name_span,
        Base.hint("declare the fields of the C struct, in the order of its header"),
      ),
    )
  end

  depth = 0
  deepest = 0
  leaves = 0
  for char in layout.split("")
    if char == "{"
      depth += 1
      if depth > deepest
        deepest = depth
      end
    elsif char == "}"
      depth -= 1
    else
      leaves += 1
    end
  end

  if leaves > STRUCT_MAX_FIELDS or deepest > STRUCT_MAX_DEPTH
    return error(
      Base.bail_span(
        "PARSE-EXTERN-ARITY",
        "a C struct has at most #{STRUCT_MAX_FIELDS} fields and #{STRUCT_MAX_DEPTH} levels, nested structs counted",
        node.name_span,
        Base.hint("split the struct, or keep a part of it as a C.Pointer to memory read with Native.get_*"),
      ),
    )
  end

  ok()
end

def c_name_failure(e: Base.Env, at: Int, name: String) -> String
  Base.bail(
    e,
    at,
    "PARSE-EXTERN-NAME",
    "\"#{name}\" is not a C function name",
    Base.hint("an extern function is named as in C: letters, digits and _, without ? or !"),
  )
end

# PARSE-EXTERN-FREE at the name: a def of the free function would let the program free the pointer that the VM frees
# again on close or at the end of the owning task.
def free_failure(e: Base.Env, at: Int, name: String) -> String
  Base.bail(
    e,
    at,
    "PARSE-EXTERN-FREE",
    "\"#{name}\" is the free function of a resource of this block, so it cannot also be declared with def",
    Base.hint("close the resource with Native.close(resource), which calls #{name} once"),
  )
end

# [compute] def name(params) -> Type [= "symbol"] NL in an extern block: a C name, C types, no defaults, and `...`
# before the variadic part of a variadic C function. The C name is the def's unless the string gives it. start is the
# first token (compute or def) and pos the def. A function with out parameters takes only the others, and returns its
# record, made here (Ast.StructDecl.record_of): the C result as `result` (none for Void), then each out value, named
# after it. A first parameter of type C.Function makes it a call through a function pointer: the def calls that
# address, has no C name (ExternAt.symbol is ""), and takes no = "symbol". A sole C.Function parameter of a def that
# returns a resource of a free: C.Function kind is that resource's free function instead (callee?).
def parse_extern_function(
  e: Base.Env,
  start: Int,
  pos: Int,
  ids: Int,
  doc: Optional[String],
  block: ExternBlock,
) -> Result[ExternAt]
  after_name = try Base.expect(e, pos + 1, "name", "a function name", true)
  name = e.tokens[pos + 1].lexeme
  return error(c_name_failure(e, pos + 1, name)) if name.end_with?("?") or name.end_with?("!")

  after_open = try Base.expect(e, after_name, "left-paren", "\"(\"", false)
  params = try parse_parameters(e, after_open, ids, true)
  after_params = try Base.expect(e, params.pos, "right-paren", "\")\"", false)
  after_arrow = try Base.expect(e, after_params, "arrow", "\"->\"", false)
  result = try Base.parse_type(e, after_arrow, params.ids)
  symbol_at = pos + 1
  after_signature = result.pos
  if e.tokens[after_signature].kind == "assign"
    symbol_at = after_signature + 1
    after_signature = try symbol_string(e, symbol_at)
  end

  symbol = Base.token_text(e.tokens[symbol_at])
  callee = callee?(params, result.node, block)
  if callee and symbol_at != pos + 1
    return error(
      Base.bail_span(
        "PARSE-EXTERN-FUNCTION",
        "a call through a C.Function has no C name",
        Base.span_from(e, symbol_at, after_signature),
        Base.hint("the def calls the address of its first parameter: write it without = \"symbol\""),
      ),
    )
  end

  if !callee and block.resources.values.any? do |free: String| free == symbol or free == "&#{symbol}" end
    return error(free_failure(e, symbol_at, symbol))
  end

  stop = try expect_statement_end(e, after_signature, "a newline after the extern function")
  next_id = result.ids
  codes: List[String] = []
  returned = try extern_type(result.node, true, block, next_id)
  next_id = returned.ids
  codes = codes.push(returned.code)
  if params.nodes.size > EXTERN_MAX_PARAMS
    return error(
      Base.bail_span(
        "PARSE-EXTERN-ARITY",
        "an extern function takes at most #{EXTERN_MAX_PARAMS} parameters",
        params.nodes[EXTERN_MAX_PARAMS].span,
        Base.hint("pass the values in fewer parameters"),
      ),
    )
  end

  typed: List[Ast.Param] = []
  fields: List[Ast.FieldDecl] = []
  outs: List[Ast.NativeResource] = []
  # The types of the resources of a free: C.Function kind that the call makes, and the free C.Function parameter.
  by_pointer: List[Ast.TypeRef] = []
  if returned.code == "r" and block.resources[result.node.name] == FUNCTION_TYPE
    by_pointer = by_pointer.push(result.node)
  end

  free_params: List[Ast.Param] = []
  # The C.Function parameters before the ... of a variadic def, which C does not get.
  not_c = 0
  index = 0
  for param in params.nodes
    case param.default
      some(_) ->
        return error(
          Base.bail_span(
            "PARSE-EXTERN-DEFAULT",
            "the extern parameter \"#{param.name}\" has a default value",
            param.span,
            Base.hint("C has no default values: write the parameter without = value"),
          ),
        )
      none -> codes = codes
    end

    taken = try extern_type(param.type, false, block, next_id)
    next_id = taken.ids
    if index == params.fixed
      codes = codes.push(VARIADIC_MARK)
    end

    if params.fixed >= 0 and index >= params.fixed
      try variadic_type(param, taken, params.outs[index])
    end

    # An in and an out parameter of one name would be a parameter of the function and a field of its record; two of
    # the same side are the checker's CHECK-REDEFINED-NAME.
    if other_side?(params, index)
      return error(
        Base.bail_span(
          "PARSE-EXTERN-OUT",
          "the parameter \"#{param.name}\" is declared twice",
          param.name_span,
          Base.hint("give one of them another name"),
        ),
      )
    end

    if params.outs[index] and (block.callbacks.include?(param.type.name) or taken.code == "o")
      callback = param.type.name
      if taken.code == "o"
        callback = param.type.args[0].name
      end

      return error(
        Base.bail_span(
          "PARSE-EXTERN-OUT",
          "the callback #{callback} cannot be an out parameter",
          param.type.span,
          Base.hint(EXTERN_OUT_HELP),
        ),
      )
    end

    if params.outs[index]
      field = try out_field(param, taken, returned.code)
      codes = codes.push(taken.code.upcase)
      fields = fields.push(field)
      if taken.code == "r"
        outs = outs.push(Ast.NativeResource(name: param.type.name, free: block.resources[param.type.name]))
        if block.resources[param.type.name] == FUNCTION_TYPE
          by_pointer = by_pointer.push(param.type)
        end
      end
    else
      code = taken.code
      if code == "c" and (index > 0 or !callee)
        return error(function_failure(param.type)) if index != params.nodes.size - 1

        code = "e"
        free_params = free_params.push(param)
      end

      if (code == "c" or code == "e") and index < params.fixed
        not_c += 1
      end

      codes = codes.push(code)
      typed = typed.push(param.with(type: taken.type))
    end

    index += 1
  end

  try free_function(by_pointer, free_params)
  if params.fixed > 0 and params.fixed == not_c
    return error(
      Base.bail(
        e,
        params.mark,
        "PARSE-EXTERN-VARIADIC-FIXED",
        "a variadic function takes at least one parameter before ..., besides its C.Function ones",
        Base.hint("declare the fixed parameters of the C function first, as its header does"),
      ),
    )
  end

  # An empty variadic part (`def printf(format: C.String, ...)`) still marks the call as variadic.
  if params.fixed == params.nodes.size
    codes = codes.push(VARIADIC_MARK)
  end

  resource = ""
  free = ""
  if returned.code == "r"
    resource = result.node.name
    free = block.resources[resource]
  end

  span = Base.span_from(e, start, stop)
  records: List[Ast.Decl] = []
  result_type = returned.type
  if fields.size > 0
    record = record_name(name)
    if record == ""
      return error(
        Base.bail(
          e,
          pos + 1,
          "PARSE-EXTERN-OUT",
          "\"#{name}\" gives no name for the record of its out parameters",
          Base.hint("the record is named after the function in CamelCase, so the name needs a letter after its _"),
        ),
      )
    end

    if returned.code != "v"
      first = Ast.FieldDecl(
        id: next_id,
        name: "result",
        name_span: result.node.span,
        type: returned.type,
        default: none,
        doc: none,
        span: result.node.span,
      )

      fields = [first].concat(fields)
      next_id += 1
    end

    made = Ast.StructDecl(
      id: next_id,
      name: record,
      name_span: e.tokens[pos + 1].span,
      type_parameters: [],
      fields: fields,
      doc: some("The result of `#{name}`."),
      record_of: name,
      layout: "",
      span: span,
    )

    records = records.push(Ast.Decl.Struct(made))
    result_type = Ast.TypeRef(id: next_id + 1, name: record, args: [], span: result.node.span)
    next_id += 2
  end

  node = Ast.Decl.Function(
    Ast.FunctionDecl(
      id: next_id,
      name: name,
      name_span: e.tokens[pos + 1].span,
      type_parameters: [],
      type_parameter_spans: [],
      params: typed,
      result: result_type,
      body: [],
      doc: doc,
      native: some(
        Ast.Native(
          library: block.library,
          symbol: symbol,
          codes: codes.join(""),
          mode: mode_word(e, start, pos),
          resource: resource,
          free: free,
          outs: outs,
          with_types: block.with_types,
          module: false,
        ),
      ),
      span: span,
    ),
  )

  decl = try decl_at(node, stop, next_id)
  if callee
    symbol = ""
  end

  ok(ExternAt(decl: decl, symbol: symbol, records: records))
end

# One member of an `extern module "NAME"` block at pos (after its doc): a resource or a [compute | main] def. A
# callback or a struct is PARSE-EXTERN-MODULE at its first word: the types that cross are the program's own.
def parse_module_member(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], block: ExternBlock) -> Result[DeclAt]
  return parse_module_resource(e, pos, ids, doc, block) if resource_start?(e, pos)

  if callback_start?(e, pos) or e.tokens[pos].kind == "struct"
    return error(
      Base.bail(
        e,
        pos,
        "PARSE-EXTERN-MODULE",
        "an extern module block declares only resource, def, compute def and main def",
        Base.hint("declare the structs and enums that cross outside the block, as plain declarations"),
      ),
    )
  end

  at = pos
  if compute_start?(e, at) or main_start?(e, at)
    at += 1
  end

  if e.tokens[at].kind != "def"
    return error(Base.found(e, at, "def, compute def, main def or end in an extern module block"))
  end

  parse_module_function(e, pos, at, ids, doc, block)
end

# resource Name NL in an extern module block at pos (the word resource): a type of the module's resource table, which
# frees its values itself, so a free function after a comma is PARSE-EXTERN-MODULE.
def parse_module_resource(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], block: ExternBlock) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "type-name", "a resource name", false)
  if Base.kind_at(e, after_name) == "comma"
    return error(
      Base.bail(
        e,
        after_name,
        "PARSE-EXTERN-MODULE",
        "a resource of a native module has no free function",
        Base.hint("the module's resource table frees its values: write resource #{e.tokens[pos + 1].lexeme}"),
      ),
    )
  end

  stop = try expect_statement_end(e, after_name, "a newline after the resource")
  node = Ast.Decl.Resource(
    Ast.ResourceDecl(
      id: ids,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      free: "",
      by_ref: false,
      callback: none,
      module: block.library,
      doc: doc,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, ids)
end

# [compute | main] def name(params) -> Type NL in an extern module block at pos (start is the first word): a function
# of the module's table, named as the table names it (`?` and `!` included), with the Agentica types as written; the
# checker says which cross (CHECK-NATIVE-TYPE). The table gives the C function, so an out parameter, a `...` and a C
# name after `=` are PARSE-EXTERN-MODULE, a C type anywhere in a type is PARSE-EXTERN-TYPE, a default is
# PARSE-EXTERN-DEFAULT and a 65th parameter PARSE-EXTERN-ARITY, as in an extern block.
def parse_module_function(
  e: Base.Env,
  start: Int,
  pos: Int,
  ids: Int,
  doc: Optional[String],
  block: ExternBlock,
) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "name", "a function name", true)
  after_open = try Base.expect(e, after_name, "left-paren", "\"(\"", false)
  params = try parse_parameters(e, after_open, ids, true)
  after_params = try Base.expect(e, params.pos, "right-paren", "\")\"", false)
  after_arrow = try Base.expect(e, after_params, "arrow", "\"->\"", false)
  result = try Base.parse_type(e, after_arrow, params.ids)
  if e.tokens[result.pos].kind == "assign"
    return error(
      Base.bail(
        e,
        result.pos,
        "PARSE-EXTERN-MODULE",
        "a function of a native module has no C name",
        Base.hint("the module's table names its functions as the def does: write the def without = \"symbol\""),
      ),
    )
  end

  stop = try expect_statement_end(e, result.pos, "a newline after the function")
  if params.fixed >= 0
    return error(
      Base.bail(
        e,
        params.mark,
        "PARSE-EXTERN-MODULE",
        "a function of a native module has no variadic part",
        Base.hint("take the values in a List"),
      ),
    )
  end

  if params.nodes.size > EXTERN_MAX_PARAMS
    return error(
      Base.bail_span(
        "PARSE-EXTERN-ARITY",
        "a function of a native module takes at most #{EXTERN_MAX_PARAMS} parameters",
        params.nodes[EXTERN_MAX_PARAMS].span,
        Base.hint("pass the values in fewer parameters"),
      ),
    )
  end

  index = 0
  for param in params.nodes
    if params.outs[index]
      return error(
        Base.bail_span(
          "PARSE-EXTERN-MODULE",
          "a function of a native module has no out parameters",
          param.span,
          Base.hint("return the values in a struct"),
        ),
      )
    end

    if param.default.some?
      return error(
        Base.bail_span(
          "PARSE-EXTERN-DEFAULT",
          "the parameter \"#{param.name}\" of a native module function has a default value",
          param.span,
          Base.hint("write the parameter without = value"),
        ),
      )
    end

    try agentica_type(param.type)
    index += 1
  end

  try agentica_type(result.node)
  name = e.tokens[pos + 1].lexeme
  native = Ast.Native(
    library: block.library,
    symbol: name,
    codes: "",
    mode: mode_word(e, start, pos),
    resource: "",
    free: "",
    outs: [],
    with_types: false,
    module: true,
  )

  node = Ast.Decl.Function(
    Ast.FunctionDecl(
      id: result.ids,
      name: name,
      name_span: e.tokens[pos + 1].span,
      type_parameters: [],
      type_parameter_spans: [],
      params: params.nodes,
      result: result.node,
      body: [],
      doc: doc,
      native: some(native),
      span: Base.span_from(e, start, stop),
    ),
  )

  decl_at(node, stop, result.ids)
end

# PARSE-EXTERN-TYPE at a C type anywhere in a type of a native module function: a module takes and returns Agentica
# values. The parser's nesting limit bounds the depth.
def agentica_type(ref: Ast.TypeRef) -> Result[Void]
  if ref.name.start_with?("C.")
    return error(
      Base.bail_span(
        "PARSE-EXTERN-TYPE",
        "#{ref.name} is a C type, and a native module takes and returns Agentica values",
        ref.span,
        Base.hint(MODULE_TYPES_HELP),
      ),
    )
  end

  for arg in ref.args
    try agentica_type(arg)
  end

  ok()
end

# PARSE-EXTERN-FUNCTION at the type of a C.Function parameter that is neither the function to call nor a free function.
def function_failure(type: Ast.TypeRef) -> String
  Base.bail_span(
    "PARSE-EXTERN-FUNCTION",
    "a C.Function parameter is the function to call or a free function",
    type.span,
    Base.hint(FUNCTION_HELP),
  )
end

# Whether the first parameter is a C.Function (not an out one): the def calls the function at that address. A sole
# C.Function parameter of a def that returns a resource of a free: C.Function kind is its free function, so
# `def thing_new(free: C.Function) -> Thing` calls thing_new by name; a call through a pointer that makes such a
# resource takes two. (A def with out parameters has its free function last, so its first parameter is not it.)
def callee?(params: ParamsAt, result: Ast.TypeRef, block: ExternBlock) -> Bool
  return false if params.nodes.size == 0 or params.outs[0]

  first = params.nodes[0].type
  return false if first.name != FUNCTION_TYPE or first.args.size > 0

  params.nodes.size > 1 or block.resources.get(result.name, "") != FUNCTION_TYPE
end

# A call that makes a resource of a free: C.Function kind (made: the type of each) takes its free function as its last
# parameter, a C.Function (free_params: none or that one), and a call that makes none takes no such parameter; one call
# makes one such resource at most. Else PARSE-EXTERN-FUNCTION.
def free_function(made: List[Ast.TypeRef], free_params: List[Ast.Param]) -> Result[Void]
  if made.size > 1
    return error(
      Base.bail_span(
        "PARSE-EXTERN-FUNCTION",
        "a call makes one resource of a free: C.Function kind at most",
        made[1].span,
        Base.hint("declare the resources with their own free functions, or split the call"),
      ),
    )
  end

  if made.size == 1 and free_params.size == 0
    return error(
      Base.bail_span(
        "PARSE-EXTERN-FUNCTION",
        "#{made[0].name} is freed through a C.Function that the call takes",
        made[0].span,
        Base.hint("add the free function as the last parameter: free: C.Function"),
      ),
    )
  end

  return error(function_failure(free_params[0].type)) if made.size == 0 and free_params.size == 1

  ok()
end

# The string at `at` after the = of an extern function, which names its C function, and the position after it: a
# plain "..." literal holding a C name, else PARSE-EXTERN-SYMBOL at it.
def symbol_string(e: Base.Env, at: Int) -> Result[Int]
  kind = Base.kind_at(e, at)
  stop = at + 1
  if kind == "interp-start"
    stop = interpolation_end(e, at) + 1
  end

  return ok(stop) if kind == "string" and !Base.heredoc?(e.tokens[at]) and c_name?(Base.token_text(e.tokens[at]))

  if kind != "string" and kind != "interp-start"
    return error(Base.found(e, at, "the C name of the function as a string"))
  end

  error(
    Base.bail_span(
      "PARSE-EXTERN-SYMBOL",
      "the C name of an extern function is a plain string of letters, digits and _",
      Base.span_from(e, at, stop),
      Base.hint(EXTERN_SYMBOL_HELP),
    ),
  )
end

# A C identifier: letters, digits and _, not starting with a digit. The VM reads the name up to a space.
def c_name?(text: String) -> Bool
  return false if text == "" or DIGITS.include?(text.slice(0, 1))

  text.split("").all? do |char: String| C_NAME_CHARS.include?(char) end
end

# PARSE-EXTERN-VARIADIC-TYPE for a parameter of the variadic part that C would promote (C.Bool, C.Float and the four
# integer types narrower than an int) or that is an out parameter.
def variadic_type(param: Ast.Param, taken: ExternType, out: Bool) -> Result[Void]
  if out
    return error(
      Base.bail_span(
        "PARSE-EXTERN-VARIADIC-TYPE",
        "the variadic parameter \"#{param.name}\" cannot be an out parameter",
        param.span,
        Base.hint(VARIADIC_HELP),
      ),
    )
  end

  if !VARIADIC_CODES.include?(taken.code)
    return error(
      Base.bail_span(
        "PARSE-EXTERN-VARIADIC-TYPE",
        "#{param.type.name} cannot be a variadic parameter",
        param.type.span,
        Base.hint(VARIADIC_HELP),
      ),
    )
  end

  ok()
end

# The field of the record for an out parameter, of the parameter's Agentica type (a resource itself, not a Result), or
# PARSE-EXTERN-OUT: at the type for C.String and C.Bytes (who frees what C writes there is not known) and C.Function
# (an out function pointer is a C.Pointer), and at the name for `result`, which the C result takes unless it is Void.
def out_field(param: Ast.Param, taken: ExternType, result: String) -> Result[Ast.FieldDecl]
  if taken.code.start_with?("{")
    return error(
      Base.bail_span(
        "PARSE-EXTERN-OUT",
        "the struct #{param.type.name} cannot be an out parameter",
        param.type.span,
        Base.hint(STRUCT_OUT_HELP),
      ),
    )
  end

  if taken.code == "s" or taken.code == "y" or taken.code == "c"
    return error(
      Base.bail_span(
        "PARSE-EXTERN-OUT",
        "#{param.type.name} cannot be an out parameter",
        param.type.span,
        Base.hint(EXTERN_OUT_HELP),
      ),
    )
  end

  if param.name == "result" and result != "v"
    return error(
      Base.bail_span(
        "PARSE-EXTERN-OUT",
        "an out parameter cannot be named result, which holds the C result",
        param.name_span,
        Base.hint("give the out parameter another name"),
      ),
    )
  end

  field = Ast.FieldDecl(
    id: param.id,
    name: param.name,
    name_span: param.name_span,
    type: taken.type,
    default: none,
    doc: none,
    span: param.span,
  )

  ok(field)
end

# Whether a parameter before the one at index has its name and is on the other side (in or out).
def other_side?(params: ParamsAt, index: Int) -> Bool
  at = 0
  while at < index
    return true if params.nodes[at].name == params.nodes[index].name and params.outs[at] != params.outs[index]

    at += 1
  end

  false
end

# The name of the record of an extern function with out parameters: its name in CamelCase (sqlite3_open is
# Sqlite3Open), or "" when that does not start with a letter.
def record_name(name: String) -> String
  pieces = name.split("_").filter do |piece: String| piece != "" end
  words = pieces.map do |piece: String| piece.slice(0, 1).upcase + piece.slice(1, piece.size - 1) end
  joined = words.join("")
  return "" if joined == "" or !"ABCDEFGHIJKLMNOPQRSTUVWXYZ".include?(joined.slice(0, 1))

  joined
end

# The code and the Agentica type of a C type of an extern signature, or PARSE-EXTERN-TYPE at it. Void is a result only,
# and C.Bytes (a Bytes) a parameter only. A resource of the block is the resource as a parameter, and a
# Result of it as a result (NULL is an error). A callback of the block, or an Optional of one (none is NULL), is a
# parameter only. ids is the first free node id, for the types this adds.
def extern_type(ref: Ast.TypeRef, result: Bool, block: ExternBlock, ids: Int) -> Result[ExternType]
  code = ""
  if ref.args.size == 0
    found = EXTERN_CODES.get(ref.name)
    if found.some? and !(result and (found.unwrap! == "y" or found.unwrap! == "c"))
      code = found.unwrap!
    elsif result and ref.name == "Void"
      code = "v"
    elsif block.resources.has_key?(ref.name)
      code = "r"
    elsif block.callbacks.include?(ref.name) and !result
      # A callback goes to C as the resource it is: the VM passes its function pointer.
      code = "r"
    elsif block.structs.has_key?(ref.name)
      code = block.structs[ref.name]
    end
  elsif optional_callback?(ref, block) and not result
    # A callback that C takes as NULL or a function pointer: none passes NULL.
    code = "o"
  end

  if code == ""
    help = EXTERN_TYPES_HELP
    if TYPE_NAME_HELP.has_key?(ref.name) and ref.args.size == 0
      help = TYPE_NAME_HELP[ref.name]
    elsif ref.name == FUNCTION_TYPE and ref.args.size == 0
      help = FUNCTION_RESULT_HELP
    elsif block.callbacks.include?(ref.name)
      help = "a callback is a parameter only; declare a function that returns a function pointer -> C.Pointer"
    end

    return error(
      Base.bail_span(
        "PARSE-EXTERN-TYPE",
        "#{ref.name} is not a C type of an extern function",
        ref.span,
        Base.hint(help),
      ),
    )
  end

  if code.start_with?("{")
    return ok(ExternType(code: code, type: ref, ids: ids))
  elsif code == "r" and result
    wrapped = Ast.TypeRef(id: ids, name: "Result", args: [ref], span: ref.span)
    return ok(ExternType(code: code, type: wrapped, ids: ids + 1))
  elsif code == "r" or code == "o"
    return ok(ExternType(code: code, type: ref, ids: ids))
  end

  ok(ExternType(code: code, type: ref.with(name: EXTERN_TYPES[code]), ids: ids))
end

def optional_callback?(ref: Ast.TypeRef, block: ExternBlock) -> Bool
  return false if ref.name != "Optional" or ref.args.size != 1

  inner = ref.args[0]
  inner.args.size == 0 and block.callbacks.include?(inner.name)
end

def parse_field_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[FieldAt]
  after_name = try Base.expect(e, pos, "name", "a field name", false)
  colon = try Base.expect(e, after_name, "colon", "\":\"", false)
  type = try Base.parse_type(e, colon, ids)
  default: Optional[Ast.Expr] = none
  after_type = type.pos
  field_id = type.ids
  # As for a parameter, any expression is read after "=" so that the checker can say why a default is not a constant.
  # The id of the field follows the ids of its default (post-order).
  if e.tokens[after_type].kind == "assign"
    value = try parse_expression(e, after_type + 1, type.ids)
    default = some(value.node)
    after_type = value.pos
    field_id = value.ids
  end

  stop = try Base.expect(e, after_type, "NL", "a newline after the field", false)
  node = Ast.FieldDecl(
    id: field_id,
    name: e.tokens[pos].lexeme,
    name_span: e.tokens[pos].span,
    type: type.node,
    default: default,
    doc: doc,
    span: Base.span_from(e, pos, stop),
  )

  ok(FieldAt(node: node, pos: stop, ids: field_id + 1))
end

def parse_variant_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[VariantAt]
  cursor = try Base.expect(e, pos, "type-name", "an enum variant", false)
  payload: List[Ast.TypeRef] = []
  next_id = ids
  if e.tokens[cursor].kind == "left-paren"
    first = try Base.parse_type(e, cursor + 1, next_id)
    payload = payload.push(first.node)
    cursor = first.pos
    next_id = first.ids
    while e.tokens[cursor].kind == "comma"
      more = try Base.parse_type(e, cursor + 1, next_id)
      payload = payload.push(more.node)
      cursor = more.pos
      next_id = more.ids
    end

    cursor = try Base.expect(e, cursor, "right-paren", ")", false)
  end

  stop = try Base.expect(e, cursor, "NL", "a newline after the enum variant", false)
  node = Ast.EnumVariant(
    id: next_id,
    name: e.tokens[pos].lexeme,
    name_span: e.tokens[pos].span,
    payload_types: payload,
    doc: doc,
    span: Base.span_from(e, pos, stop),
  )

  ok(VariantAt(node: node, pos: stop, ids: next_id + 1))
end

def starts_member?(e: Base.Env, pos: Int, member: String) -> Bool
  kind = e.tokens[pos].kind
  return kind == "name" if member == "field"

  return kind == "type-name" if member == "variant"

  if member == "extern"
    return (
      kind == "def" or
      kind == "struct" or
      kind == "export" or
      compute_start?(e, pos) or
      main_start?(e, pos) or
      resource_start?(e, pos) or
      callback_start?(e, pos)
    )
  end

  return kind == "def" or resource_start?(e, pos) if member == "host module"

  (
    kind == "def" or
    kind == "struct" or
    kind == "enum" or
    kind == "at" or
    (kind == "export" and !reexport_start?(e, pos)) or
    constant_start?(e, pos) or
    (kind == "name" and e.tokens[pos].lexeme == "type") or
    module_start?(e, pos) or
    host_start?(e, pos)
  )
end

def doc_block(token: Tokens.Token) -> Tokens.DocBlock
  case token.value
    Tokens.Value.Doc(block) -> block
    _ -> Tokens.DocBlock(text: "", next: "")
  end
end

# A doc block has to be directly followed by a declaration, field or variant of the right kind (starts_member?), else
# PARSE-DETACHED-DOC at the doc.
def take_doc(e: Base.Env, pos: Int, member: String) -> Result[DocAt]
  block = doc_block(e.tokens[pos])
  if block.next == "code" and e.tokens[pos + 1].kind == "NL" and starts_member?(e, pos + 2, member)
    return ok(DocAt(doc: some(block.text), pos: pos + 2))
  end

  error(Base.bail_detached(e, pos))
end

def documented(e: Base.Env, pos: Int, member: String) -> Result[DocAt]
  return take_doc(e, pos, member) if e.tokens[pos].kind == "DOC"

  ok(DocAt(doc: none, pos: pos))
end

def parse_struct_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  parsed = try parse_struct(e, pos, ids, doc, true)
  decl_at(Ast.Decl.Struct(parsed.node), parsed.pos, parsed.ids)
end

# struct Name NL fields end NL at pos, with the next position and the next free node id. generic says the name may
# be followed by type parameters (struct Box[T]); a C struct of an extern block takes none.
def parse_struct(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], generic: Bool) -> Result[StructAt]
  after_name = try Base.expect(e, pos + 1, "type-name", "a struct name", false)
  parameters = TypeParametersAt(names: [], spans: [], pos: after_name)
  if generic
    parameters = try parse_type_parameters(e, after_name)
  end

  cursor = try Base.expect(e, parameters.pos, "NL", "a newline after the struct name", false)
  fields: List[Ast.FieldDecl] = []
  private_mark: Optional[Ast.PrivateMark] = none
  # The token after a field or after `private`, where another field or `private` needs a blank line first.
  touching = -1
  next_id = ids
  looping = true
  while looping
    kind = e.tokens[cursor].kind
    if cursor == touching and (kind == "name" or kind == "DOC") and (private_mark.some? or private_start?(e, cursor))
      try private_blank_line(e, cursor, private_mark, fields.size)
    end

    cursor = Base.skip_newlines(e, cursor)
    kind = e.tokens[cursor].kind
    if kind == "end" or kind == "EOF"
      looping = false
    elsif generic and private_start?(e, cursor)
      if private_mark.some?
        return error(
          Base.bail(
            e,
            cursor,
            "PARSE-SECOND-PRIVATE",
            "a struct has one private line",
            Base.hint("every field after the first private is private already: remove this one"),
          ),
        )
      end

      private_mark = some(Ast.PrivateMark(index: fields.size, span: e.tokens[cursor].span))
      cursor += 1
      if Base.kind_at(e, cursor) == "NL"
        cursor += 1
      end

      touching = cursor
    elsif kind == "name" or kind == "DOC"
      taken = try documented(e, cursor, "field")
      field = try parse_field_decl(e, taken.pos, next_id, taken.doc)
      fields = fields.push(field.node)
      cursor = field.pos
      touching = cursor
      next_id = field.ids
    elsif Base.reserved_name_at?(e, cursor)
      return error(Base.reserved_name(e, cursor, "a field name"))
    else
      return error(Base.found(e, cursor, "a field name or \"end\""))
    end
  end

  close = try expect_end(e, cursor)
  stop = try expect_statement_end(e, close, "a newline after end")
  node = Ast.StructDecl(
    id: next_id,
    name: e.tokens[pos + 1].lexeme,
    name_span: e.tokens[pos + 1].span,
    type_parameters: parameters.names,
    fields: fields,
    doc: doc,
    record_of: "",
    layout: "",
    span: Base.span_from(e, pos, stop),
    private_mark: private_mark,
  )

  ok(StructAt(node: node, pos: stop, ids: next_id))
end

# PARSE-MISSING-BLANK-LINE at a field or `private` that directly follows a field or `private` of a struct with a
# `private` line, which stands apart from the fields around it. mark is the line read so far (none when the token at
# `at` is that line), and count the number of fields read.
def private_blank_line(e: Base.Env, at: Int, mark: Optional[Ast.PrivateMark], count: Int) -> Result[Void]
  return ok() if mark.some? and mark.unwrap!.index < count

  where = "after private"
  if mark.none?
    where = "before private"
  end

  error(Base.bail(e, at, "PARSE-MISSING-BLANK-LINE", "expected a blank line #{where}", Diag.Help.NoHelp))
end

# The [T, U] after the name of a struct, enum, alias or function, with the span of each name; none when the next token
# is not a left bracket.
def parse_type_parameters(e: Base.Env, pos: Int) -> Result[TypeParametersAt]
  names: List[String] = []
  spans: List[Source.Span] = []
  return ok(TypeParametersAt(names: names, spans: spans, pos: pos)) if e.tokens[pos].kind != "left-bracket"

  cursor = try Base.expect(e, pos + 1, "type-name", "a type parameter", false)
  names = names.push(e.tokens[pos + 1].lexeme)
  spans = spans.push(e.tokens[pos + 1].span)
  while e.tokens[cursor].kind == "comma"
    after = try Base.expect(e, cursor + 1, "type-name", "a type parameter", false)
    names = names.push(e.tokens[cursor + 1].lexeme)
    spans = spans.push(e.tokens[cursor + 1].span)
    cursor = after
  end

  cursor = try Base.expect(e, cursor, "right-bracket", "]", false)
  ok(TypeParametersAt(names: names, spans: spans, pos: cursor))
end

def parse_enum_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "type-name", "an enum name", false)
  parameters = try parse_type_parameters(e, after_name)
  cursor = try Base.expect(e, parameters.pos, "NL", "a newline after the enum name", false)
  variants: List[Ast.EnumVariant] = []
  next_id = ids
  looping = true
  while looping
    cursor = Base.skip_newlines(e, cursor)
    kind = e.tokens[cursor].kind
    if kind == "end" or kind == "EOF"
      looping = false
    elsif kind == "type-name" or kind == "DOC"
      taken = try documented(e, cursor, "variant")
      variant = try parse_variant_decl(e, taken.pos, next_id, taken.doc)
      variants = variants.push(variant.node)
      cursor = variant.pos
      next_id = variant.ids
    else
      return error(Base.found(e, cursor, "an enum variant or end"))
    end
  end

  return error(Base.unexpected(e, cursor, "an enum must declare at least one variant")) if variants.size == 0

  close = try expect_end(e, cursor)
  stop = try expect_statement_end(e, close, "a newline after end")
  node = Ast.Decl.Enum(
    Ast.EnumDecl(
      id: next_id,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      type_parameters: parameters.names,
      variants: variants,
      doc: doc,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, next_id)
end

def parse_type_alias_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  after_word = try expect_word(e, pos, "type", "")
  after_name = try Base.expect(e, after_word, "type-name", "a type alias name", false)
  parameters = try parse_type_parameters(e, after_name)
  assign = try Base.expect(e, parameters.pos, "assign", "=", false)
  target = try Base.parse_type(e, assign, ids)
  stop = try Base.expect(e, target.pos, "NL", "a newline after the type alias", false)
  node = Ast.Decl.TypeAlias(
    Ast.TypeAliasDecl(
      id: target.ids,
      name: e.tokens[after_word].lexeme,
      name_span: e.tokens[after_word].span,
      type_parameters: parameters.names,
      target: target.node,
      doc: doc,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, target.ids + 1)
end

# A constant starts with a type-name token followed by `=` or `:` (docs/grammar/06-semantics.md). The name
# is checked when it is parsed, so `Limit = 1` is PARSE-CONSTANT-NAME and not a statement.
def constant_start?(e: Base.Env, at: Int) -> Bool
  following = Base.kind_at(e, at + 1)
  Base.kind_at(e, at) == "type-name" and (following == "assign" or following == "colon")
end

# Whether the declaration after the doc block that may start at `at` is a constant: the blank line
# rule lets constants follow each other.
def constant_follows?(e: Base.Env, at: Int) -> Bool
  cursor = at
  if Base.kind_at(e, cursor) == "DOC"
    cursor += 2
  end

  constant_start?(e, cursor)
end

# Whether a one-line def starts at `at`, after its doc block: a `def` whose signature, outside its
# parentheses and brackets, has `->` and then `=` before the end of its line.
def one_line_def_follows?(e: Base.Env, at: Int) -> Bool
  cursor = at
  if Base.kind_at(e, cursor) == "DOC"
    cursor += 2
  end

  return false if Base.kind_at(e, cursor) != "def"

  depth = 0
  arrow = false
  cursor += 1
  while cursor < e.size
    kind = e.tokens[cursor].kind
    if kind == "left-paren" or kind == "left-bracket"
      depth += 1
    elsif kind == "right-paren" or kind == "right-bracket"
      depth -= 1
    elsif depth == 0 and kind == "arrow"
      arrow = true
    elsif depth == 0 and kind == "assign"
      return arrow
    elsif depth == 0 and (kind == "NL" or kind == "EOF")
      return false
    end

    cursor += 1
  end

  false
end

# The name in UPPER_SNAKE_CASE for a CamelCase one (MaxDepth is MAX_DEPTH), or "" when the result is still not a
# constant name (a single letter).
def constant_suggestion(text: String) -> String
  letters = text.split("")
  out: List[String] = []
  index = 0
  while index < letters.size
    code = String.code(letters[index])
    if index > 0 and code >= 65 and code <= 90
      before = String.code(letters[index - 1])
      if (before >= 97 and before <= 122) or (before >= 48 and before <= 57)
        out = out.push("_")
      end
    end

    out = out.push(letters[index])
    index += 1
  end

  snake = out.join("").upcase
  return snake if Base.constant_name?(snake)

  ""
end

def constant_name_help(text: String) -> String
  suggestion = constant_suggestion(text)
  if suggestion == ""
    return "write constant names in capitals with underscores, at least two characters, such as LIMIT"
  end

  "write constant names in capitals with underscores: use #{suggestion}"
end

# NAME[: Type] = value. name_at is the name token. The scope's `private` line decides whether it is public (publish).
def parse_constant_decl(e: Base.Env, name_at: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  name = e.tokens[name_at].lexeme
  if !Base.constant_name?(name)
    return error(
      Base.bail(
        e,
        name_at,
        "PARSE-CONSTANT-NAME",
        "\"#{name}\" is not a constant name",
        Base.hint(constant_name_help(name)),
      ),
    )
  end

  type: Optional[Ast.TypeRef] = none
  cursor = name_at + 1
  next_id = ids
  if e.tokens[cursor].kind == "colon"
    parsed = try Base.parse_type(e, cursor + 1, next_id)
    type = some(parsed.node)
    cursor = parsed.pos
    next_id = parsed.ids
  end

  assign = try Base.expect(e, cursor, "assign", "\"=\"", false)
  value = try parse_expression(e, assign, next_id)
  stop = try expect_statement_end(e, value.pos, "a newline after the statement")
  node = Ast.Decl.Constant(
    Ast.ConstDecl(
      id: value.ids,
      name: name,
      name_span: e.tokens[name_at].span,
      type: type,
      value: value.node,
      exported: false,
      doc: doc,
      span: Base.span_from(e, name_at, stop),
    ),
  )

  decl_at(node, stop, value.ids)
end

def parse_declaration(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  kind = e.tokens[pos].kind
  try no_export(e, pos)
  return parse_constant_decl(e, pos, ids, doc) if constant_start?(e, pos)

  return parse_function_decl(e, pos, ids, doc) if kind == "def"

  return parse_struct_decl(e, pos, ids, doc) if kind == "struct"

  return parse_type_alias_decl(e, pos, ids, doc) if kind == "name" and e.tokens[pos].lexeme == "type"

  return parse_module_decl(e, pos, ids, doc) if module_start?(e, pos)

  return parse_host_module_decl(e, pos, ids, doc) if host_start?(e, pos)

  parse_enum_decl(e, pos, ids, doc)
end

# The `@Name(name, ...)` lines at pos, each on its own line; after them comes `struct` or `def` (PARSE-ATTRIBUTE-PLACE
# at the first one otherwise).
def parse_attributes(e: Base.Env, pos: Int) -> Result[AttributesAt]
  nodes: List[Ast.Attribute] = []
  cursor = pos
  while e.tokens[cursor].kind == "at"
    parsed = try parse_attribute(e, cursor)
    nodes = nodes.push(parsed.node)
    cursor = parsed.pos
  end

  for node in nodes
    next if !file_mark?(node)

    message = "@#{node.name}(pure, file) marks a whole file, so it is the first lines of the file"
    help = Base.hint("move it above the module doc and the imports, with a blank line after it, and write it once")
    return error(Base.bail_span("PARSE-ATTRIBUTE-PLACE", message, node.span, help))
  end

  if nodes.size > 0 and e.tokens[cursor].kind != "struct" and e.tokens[cursor].kind != "def"
    message = "an attribute goes directly above a struct or a def"
    help = "write @#{nodes[0].name}(...) on the line above struct or def, after its doc block"
    if nodes[0].name == Ast.NATIVE_MARK
      help = "write @Native(pure) on the line above def, or @Native(pure, file) as the first lines of the file"
    end

    return error(Base.bail_span("PARSE-ATTRIBUTE-PLACE", message, nodes[0].span, Base.hint(help)))
  end

  ok(AttributesAt(nodes: nodes, pos: cursor))
end

# `@Name(name, Alias.name)` and its newline at pos: at least one name, each bare or after an import alias and a dot,
# and a trailing comma may follow the last.
def parse_attribute(e: Base.Env, pos: Int) -> Result[AttributeAt]
  help = "an attribute is @Name(name, ...), such as @Derive(to_map, key)"
  return error(attribute_shape(e, pos + 1, help)) if e.tokens[pos + 1].kind != "type-name"
  return error(attribute_shape(e, pos + 2, help)) if e.tokens[pos + 2].kind != "left-paren"

  args: List[Ast.AttributeArg] = []
  cursor = pos + 3
  looping = true
  while looping
    return error(attribute_line(e, pos, cursor)) if e.tokens[cursor].span.start.line != e.tokens[pos].span.start.line

    start = cursor
    if e.tokens[cursor].kind == "type-name" and e.tokens[cursor + 1].kind == "dot"
      cursor += 2
      return error(attribute_line(e, pos, cursor)) if e.tokens[cursor].span.start.line != e.tokens[pos].span.start.line
    end

    return error(attribute_shape(e, cursor, help)) if e.tokens[cursor].kind != "name"

    name = e.tokens[cursor].lexeme
    if cursor > start
      name = "#{e.tokens[start].lexeme}.#{name}"
    end

    args = args.push(Ast.AttributeArg(name: name, span: Base.span_from(e, start, cursor + 1)))
    cursor += 1
    if e.tokens[cursor].kind == "comma"
      cursor += 1
    end

    return error(attribute_line(e, pos, cursor)) if e.tokens[cursor].span.start.line != e.tokens[pos].span.start.line

    looping = e.tokens[cursor].kind != "right-paren"
    return error(attribute_shape(e, cursor, help)) if looping and e.tokens[cursor - 1].kind != "comma"
  end

  stop = try expect_statement_end(e, cursor + 1, "a newline after the attribute")
  node = Ast.Attribute(
    name: e.tokens[pos + 1].lexeme,
    name_span: e.tokens[pos + 1].span,
    args: args,
    span: Base.span_from(e, pos, cursor + 1),
  )

  ok(AttributeAt(node: node, pos: stop))
end

# A token of the attribute that starts at `pos` on a later line than its `@`.
def attribute_line(e: Base.Env, pos: Int, at: Int) -> String
  Base.unexpected_help(
    e,
    at,
    "an attribute is written on one line, found #{Base.describe(e.tokens[at])} on the next",
    "write @#{e.tokens[pos + 1].lexeme}(...) with all its names on one line",
  )
end

def attribute_shape(e: Base.Env, at: Int, help: String) -> String
  Base.unexpected_help(e, at, "expected #{attribute_part(e, at)}, found #{Base.describe(e.tokens[at])}", help)
end

def attribute_part(e: Base.Env, at: Int) -> String
  before = e.tokens[at - 1].kind
  return "the name of the attribute" if before == "at"

  return "\"(\" after the name of the attribute" if before == "type-name"

  return "\",\" or \")\"" if before == "name"

  "a name"
end

# A declaration after its doc, with the attributes above it (parse_attributes allows them only before a struct or a
# def).
def parse_attributed(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  attributes = try parse_attributes(e, pos)
  parsed = try parse_declaration(e, attributes.pos, ids, doc)
  return ok(parsed) if attributes.nodes.empty?

  case parsed.node
    Ast.Decl.Struct(node) -> ok(parsed.with(node: Ast.Decl.Struct(node.with(attributes: attributes.nodes))))
    Ast.Decl.Function(node) -> ok(parsed.with(node: Ast.Decl.Function(node.with(attributes: attributes.nodes))))
    _ -> ok(parsed)
  end
end

# `module` is a plain name: it starts a module block only before a type name (`extern module "NAME"` takes a string).
def module_start?(e: Base.Env, at: Int) -> Bool
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "module" and Base.kind_at(e, at + 1) == "type-name"
end

# module Name NL declarations end NL. The body follows the rules of a file without imports, re-exports, extern blocks
# and module blocks.
def parse_module_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "type-name", "a module name", false)
  cursor = try Base.expect(e, after_name, "NL", "a newline after the module name", false)
  body = try parse_body(e, cursor, ids, true)
  close = try expect_end(e, body.pos)
  stop = try expect_statement_end(e, close, "a newline after end")
  node = Ast.Decl.Module(
    Ast.ModuleDecl(
      id: body.ids,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      declarations: body.declarations,
      doc: doc,
      span: Base.span_from(e, pos, stop),
      private_mark: body.private_mark,
    ),
  )

  decl_at(node, stop, body.ids)
end

# The `module` of a module block inside another one, after its doc block, or -1.
def nested_module_at(e: Base.Env, at: Int) -> Int
  cursor = at
  if Base.kind_at(e, cursor) == "DOC"
    cursor += 2
  end

  return cursor if module_start?(e, cursor)

  -1
end

def declaration_start?(e: Base.Env, at: Int) -> Bool
  kind = e.tokens[at].kind
  (
    kind == "def" or
    kind == "struct" or
    kind == "at" or
    kind == "enum" or
    kind == "export" or
    constant_start?(e, at) or
    (kind == "name" and e.tokens[at].lexeme == "type") or
    module_start?(e, at) or
    host_start?(e, at) or
    extern_start?(e, at)
  )
end

# `compute` is a plain name: inside an extern block, before def, it makes the function a compute call.
def compute_start?(e: Base.Env, at: Int) -> Bool
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "compute" and Base.kind_at(e, at + 1) == "def"
end

# `main` is a plain name too: inside an extern module block, before def, it makes the function a main call.
def main_start?(e: Base.Env, at: Int) -> Bool
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "main" and Base.kind_at(e, at + 1) == "def"
end

# The mode of an extern function (Ast.Native.mode): the word at start, before the def at pos, or "" for none.
def mode_word(e: Base.Env, start: Int, pos: Int) -> String
  return "" if start == pos

  e.tokens[start].lexeme
end

def main_def_failure(e: Base.Env, at: Int) -> String
  Base.unexpected_help(
    e,
    at,
    "main def declares a function of a native module",
    "declare it in an extern module \"NAME\" block; for a C function use def or compute def",
  )
end

# `host` is a plain name: it starts a host module block only before `module`.
def host_start?(e: Base.Env, at: Int) -> Bool
  (
    e.tokens[at].kind == "name" and
    e.tokens[at].lexeme == "host" and
    Base.kind_at(e, at + 1) == "name" and
    e.tokens[at + 1].lexeme == "module"
  )
end

# `host module Name NL { resource | def } end NL`: a host module declaration with opaque resources and bodyless defs.
def parse_host_module_decl(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 2, "type-name", "a host module name", false)
  host_name = e.tokens[pos + 2].lexeme
  name_span = e.tokens[pos + 2].span
  cursor = try Base.expect(e, after_name, "NL", "a newline after the host module name", false)
  members: List[Ast.Decl] = []
  next_id = ids
  looping = true
  while looping
    cursor = Base.skip_newlines(e, cursor)
    if e.tokens[cursor].kind == "end" or e.tokens[cursor].kind == "EOF"
      looping = false
    else
      taken = try documented(e, cursor, "host module")
      try no_export(e, taken.pos)
      member = try parse_host_member(e, taken.pos, next_id, taken.doc, host_name)
      members = members.push(member.node)
      cursor = member.pos
      next_id = member.ids
    end
  end

  close = try expect_end(e, cursor)
  stop = try expect_statement_end(e, close, "a newline after end")
  published = publish(members, members.size, next_id)
  node = Ast.Decl.Module(
    Ast.ModuleDecl(
      id: published.ids,
      name: host_name,
      name_span: name_span,
      declarations: published.nodes,
      doc: doc,
      span: Base.span_from(e, pos, stop),
      private_mark: none,
      host: true,
    ),
  )

  decl_at(node, stop, published.ids)
end

# One member of a host module block at pos (after its doc): `resource Name` or bodyless `def`.
def parse_host_member(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], host_name: String) -> Result[DeclAt]
  return parse_host_resource(e, pos, ids, doc) if resource_start?(e, pos)

  return parse_host_function(e, pos, ids, doc, host_name) if e.tokens[pos].kind == "def"

  error(
    Base.bail(
      e,
      pos,
      "PARSE-HOST-MODULE",
      "a host module declares only resource and bodyless def",
      Base.hint("write resource Name or def name(params) -> Type"),
    ),
  )
end

# `resource Name NL` inside a host module: no free function.
def parse_host_resource(e: Base.Env, pos: Int, ids: Int, doc: Optional[String]) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "type-name", "a resource name", false)
  if Base.kind_at(e, after_name) != "NL" and Base.kind_at(e, after_name) != "EOF"
    return error(
      Base.bail(
        e,
        after_name,
        "PARSE-HOST-MODULE",
        "a resource of a host module takes no free function",
        Base.hint("write resource #{e.tokens[pos + 1].lexeme}"),
      ),
    )
  end

  stop = try expect_statement_end(e, after_name, "a newline after the resource")
  node = Ast.Decl.Resource(
    Ast.ResourceDecl(
      id: ids,
      name: e.tokens[pos + 1].lexeme,
      name_span: e.tokens[pos + 1].span,
      free: "",
      by_ref: false,
      callback: none,
      module: "",
      doc: doc,
      span: Base.span_from(e, pos, stop),
      host: true,
    ),
  )

  decl_at(node, stop, ids)
end

# `def name(params) -> Type NL` inside a host module: no type parameters, no defaults, no ..., no out, no body.
def parse_host_function(e: Base.Env, pos: Int, ids: Int, doc: Optional[String], host_name: String) -> Result[DeclAt]
  after_name = try Base.expect(e, pos + 1, "name", "a function name", true)
  if Base.kind_at(e, after_name) == "left-bracket"
    return error(
      Base.bail(
        e,
        after_name,
        "PARSE-HOST-MODULE",
        "a host module function cannot have type parameters",
        Base.hint("write concrete types in the signature"),
      ),
    )
  end

  after_open = try Base.expect(e, after_name, "left-paren", "\"(\"", false)
  params = try parse_parameters(e, after_open, ids, true)
  after_params = try Base.expect(e, params.pos, "right-paren", "\")\"", false)
  after_arrow = try Base.expect(e, after_params, "arrow", "\"->\"", false)
  result = try Base.parse_type(e, after_arrow, params.ids)
  if e.tokens[result.pos].kind == "assign"
    return error(
      Base.bail(
        e,
        result.pos,
        "PARSE-HOST-MODULE",
        "a host module function has no body",
        Base.hint("remove = ...; the host VM provides the implementation"),
      ),
    )
  end

  if Base.kind_at(e, result.pos) != "NL" and Base.kind_at(e, result.pos) != "EOF"
    return error(
      Base.bail(
        e,
        result.pos,
        "PARSE-HOST-MODULE",
        "expected a newline after the host function signature",
        Base.hint("a host module function has no body"),
      ),
    )
  end

  stop = try expect_statement_end(e, result.pos, "a newline after the function")
  if params.fixed >= 0
    return error(
      Base.bail(
        e,
        params.mark,
        "PARSE-HOST-MODULE",
        "a host module function cannot be variadic",
        Base.hint("take the values in a List"),
      ),
    )
  end

  index = 0
  for param in params.nodes
    if params.outs[index]
      return error(
        Base.bail_span(
          "PARSE-HOST-MODULE",
          "a host module function has no out parameters",
          param.span,
          Base.hint("return the values in a struct or Result"),
        ),
      )
    end

    if param.default.some?
      return error(
        Base.bail_span(
          "PARSE-HOST-MODULE",
          "the parameter \"#{param.name}\" of a host module function cannot have a default value",
          param.span,
          Base.hint("write the parameter without = value"),
        ),
      )
    end

    index += 1
  end

  name = e.tokens[pos + 1].lexeme
  node = Ast.Decl.Function(
    Ast.FunctionDecl(
      id: result.ids,
      name: name,
      name_span: e.tokens[pos + 1].span,
      type_parameters: [],
      type_parameter_spans: [],
      params: params.nodes,
      result: result.node,
      body: [],
      doc: doc,
      native: none,
      span: Base.span_from(e, pos, stop),
      host: some("#{host_name}.#{name}"),
    ),
  )

  decl_at(node, stop, result.ids)
end

# `extern` is a plain name: it starts a block only at the top level and before a string.
def extern_start?(e: Base.Env, at: Int) -> Bool
  string = at + 1
  if module_word?(e, string)
    string += 1
  end

  next = Base.kind_at(e, string)
  library = next == "string" or next == "interp-start"
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "extern" and library
end

# Whether the token at pos is the word module of `extern module "NAME"`: the name module before a string.
def module_word?(e: Base.Env, pos: Int) -> Bool
  next = Base.kind_at(e, pos + 1)
  string = next == "string" or next == "interp-start"
  Base.kind_at(e, pos) == "name" and e.tokens[pos].lexeme == "module" and string
end

# The position of the interp-end token that closes the interpolated string starting at start (nested strings
# included), or the last token when the string never closes.
def interpolation_end(e: Base.Env, start: Int) -> Int
  depth = 0
  at = start
  while at < e.tokens.size - 1
    kind = e.tokens[at].kind
    if kind == "interp-start"
      depth += 1
    elsif kind == "interp-end"
      depth -= 1
      return at if depth == 0
    end

    at += 1
  end

  at
end

def top_level_help(token: Tokens.Token) -> String
  kind = token.kind
  if kind == "name" and token.lexeme == "private"
    return "private stands alone on its line, and every declaration after it is private"
  end

  if kind == "end"
    return "this end closes nothing: each def, if, while, for, case, struct, enum and do block needs exactly one end"
  end

  return "this else has no matching if" if kind == "else" or kind == "elsif"
  (
    "statements go inside a function: def main() -> Void ... end; " +
    "a file holds only def, struct, enum, type aliases, import, re-export and constants (NAME = value)"
  )
end

# The two import forms. A string after `import` is the path-first form of earlier versions: the help shows the new one.
# `from` and `as` are plain name tokens read by their text, so a parameter or a function called `from` or `as` still
# works.
def parse_import(e: Base.Env, pos: Int, ids: Int) -> Result[DeclAt]
  kind = Base.kind_at(e, pos + 1)
  if kind == "type-name"
    return parse_import_alias(e, pos, ids)
  elsif kind == "left-brace"
    return parse_import_names(e, pos, ids)
  end

  message = "expected a module alias or \"{\", found #{Base.describe(e.tokens[pos + 1])}"
  return error(Base.unexpected_help(e, pos + 1, message, "write import Alias from \"path\"")) if kind == "string"

  error(Base.unexpected(e, pos + 1, message))
end

# The path of an import. A heredoc is a `string` token too; the path takes a "..." literal only.
def expect_import_path(e: Base.Env, pos: Int) -> Result[Int]
  if Base.kind_at(e, pos) == "string" and Base.heredoc?(e.tokens[pos])
    return error(
      Base.unexpected_help(e, pos, "an import path is not a heredoc", "write the path as a \"...\" string literal"),
    )
  end

  Base.expect(e, pos, "string", "an import path", false)
end

# import Alias from "path"
def parse_import_alias(e: Base.Env, pos: Int, ids: Int) -> Result[DeclAt]
  mixed = ""
  if Base.kind_at(e, pos + 2) == "comma"
    mixed = "write the alias and the names on two import lines"
  end

  after_from = try expect_word(e, pos + 2, "from", mixed)
  after_path = try expect_import_path(e, after_from)
  stop = try Base.expect(e, after_path, "NL", "a newline after import", false)
  alias = some(e.tokens[pos + 1].lexeme)
  node = Ast.Decl.Import(
    Ast.ImportDecl(
      id: ids,
      path: Base.token_text(e.tokens[after_from]),
      alias: alias,
      names: [],
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, ids)
end

# import {A, B as C} from "path"
def parse_import_names(e: Base.Env, pos: Int, ids: Int) -> Result[DeclAt]
  listed = try parse_import_list(e, pos + 2)
  after_from = try expect_word(e, listed.pos, "from", "")
  after_path = try expect_import_path(e, after_from)
  stop = try Base.expect(e, after_path, "NL", "a newline after import", false)
  node = Ast.Decl.Import(
    Ast.ImportDecl(
      id: ids,
      path: Base.token_text(e.tokens[after_from]),
      alias: none,
      names: listed.nodes,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, ids)
end

# The position after the name token with this text (from, as). help is "" for none.
def expect_word(e: Base.Env, at: Int, word: String, help: String) -> Result[Int]
  return ok(at + 1) if e.tokens[at].kind == "name" and e.tokens[at].lexeme == word

  message = "expected #{word}, found #{Base.describe(e.tokens[at])}"
  return error(Base.unexpected(e, at, message)) if help == ""

  error(Base.unexpected_help(e, at, message, help))
end

# The entries after "{": one or more, a trailing comma allowed, then "}".
def parse_import_list(e: Base.Env, at: Int) -> Result[ImportNamesAt]
  if Base.kind_at(e, at) == "right-brace"
    return error(
      Base.unexpected_help(
        e,
        at,
        "expected an imported name, found #{Base.describe(e.tokens[at])}",
        "name at least one export, as in import {name} from \"path\"",
      ),
    )
  end

  nodes: List[Ast.ImportName] = []
  cursor = at
  looping = true
  while looping
    entry = try parse_import_name(e, cursor)
    nodes = nodes.push(entry.node)
    cursor = entry.pos
    kind = Base.kind_at(e, cursor)
    if kind == "comma"
      cursor += 1
      if Base.kind_at(e, cursor) == "right-brace"
        cursor += 1
        looping = false
      end
    elsif kind == "right-brace"
      cursor += 1
      looping = false
    else
      message = "expected \",\" or \"}\", found #{Base.describe(e.tokens[cursor])}"
      return error(Base.unexpected_help(e, cursor, message, "separate names with commas: import {a, b} from \"path\""))
    end
  end

  ok(ImportNamesAt(nodes: nodes, pos: cursor))
end

# An exported name, then optionally `as` and the local name. The original always comes first, so `{as}` imports a
# function called as.
def parse_import_name(e: Base.Env, at: Int) -> Result[ImportNameAt]
  after_name = try import_word(e, at, "an imported name")
  original = e.tokens[at]
  if e.tokens[after_name].kind == "name" and e.tokens[after_name].lexeme == "as"
    after_local = try import_word(e, after_name + 1, "a local name")
    local = e.tokens[after_name + 1]
    return ok(
      ImportNameAt(
        node: Ast.ImportName(name: original.lexeme, local: local.lexeme, span: original.span, local_span: local.span),
        pos: after_local,
      ),
    )
  end

  ok(
    ImportNameAt(
      node: Ast.ImportName(
        name: original.lexeme,
        local: original.lexeme,
        span: original.span,
        local_span: original.span,
      ),
      pos: after_name,
    ),
  )
end

# A name or a type name; a name may end in ? or !, as a function does.
def import_word(e: Base.Env, at: Int, description: String) -> Result[Int]
  kind = Base.kind_at(e, at)
  return ok(at + 1) if kind == "name" or kind == "type-name"

  error(Base.found(e, at, description))
end

# `export` followed by a type name and a dot is a re-export. Before a declaration `export` is refused (no_export), so a
# constant (a type name and `=` or `:`) after it is not a clash.
def reexport_start?(e: Base.Env, at: Int) -> Bool
  Base.kind_at(e, at) == "export" and Base.kind_at(e, at + 1) == "type-name" and Base.kind_at(e, at + 2) == "dot"
end

# export Alias.name, or export Alias.TypeName: no `as`, no wildcard (docs/grammar/05b-modules.md).
def parse_reexport(e: Base.Env, pos: Int, ids: Int) -> Result[DeclAt]
  alias = e.tokens[pos + 1]
  kind = Base.kind_at(e, pos + 3)
  return error(Base.found(e, pos + 3, "a name to re-export")) if kind != "name" and kind != "type-name"

  member = e.tokens[pos + 3]
  stop = try Base.expect(e, pos + 4, "NL", "a newline after export", false)
  node = Ast.Decl.Reexport(
    Ast.ReexportDecl(
      id: ids,
      alias: alias.lexeme,
      name: member.lexeme,
      alias_span: alias.span,
      name_span: member.span,
      span: Base.span_from(e, pos, stop),
    ),
  )

  decl_at(node, stop, ids)
end

# The blank line rule: right after a declaration other than an import, the next token must not start a declaration, an
# import or a doc block (PARSE-MISSING-BLANK-LINE), before the newlines are skipped. A constant may follow a constant,
# and a one-line def a one-line def. The first doc block of a file, followed by a blank line, is the module doc.
def parse_program(e: Base.Env, first_id: Int) -> Result[Ast.Program]
  mark = try parse_file_mark(e)
  body = try parse_body(e, mark.pos, first_id, false)
  span = Base.span_from(e, 0, body.pos)
  ok(
    Ast.Program(
      id: body.ids,
      declarations: body.declarations,
      module_doc: body.module_doc,
      span: span,
      private_mark: body.private_mark,
      file_mark: mark.node,
    ),
  )
end

# `@Native(pure, file)` as the first lines of the file, with a blank line after it, or no node and the position of the
# first token. An attribute with no `file` there belongs to the declaration below it, as anywhere else.
def parse_file_mark(e: Base.Env) -> Result[FileMarkAt]
  start = Base.skip_newlines(e, 0)
  unmarked = FileMarkAt(node: none, pos: 0)
  return ok(unmarked) if e.tokens[start].kind != "at" or e.tokens[start + 1].lexeme != Ast.NATIVE_MARK

  parsed = try parse_attribute(e, start)
  return ok(unmarked) if !file_mark?(parsed.node)

  kind = e.tokens[parsed.pos].kind
  if kind != "NL" and kind != "EOF"
    message = "expected a blank line after the mark of the file"
    return error(Base.bail(e, parsed.pos, "PARSE-MISSING-BLANK-LINE", message, Diag.Help.NoHelp))
  end

  ok(FileMarkAt(node: some(parsed.node), pos: parsed.pos))
end

# Whether an attribute is the mark of a whole file.
def file_mark?(attribute: Ast.Attribute) -> Bool
  attribute.name == Ast.NATIVE_MARK and attribute.args.any? do |arg: Ast.AttributeArg| arg.name == "file" end
end

# The declarations from `start` to the end of the file, or for a module block (`nested`) to the `end` that closes it,
# which is left for the caller. A module block holds no import, re-export, extern block or other module block.
def parse_body(e: Base.Env, start: Int, first_id: Int, nested: Bool) -> Result[BodyAt]
  declarations: List[Ast.Decl] = []
  module_doc: Optional[String] = none
  private_mark: Optional[Ast.PrivateMark] = none
  after_private = false
  after_import = false
  after_declaration = false
  after_constant = false
  after_one_line = false
  cursor = start
  next_id = first_id
  looping = true
  while looping
    kind = e.tokens[cursor].kind
    # Imports and re-exports may follow each other directly, but `private` comes after a blank line.
    if after_import and private_start?(e, cursor)
      return error(
        Base.bail(e, cursor, "PARSE-MISSING-BLANK-LINE", "expected a blank line before private", Diag.Help.NoHelp),
      )
    end

    if (
      after_declaration and
      (declaration_start?(e, cursor) or kind == "import" or kind == "DOC" or private_start?(e, cursor)) and
      !(after_constant and constant_follows?(e, cursor)) and
      !(after_one_line and one_line_def_follows?(e, cursor))
    )
      message = "expected a blank line after the end of a declaration"
      if after_private
        message = "expected a blank line after private"
      end

      return error(Base.bail(e, cursor, "PARSE-MISSING-BLANK-LINE", message, Diag.Help.NoHelp))
    end

    cursor = Base.skip_newlines(e, cursor)
    kind = e.tokens[cursor].kind
    after_declaration = false
    after_constant = false
    after_one_line = false
    after_private = false
    after_import = false
    if kind == "EOF" or (nested and kind == "end")
      looping = false
    elsif (
      nested and
      (kind == "import" or reexport_start?(e, cursor) or extern_start?(e, cursor) or host_start?(e, cursor))
    )
      return error(
        Base.unexpected_help(
          e,
          cursor,
          "a module block holds no import, re-export, extern block or host module",
          "write it at the top level of the file, outside the module block",
        ),
      )
    elsif nested and nested_module_at(e, cursor) >= 0
      return error(
        Base.bail(
          e,
          nested_module_at(e, cursor),
          "PARSE-NESTED-MODULE",
          "a module block cannot be inside another module block",
          Base.hint("write each module block at the top level of the file"),
        ),
      )
    elsif (
      !nested and
      kind == "DOC" and
      declarations.size == 0 and
      doc_block(e.tokens[cursor]).next == "blank" and
      module_doc_absent?(module_doc)
    )
      module_doc = some(doc_block(e.tokens[cursor]).text)
      cursor += 1
    elsif kind == "import"
      parsed = try parse_import(e, cursor, next_id)
      declarations = declarations.push(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
      after_import = true
    elsif reexport_start?(e, cursor)
      parsed = try parse_reexport(e, cursor, next_id)
      declarations = declarations.push(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
      after_import = true
    elsif private_start?(e, cursor)
      if private_mark.some?
        return error(
          Base.bail(
            e,
            cursor,
            "PARSE-SECOND-PRIVATE",
            "a file or module block has one private line",
            Base.hint("everything after the first private is private already: remove this one"),
          ),
        )
      end

      private_mark = some(Ast.PrivateMark(index: declarations.size, span: e.tokens[cursor].span))
      cursor += 1
      if Base.kind_at(e, cursor) == "NL"
        cursor += 1
      end

      after_declaration = true
      after_private = true
    elsif extern_start?(e, cursor)
      block = try parse_extern_block(e, cursor, next_id)
      declarations = declarations.concat(block.nodes)
      cursor = block.pos
      next_id = block.ids
      after_declaration = true
    elsif declaration_start?(e, cursor) or kind == "DOC"
      taken = try documented(e, cursor, "declaration")
      if nested and host_start?(e, taken.pos)
        return error(
          Base.unexpected_help(
            e,
            taken.pos,
            "a module block holds no host module",
            "write it at the top level of the file, outside the module block",
          ),
        )
      end

      parsed = try parse_attributed(e, taken.pos, next_id, taken.doc)
      declarations = declarations.push(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
      after_declaration = true
      after_constant = constant?(parsed.node)
      after_one_line = one_line_def?(parsed.node)
    else
      return error(
        Base.bail(
          e,
          cursor,
          "PARSE-TOP-LEVEL-STATEMENT",
          "expected a top-level declaration (def, struct, enum, type alias, constant, or import), " +
          "found #{Base.describe(e.tokens[cursor])}",
          Base.hint(top_level_help(e.tokens[cursor])),
        ),
      )
    end
  end

  public_count = declarations.size
  case private_mark
    some(mark) -> public_count = mark.index
    none -> public_count = declarations.size
  end

  published = publish(declarations, public_count, next_id)
  declarations = published.nodes
  next_id = published.ids

  ok(BodyAt(declarations: declarations, module_doc: module_doc, pos: cursor, ids: next_id, private_mark: private_mark))
end

# `private` alone on its line, at the level of the declarations of a file or a module block, starts the private part.
# It is a plain name, so a function or a local called private still works.
def private_start?(e: Base.Env, at: Int) -> Bool
  next = Base.kind_at(e, at + 1)
  e.tokens[at].kind == "name" and e.tokens[at].lexeme == "private" and (next == "NL" or next == "EOF")
end

# `export` before a declaration is refused: a declaration is public unless it comes after `private`.
def no_export(e: Base.Env, at: Int) -> Result[Void]
  return ok() if e.tokens[at].kind != "export"

  error(
    Base.unexpected_help(
      e,
      at,
      "export before a declaration",
      "remove export, and put what must stay private after a private line: a declaration is public otherwise",
    ),
  )
end

# The declarations of a scope, public before `index` (every one of a scope with no `private`): each one that is not an
# import or a re-export becomes an ExportDecl, with node ids from `ids` on (after every id of the scope, so they stay
# unique). The ExportDecl takes the doc and the span of the declaration, which keeps its doc too.
def publish(declarations: List[Ast.Decl], index: Int, ids: Int) -> DeclsAt
  nodes: List[Ast.Decl] = []
  next_id = ids
  at = 0
  for decl in declarations
    node = decl
    if at < index
      case decl
        Ast.Decl.Import(_) -> node = decl
        Ast.Decl.Reexport(_) -> node = decl
        Ast.Decl.Constant(inner) -> node = Ast.Decl.Constant(inner.with(exported: true))
        _ ->
          node = Ast.Decl.Export(
            Ast.ExportDecl(id: next_id, declaration: decl, doc: Ast.doc_of(decl), span: Ast.decl_span(decl)),
          )

          next_id += 1
      end
    end

    nodes = nodes.push(node)
    at += 1
  end

  DeclsAt(nodes: nodes, pos: 0, ids: next_id)
end

def constant?(decl: Ast.Decl) -> Bool
  case decl
    Ast.Decl.Constant(_) -> true
    _ -> false
  end
end

# A one-line def (`def name() -> Type = value`), public or private.
def one_line_def?(decl: Ast.Decl) -> Bool
  case decl
    Ast.Decl.Function(node) -> node.expression
    _ -> false
  end
end

def module_doc_absent?(doc: Optional[String]) -> Bool = doc.none?

def entry_items(e: Base.Env, first_id: Int) -> Result[List[EntryItem]]
  items: List[EntryItem] = []
  cursor = Base.skip_newlines(e, 0)
  next_id = first_id
  while e.tokens[cursor].kind != "EOF"
    start = cursor
    declaration: Optional[Ast.Decl] = none
    statement: Optional[Ast.Stmt] = none
    if e.tokens[cursor].kind == "import"
      parsed = try parse_import(e, cursor, next_id)
      declaration = some(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
    elsif declaration_start?(e, cursor) or e.tokens[cursor].kind == "DOC"
      taken = try documented(e, cursor, "declaration")
      parsed = try parse_attributed(e, taken.pos, next_id, taken.doc)
      declaration = some(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
    else
      parsed = try parse_statement(Base.with_depth(e, 0), cursor, next_id)
      statement = some(parsed.node)
      cursor = parsed.pos
      next_id = parsed.ids
    end

    last = cursor - 1
    while last > start and e.tokens[last].kind == "NL"
      last -= 1
    end

    items = items.push(
      EntryItem(declaration: declaration, statement: statement, span: Base.span_from(e, start, last + 1)),
    )

    cursor = Base.skip_newlines(e, cursor)
  end

  ok(items)
end
