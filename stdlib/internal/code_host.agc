## What runs around a program of std/code, in the child process: the guest `main` runs in a task of its own, so its
## crash reaches this module, which tells the parent how the program ended.
##
## The parent's channel carries it. The parent sends a key first, which every line of this module starts with: the
## guest may write to the channel too, but cannot read the key, so it cannot write such a line. The end of the channel
## (the parent stops the program, or has ended) ends the run.

## What follows the key in the line that says that the program compiled and starts now.
STARTED = "started"

## The word after the key that asks the child to stay after the program's end until the parent stops it: the group of
## a child that has ended cannot be signalled.
STAY = "stay"

## How the program ended: the diagnostic that stopped it, with `code` "" for none.
struct Ending
  code: String = ""
  message: String = ""
  file: String = ""
  line: Int = 0
  column: Int = 0
end

## Runs `main` as the program.
def run(main: Fn[Void]) -> Void
  words = Process.parent_read_line(NEVER).unwrap_or("").split(" ")
  Task.spawn(&stop_with_parent)
  send(words[0], STARTED)
  inbox: Channel[TaskDown] = Channel.new(1)
  Task.monitor(Task.spawn(main), inbox) do |down| down end
  ending = ending_of(inbox.recv(NEVER).unwrap!)
  IO.flush()
  send(words[0], JSON.encode(ending))
  if words.size > 1
    Task.sleep(NEVER)
  elsif ending.code != ""
    System.exit(1)
  end
end

private

NEVER = 2_000_000_000

def stop_with_parent() -> Void
  _ = Process.parent_read_line(NEVER)
  System.exit(1)
end

def send(key: String, text: String) -> Void
  _ = Process.parent_send("#{key} #{text}\n", NEVER)
end

def ending_of(down: TaskDown) -> Ending
  if down.reason == TaskExit.Crashed
    return Ending(code: down.code, message: down.message, file: down.file, line: down.line, column: down.column)
  end

  case Task.unobserved_crash()
    ok(text) -> crash_of(text)
    error(_) -> Ending()
  end
end

# A crash that no task saw, from its text: `task crashed: CODE at FILE:LINE:COLUMN: MESSAGE`.
def crash_of(text: String) -> Ending
  words = text.split(" ")
  place = words[4].split(":")
  message = words.drop(5).join(" ")
  Ending(
    code: words[2],
    message: message,
    file: place[0],
    line: place[1].to_i.unwrap_or(0),
    column: place[2].to_i.unwrap_or(0),
  )
end
