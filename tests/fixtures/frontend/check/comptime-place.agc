struct User
  name: String
end

def main() -> Void
  while true
    comptime for field in User.members
      break
    end
  end
end
