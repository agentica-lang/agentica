LF = 10

DOLLAR = 36

def scale() -> Int
  return 1
end

# Pipelined RESP requests ("*3\r\n$3\r\nSET\r\n$9\r\nkey:12345\r\n$N\r\nvalue...\r\n"), as a key-value server reads
# them (#2076).
def requests(count: Int) -> Bytes
  Bytes.build do |out|
    for i in 0...count
      key = "key:#{i * 7919 % 100003}"
      value = "value-#{i}-#{i % 9973}"
      out.write("*3\r\n$3\r\nSET\r\n$", key.bytes.length, "\r\n", key, "\r\n")
      out.write("$", value.bytes.length, "\r\n", value, "\r\n")
    end
  end
end

# Walks the buffer with Bytes.index for each line end and Bytes.to_i for each length, then reads each argument
# byte by byte with buf[i] up to buf.size: the reader loops that the JIT runs inline.
def scan(buf: Bytes) -> Int
  total = 0
  at = 0
  while at < buf.size
    lf = buf.index(LF, at).unwrap!
    items = buf.to_i(at + 1, lf - at - 2).unwrap!
    at = lf + 1
    for _k in 0...items
      lf = buf.index(LF, at).unwrap!
      if buf[at] != DOLLAR
        return -1
      end
      size = buf.to_i(at + 1, lf - at - 2).unwrap!
      at = lf + 1
      stop = at + size
      while at < stop
        total = (total * 31 + buf[at]) % 1000000007
        at += 1
      end
      at += 2
    end
  end
  total
end

def main() -> Void
  count = 20000
  buf = requests(count)
  checksum = 0
  for _r in 0...(20 * scale())
    checksum = (checksum + scan(buf)) % 1000000007
  end
  puts("resp-scan #{count} #{buf.size}: checksum #{checksum}")
end
