# Task.link and Task.unlink on running tasks: a link made later joins two tasks that the tree does not, a crash goes
# through it as through Task.spawn_link, and an unlinked task is out of reach. Linking twice is one link, and
# linking itself does nothing.
struct Target
  task: Task[Int]
  idle: Channel[Int]
end

def divide(n: Int) -> Int = 10 / n

def crasher(go: Channel[Int]) -> Int
  _ = go.recv(5000).unwrap!
  divide(0)
end

def linker(target: Target) -> Int
  Task.link(target.task)
  Task.link(target.task)
  Task.link(Task.current)
  target.idle.recv(600000).unwrap!
end

def unlinker(target: Target) -> Int
  Task.link(target.task)
  Task.link(target.task)
  Task.unlink(target.task)
  target.idle.recv(300).unwrap_or(5)
end

def main() -> Void
  go: Channel[Int] = Channel.new(1)
  idle: Channel[Int] = Channel.new(1)
  notices: Channel[String] = Channel.new(4)
  first = Task.spawn(&crasher, go)
  joined = Task.spawn(&linker, Target(task: first, idle: idle))
  apart = Task.spawn(&unlinker, Target(task: first, idle: idle))
  Task.monitor(first, notices) do |down| "crasher #{down.reason} #{down.code} #{down.line}" end
  Task.monitor(joined, notices) do |down| "linker #{down.reason} #{down.code} #{down.line}" end
  Task.sleep(50)
  _ = go.send(1, 1000)
  lines = (1..2).map do |_n| notices.recv(5000).unwrap! end
  lines.sort.each do |line| puts(line) end
  puts("unlinker #{Task.await(apart)}")
  puts(Task.unobserved_crash().ok?)
end
