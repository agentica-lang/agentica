@Native(pure)
def row(y: Int, size: Int) -> Int
  ci = 2.0 * y.to_f / size.to_f - 1.0
  inside = 0
  x = 0
  while x < size
    cr = 2.0 * x.to_f / size.to_f - 1.5
    zr = 0.0
    zi = 0.0
    n = 0
    while n < 100 and zr * zr + zi * zi <= 4.0
      next_r = zr * zr - zi * zi + cr
      zi = 2.0 * zr * zi + ci
      zr = next_r
      n += 1
    end
    if n == 100
      inside += 1
    end
    x += 1
  end
  inside
end

def main() -> Void
  began = Time.monotonic_ms()
  size = 600
  inside = 0
  for y in 0...size
    inside += row(y, size)
  end
  IO.warn("ms #{Time.monotonic_ms() - began}")
  puts("mandelbrot #{inside}")
end
