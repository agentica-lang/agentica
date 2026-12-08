# Task.demonitor: a monitor removed before the end, or after its task ended but before its notice went in, sends
# nothing and gives true; one whose notice is in the channel gives false, and so does a second call or a Ref that is
# not a monitor's. A Task.monitor whose Ref is dropped still sends. A monitor through a TaskRef is removed the
# same way.
def wait_for(go: Channel[Int]) -> Int = go.recv(5000).unwrap!

def main() -> Void
  inbox: Channel[TaskDown] = Channel.new(4)
  go: Channel[Int] = Channel.new(1)
  task = Task.spawn(&wait_for, go)
  removed = Task.monitor(task, inbox) do |down| down end
  Task.monitor(task, inbox) do |down| down end
  puts("before the end: #{Task.demonitor(removed)}")
  puts("again: #{Task.demonitor(removed)}")
  _ = go.send(7, 1000)
  puts(Task.await(task))
  puts("kept: #{inbox.recv(5000).unwrap!.reason}")
  puts("nothing more: #{inbox.empty?}")

  # The message block waits for the gate, so the demonitor lands after the fire and before the send on any number of
  # schedulers.
  gate: Channel[Int] = Channel.new(1)
  late = Task.monitor(task, inbox) do |down|
    _ = gate.recv(5000)
    down
  end

  puts("ended, not sent: #{Task.demonitor(late)}")
  _ = gate.send(1, 1000)
  sent = Task.monitor(task, inbox) do |down| down end
  puts("sent: #{inbox.recv(5000).unwrap!.reason}")
  puts("after the notice: #{Task.demonitor(sent)}")
  puts("nothing more: #{inbox.empty?}")
  puts("not a monitor: #{Task.demonitor(Ref.new)}")

  mine = Task.monitor(Task.current, inbox) do |down| down end
  puts("through a TaskRef: #{Task.demonitor(mine)}, again #{Task.demonitor(mine)}")
end
