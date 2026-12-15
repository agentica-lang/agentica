## A struct whose derivation reads a constant of this module that is not a literal; the importer calls the derivation
## only as a method.

LABEL = ["tag"].first

@Derive(tagged)
struct Tag
  name: String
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
