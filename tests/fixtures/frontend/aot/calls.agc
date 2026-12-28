# Calls. The golden has gcd, which has no mark, but not idle or shown, which no marked function that fits calls.
def gcd(a: Int, b: Int) -> Int
  return a if b == 0

  gcd(b, a % b)
end

def idle(n: Int) -> Int = n + 1

@Native(pure)
def fib(n: Int) -> Int
  return n if n < 2

  fib(n - 1) + fib(n - 2)
end

@Native(pure)
def coprime?(a: Int, b: Int) -> Bool = gcd(a, b) == 1

@Native(pure)
def even?(n: Int) -> Bool
  return true if n == 0

  odd?(n - 1)
end

@Native(pure)
def odd?(n: Int) -> Bool
  return false if n == 0

  even?(n - 1)
end

@Native(pure)
def down(n: Int) -> Int
  return 0 if n <= 0

  up(n - 1)
end

@Native(pure)
def up(n: Int) -> Int = down(n - shown(n))

def shown(n: Int) -> Int = "#{idle(n)}".length

@Native(pure)
def far(n: Int) -> Int = down(n) + fib(n)

@Native(pure)
def ticks(n: Int) -> Int
  return n if n <= 0

  Task.pass()
  ticks(n - 1)
end

@Native(pure)
def ticks_in_the_middle(n: Int) -> Int
  return n if n <= 0

  Task.pass()
  ticks_in_the_middle(n - 1) + 1
end

@Native(pure)
def spins(n: Int) -> Void
  if n > 0
    Task.pass()
    return spins(n - 1)
  end
end

@Native(pure)
def spins_without_return(n: Int) -> Void
  if n > 0
    Task.pass()
    spins_without_return(n - 1)
  end
end

@Native(pure)
def calls_ticks(n: Int) -> Int = ticks(n)

@Native(pure)
def calls_calls_ticks(n: Int) -> Int = calls_ticks(n) + 1

def main() -> Void
  puts(fib(3) + far(2) + ticks(1) + ticks_in_the_middle(1) + calls_calls_ticks(1))
  spins(1)
  spins_without_return(1)
  puts(coprime?(1, 2) and even?(2))
end
