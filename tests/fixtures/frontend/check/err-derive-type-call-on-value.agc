@Derive(from_map)
struct Dot
  x: Int
end

def main() -> Void
  found = Dot(x: 1).from_map({})
  puts(found.to_s)
end
