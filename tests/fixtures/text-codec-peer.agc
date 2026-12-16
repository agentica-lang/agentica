# Reads a JSON Cases document on stdin and prints, as JSON, the answer of
# Bytes.decode, String.from_bytes, Bytes.scrub or String.encode for each case
# (a failed decode answers details["byte"] in data, which the test compares
# with Python, then 1 when the bytes before it decode, else 0, a check of the
# VM against itself; scrub replaces
# with text, "default" for U+FFFD; tail answers incomplete_utf8_length in data; stream
# scrubs the data in chunks of size bytes, keeping the bytes that incomplete_utf8_length
# counts for the next chunk, and answers the count of each chunk in data); tests/test_vm_text_codecs.py
# compares them with Python's bytes.decode and str.encode. JSON has no byte
# type, so the bytes come and go as lists of Ints.
struct Case
  op: String
  encoding: String
  data: List[Int]
  text: String
  size: Int
end

struct Cases
  cases: List[Case]
end

struct Answer
  passed: Bool
  data: List[Int]
  text: String
  message: String
end

def stream_scrub(data: Bytes, size: Int) -> Answer
  step = [size, 1].max.unwrap!
  text = ""
  kept_by_chunk: List[Int] = []
  carry = Bytes.from_list([]).unwrap!
  at = 0
  while at < data.length
    chunk = carry + data.slice(at, [step, data.length - at].min.unwrap!)
    at += step
    kept = chunk.incomplete_utf8_length
    kept_by_chunk = kept_by_chunk.append(kept)
    text += chunk.take(chunk.length - kept).scrub
    carry = chunk.drop(chunk.length - kept)
  end
  Answer(passed: true, data: kept_by_chunk, text: text + carry.scrub, message: "")
end

def decode(c: Case, data: Bytes) -> Result[String]
  return String.from_bytes(data) if c.op == "from_bytes"

  data.decode(c.encoding)
end

def prefix_decodes(data: Bytes, at: Int, encoding: String) -> Int
  return 0 if at < 0 or not data.slice(0, at).decode(encoding).ok?

  1
end

def answer(c: Case) -> Answer
  return stream_scrub(Bytes.from_list(c.data).unwrap!, c.size) if c.op == "stream"
  if c.op == "tail"
    return Answer(passed: true, data: [Bytes.from_list(c.data).unwrap!.incomplete_utf8_length], text: "", message: "")
  end
  if c.op == "scrub"
    data = Bytes.from_list(c.data).unwrap!
    return Answer(passed: true, data: [], text: data.scrub, message: "") if c.text == "default"
    return Answer(passed: true, data: [], text: data.scrub(c.text), message: "")
  end
  if c.op == "decode" or c.op == "from_bytes"
    data = Bytes.from_list(c.data).unwrap!
    case decode(c, data)
      ok(text) -> return Answer(passed: true, data: [], text: text, message: "")
      error(e) ->
        at = e.details.get("byte", "-1").to_i.unwrap!
        return Answer(passed: false, data: [at, prefix_decodes(data, at, c.encoding)], text: "", message: e.message)
    end
  end

  case c.text.encode(c.encoding)
    ok(bytes) -> Answer(passed: true, data: bytes.to_a, text: "", message: "")
    error(e) -> Answer(passed: false, data: [], text: "", message: e.message)
  end
end

def main() -> Void
  cases = JSON.decode(IO.read(), Cases).unwrap!.cases
  puts(JSON.encode(cases.map do |c: Case| answer(c) end))
end
