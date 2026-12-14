enum Color
  Red
end

def main() -> Void
  comptime for field in Color.members
    puts(field.name)
  end
end
