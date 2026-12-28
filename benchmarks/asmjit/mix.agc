@Native(pure)
def mix(rounds: Int) -> Int
  a = 1
  b = 2
  c = 3
  total = 0
  i = 0
  while i < rounds
    a = a + b - i
    b = c - a
    c = c + i - b
    if a > b
      total += 3
    elsif total > 1000000
      total -= 1000000
    end
    if c > 1000000000 or c < -1000000000
      a = 1
      b = 2
      c = 3
    end
    i += 1
  end
  total + a + b + c
end

def main() -> Void
  began = Time.monotonic_ms()
  sum = 0
  for r in 1..20
    sum += mix(1000000 + r)
  end
  IO.warn("ms #{Time.monotonic_ms() - began}")
  puts("mix #{sum}")
end
