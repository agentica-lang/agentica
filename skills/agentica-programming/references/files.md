# Files and paths

`File`, `Dir` and `Path` are reserved; `File.Handle` and `File.Info` are members
of `File`. The interpreter uses the host user's filesystem permissions. With
`--deny-fs` (or `--sandbox`) every call here but `Path.join`, and
`Lazy.write_lines` and `Lazy.write_bytes`, returns an error starting `denied:
--deny-fs`.

```text
File.open(path: String, mode: String = "read", timeout_ms: Int = 30000) -> Result[File.Handle]
File.open(path: String, mode: String = "read", timeout_ms: Int = 30000) do |f| ... end -> Result[T]
File.read_bytes(handle: File.Handle, max_bytes: Int, timeout_ms: Int = 30000) -> Result[Bytes]
File.read_line(handle: File.Handle, timeout_ms: Int = 30000) -> Result[String]
File.seek(handle: File.Handle, offset: Int, timeout_ms: Int = 30000) -> Result[Void]
File.write(handle: File.Handle, text: String, timeout_ms: Int = 30000) -> Result[Void]
File.write_bytes(handle: File.Handle, bytes: Bytes, timeout_ms: Int = 30000) -> Result[Void]
File.flush(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Void]
File.sync(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Void]   # flush, then fdatasync
File.truncate(handle: File.Handle, size: Int, timeout_ms: Int = 30000) -> Result[Void]   # flush, then cut or zero-extend
File.close(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Void]
File.each_line(path: String, buffer_bytes: Int = 65536, timeout_ms: Int = 30000) do |line| ... end -> Result[Void]
File.foreach(path: String, buffer_bytes: Int = 65536, timeout_ms: Int = 30000) -> Lazy[String]   # lazy.md
Lazy.write_lines(lazy: Lazy[String], path: String, timeout_ms: Int = 30000) -> Result[Void]   # lazy.md
File.read_text(path: String, timeout_ms: Int = 30000) -> Result[String]
File.binread(path: String, timeout_ms: Int = 30000) -> Result[Bytes]   # whole file, max 16 MiB, one pool job
File.sha256(path: String, timeout_ms: Int = 30000) -> Result[Bytes]
File.write_text(path: String, text: String, timeout_ms: Int = 30000) -> Result[Void]
File.replace(path: String, data: Bytes, timeout_ms: Int = 30000) -> Result[Void]
File.copy(from: String, to: String, timeout_ms: Int = 30000) -> Result[Void]
File.append_text(path: String, text: String, timeout_ms: Int = 30000) -> Result[Void]
File.stat(path: String, timeout_ms: Int = 30000) -> Result[File.Info]
File.lstat(path: String, timeout_ms: Int = 30000) -> Result[File.Info]
File.chmod(path: String, mode: Int, timeout_ms: Int = 30000) -> Result[Void]
File.symlink(target: String, link: String, timeout_ms: Int = 30000) -> Result[Void]
File.readlink(path: String, timeout_ms: Int = 30000) -> Result[String]
File.try_lock(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Bool]
Dir.list(path: String, timeout_ms: Int = 30000) -> Result[List[String]]
Dir.mkdir(path: String, timeout_ms: Int = 30000) -> Result[Void]
Dir.mkdir_private(path: String, timeout_ms: Int = 30000) -> Result[Void]
Dir.sync(path: String, timeout_ms: Int = 30000) -> Result[Void]   # fsync of the folder; Windows: check only
Path.cwd() -> Result[String]
Path.join(list: List[String]) -> Result[String]
Path.resolve(path: String) -> Result[String]
Path.real(path: String) -> Result[String]
Path.remove(path: String, timeout_ms: Int = 30000) -> Result[Void]
Path.rename(from: String, to: String, timeout_ms: Int = 30000) -> Result[Void]
Path.replace(from: String, to: String, timeout_ms: Int = 30000) -> Result[Void]
```

Every `timeout_ms` above may be left out (default 30000). `File.open(path)`
also reads, and `each_line` and `foreach` default `buffer_bytes` to 65536.

## Opening and reading

- Calls accept regular files, symlinks to them, and FIFOs, pipes and devices
  that can wait (their calls wait on the event loop). They reject directories, a
  missing path for a read, and a path that reopens a pipe the VM made for itself
  (`/proc/self/fd/N`, `/dev/fd/N`). On Windows they accept only regular files
  (and folders where a folder is meant).
- Modes: `read` needs an existing non-directory; `write` creates or truncates;
  `append` creates or appends; `create_private` creates a new write-only file
  only you can use and fails if the path exists (a dangling link too; it never
  follows a link). Unix: mode 0600. `temp` is `create_private` that removes
  the file when the handle closes (also when its task is cancelled or ends, or
  the run ends) unless its path no longer names that file: write, then
  `Path.replace(path, final)` while open, then close. SIGKILL or a crash leaves
  the file.
- Text is strict UTF-8. Whole-text helpers and each stream read or write are
  limited to 1 MiB. `read_bytes` takes 1..1048576 bytes and returns empty bytes
  at EOF; `write_bytes` takes at most 1048576 bytes (`bytes.md`).
- `File.sha256` hashes a whole regular file with SHA-256 and returns the 32
  digest bytes as a `Bytes`, as `OpenSSL.Digest.sha256` does
  (`OpenSSL.Digest.hexencode` for hex). It has no 1 MiB cap; a missing path, a
  directory, a FIFO, pipe or device is an error. No snapshot: hash a temporary
  file, then `Path.rename` it into place.
- `read_line` removes LF or CRLF and accepts a final unterminated line. EOF
  before any line, or invalid UTF-8, is an error.
- `File.seek(handle, offset)` moves a read handle to `offset` bytes from the
  start; the next read starts there. Past the end, the next `read_bytes`
  gives empty bytes. A negative offset halts (`RUNTIME-INDEX-OUT-OF-RANGE` at
  the offset); a handle not open for reading, a pipe, FIFO or terminal is an
  error Result.
- `File.stat` follows symlinks and returns `File.Info(kind: String, size_bytes:
  Int, modified_seconds: Int, mode: Int, user_id: Int, group_id: Int)`;
  directory sizes are zero; `mode` is the permission bits with setuid, setgid
  and sticky (384 is `rw-------`). On Windows `mode` is only the read-only
  attribute and `user_id` and `group_id` are always 0. `kind` is Ruby's
  `File::Stat#ftype` name: `"file"` (regular only), `"directory"`, `"link"`,
  `"fifo"`, `"socket"`, `"characterSpecial"`, `"blockSpecial"` or `"unknown"`.
  `File.lstat` does not follow a final symlink: `kind` is `"link"`.
- `File.chmod(path, mode, ms)` sets the permission bits of a file or directory
  (a symlink is followed); `mode` is octal, so write `0o755` (`755` is
  `0o1363`), 0 to 4095, else an `argument` error. Windows keeps only the owner
  write bit of a file, as the read-only attribute (`File.stat` then gives 438
  or 292); a folder's attribute is not enforced there.
- `File.symlink(target, link, ms)` makes the symlink `link` with the text
  `target` (a relative text is read from the folder of `link`; it may name
  nothing). It never replaces: an existing `link` is `io.exists`. Windows needs
  Developer Mode or an administrator, else `io.unsupported`; make a folder
  target first; a Windows target starting `\\.\` or `\\?\` is an `argument`
  error. `File.readlink(path, ms)` gives the text (`io.failed` for a path that
  is not a link; `text.encoding` when the text is not UTF-8; Windows shows `/`
  for `\`). A link is told by `File.lstat(path).unwrap!.kind == "link"`.
- `Dir.list` returns immediate entry names sorted by name. `Dir.mkdir` creates
  parents and succeeds if the directory exists. `Dir.mkdir_private` makes one
  directory only you can use and fails if the path exists or the parent is
  missing (Unix: mode 0700).
- `File.try_lock(handle, ms)` takes an exclusive lock on an open regular file
  without waiting: `ok(true)` if taken, `ok(false)` if another handle or process
  holds it (a pipe, FIFO or device such as `/dev/null` is an error). It ends
  when the handle closes or the program ends; there is no unlock; repeat calls
  on the same handle succeed. Unix locks are advisory (`flock`); on Windows the
  OS also rejects reads and writes through other handles while it is held.
- `Path.remove` deletes a file, a symlink itself, or a directory with all it
  holds, never following a symlink (a link inside is removed as a link). A
  missing path is `ok()`. It refuses a filesystem root, a trailing separator,
  `.` or `..` as the final component, and trees deeper than 128 levels. A
  failure inside the tree names the entry that failed; what went before stays
  removed. Unix removal crosses mount points like `rm -rf`. A timeout gives an
  error but does not stop a removal in progress.
- `File.replace(path, data, ms)` swaps an existing regular file for at most
  16 MiB of bytes in one rename: a reader never sees a part or no file. It keeps
  the permission bits and writes through a symlink, which stays a link. A
  missing file is an error; Windows refuses a read-only one. It ignores a
  failed flush of the folder: `Dir.sync` the folder for durability.
- `File.copy(from, to, ms)` copies a regular file of any size with its
  permission bits (not setuid, setgid or sticky), in one rename: `to` is
  replaced or made, a symlink at `to` is followed and stays a link, a directory
  is `io.is_directory`, a FIFO or device `io.exists`; a failure, a timeout or
  the end of the program leaves `to` as it was. The error `details` hold `from`
  and `to`. Windows refuses a read-only `to`.
- `Path.rename(from, to, ms)` moves a file, a symlink (as a link) or a directory
  to a path that does not exist, atomically: an existing target, even an empty
  directory, is an error and never replaced, so racing programs get one winner.
  Both paths must be on one file system. It does not flush the folder:
  `Dir.sync` the folder of `to` for durability. On Windows it can fail for a
  moment while a `Path.remove` is deleting `to` or its folder: try again.
- `Path.replace(from, to, ms)` renames the regular file `from` over `to` in one
  step: a file or a symlink (the link itself) at `to` is
  replaced, a directory is an `io.is_directory` error, and `from` is synced
  first. Write a new file beside `to`, then replace it, to swap a file whole:
  write `NAME.part`, `Path.replace` it, and remove the `.part` on any failure
  (`Path.rename` never replaces, so a second save fails). Test saving twice
  into one folder. A failed flush of the folder after the rename (an I/O
  error) is an error, though `to` already names the new file; a folder it
  cannot read, or one with no flush, gives `ok`.
- `Path.join` uses host path rules. `Path.resolve` makes a lexical absolute path
  without resolving symlinks. `Path.cwd` and `Path.resolve` give no trailing `/`
  except at a root; `resolve` keeps one only when the path ends in `/`.
  `Path.real` resolves every symlink like POSIX
  `realpath`: the path must exist, and it has no timeout argument. Windows
  fails on absolute paths of 260 characters or more unless `LongPathsEnabled`
  is 1.

## A handle for one block

`File.open(path, mode, ms) do |f| ... end` is the way to read or write through a
handle: it opens the file, calls the block with the handle and closes it with
`File.close(f, ms)` when the block ends. Open and close by hand only a handle
that outlives one block (one shared with tasks).

```agentica
def read_lines(path: String) -> Result[List[String]]
  File.open(path, "read", 1000) do |f|
    lines: List[String] = []
    line = File.read_line(f)
    while line.ok?
      lines = lines.push(line.unwrap!)
      line = File.read_line(f)
    end
    ok(lines)
  end
end
```

- The block gives `Result[T]` and `try` works in it; `T` comes from the
  expected type of the call, else from the block. A block that only gives
  `error(...)` needs the type, else that `error(...)` is `CHECK-RESULT-TYPE`:
  `r: Result[Int] = File.open(...) do ... end`.
- `ms` limits the open and the close, each on its own, not the block. A failed
  open is the call's error, and the block does not run.
- The close runs after `ok`, `error`, an early `return` and a failed `try`.
  After `ok(v)` the call gives `ok(v)`, or the close error (the close writes
  pending data); after an error it gives that error and drops a close error.

## Streaming lines

`File.each_line` opens `path` and calls the block once per line without reading
the whole file. The block returns `Result[Void]`: `ok()` continues; an
`error(...)` stops the call and becomes its result. `try` and `return
error(...)` work inside it.

- A line with its terminator is at most `buffer_bytes` (1024..16777216), else
  `RUNTIME-INVALID-COUNT` at that argument before the file opens. A longer line
  gives `error("filesystem: line exceeds buffer_bytes")`.
- `timeout_ms` bounds each read, the open and the close, not the whole call; it
  must be positive, else an error Result.
- LF and CRLF are removed and a final unterminated line is passed. Invalid UTF-8
  ends the call with an error. The file closes on every return path.
- For steps over the lines use `File.foreach` (`lazy.md`).

## Ownership and closing

- A file belongs to the task that opened it. The VM closes it, flushing its
  output, when that task returns, crashes or is cancelled (`tasks.md`).
- `close` flushes and is idempotent. `flush` and `close` return Results.
- Output is buffered (4096 bytes per handle) until it overflows, `File.flush`,
  `File.close` or the end of the run, so a write error may show up late.
- `flush` and `close` hand the data to the OS only; `File.sync` also waits until
  it is on the disk (a write handle; a pipe or FIFO is an error).
- A file made, removed or renamed lasts a power loss only after `Dir.sync` of
  its folder. `File.truncate` keeps the position: an `"append"` handle writes
  at the new end; follow it with `File.sync`.

## Timeouts

- Timeouts are positive milliseconds and include waiting for the handle's lock.
- A timeout during active I/O closes that handle (later calls say it is closed);
  a timeout only waiting for the lock leaves it open.
- Calls on regular files, DNS lookups and TLS certificate loading share one
  thread pool of 4 threads; set `UV_THREADPOOL_SIZE` before the program starts.

## End of run and signals

At the end of a run the VM closes every open file and waits for pending writes
and the stdout and stderr buffers, at most 30000 ms. `--flush-timeout MS`, or
`AGENTICA_FLUSH_TIMEOUT_MS` (the flag wins), sets that wait. When time runs out
the run ends with the same exit code and one stderr warning line, `agentica:
file data may not be written: ...`. `SIGINT`, `SIGTERM` and `SIGHUP` end the
same way: files are written, then the VM ends by the signal (`processes.md`).
