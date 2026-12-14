struct User
  name: String
end

def main() -> Void
  comptime for field in User.members
    puts(field)
  end
end
