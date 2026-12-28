# A template has a function for each type it is used with, which the mark of the file covers; not the derivation
# tag nor
# the extern function abs.
@Native(pure, file)

struct Dot
  x: Int
end

extern "libm.so.6"
  def abs(x: C.Int32) -> C.Int32
end

def fields[T](value: T) -> Int
  total = 0
  comptime for field in T.members
    total += 1
  end

  total
end

# A template for what it calls.
def twice[T](value: T) -> Int = fields(value) * 2

def same[T](value: T) -> T = value

def calls_same(n: Int) -> Int = same(n)

def calls_abs(n: Int) -> Int = abs(n)

@Derivation(tag)
def tag[T](value: T) -> Int
  total = 0
  comptime for field in T.members
    total += 1
  end

  total
end

def main() -> Void
  puts(twice(Dot(x: 1)) + tag(Dot(x: 1)))
  puts(calls_same(1) + calls_abs(1))
end
