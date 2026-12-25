## Runs the system `git` for the package commands (docs/grammar/05b-modules.md): the user's git config, SSH keys
## and credential helpers apply, and the front end keeps no tokens of its own. The arguments go straight to git with no
## shell. Standard input is closed at once, so git never waits for text from this process (git may still ask on a
## terminal, which the deadline below ends).

## What a run of git gave. `Exited` has the status, standard output as bytes (a blob is not text) and the standard
## error as text; `Missing` is a git that did not start; `Broken` is a git that started but whose output could not be
## read in time or in full (a deadline, or more output than the VM keeps).
enum Ran
  Exited(Int, Bytes, String)
  Missing(String)
  Broken(String)
end

## Runs `git` with `arguments` in the folder `dir`, so that it never looks for a repository around the working folder.
def run(arguments: List[String], dir: String) -> Ran
  spawned = Process.spawn_captured("git", arguments, Process.Options(chdir: dir, timeout_ms: START_TIMEOUT_MS))
  return Ran.Missing(spawned.message) if !spawned.ok?

  child = spawned.unwrap!
  _ = Process.close_stdin(child, CLOSE_TIMEOUT_MS)
  ran = finish(child)
  Process.close(child)
  ran
end

private

# The deadline of each read and of the wait for the exit, in milliseconds: a fetch of a large repository is slow.
GIT_TIMEOUT_MS = 300_000
START_TIMEOUT_MS = 10_000
CLOSE_TIMEOUT_MS = 5_000
# Standard output is read in pieces as it arrives. The VM keeps at most 1 MiB of output that was not read yet and then
# cuts the stream, so a read that waits for a big count would let a large blob overflow it.
CHUNK_BYTES = 65_536

# Reads standard output to its end, then standard error and the exit status. The pieces are joined once at the end.
def finish(child: Process) -> Ran
  pieces: List[Bytes] = []
  finished = false
  while !finished
    got = Process.read_bytes(child, CHUNK_BYTES, GIT_TIMEOUT_MS)
    return Ran.Broken(got.message) if !got.ok?

    finished = got.unwrap!.empty?
    pieces = pieces.push(got.unwrap!)
  end

  output = Process.output(child, GIT_TIMEOUT_MS)
  return Ran.Broken(output.message) if !output.ok?
  return Ran.Broken("git ended, but a program that it started holds its output") if !output.unwrap!.closed

  waited = Process.wait(child, GIT_TIMEOUT_MS)
  return Ran.Broken(waited.message) if !waited.ok?

  Ran.Exited(waited.unwrap!, Bytes.concat(pieces), output.unwrap!.stderr)
end
