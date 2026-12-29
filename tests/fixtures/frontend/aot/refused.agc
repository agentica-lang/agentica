# One function for each kind of thing that has no C. The golden has no function that fits.
@Native(pure, file)

LIMIT = 10 * 100

struct Point
  x: Int
end

module Inner
  def inner(n: Int) -> Int = "#{n}".length
end

def constant(n: Int) -> Int = n + LIMIT

def text(n: Int) -> Int = "#{n}".length

def takes_text(s: String) -> Int = 1

def takes_int8(n: Int8) -> Bool = true

def generic[T](x: T) -> Int = 1

def list(n: Int) -> Int = [n].size

def list_of_text(xs: List[String]) -> Int = xs.size

def list_of_bools(xs: List[Bool]) -> Int = xs.size

def list_of_lists(xs: List[List[Int]]) -> Int = xs.size

def gives_list(xs: List[Int]) -> List[Int] = xs

def gives_bytes(data: Bytes) -> Bytes = data

def longer(xs: List[Int]) -> Int = xs.push(1).size

def cut(data: Bytes) -> Int = data.slice(0, 1).length

def summed(xs: List[Float]) -> Float = xs.sum

def same_list(xs: List[Int]) -> Bool = xs == xs

def literal_bytes(n: Int) -> Int = "ab".bytes[n]

def struct_of(n: Int) -> Int = Point(x: n).x

def optional(n: Int) -> Bool = some(n).some?

def result(n: Int) -> Result[Int] = ok(n)

def failed(n: Int) -> Result[Int] = error("no #{n}")

def nothing() -> Result[Void] = ok()

def power(n: Int) -> Int = n.pow(2)

def rounded(x: Float) -> Int = x.floor + 1

def shown(x: Float) -> String = x.to_s

def packed(n: Int) -> Int = "#{n}".bytes.size

def small(n: Int) -> Bool
  a: Int8 = 100
  a + a > 0
end

def small_result(n: Int) -> Int8
  a: Int8 = 100
  -a
end

def small_unsigned(n: Int) -> Bool
  a: UInt8 = 3
  a - 4 > 0
end

def small_product(n: Int) -> UInt32
  a: UInt32 = 3
  a * a
end

def small_shift(n: Int) -> Int16
  a: Int16 = 3
  a.shift_left(2)
end

def widened(n: Int) -> Int
  a: Int32 = 3
  a.to_i + n
end

def narrowed(n: Int) -> UInt16 = n.to_uint16!

def block(n: Int) -> Int
  f = ->(x: Int) { x + n }
  f.call(1)
end

def range(n: Int) -> Int
  r = 1..n
  total = 0
  for i in r
    total += i
  end

  total
end

def prints() -> Void
  puts(1)
end

def map(n: Int) -> Int = {1: n}.size

def none_of(n: Int) -> Bool
  found: Optional[Int] = none
  found.some? and n > 0
end

def literal(n: Int) -> Int
  name = "abc"
  name.length + n
end

def wide(n: Int) -> UInt64 = 3

def narrow(n: Int) -> Float32 = 1.5

def found?(data: Bytes) -> Bool = data.index(10).some?

def found_or(data: Bytes) -> Int = data.index(10).unwrap_or(0)

def found_later(data: Bytes) -> Int
  at = data.index(10)
  at.unwrap!
end

def matched(data: Bytes) -> Int
  case data.index(10)
    some(at) -> at
    none -> -1
  end
end

def numeral_or(data: Bytes) -> Int = data.to_i(0, 1).unwrap_or(0)

def numeral?(data: Bytes) -> Bool = data.to_i(0, 1).ok?

def two_reasons(n: Int) -> Int = [n].size + "#{n}".length

def main() -> Void
  puts(constant(3))
end
