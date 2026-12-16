def echo(socket: UDP.Socket) -> Int
  count = 0
  got = UDP.recvfrom(socket, 1000, 30000).unwrap!
  while got.data != "stop".bytes
    UDP.send(socket, got.data, got.host, got.port, 5000).unwrap!
    count += 1
    got = UDP.recvfrom(socket, 1000, 30000).unwrap!
  end

  count
end

def wait(socket: UDP.Socket) -> Result[UDP.Datagram] = UDP.recvfrom(socket, 100, 60000)

def main() -> Void
  server = UDP.bind("127.0.0.1", 0).unwrap!
  port = UDP.local_port(server)
  echoer = Task.spawn_owning(&echo, server)
  client = UDP.bind("127.0.0.1", 0).unwrap!
  every = Bytes.from_list((0..255).to_a).unwrap!
  for data in ["one".bytes, "".bytes, every]
    UDP.send(client, data, "localhost", port, 5000).unwrap!
    got = UDP.recvfrom(client, 1000, 5000).unwrap!
    IO.inspect([got.data == data, got.host == "127.0.0.1", got.port == port])
  end

  UDP.send(client, "stop".bytes, "127.0.0.1", port, 5000).unwrap!
  IO.inspect(Task.await(echoer))
  # The task owned the socket, so its end closed it and freed the port.
  again = UDP.bind("127.0.0.1", port).unwrap!
  IO.inspect(UDP.local_port(again) == port)
  # A read cancelled while it waits leaves its place: the next datagram goes to the next read.
  IO.inspect(Task.map([again], 1, 50) do |s: UDP.Socket| UDP.recvfrom(s, 100, 60000) end)
  UDP.send(client, "kept".bytes, "127.0.0.1", port, 5000).unwrap!
  IO.inspect(UDP.recvfrom(again, 100, 5000).unwrap!.data == "kept".bytes)
  # A close while a read waits ends the read.
  waiter = Task.spawn(&wait, again)
  Task.sleep(20)
  UDP.close(again)
  IO.inspect(Task.await(waiter))
  IO.inspect(again)
  UDP.close(client)
end
