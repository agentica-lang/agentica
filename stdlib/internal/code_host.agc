## What runs around a program of std/code, in the child process: the guest `main` runs in a task of its own, so its
## crash reaches this module, which tells the parent how the program ended.
##
## The parent's channel carries it. The parent sends a key first, which every line of this module starts with: the
## guest may write to the channel too, but cannot read the key, so it cannot write such a line. The end of the channel
## (the parent stops the program, or has ended) ends the run.

## What follows the key in the line that says that the program compiled and starts now.
STARTED = "started"

## The last word of the parent's first line, after the key and the time limit in milliseconds. It asks the child to
## stay after the program's end until the parent stops it: the group of a child that has ended cannot be signalled.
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
  start = Time.monotonic_ms()
  words = Process.parent_read_line(NEVER).unwrap_or("").split(" ")
  Task.spawn(-> { stop_with_parent(words, start) })
  _ = send(words[0], STARTED)
  inbox: Channel[TaskDown] = Channel.new(1)
  Task.monitor(Task.spawn(main), inbox) do |down| down end
  ending = ending_of(inbox.recv(NEVER).unwrap!)
  IO.flush()
  sent = send(words[0], fitted(ending, LINE_MOST - words[0].length - 3))
  if words.size > 2 and sent.ok?
    Task.sleep(NEVER)
  elsif ending.code != ""
    System.exit(1)
  end
end

## The start of `message`, at most 4096 characters.
def short(message: String) -> String
  return message if message.length <= MESSAGE_MOST

  message.slice(0, MESSAGE_MOST)
end

private

NEVER = 2_000_000_000
MESSAGE_MOST = 4096
CRASHED = "task crashed: "
# The most bytes of the line that tells the ending. Once the standard error of the program is cut, the VM of the
# parent reads only this much more of the channel (READ_AHEAD in vm/stream.c), so the rest of a longer line would
# never arrive.
LINE_MOST = 4096

# The guest can close the channel, by a call on it that times out. Then nothing tells that the parent has ended,
# and the time limit, counted from `start`, does it.
def stop_with_parent(words: List[String], start: Int) -> Void
  case Process.parent_read_line(NEVER)
    error(e) if words.size > 1 and !e.is_a?("process.eof") ->
      left = start + words[1].to_i.unwrap_or(0) - Time.monotonic_ms()
      Task.sleep([left, 1].max.unwrap_or(1))
    _ -> nil
  end

  System.exit(1)
end

# The first line end closes what the guest may have sent of a line.
def send(key: String, text: String) -> Result[Void] = Process.parent_send("\n#{key} #{text}\n", NEVER)

# `ending` as JSON of at most `most` bytes: the message gives way, a part at a time, since a character of it may take
# up to 6 bytes.
def fitted(ending: Ending, most: Int) -> String
  text = JSON.encode(ending)
  message = ending.message
  while text.bytes.size > most and message != ""
    fewer = (text.bytes.size - most) / 6 + 1
    message = message.slice(0, [message.length - fewer, 0].max.unwrap_or(0))
    text = JSON.encode(ending.with(message: message))
  end

  text
end

def ending_of(down: TaskDown) -> Ending
  if down.reason == TaskExit.Crashed
    return Ending(code: down.code, message: short(down.message), file: down.file, line: down.line, column: down.column)
  end

  case Task.unobserved_crash()
    ok(text) -> crash_of(text)
    error(_) -> Ending()
  end
end

# A crash that no task saw, from its text: `task crashed: CODE at FILE:LINE:COLUMN: MESSAGE`, where FILE may hold any
# character: the place ends at the first `:LINE:COLUMN: `.
def crash_of(text: String) -> Ending
  words = text.split(" ")
  parts = text.split(":")
  for at in 2...(parts.size - 1)
    line = parts[at].to_i
    column = parts[at + 1].to_i
    next if !line.ok? or !column.ok? or at + 2 >= parts.size or !parts[at + 2].start_with?(" ") or words.size < 5

    code = words[2]
    head = "#{CRASHED}#{code} at ".length
    file = parts.take(at).join(":")
    message = parts.drop(at + 2).join(":")
    return Ending(
      code: code,
      message: short(message.slice(1, message.length - 1)),
      file: file.slice(head, file.length - head),
      line: line.unwrap!,
      column: column.unwrap!,
    )
  end

  Ending(code: "RUNTIME-TASK-CRASHED", message: short(text))
end
