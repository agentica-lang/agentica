# OpenSSL.PKey.generate_key("RSA") runs on the compute pool, as the KDF calls
# of kdf-pool do: the generating task parks, and the other task of its
# scheduler keeps running. The generating task logs "start" before the call
# and "done" after it; main logs "tick", lets the other task run
# (Task.sleep(0)) and logs "tick" again. A 3072-bit key takes OpenSSL a tenth
# of a second or more, thousands of times what main needs; a call that held
# its scheduler would end its turn with the key, so at one scheduler the log
# would read start, tick, done, tick. A cancel ends the wait at once: a
# generation that has started runs to its end and its key is dropped, one that
# has not is skipped. At one scheduler the pool has one thread, so the call of
# cancel_queued waits behind the generation ahead of it and is always skipped,
# and the key ahead is right. At more schedulers that call may start at once;
# a 4096-bit generation is slow enough that the cancel, which needs only main
# to wake up, almost always comes first: a margin, not a guarantee.
def generate(bits: Int) -> Result[OpenSSL.PKey] = OpenSSL.PKey.generate_key("RSA", bits: bits)

def describe(key: OpenSSL.PKey) -> String
  data = "rsa keygen pool".bytes
  "#{key.algorithm} #{key.private?} #{key.sign(data).size} #{key.verify_pss(key.sign_pss(data), data)}"
end

def outcome(r: Result[OpenSSL.PKey]) -> String
  case r
    ok(key) -> describe(key)
    error(e) -> "error #{e.kind}"
  end
end

def race() -> Void
  log: Channel[String] = Channel.new(4)
  started: Channel[Bool] = Channel.new(1)
  task = Task.spawn do
    _ = log.send("start", 0)
    _ = started.send(true, 0)
    key = generate(3072)
    _ = log.send("done", 0)
    key
  end
  _ = started.recv(60000)
  _ = log.send("tick", 0)
  Task.sleep(0)
  _ = log.send("tick", 0)
  key = describe(Task.await(task).unwrap!)
  words = [log.recv(0).unwrap!, log.recv(0).unwrap!, log.recv(0).unwrap!, log.recv(0).unwrap!]
  puts("race: #{words.join(" ")} #{key}")
end

def cancel_one() -> Void
  started: Channel[Bool] = Channel.new(1)
  task = Task.spawn do
    _ = started.send(true, 0)
    generate(4096)
  end
  _ = started.recv(60000)
  Task.cancel(task)
  puts("cancelled: #{outcome(Task.await(task))}")
end

def cancel_queued() -> Void
  started: Channel[Bool] = Channel.new(1)
  ahead = Task.spawn do
    _ = started.send(true, 0)
    generate(2048)
  end
  _ = started.recv(60000)
  queued = Task.spawn do
    _ = started.send(true, 0)
    generate(4096)
  end
  _ = started.recv(60000)
  Task.cancel(queued)
  puts("queued: #{outcome(Task.await(queued))}")
  puts("ahead: #{describe(Task.await(ahead).unwrap!)}")
end

def main() -> Void
  race()
  cancel_one()
  cancel_queued()
end
