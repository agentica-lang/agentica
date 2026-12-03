# A link that a child makes to its parent is the link of Task.spawn_link: a crash of the parent fails the child with
# its diagnostic instead of cancelling it. A parent that unlinks a Task.spawn_link child is no longer reached by its
# crash, and its crash cancels that child as it cancels any other.
struct Lines
  refs: Channel[Task[Int]]
  kids: Channel[Task[Int]]
  idle: Channel[Int]
  go: Channel[Int]
end

struct Up
  parent: TaskRef
  idle: Channel[Int]
end

def divide(n: Int) -> Int = 10 / n

def child(up: Up) -> Int
  Task.link(up.parent)
  up.idle.recv(600000).unwrap!
end

def parent(lines: Lines) -> Int
  kid = Task.spawn(&child, Up(parent: Task.current, idle: lines.idle))
  _ = lines.refs.send(kid, 1000)
  _ = lines.go.recv(5000).unwrap!
  divide(0)
end

def boom(go: Channel[Int]) -> Int
  _ = go.recv(5000).unwrap!
  divide(0)
end

def releasing(lines: Lines) -> Int
  kid = Task.spawn_link(&boom, lines.go)
  _ = lines.kids.send(kid, 1000)
  Task.unlink(kid)
  lines.idle.recv(300).unwrap_or(9)
end

def main() -> Void
  lines = Lines(refs: Channel.new(1), kids: Channel.new(1), idle: Channel.new(1), go: Channel.new(1))
  notices: Channel[String] = Channel.new(2)
  crashing = Task.spawn(&parent, lines)
  kid = lines.refs.recv(5000).unwrap!
  Task.monitor(kid, notices) do |down| "child #{down.reason} #{down.code}" end
  Task.monitor(crashing, notices) do |down| "parent #{down.reason} #{down.code}" end
  Task.sleep(50)
  _ = lines.go.send(1, 1000)
  ends = (1..2).map do |_n| notices.recv(5000).unwrap! end
  ends.sort.each do |line| puts(line) end
  released = Task.spawn(&releasing, lines)
  Task.monitor(lines.kids.recv(5000).unwrap!, notices) do |down| "released #{down.reason} #{down.code}" end
  Task.sleep(50)
  _ = lines.go.send(1, 1000)
  puts(notices.recv(5000).unwrap!)
  puts("releasing #{Task.await(released)}")
  puts(Task.unobserved_crash().ok?)
end
