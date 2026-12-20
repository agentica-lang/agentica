import Types from "../syntax/types"
import Model from "builtin_model"

START = Model.Builtin(
  name: "GC.start",
  parameters: [],
  result: Types.Type.Void,
  rule: Model.Rule.Plain,
  implementation: "GC.start",
  effects: ["gc"],
  description: "Run a full garbage collection and return free heap pages to the system.",
  alternatives: [],
)

ROWS: List[Model.Builtin] = [
  START,
  START.with(name: "GC.collect"),
  Model.Builtin(
    name: "GC.stat",
    parameters: [],
    result: Types.Type.Struct("GC.Stat", []),
    rule: Model.Rule.Plain,
    implementation: "GC.stat",
    effects: ["gc"],
    description: "Read the collection count and the mapped heap and free bytes of the program.",
    alternatives: [],
  ),
]
