import Types from "../syntax/types"
import Model from "builtin_model"

ROWS: List[Model.Builtin] = [
  Model.Builtin(
    name: "ActorInbox.set",
    parameters: [
      Model.Named(name: "channel", type: Types.Type.Channel(Types.Type.Var("T"))),
      Model.Named(name: "task", type: Types.Type.Task(Types.Type.Result(Types.Type.Void))),
    ],
    result: Types.Type.Void,
    rule: Model.Rule.ChannelTarget,
    implementation: "ActorInbox.set",
    effects: ["concurrency"],
    description: "Internal to std/actor: keep the channel as the inbox of the actor task.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "ActorInbox.get",
    parameters: [],
    result: Types.Type.Optional(Types.Type.Channel(Types.Type.Var("T"))),
    rule: Model.Rule.ActorInbox,
    implementation: "ActorInbox.get",
    effects: ["concurrency"],
    description: "Internal to std/actor: the inbox that ActorInbox.set kept in the running task, if any.",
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
]
