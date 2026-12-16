## Test driver of tests/test_std_uri.py: reads one JSON case per line of stdin, runs one function of std/uri and prints
## one JSON line with the result.

import URI from "std/uri"

# A case holds both inputs so one type decodes every line: `text` for the component functions and the query decoder,
# `pairs` for the query encoder.
struct Case
  op: String
  text: String
  pairs: List[URI.Pair]
end

# `message` is empty on success, and `details` are those of the error. `text` is the string result and `pairs` the
# pairs of `decode_www_form`.
struct Reply
  success: Bool
  message: String
  details: Map[String, String]
  text: String
  pairs: List[URI.Pair]
end

def text_reply(result: Result[String]) -> Reply
  case result
    ok(text) -> Reply(success: true, message: "", details: {}, text: text, pairs: [])
    error(e) -> Reply(success: false, message: e.message, details: e.details, text: "", pairs: [])
  end
end

def run_case(c: Case) -> Reply
  case c.op
    "encode_www_form_component" -> text_reply(ok(URI.encode_www_form_component(c.text)))
    "encode_uri_component" -> text_reply(ok(URI.encode_uri_component(c.text)))
    "decode_www_form_component" -> text_reply(URI.decode_www_form_component(c.text))
    "decode_uri_component" -> text_reply(URI.decode_uri_component(c.text))
    "encode_www_form" -> text_reply(ok(URI.encode_www_form(c.pairs)))
    "decode_www_form" ->
      case URI.decode_www_form(c.text)
        ok(pairs) -> Reply(success: true, message: "", details: {}, text: "", pairs: pairs)
        error(e) -> Reply(success: false, message: e.message, details: e.details, text: "", pairs: [])
      end
    _ -> Reply(success: false, message: "unknown op #{c.op}", details: {}, text: "", pairs: [])
  end
end

def main() -> Void
  while true
    line = IO.gets()
    return if !line.ok?
    case JSON.decode(line.unwrap!, Case)
      ok(c) -> puts(JSON.encode(run_case(c)))
      error(message) ->
        puts(JSON.encode(Reply(success: false, message: "bad case: #{message}", details: {}, text: "", pairs: [])))
    end
  end
end
