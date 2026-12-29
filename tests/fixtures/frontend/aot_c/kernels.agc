# The C of each kind of statement and place: tests/test_frontend_aot.py compares it, tests/test_aot.py runs it.
@Native(pure, file)

def grid(rows: Int, step: Float, deep: Bool) -> Float
  total = -0.0
  for row in 1..rows
    next if row % 3 == 0

    column = 0
    while column < row
      column += 1
      case column
        1 -> total = total + step
        -9223372036854775808, 2 -> total = total - 1.5
        _ -> total = total * column.to_f
      end

      if (deep and column > 2) or !deep
        Task.pass()
      end
    end

    break if total > 1e300
  end

  total
end

def fib(n: Int) -> Int
  return settle(n) if n < 2

  fib(n - 1) + fib(n - 2)
end

def settle(n: Int) -> Int = n * 1

def even?(n: Int) -> Bool
  return true if n == 0

  odd?(n - 1)
end

def odd?(n: Int) -> Bool
  return false if n == 0

  even?(n - 1)
end

def alone(n: Int) -> Int = -n

def reads(xs: List[Float], data: Bytes) -> Float
  total = 0.0
  for x in xs
    total += x
    Task.pass()
  end

  for i in 0...data.length
    total += xs[data[i]]
  end

  total + xs.size.to_f
end

def parse(data: Bytes) -> Int
  total = 0
  at = 0
  while at < data.size
    stop = data.index(10, at).unwrap!
    total += data.to_i(at, stop - at).unwrap!
    at = stop + 1
  end

  total
end

def main() -> Void
  puts(parse("12\n-3\n".bytes))
  puts(grid(5, 0.1, true))
  puts(fib(10) + alone(1))
  puts(even?(3))
  puts(reads([0.5], "a".bytes.take(0)))
end
