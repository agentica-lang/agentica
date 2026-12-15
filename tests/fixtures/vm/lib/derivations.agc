## A struct whose derivation reads a constant of this module that is not a literal; the importer calls the derivation
## only as a method. The public derivation `labeled` is for the structs of the importer, `@Derive(Tags.labeled)`.

LABEL = ["tag"].first

@Derive(tagged)
struct Tag
  name: String
end

## The fields as `name=value` after the name of the type.
@Derivation(labeled)
def label[T](value: T) -> String
  parts: List[String] = []
  comptime for field in T.members
    parts = parts.push("#{field.name}=#{value[field]}")
  end

  parts.join(" ")
end

## The number of fields of the type.
@Derivation(labeled)
def label_size[T]() -> Int
  count = 0
  comptime for field in T.members
    count += 1
  end

  count
end

private

@Derivation(tagged)
def tagged[T](value: T) -> String
  parts: List[String] = []
  comptime for field in T.members
    parts = parts.push("#{LABEL} #{field.name}=#{value[field]}")
  end

  parts.join(" ")
end
