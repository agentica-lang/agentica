def worker(name: String) -> Void
  for i in 1..3
    puts("#{name}#{i}")
    Task.pass()
  end
end

def forever() -> Void
  while true
    Task.pass()
  end
end

def doubled(x: Int) -> Result[Int]
  Task.pass()
  ok(x * 2)
end

def alone() -> Int
  total = 0
  for i in 1..5
    Task.pass()
    total += i
  end

  total
end

def main() -> Void
  puts("alone #{alone()}")
  a = Task.spawn(&worker, "a")
  b = Task.spawn(&worker, "b")
  Task.pass()
  puts("main")
  Task.await(a)
  Task.await(b)
  looping = Task.spawn(&forever)
  Task.pass()
  Task.cancel(looping)
  Task.pass()
  puts("cancelled #{!Task.alive?(looping)}")
  puts(Task.map([1, 2, 3], 2, 10_000, &doubled).map(->(r) { r.unwrap!.to_s }).join(" "))
  shifted = [1, 2].map do |x|
    Task.pass()
    x + 1
  end

  puts(shifted.map(->(x) { x.to_s }).join(" "))
end
