# A derivation of the file: @Derivation(yaml) above two functions gives a struct with @Derive(yaml) both methods,
# next to the derivations of std/derive. Each line prints whether the method equals the call of its function.

@Derive(yaml, key)
struct User
  name: String
  age: Int
  nick: Optional[String]
end

@Derive(yaml)
struct Box[T]
  value: T
end

## The fields as YAML lines; a `none` field is `~`.
@Derivation(yaml)
def to_yaml[T](value: T) -> String
  lines: List[String] = []
  comptime for field in T.members
    comptime if field.type.optional?
      lines = lines.push("#{field.name}: #{value[field].map { |found| found.to_s }.unwrap_or("~")}")
    else
      lines = lines.push("#{field.name}: #{value[field]}")
    end
  end

  lines.join("\n")
end

## The number of fields.
@Derivation(yaml)
def yaml_size[T](value: T) -> Int
  count = 0
  comptime for field in T.members
    count += 1
  end

  count
end

def shown[T](box: Box[T]) -> String = box.to_yaml

def main() -> Void
  ann = User(name: "ann", age: 41, nick: none)
  puts(ann.to_yaml)
  puts(ann.to_yaml == to_yaml(ann))
  puts(ann.yaml_size)
  puts(ann.key)
  bo = User(name: "bo", age: 7, nick: some("b"))
  maybe: Optional[User] = some(bo)
  puts(maybe&.to_yaml.unwrap_or(""))
  puts(bo |> yaml_size())
  puts(Box(value: 3).to_yaml)
  puts(shown(Box(value: "s")))
end
