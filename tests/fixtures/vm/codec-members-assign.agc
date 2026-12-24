# The members of a codec that a call gives, assigned to a variable in scope: the call keeps its own registers, so the
# locals around the variable keep their values.
struct User
  name: String
end

struct Team
  title: String
  size: Int
end

def users() -> Codec[User] = User.codec

def pick(n: Int, codec: Codec[User]) -> Codec[User]
  puts(n)
  codec
end

def main() -> Void
  fields = Team.codec.members
  first = "first"
  second = "second"
  puts(fields.size)
  fields = users().members
  puts(first)
  puts(second)
  puts(fields.size)
  fields = pick(7, User.codec).members
  puts(fields.size)
end
