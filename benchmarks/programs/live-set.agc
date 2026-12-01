def scale() -> Int
  return 1
end

# A store that keeps 200,000 entries alive while requests replace values and read them back, as a key-value server
# does: every collection marks the whole live set, so how often the collector runs decides the time (#2077).
def main() -> Void
  keys = 200000
  requests = 400000 * scale()
  store: Map[String, Bytes] = {}
  for i in 0...keys
    store = store.put("key:#{i}", "value-#{i}-#{i * 7919 % 1000003}".bytes)
  end
  checksum = 0
  for r in 0...requests
    key = "key:#{r * 7919 % keys}"
    store = store.put(key, "value-#{r}-#{r % 9973}".bytes)
    value = store[key]
    reply = Bytes.concat(["$#{value.length}\r\n".bytes, value, "\r\n".bytes])
    checksum = (checksum + reply.length * (r % 31 + 1)) % 1000000007
  end
  puts("live-set #{keys} #{requests}: checksum #{checksum} size #{store.size}")
end
