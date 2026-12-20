def worker(id: Int) -> Int
  strings = (1..1000).to_a.map { |i| "#{id}-#{i}" }
  before: GC.Stat = GC.stat
  if id % 2 == 0
    GC.start
  else
    GC.collect
  end
  after = GC.stat
  if after.heap_bytes > 0 and after.count <= before.count
    return -1
  end
  return -1 if after.free_bytes < 0 or after.free_bytes > after.heap_bytes

  strings[id].length
end

def collector_loop(done: Channel[Int]) -> Int
  rounds = 0
  while rounds < 20
    GC.start
    rounds += 1
  end
  _ = done.send(rounds, 1000)
  rounds
end

def sum_work(n: Int) -> Int
  (1..n).to_a.sum
end

def main() -> Void
  tasks = (1..4).to_a.map { |i| Task.spawn(&worker, i) }
  GC.collect
  puts(tasks.map { |task| Task.await(task) }.sum)
  done: Channel[Int] = Channel.new(1)
  loop_task = Task.spawn(&collector_loop, done)
  other = Task.spawn(&sum_work, 500)
  puts(Task.await(other))
  puts(Task.await(loop_task))
end
