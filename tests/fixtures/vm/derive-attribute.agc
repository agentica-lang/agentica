import Derive from "std/derive"

@Derive(to_map, key)
struct User
  name: String
  age: Int
  nick: Optional[String]
end

## A box of any value std/derive supports.
@Derive(key, to_map)
struct Box[T]
  value: T
end

module Shapes
  @Derive(key)
  struct Dot
    x: Float
  end
end

def show(map: Map[String, String]) -> String = map.keys.map { |name| "#{name}=#{map[name]}" }.join(";")

def main() -> Void
  ann = User(name: "ann", age: 41, nick: none)
  bo = User(name: "b|o", age: -7, nick: some("b"))
  puts("#{ann.to_map == Derive.to_map(ann)} #{show(ann.to_map)}")
  puts("#{bo.to_map == Derive.to_map(bo)} #{show(bo.to_map)}")
  puts("#{ann.key == Derive.key(ann)} #{ann.key}")
  puts("#{(bo |> key()) == Derive.key(bo)} #{bo.key}")
  maybe: Optional[User] = some(ann)
  puts("#{maybe&.key == some(Derive.key(ann))} #{maybe&.key}")
  puts("#{Box(value: 3).key == Derive.key(Box(value: 3))} #{Box(value: 3).key}")
  puts("#{Box(value: "x").to_map == Derive.to_map(Box(value: "x"))} #{show(Box(value: "x").to_map)}")
  puts("#{Shapes.Dot(x: -0.0).key == Shapes.Dot(x: 0.0).key} #{Shapes.Dot(x: 1.5).key}")
end
