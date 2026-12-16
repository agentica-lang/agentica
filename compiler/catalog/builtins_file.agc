import Types from "../syntax/types"
import Model from "builtin_model"

ROWS: List[Model.Builtin] = [
  Model.Builtin(
    name: "File.append_text",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "text", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.append_text",
    effects: ["filesystem"],
    description: "Append at most 1 MiB of UTF-8 text.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.chmod",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "mode", type: Types.Type.Int),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.chmod",
    effects: ["filesystem"],
    description: (
      "Set the permission bits (0 to 4095, with setuid, setgid and sticky) of the file or directory at path, " +
      "following a symbolic link; Windows keeps only the owner write bit, as the read-only attribute; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.chunks",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "size", type: Types.Type.Int, default: Model.Default.Whole(65536)),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Lazy(Types.Type.Bytes),
    rule: Model.Rule.Prelude,
    implementation: "",
    effects: [],
    description: (
      "Source: the bytes of a regular file in chunks of size bytes (1 to 16777216), the last one shorter; the " +
      "file opens when a terminal starts and closes before it returns; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.close",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.close",
    effects: ["filesystem"],
    description: "Flush and close a file handle idempotently.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.copy",
    parameters: [
      Model.Named(name: "from", type: Types.Type.String),
      Model.Named(name: "to", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.copy",
    effects: ["filesystem"],
    description: (
      "Copy the regular file from to a new file beside to, which takes the permission bits of from and is renamed " +
      "over to in one step, so a reader sees the old file or the whole copy; a link at to is replaced itself and a " +
      "directory there is an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.each_line",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "buffer_bytes", type: Types.Type.Int, default: Model.Default.Whole(65536)),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
      Model.Named(name: "block", type: Types.Type.Fn([Types.Type.String], Types.Type.Result(Types.Type.Void))),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.each_line",
    effects: ["filesystem"],
    description: (
      "Call the block once for each line of a file, in order, reading blocks of buffer_bytes (1024 to 16777216, " +
      "also the longest line); the block returns Result[Void] and an error stops the call; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.flush",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.flush",
    effects: ["filesystem"],
    description: "Hand the handle's buffered output to the OS; File.sync makes it durable.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.foreach",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "buffer_bytes", type: Types.Type.Int, default: Model.Default.Whole(65536)),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Lazy(Types.Type.String),
    rule: Model.Rule.Prelude,
    implementation: "",
    effects: [],
    description: (
      "Source: the lines of a file, read as File.each_line reads them; the file opens when a terminal starts and " +
      "closes before it returns; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.lstat",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Struct("File.Info", [])),
    rule: Model.Rule.Plain,
    implementation: "File.lstat",
    effects: ["filesystem"],
    description: "Like File.stat, but a symbolic link is described itself and has kind \"link\"; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.open",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "mode", type: Types.Type.String, default: Model.Default.Text("read")),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Opaque("File.Handle")),
    rule: Model.Rule.Plain,
    implementation: "File.open",
    effects: ["filesystem"],
    description: (
      "Open a regular file for read, write, append, create_private or temp with a deadline; create_private makes a " +
      "new file only the current user can use and fails when the path exists, and temp does the same and removes " +
      "the file when the handle closes unless its path was moved away; SIGKILL or a crash leaves it."
    ),
    alternatives: [
      Model.Builtin(
        name: "File.open",
        parameters: [
          Model.Named(name: "path", type: Types.Type.String),
          Model.Named(name: "mode", type: Types.Type.String, default: Model.Default.Text("read")),
          Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
          Model.Named(
            name: "block",
            type: Types.Type.Fn([Types.Type.Opaque("File.Handle")], Types.Type.Result(Types.Type.Var("A"))),
          ),
        ],
        result: Types.Type.Result(Types.Type.Var("A")),
        rule: Model.Rule.Prelude,
        implementation: "",
        effects: ["filesystem"],
        description: (
          "Open the file, call the block with the handle, and close the handle when the block ends, with ok or " +
          "error; gives the block's Result, or the close error after an ok block; VM only."
        ),
        alternatives: [],
      ),
    ],
  ),
  Model.Builtin(
    name: "File.read_bytes",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "max_bytes", type: Types.Type.Int),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "File.read_bytes.bytes",
    effects: ["filesystem"],
    description: "Read up to max_bytes; empty means EOF.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.read_line",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.String),
    rule: Model.Rule.Plain,
    implementation: "File.read_line",
    effects: ["filesystem"],
    description: "Read one bounded UTF-8 line, removing LF or CRLF.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.read_text",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.String),
    rule: Model.Rule.Plain,
    implementation: "File.read_text",
    effects: ["filesystem"],
    description: "Read and strictly decode at most 1 MiB of UTF-8 text.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.binread",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "File.binread",
    effects: ["filesystem"],
    description: "Read a whole file of at most 16 MiB as Bytes, in one step; VM only.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.readlink",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.String),
    rule: Model.Rule.Plain,
    implementation: "File.readlink",
    effects: ["filesystem"],
    description: (
      "Return the text of the symbolic link at path as it was made, whether or not it names something; a path that " +
      "is not a link is an error; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.replace",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "data", type: Types.Type.Bytes),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.replace",
    effects: ["filesystem"],
    description: (
      "Replace the existing regular file at path, after its symbolic links, with at most 16 MiB of data in one " +
      "step; the file keeps its permission bits and a link stays a link; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.seek",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "offset", type: Types.Type.Int),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.seek",
    effects: ["filesystem"],
    description: (
      "Move a read handle to offset bytes from the start; past the end the next read gives empty bytes; a negative " +
      "offset halts; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.sha256",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Bytes),
    rule: Model.Rule.Plain,
    implementation: "File.sha256.bytes",
    effects: ["filesystem"],
    description: (
      "Hash the whole file at path with SHA-256, streaming in fixed chunks, and return the 32 digest bytes; " +
      "VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.stat",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Struct("File.Info", [])),
    rule: Model.Rule.Plain,
    implementation: "File.stat",
    effects: ["filesystem"],
    description: (
      "Return the kind, byte size, modification time, permission bits and owner of a file, following symbolic " +
      "links."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.symlink",
    parameters: [
      Model.Named(name: "target", type: Types.Type.String),
      Model.Named(name: "link", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.symlink",
    effects: ["filesystem"],
    description: (
      "Make the symbolic link link whose text is target, which need not exist and is read from the folder of link " +
      "when relative; an existing path at link is an error, never replaced; io.unsupported on Windows without the " +
      "right to make links or where the system answers ENOTSUP; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.sync",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.sync",
    effects: ["filesystem"],
    description: (
      "Write the handle's buffered output and wait until the OS has the file's data on the disk (fdatasync); " +
      "the handle must be open for writing; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.truncate",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "size", type: Types.Type.Int),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.truncate",
    effects: ["filesystem"],
    description: (
      "Write the handle's buffered output, then cut the file to size bytes or extend it with zero bytes; the " +
      "handle must be open for writing; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.try_lock",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Bool),
    rule: Model.Rule.Plain,
    implementation: "File.try_lock",
    effects: ["filesystem"],
    description: (
      "Take an exclusive lock on the open regular file without waiting: ok(true) when taken, ok(false) when " +
      "another handle or process holds it; the lock lasts until the handle is closed or the process ends; VM only."
    ),
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.write",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "text", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.write",
    effects: ["filesystem"],
    description: "Write UTF-8 text, at most 1 MiB per call.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.write_bytes",
    parameters: [
      Model.Named(name: "handle", type: Types.Type.Opaque("File.Handle")),
      Model.Named(name: "bytes", type: Types.Type.Bytes),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.write_bytes.bytes",
    effects: ["filesystem"],
    description: "Write bytes, at most 1 MiB per call.",
    alternatives: [],
  ),
  Model.Builtin(
    name: "File.write_text",
    parameters: [
      Model.Named(name: "path", type: Types.Type.String),
      Model.Named(name: "text", type: Types.Type.String),
      Model.Named(name: "timeout_ms", type: Types.Type.Int, default: Model.Default.Whole(30000)),
    ],
    result: Types.Type.Result(Types.Type.Void),
    rule: Model.Rule.Plain,
    implementation: "File.write_text",
    effects: ["filesystem"],
    description: "Overwrite a file with at most 1 MiB of UTF-8 text.",
    alternatives: [],
  ),
]
