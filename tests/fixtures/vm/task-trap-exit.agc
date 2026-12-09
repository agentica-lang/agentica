# Task.trap_exit: the end of a linked task reaches a trapping task as a TaskDown message on its channel, and the
# trapping task goes on. A crash comes with its diagnostic and counts as observed; a return and a cancel come too.
# The crash still fails a linked task that does not trap.
enum Msg
  Down(TaskDown)
end

def divide(n: Int) -> Int = 10 / n

def crasher(go: Channel[Int]) -> Int
  _ = go.recv(5000).unwrap!
  divide(0)
end

def quick(go: Channel[Int]) -> Int
  _ = go.recv(5000).unwrap!
  7
end

def sleeper(go: Channel[Int]) -> Int = go.recv(600000).unwrap!

def bystander(target: Task[Int]) -> Int
  Task.link(target)
  Task.sleep(600000)
  1
end

def main() -> Void
  inbox: Channel[Msg] = Channel.new(4)
  notices: Channel[String] = Channel.new(1)
  Task.trap_exit(inbox) do |down| Msg.Down(down) end
  go: Channel[Int] = Channel.new(4)
  boom = Task.spawn_link(&crasher, go)
  done = Task.spawn_link(&quick, go)
  # The sleeper waits on a channel of its own: on several schedulers it could take one of the two values that
  # crasher and quick wait for (#2191).
  stopped = Task.spawn_link(&sleeper, Channel.new(1))
  other = Task.spawn(&bystander, boom)
  Task.monitor(other, notices) do |down| "bystander #{down.reason} #{down.code}" end
  Task.sleep(50)
  _ = go.send(1, 1000)
  _ = go.send(1, 1000)
  Task.cancel(stopped)
  ids: Map[Int, String] = {}
  ids = ids.put(boom.id, "crasher").put(done.id, "quick").put(stopped.id, "sleeper")
  lines = (1..3).map do |_n|
    case inbox.recv(5000).unwrap!
      Msg.Down(down) -> "#{ids[down.task_id]} #{down.reason} #{down.code} #{down.line}"
    end
  end

  lines.sort.each do |line| puts(line) end
  puts(notices.recv(5000).unwrap!)
  puts(Task.unobserved_crash().ok?)
end
