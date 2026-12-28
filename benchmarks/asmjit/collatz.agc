@Native(pure)
def collatz_length(start: Int) -> Int
  n = start
  steps = 0
  while n != 1
    if n % 2 == 0
      n /= 2
    else
      n = 3 * n + 1
    end
    steps += 1
  end
  steps
end

def main() -> Void
  began = Time.monotonic_ms()
  total = 0
  longest = 0
  for n in 1..200000
    steps = collatz_length(n)
    total += steps
    if steps > longest
      longest = steps
    end
  end
  IO.warn("ms #{Time.monotonic_ms() - began}")
  puts("collatz #{total} #{longest}")
end
