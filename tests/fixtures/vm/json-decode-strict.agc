# JSON.decode and codec.decode with strict: an enum object takes only "tag" and "values", a codec and a JSON.Value
# decode as text does, a struct with no fields takes no key, TOML goes through Toml.to_json, and strict: false is the
# default. Named arguments run in the order they are written.
import Toml from "std/toml"

struct Server
  host: String
  timeout_ms: Int = 1000
end

enum Shape
  Dot
  Circle(Float)
end

struct Drawing
  shape: Shape
end

struct Empty
end

def said[T](word: String, value: T) -> T
  puts(word)
  value
end

def main() -> Void
  puts(JSON.decode("{\"shape\": {\"tag\": \"Circle\", \"values\": [1.0]}}", Drawing, strict: true))
  puts(JSON.decode("{\"shape\": {\"tag\": \"Dot\", \"color\": \"red\"}}", Drawing, strict: true))
  puts(JSON.decode("{\"shape\": {\"tag\": \"Dot\", \"color\": \"red\"}}", Drawing))
  puts(JSON.decode("{\"host\": \"a\", \"port\": 1}", Server, strict: false))
  puts(Server.codec.decode("{\"host\": \"a\", \"port\": 1}", strict: true))
  puts(Server.codec.decode(JSON.parse("{\"host\": \"a\", \"port\": 1}").unwrap!, strict: true))
  puts(Server.codec.decode("{\"host\": \"a\", \"port\": 1}"))
  puts(JSON.decode("[{\"host\": \"a\"}, {\"host\": \"b\", \"port\": 1}]", List[Server], strict: true))
  puts(JSON.decode("{\"a\": {\"host\": \"a\", \"port\": 1}}", Map[String, Server], strict: true))
  puts(JSON.decode("{\"x\": 1}", Empty, strict: true))
  puts(JSON.decode("{\"a\": 1}", Shape, strict: true))
  puts(Server.codec.decode(strict: said("flag", true), text: said("text", "{\"host\": \"a\", \"port\": 1}")))
  puts(JSON.decode(strict: said("flag", true), text: said("text", "{}"), type: Empty))
  strict = true
  doc = Toml.parse("host = \"h\"\ntimout_ms = 5\n").unwrap!
  puts(JSON.decode(Toml.to_json(doc).unwrap!, Server, strict: strict))
end
