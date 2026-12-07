# Task.alive? for a running, returned, crashed and cancelled task, a Task or a TaskRef: false once the task has ended,
# as its monitor's notice sees it. Asking takes no result (the await still gives it) and does not observe a crash, so
# the run exits 1.
def wait_for(go: Channel[Int]) -> Int = go.recv(60000).unwrap!

def divide(n: Int) -> Int = 10 / n

def watch(me: TaskRef) -> Bool = me.alive?

def main() -> Void
  downs: Channel[TaskDown] = Channel.new(4)
  go: Channel[Int] = Channel.new(1)
  task = Task.spawn(&wait_for, go)
  Task.monitor(task, downs) do |down| down end
  puts("running: #{task.alive?}")
  puts("main through a TaskRef: #{Task.current.alive?}")
  puts("a task about itself: #{Task.await(Task.spawn do watch(Task.current) end)}")
  _ = go.send(5, 1000)
  _ = downs.recv(5000).unwrap!
  puts("returned: #{Task.alive?(task)}, result #{Task.await(task)}")

  crashed = Task.spawn(&divide, 0)
  while crashed.alive?
    Task.sleep(1)
  end
  puts("crashed: #{crashed.alive?}, unobserved #{Task.unobserved_crash().ok?}")

  cancelled = Task.spawn(&wait_for, go)
  Task.cancel(cancelled)
  while cancelled.alive?
    Task.sleep(1)
  end
  puts("cancelled: #{cancelled.alive?}")
end
