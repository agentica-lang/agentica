struct User
  name: String
end

def main() -> Void
  user = User(name: "a")
  comptime for field in User.members
    comptime if user.name == "a"
      puts(user[field])
    end
  end
end
