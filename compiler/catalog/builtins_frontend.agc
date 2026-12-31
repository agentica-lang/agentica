import Types from "../syntax/types"
import Model from "builtin_model"

ROWS: List[Model.Builtin] = [
  Model.Builtin(
    name: "FrontEnd.hand_off",
    parameters: [
      Model.Named(name: "program", type: Types.Type.Bytes),
      Model.Named(name: "options", type: Types.Type.List(Types.Type.String)),
      Model.Named(name: "arguments", type: Types.Type.List(Types.Type.String)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "FrontEnd.hand_off.bytes",
    effects: ["process"],
    description: (
      "Front end only: hand the compiled program, the VM options and the program arguments to the VM, which ends " +
      "this run and runs the program in a new one; it returns an error only when an argument cannot be passed on " +
      "(a program too large to load, or a character 0 in a word). Any other program fails with " +
      "RUNTIME-FRONT-END-ONLY."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "FrontEnd.kernel_image",
    parameters: [Model.Named(name: "library", type: Types.Type.String)],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "FrontEnd.kernel_image",
    effects: ["process"],
    description: (
      "Front end only: the code of the library of kernels at a path, as one block that runs at any address, after " +
      "three 32-bit words of the machine: its size and the offsets in it of agentica_aot and agentica_aot_fill. " +
      "A library that needs a loader or is of another contract is an error with the reason. Any other program " +
      "fails with RUNTIME-FRONT-END-ONLY."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "FrontEnd.serve_session",
    parameters: [],
    result: Types.Type.Void,
    rule: Model.Rule.Plain,
    implementation: "FrontEnd.serve_session",
    effects: ["process"],
    description: (
      "Session child only: the main loop of `agentica run --session`, the child of a session of " +
      "std/code. It reads each entry on the parent channel, loads the session's program over the " +
      "running one, runs the entry as a task and answers one JSON line, until the channel ends. Any other " +
      "program fails with RUNTIME-FRONT-END-ONLY."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "FrontEnd.spawn_session",
    parameters: [
      Model.Named(name: "command", type: Types.Type.String),
      Model.Named(name: "options", type: Types.Type.List(Types.Type.String)),
      Model.Named(name: "json", type: Types.Type.Bool),
    ],
    result: Types.Type.Result(Types.Type.Opaque("Process")),
    rule: Model.Rule.Plain,
    implementation: "FrontEnd.spawn_session",
    effects: ["subprocess"],
    description: (
      "Front end only: start the child of a session of std/code, `command run --session --driver-pid PID " +
      "options... -`, with the parent channel; it ends when the front end does. Its stdin is a pipe, and its " +
      "stdout and stderr are both the front end's stdout. It leads its own process group where the system has " +
      "them. `json` has no use: the seed of the build (bootstrap/stage0.agcb) knows the builtin with it. Any " +
      "other program fails with RUNTIME-FRONT-END-ONLY."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "FrontEnd.std_source",
    parameters: [Model.Named(name: "path", type: Types.Type.String)],
    result: Types.Type.Result(Types.Type.String),
    rule: Model.Rule.Plain,
    implementation: "FrontEnd.std_source",
    effects: ["process"],
    description: (
      "Front end only: the text of an embedded std/ source, by its path in stdlib/ such as queue.agc or " +
      "bdd/gherkin.agc; an unknown path is an error. Any other program fails with RUNTIME-FRONT-END-ONLY."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "FrontEnd.stdin_bytes",
    parameters: [],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "FrontEnd.stdin_bytes.bytes",
    effects: ["process"],
    description: (
      "Front end only: standard input as bytes, read to its end (a later call reads on from there); more than " +
      "16 MiB, or a read that fails, is an error. The front end has no input stream otherwise. Any other program " +
      "fails with RUNTIME-FRONT-END-ONLY."
    ),
    alternatives: [],
  ),
]
