struct User
  name: String
  age: Int
end

def row(user: User) -> List[String]
  cells: List[String] = []
  comptime for field in User.members
    cells = cells.push("#{field.name}=#{user[field]}")
  end

  cells
end

def main() -> Void
  puts(row(User(name: "a", age: 1)))
end
