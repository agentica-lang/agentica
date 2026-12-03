# Checks JSON.decode with strict: true against the vectors of tests/fixtures/json-strict-vectors.py: each document is
# decoded from its text and from its JSON.Value value, and both must give the peer's encoded text or error message.
struct Empty
end

struct Server
  host: String
  timeout_ms: Int = 1000
end

struct Config
  name: String
  server: Server
  replicas: List[Server] = []
  labels: Map[String, Int] = {}
  backup: Optional[Server]
  features: Optional[Empty]
end

# The outcome of one decode in the peer's words: "ok", a tab and the encoded text, or "error", a tab and the message.
def outcome(decoded: Result[Config]) -> String
  case decoded
    ok(config) -> "ok\t#{JSON.encode(config)}"
    error(message) -> "error\t#{message}"
  end
end

def check(line: String) -> Int
  fields = line.split("\t")
  want = "#{fields[1]}\t#{fields[2]}"
  from_text = outcome(JSON.decode(fields[0], Config, strict: true))
  from_value = outcome(JSON.decode(JSON.parse(fields[0]).unwrap!, Config, strict: true))
  if from_text != want or from_value != want
    puts("#{fields[0]}: text gave #{from_text}, Json gave #{from_value}, want #{want}")
    return 1
  end

  0
end

def main() -> Void
  _ = IO.gets()
  count = 0
  failed = 0
  running = true
  while running
    case IO.gets()
      ok(line) ->
        failed += check(line)
        count += 1
      error(_) -> running = false
    end
  end

  if failed == 0
    puts("#{count} vectors ok")
  else
    puts("#{failed} of #{count} vectors failed")
  end
end
