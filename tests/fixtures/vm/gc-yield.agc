def acknowledge(ch: Channel[Int]) -> Int
  ch.send(1, 0).unwrap!
  1
end

def main() -> Void
  ack: Channel[Int] = Channel.new(1)
  other = Task.spawn(&acknowledge, ack)
  for i in 1..3
    GC.start
    if i == 2
      puts(ack.recv(0).ok?)
    end
  end
  puts(Task.await(other))
end
