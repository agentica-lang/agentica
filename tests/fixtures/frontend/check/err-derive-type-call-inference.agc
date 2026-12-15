@Derive(from_map)
struct Box[T]
  value: T
end

def main() -> Void
  found = Box.from_map({"value": "1"})
  puts(found.to_s)
end
