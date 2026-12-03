## The data types of the builtin catalog. The rows are builtins_<module>.agc, edited by hand.

import Types from "../syntax/types"

## The special checking rule of a builtin, the `rule` field of a catalog row. Plain is no rule: the arguments are
## checked against the parameters. The other variants name a special rule of the checker in CamelCase (a task spawn is
## TaskSpawn); a test compares the two lists. Prelude is a function written in Agentica in stdlib/prelude/ (its
## PreludeRow says which): the arguments are matched against the type variables of the row.
enum Rule
  Plain
  ActorInbox
  AddressSend
  AtsCall
  AtsNew
  BytesWrite
  ChannelAddress
  ChannelNew
  ChannelRecv
  ChannelSend
  ChannelTarget
  CodecDecode
  CodecEncode
  CodecMembers
  Error
  ErrorKind
  Format
  Identity
  JsonDecode
  JsonEncode
  JsonFrom
  JsonSchema
  ListAll
  ListAny
  ListAppend
  ListAt
  ListConcat
  ListCount
  ListEach
  ListFilter
  ListMap
  ListReduce
  ListRepeat
  ListReverse
  ListSet
  ListSize
  ListSort
  ListSortBy
  MapDelete
  MapGet
  MapGetDefault
  MapHas
  MapKeys
  MapPut
  MapSize
  MapValues
  NativeArena
  NativeCallback
  NativeClose
  NativeClosed
  NativeMemoryBlock
  NativeStruct
  NativeSynchronize
  Ok
  OkVoid
  OptionalNone
  OptionalSome
  Prelude
  ProfileMeasure
  ResultDefault
  ResultMessage
  ResultOk
  ResultUnwrap
  SetAdd
  SetCombine
  SetInclude
  SetNew
  SetQuery
  SetSubset
  SetToA
  Show
  TaskAwait
  TaskAwaitTimeout
  TaskMap
  TaskMonitor
  TaskSpawn
  TaskSpawnOwning
  TaskTarget
  TaskTrapExit
  TermDecode
  TermEncode
  TestEq
  TestResult
end

## The default value of a builtin parameter, a constant the call site can build with no code of its own (the same
## constants as the default of a user function, and an empty Bytes). Absent is no default. Whole, Real, Text and Flag
## are the literals of those types, Nothing is nil, EmptyBytes is `"".bytes`, None is `none` (an Optional),
## Variant holds "Enum.Variant" of a builtin enum whose variant has no payload, and Fields holds the name of a builtin
## record whose fields all have a default: the record those defaults build (`Process.Options()`).
enum Default
  Absent
  Whole(Int)
  Real(Float)
  Text(String)
  Flag(Bool)
  Nothing
  EmptyList
  EmptyMap
  EmptyBytes
  None
  Variant(String)
  Fields(String)
end

## A name with a type: a parameter of a builtin, or a field of a struct. Only a parameter of a builtin has a default;
## the lowering of a call that leaves out the trailing arguments with a default puts the default in their place, so the
## VM always gets every argument.
struct Named
  name: String
  type: Types.Type
  default: Default = Default.Absent
end

## One builtin. A name may have alternatives: other forms with a different number of parameters (ok(), Task.await with
## a timeout, Map.get with a default). A Plain or Prelude builtin with no alternative may instead give a default to its
## last parameters, as a user function does (builtins.agc `default_problem` lists the rules). implementation is the
## name of the VM builtin; effects are the capabilities it needs (stdout, network, ...).
struct Builtin
  name: String
  parameters: List[Named]
  result: Types.Type
  rule: Rule
  implementation: String
  effects: List[String]
  description: String
  alternatives: List[Builtin]
end

## A builtin record type, such as HttpWire.Request, with its fields in declaration order.
struct Record
  name: String
  fields: List[Named]
end

## One variant of an enum and the types of its payload.
struct Variant
  name: String
  payload: List[Types.Type]
end

## An enum with its type parameters and variants in declaration order. The builtin enums (Await, TaskExit) and, in the
## checker, the enums of the program have this shape.
struct EnumDef
  name: String
  parameters: List[String]
  variants: List[Variant]
end

## A type variable of a prelude function that only some types may take: the key of `group_by` is an Int or a String.
## what is how the message names the value ("a key"). The variables of a row that has no Limit take any type. With
## equality the variable may take any type that == compares (allowed is then empty), as the items of `include?` do.
struct Limit
  variable: String
  allowed: List[Types.Type]
  what: String
  equality: Bool = false
end

## What the checker and the lowering need to know about a prelude function besides its catalog row (the row of the
## same name). module is the stem of the prelude file with the body (stdlib/prelude/list.agc is "list"). The body is a
## function of that file: bodies maps the word of the type that selector (a limited variable) is bound to, such as
## "Int", to the function; a function that serves every allowed type has selector "" and the one entry "". With a
## selector, the entry "" serves the types that have no entry of their own.
struct PreludeRow
  name: String
  module: String
  limits: List[Limit]
  selector: String
  bodies: Map[String, String]
end
