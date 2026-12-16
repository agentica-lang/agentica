def main() -> Void
  a = UDP.bind("127.0.0.1", 0).unwrap!
  b = UDP.bind("127.0.0.1", 0).unwrap!
  port = UDP.local_port(b)
  IO.inspect(UDP.send(a, "x".bytes, 1000))
  IO.inspect(UDP.connect(a, "127.0.0.1", 0, 1000))
  IO.inspect(UDP.connect(a, "127.0.0.1", port, 0))
  IO.inspect(UDP.connect(a, "127.0.0.1#{String.from_code(0)}", port, 1000))
  IO.inspect(UDP.send(a, "x".bytes, 0))
  IO.inspect(UDP.send(a, Bytes.from_list(List.repeat(7, 65536)).unwrap!, 1000))
  IO.inspect(UDP.connect(a, "127.0.0.1", port, 1000))
  IO.inspect(UDP.connect(a, "127.0.0.1", port, 1000))
  IO.inspect(UDP.send(a, "x".bytes, "127.0.0.1", port, 1000))
  IO.inspect(UDP.send(a, "hello".bytes, 1000))
  got = UDP.recvfrom(b, 100, 5000).unwrap!
  puts(got.data.decode("UTF-8").unwrap!)
  puts(got.port == UDP.local_port(a))
  UDP.send(b, "back".bytes, got.host, got.port, 1000).unwrap!
  IO.inspect(UDP.recvfrom(a, 100, 5000).unwrap!.data.decode("UTF-8"))
  UDP.close(a)
  IO.inspect(UDP.connect(a, "127.0.0.1", port, 1000))
  IO.inspect(UDP.send(a, "x".bytes, 1000))
  UDP.close(b)
end
