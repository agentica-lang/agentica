# T.build: decode[T] builds any struct from a Map[String, String], one copy of the block per field, and stops at the
# first field that does not parse. tests/fixtures/comptime-build-peer.py prints the same lines.

struct User
  name: String
  age: Int
  admin: Bool
end

struct Point
  x: Int
  y: Int
end

def decode[T](row: Map[String, String]) -> Result[T]
  T.build do |field|
    text = row.get(field.name, "")
    comptime if field.type == Int
      text.to_i
    elsif field.type == Bool
      text == "true"
    else
      text
    end
  end
end

def show_user(row: Map[String, String]) -> String
  found: Result[User] = decode(row)
  case found
    ok(user) -> "user #{user.name} #{user.age} #{user.admin}"
    error(_) -> "error"
  end
end

def show_point(row: Map[String, String]) -> String
  found: Result[Point] = decode(row)
  case found
    ok(point) -> "point #{point.x + point.y}"
    error(_) -> "error"
  end
end

def main() -> Void
  puts(show_user({"name": "Ana", "age": "41", "admin": "true"}))
  puts(show_user({"name": "Bo", "age": "7"}))
  puts(show_point({"x": "2", "y": "40"}))
  puts(show_point({"x": "2", "y": "z"}))
  puts(show_point({"x": "q", "y": "z"}))
end
