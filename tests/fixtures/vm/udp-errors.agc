def kind(result: Result[UDP.Socket]) -> String
  case result
    ok(_) -> "ok"
    error(err) -> err.kind
  end
end

def main() -> Void
  socket = UDP.bind("127.0.0.1", 0).unwrap!
  port = UDP.local_port(socket)
  IO.inspect(UDP.bind("127.0.0.1", -1))
  IO.inspect(UDP.bind("127.0.0.1", 65536))
  IO.inspect(UDP.bind("127.0.0.1#{String.from_code(0)}", 0))
  puts(kind(UDP.bind("127.0.0.1", port)))
  IO.inspect(UDP.recvfrom(socket, 0, 1000))
  IO.inspect(UDP.recvfrom(socket, 65536, 1000))
  IO.inspect(UDP.recvfrom(socket, 1, 0))
  IO.inspect(UDP.recvfrom(socket, 1, 30))
  IO.inspect(UDP.send(socket, "x".bytes, "127.0.0.1", 0, 1000))
  IO.inspect(UDP.send(socket, "x".bytes, "127.0.0.1", 65536, 1000))
  IO.inspect(UDP.send(socket, "x".bytes, "127.0.0.1", port, 0))
  IO.inspect(UDP.send(socket, "x".bytes, "127.0.0.1#{String.from_code(0)}", port, 1000))
  IO.inspect(UDP.send(socket, Bytes.from_list(List.repeat(7, 65536)).unwrap!, "127.0.0.1", port, 1000))
  # A datagram over max_bytes is an error, and it is gone: the next read gets the next datagram.
  UDP.send(socket, Bytes.from_list(List.repeat(7, 2000)).unwrap!, "127.0.0.1", port, 1000).unwrap!
  UDP.send(socket, "next".bytes, "127.0.0.1", port, 1000).unwrap!
  IO.inspect(UDP.recvfrom(socket, 1000, 5000))
  IO.inspect(UDP.recvfrom(socket, 1000, 5000).unwrap!.data.decode("UTF-8"))
  UDP.close(socket)
  UDP.close(socket)
  IO.inspect(UDP.send(socket, "x".bytes, "127.0.0.1", port, 1000))
  IO.inspect(UDP.recvfrom(socket, 1, 1000))
  puts(UDP.local_port(socket) == port)
end
