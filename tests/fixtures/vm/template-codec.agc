# T.codec and JSON.schema(T) in derivations: each instance gives what the named type gives.

@Derive(json_text)
struct Address
  city: String
  zip: Optional[String]
end

@Derive(json_text)
struct User
  name: String
  age: Int
  home: Address
end

enum Mode
  On
  Off
end

@Derivation(json_text)
def from_json[T](text: String) -> Result[T] = T.codec.decode(text)

@Derivation(json_text)
def schema_text[T]() -> String = JSON.schema(T).to_s

@Derivation(json_text)
def codec_schema[T]() -> JSON.Value = T.codec.schema

@Derivation(json_text)
def round_trip[T](value: T) -> Result[T] = T.codec.decode(T.codec.encode(value))

def main() -> Void
  puts(User.from_json("{\"name\": \"Ana\", \"age\": 41, \"home\": {\"city\": \"Lima\"}}"))
  puts(Address.from_json("{\"city\": \"Quito\", \"zip\": \"170150\"}"))
  puts(Address.from_json("{\"zip\": null}"))
  puts(User.schema_text)
  puts(Address.schema_text)
  puts(User.schema_text == JSON.schema(User).to_s and Address.schema_text == JSON.schema(Address).to_s)
  puts(User.codec_schema == JSON.schema(User) and Address.codec_schema == JSON.schema(Address))
  ann = User(name: "Ann", age: 7, home: Address(city: "Cusco", zip: none))
  puts(ann.round_trip)
  puts(round_trip(ann) == User.codec.decode(User.codec.encode(ann)))
  mode: Result[Mode] = from_json("\"Off\"")
  puts(mode)
end
