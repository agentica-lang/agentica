def scale() -> Int
  return 1
end

# Four tasks build and split short strings at once: every scheduler allocates, so the collector's allocation lock is
# contended (#2175). Compare with AGENTICA_SCHEDULERS=1.
def churn(rounds: Int) -> Int
  total = 0
  i = 0
  while i < rounds
    s = "item-#{i}-" + "x" * 20
    total += s.split("-").size
    i += 1
  end

  total
end

def main() -> Void
  rounds = 300000 * scale()
  tasks = (0...4).to_a.map { |_id| Task.spawn(&churn, rounds) }
  total = tasks.map { |task| Task.await(task) }.sum
  puts("parallel-alloc #{rounds}: checksum #{total}")
end
