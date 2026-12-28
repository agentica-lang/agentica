@Native(pure)
def fib(n: Int) -> Int
  return n if n < 2

  fib(n - 1) + fib(n - 2)
end

def main() -> Void
  began = Time.monotonic_ms()
  total = fib(32)
  IO.warn("ms #{Time.monotonic_ms() - began}")
  puts("fib #{total}")
end
