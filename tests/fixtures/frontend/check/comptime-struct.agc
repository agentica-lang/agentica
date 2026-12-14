def cells[T](value: T) -> List[String]
  out: List[String] = []
  comptime for field in T.members
    out = out.push(field.name)
  end

  out
end

def main() -> Void
  puts(cells(5))
end
