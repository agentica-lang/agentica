# A task linked to a task above its parent ends with that task's crash, not cancelled: the crash marks the tasks it
# links to before it cancels its other descendants, and a marked task ends with the crash. Its parent, linked to
# nothing, is cancelled as before.
struct Lines
  refs: Channel[Task[Int]]
  leaves: Channel[TaskRef]
  idle: Channel[Int]
  go: Channel[Int]
end

struct Up
  top: TaskRef
  leaves: Channel[TaskRef]
  idle: Channel[Int]
end

def leaf(up: Up) -> Int
  Task.link(up.top)
  _ = up.leaves.send(Task.current, 1000)
  up.idle.recv(600000).unwrap!
end

def middle(up: Up) -> Int
  _leaf = Task.spawn(&leaf, up)
  up.idle.recv(600000).unwrap!
end

def top(lines: Lines) -> Int
  mid = Task.spawn(&middle, Up(top: Task.current, leaves: lines.leaves, idle: lines.idle))
  _ = lines.refs.send(mid, 1000)
  _ = lines.go.recv(5000).unwrap!
  10 / 0
end

def main() -> Void
  lines = Lines(refs: Channel.new(1), leaves: Channel.new(1), idle: Channel.new(1), go: Channel.new(1))
  notices: Channel[String] = Channel.new(4)
  crashing = Task.spawn(&top, lines)
  Task.monitor(crashing, notices) do |down| "top #{down.reason} #{down.code}" end
  Task.monitor(lines.refs.recv(5000).unwrap!, notices) do |down| "middle #{down.reason} #{down.code}" end
  Task.monitor(lines.leaves.recv(5000).unwrap!, notices) do |down| "leaf #{down.reason} #{down.code}" end
  Task.sleep(50)
  _ = lines.go.send(1, 1000)
  ends = (1..3).map do |_n| notices.recv(5000).unwrap! end
  ends.sort.each do |line| puts(line) end
end
