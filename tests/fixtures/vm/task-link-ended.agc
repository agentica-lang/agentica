# Task.link of a task that has ended: a crash reaches the caller at once, before any more of its code runs, with the
# diagnostic of that crash; a return or a cancel gives nothing.
def boom() -> Int = 10 / 0

def quick() -> Int = 7

def late(target: Task[Int]) -> Int
  Task.link(target)
  puts("not reached")
  1
end

def main() -> Void
  done = Task.spawn(&quick)
  _ = Task.await(done)
  Task.link(done)
  puts("linked to a returned task")
  crashed = Task.spawn(&boom)
  notices: Channel[String] = Channel.new(2)
  Task.monitor(crashed, notices) do |down| "boom #{down.reason}" end
  puts(notices.recv(5000).unwrap!)
  follower = Task.spawn(&late, crashed)
  Task.monitor(follower, notices) do |down| "late #{down.reason} #{down.code} #{down.line}" end
  puts(notices.recv(5000).unwrap!)
  puts(Task.unobserved_crash().ok?)
end
