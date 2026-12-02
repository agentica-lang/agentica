# JSON for a nullary enum (no variant has a payload): its variant name, a string, for encode, from, decode, schema and
# a codec, with the round trip; decode also reads the older object form {"tag": name}. An enum with a payload in any
# variant keeps the object form (json-enum).
enum Mode
  Fast
  Slow
end

enum Maybe
  Just(Int)
  Nothing
end

struct Settings
  mode: Mode
  modes: List[Mode]
  spare: Optional[Mode]
  by_name: Map[String, Mode]
end

struct Pinned
  pinned: JSON.Field[Mode]
end

def main() -> Void
  settings = Settings(mode: Mode.Slow, modes: [Mode.Fast, Mode.Slow], spare: some(Mode.Fast), by_name: {"a": Mode.Fast})
  text = JSON.encode(settings)
  puts(text)
  puts(JSON.decode(text, Settings).unwrap! == settings)
  puts(JSON.from(settings))
  for mode in [Mode.Fast, Mode.Slow]
    puts("#{JSON.encode(mode)} #{JSON.decode(JSON.encode(mode), Mode).unwrap! == mode}")
  end

  puts(JSON.encode(Maybe.Nothing))
  puts(Mode.codec.encode(Mode.Fast))
  puts(Mode.codec.decode("\"Slow\""))

  puts("-- the older object form")
  puts(JSON.decode("{\"tag\":\"Fast\"}", Mode))
  puts(JSON.decode("{\"tag\":\"Slow\",\"values\":[]}", Mode))
  old = "{\"mode\":{\"tag\":\"Fast\"},\"modes\":[{\"tag\":\"Slow\"},\"Fast\"],\"spare\":{\"tag\":\"Slow\"},\"by_name\":{}}"
  puts(JSON.decode(old, Settings))

  puts("-- errors")
  puts(JSON.decode("\"Medium\"", Mode))
  puts(JSON.decode("1", Mode))
  puts(JSON.decode("{\"tag\":\"Medium\"}", Mode))
  puts(JSON.decode("{\"mode\":\"Fast\",\"modes\":[\"Fast\",true],\"by_name\":{}}", Settings))
  puts(JSON.decode("{\"mode\":\"Fast\",\"modes\":[],\"spare\":2,\"by_name\":{}}", Settings))
  puts(JSON.decode("\"Nothing\"", Maybe))
  puts(JSON.decode("{\"mode\":\"Fast\",\"modes\":[],\"spare\":\"Medium\",\"by_name\":{}}", Settings))
  puts(JSON.decode("{\"pinned\":2}", Pinned))

  puts("-- a JSON.Field")
  puts(JSON.encode(Pinned(pinned: JSON.Field.Value(Mode.Fast))))
  puts(JSON.encode(Pinned(pinned: JSON.Field.Null)))
  puts(JSON.decode("{\"pinned\":\"Slow\"}", Pinned))
  puts(JSON.decode("{\"pinned\":{\"tag\":\"Slow\"}}", Pinned))
  puts(JSON.decode("{\"pinned\":null}", Pinned))
  puts(JSON.decode("{}", Pinned))

  puts("-- schema")
  puts(JSON.schema(Mode))
  puts(JSON.schema(Settings).get("$defs").unwrap!)
end
