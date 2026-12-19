import Types from "../syntax/types"
import Model from "builtin_model"

ROWS: List[Model.Builtin] = [
  Model.Builtin(
    name: "ActorInbox.spawn",
    parameters: [
      Model.Named(name: "function", type: Types.Type.Fn([Types.Type.Var("A")], Types.Type.Var("R"))),
      Model.Named(name: "handle", type: Types.Type.Var("A")),
      Model.Named(name: "inbox", type: Types.Type.Channel(Types.Type.Var("M"))),
    ],
    result: Types.Type.Task(Types.Type.Var("R")),
    rule: Model.Rule.TaskSpawnOwning,
    implementation: "ActorInbox.spawn",
    effects: ["concurrency"],
    description: "Internal to std/actor: spawn an actor task with its owned setup and inbox set.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "ActorInbox.get",
    parameters: [],
    result: Types.Type.Optional(Types.Type.Channel(Types.Type.Var("T"))),
    rule: Model.Rule.ActorInbox,
    implementation: "ActorInbox.get",
    effects: ["concurrency"],
    description: "Internal to std/actor: the inbox that ActorInbox.spawn kept in the task, if any.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "ActorInbox.send",
    parameters: [
      Model.Named(name: "address", type: Types.Type.Address(Types.Type.Var("M"))),
      Model.Named(name: "message", type: Types.Type.Var("M")),
      Model.Named(name: "timeout_ms", type: Types.Type.Int),
      Model.Named(name: "reply", type: Types.Type.Channel(Types.Type.Var("R"))),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "ActorInbox.send",
    effects: ["concurrency"],
    description: "Internal to std/actor: watch the reply channel on the inbox and send the message.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "ActorInbox.reply",
    parameters: [
      Model.Named(name: "reply", type: Types.Type.Channel(Types.Type.Var("R"))),
      Model.Named(name: "value", type: Types.Type.Var("R")),
    ],
    result: Types.Type.Bool,
    rule: Model.Rule.Plain,
    implementation: "ActorInbox.reply",
    effects: ["concurrency"],
    description: "Internal to std/actor: deliver the answer to a reply channel and close it.",
    alternatives: [],
  ),
]
