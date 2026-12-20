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

def main() -> Void
  tasks = (1..4).to_a.map { |i| Task.spawn(&worker, i) }
  GC.collect
  puts(tasks.map { |task| Task.await(task) }.sum)
end
