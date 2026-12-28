# Everything that fits: numbers, Bools, control flow, Task.pass, literal constants and calls. The golden has
# no refusal.
@Native(pure, file)

SMALL = 3

HALF = 0.5

type Meters = Float

def ints(a: Int, b: Int) -> Int = (((a + b) * (a - b)) / SMALL) % -b

def floats(x: Float, y: Meters) -> Meters = ((x + y) * (x - y)) / HALF - -y

def mixed(n: Int, x: Float) -> Float = n.to_f * x

def compared(a: Int, x: Float, p: Bool) -> Bool
  (a < 1 and a <= 2) or (a > 3 and a >= 4) or a == 5 or !(a != 6) or (x < 1.0 and x == 2.0) or p != true
end

def branches(n: Int, p: Bool) -> Int
  if p
    return 1
  elsif n > 1
    return 2
  end

  case p
    true -> 3
    _ -> 4
  end
end

def cases(n: Int) -> Int
  case n
    1, 2 -> 10
    -9223372036854775808 -> 20
    _ -> 30
  end
end

def loops(n: Int) -> Int
  total = 0
  for i in 1..n
    next if i == 2

    for j in i...n
      break if j > 9

      total += j
    end
  end

  while total > 100
    total -= 7
  end

  total
end

def passes(n: Int) -> Void
  for i in 1..n
    if i % 1000 == 0
      Task.pass()
    end
  end
end

# A narrow integer is an Int in a register: only what can leave its range is refused.
def narrow(n: Int) -> Int8
  low: Int8 = -128
  high: Int8 = 127
  return high if n > 0 and low < high

  low
end

def main() -> Void
  puts(ints(1, 2) + branches(3, false) + cases(4) + loops(5))
  puts(floats(1.0, 2.0) + mixed(3, 4.0))
  puts(compared(1, 2.0, true))
  passes(1)
  puts(narrow(1))
end
