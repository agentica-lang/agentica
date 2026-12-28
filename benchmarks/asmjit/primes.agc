@Native(pure)
def primes_below(limit: Int) -> Int
  count = 0
  for n in 2...limit
    prime = true
    d = 2
    while prime and d * d <= n
      if n % d == 0
        prime = false
      end
      d += 1
    end
    if prime
      count += 1
    end
  end
  count
end

def main() -> Void
  began = Time.monotonic_ms()
  found = primes_below(300000)
  IO.warn("ms #{Time.monotonic_ms() - began}")
  puts("primes #{found}")
end
