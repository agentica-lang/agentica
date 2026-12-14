struct Box[T]
  value: T
end

def deep[T](value: T, n: Int) -> Int
  comptime for field in T.members
    puts(field.name)
  end

  return 0 if n == 0

  deep(Box(value: value), n - 1)
end

def main() -> Void
  puts(deep(Box(value: 1), 2))
end
