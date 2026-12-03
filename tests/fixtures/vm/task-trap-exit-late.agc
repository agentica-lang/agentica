# A trapping task that links a task that has ended gets its TaskDown at once, crashed or not, and goes on. A trapping
# linked child of a crashing parent is not failed: it gets the notice and keeps running under the task tree.
enum Msg
  Down(TaskDown)
end

def boom() -> Int = 10 / 0

def quick() -> Int = 7

def child(out: Channel[String]) -> Int
  inbox: Channel[Msg] = Channel.new(1)
  Task.trap_exit(inbox) do |down| Msg.Down(down) end
  _ = out.send("trapping", 1000)
  case inbox.recv(5000).unwrap!
    Msg.Down(down) -> _ = out.send("child got #{down.reason} #{down.code}", 1000)
  end
  1
end

def parent(out: Channel[String]) -> Int
  _kid = Task.spawn_link(&child, out)
  Task.sleep(50)
  10 / 0
end

def main() -> Void
  inbox: Channel[Msg] = Channel.new(2)
  Task.trap_exit(inbox) do |down| Msg.Down(down) end
  crashed = Task.spawn(&boom)
  returned = Task.spawn(&quick)
  _ = Task.await(returned)
  Task.sleep(20)
  Task.link(crashed)
  Task.link(returned)
  late = (1..2).map do |_n|
    case inbox.recv(5000).unwrap!
      Msg.Down(down) -> "late #{down.reason} #{down.code}"
    end
  end

  late.sort.each do |line| puts(line) end
  out: Channel[String] = Channel.new(2)
  top = Task.spawn(&parent, out)
  puts(out.recv(5000).unwrap!)
  puts(out.recv(5000).unwrap!)
  notices: Channel[String] = Channel.new(1)
  Task.monitor(top, notices) do |down| "parent #{down.reason}" end
  puts(notices.recv(5000).unwrap!)
  puts(Task.unobserved_crash().ok?)
end
