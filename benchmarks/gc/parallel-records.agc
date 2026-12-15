# Readers in TASKS tasks parse a shared list of LINES lines into records and send them in chunks of 128 through one
# bounded channel to main (#2305). The heap grows while it runs, so a GC whose rule collects at every growth shows.
# Usage: agentica parallel-records.agc TASKS LINES
struct Rec
  id: Int
  fields: Map[String, String]
  tags: List[String]
  score: Int
end

struct Job
  lines: List[String]
  lo: Int
  hi: Int
  out: Channel[List[Rec]]
end

def parse(line: String) -> Rec
  parts = line.split(",")
  fields: Map[String, String] = {
    "name": parts[1].upcase,
    "email": "#{parts[1]}@#{parts[2]}",
    "host": parts[2],
    "raw": line,
  }

  Rec(id: parts[0].to_i!, fields: fields, tags: parts[3].split(";"), score: parts[4].to_i! * 2)
end

def reader(job: Job) -> Result[Int]
  chunk: List[Rec] = []
  for i in job.lo...job.hi
    chunk = chunk.push(parse(job.lines[i]))
    if chunk.size == 128
      try job.out.send(chunk, 60000)
      chunk = []
    end
  end
  if chunk.size > 0
    try job.out.send(chunk, 60000)
  end
  ok(job.hi - job.lo)
end

def line(i: Int) -> String = "#{i},user#{i % 977},host#{i % 31}.example,a;b#{i % 7};c,#{i % 1000}"

def main() -> Void
  args = System.args
  tasks = args[0].to_i!
  n = args[1].to_i!
  lines = (0...n).map { |i| line(i) }
  out: Channel[List[Rec]] = Channel.new(64)
  per = n / tasks
  started = Time.monotonic_ms
  readers = (0...tasks).map do |k|
    hi = (k + 1) * per
    if k == tasks - 1
      hi = n
    end
    Task.spawn(&reader, Job(lines: lines, lo: k * per, hi: hi, out: out))
  end

  count = 0
  score = 0
  while count < n
    case out.recv(60000)
      ok(records) ->
        count += records.size
        for r in records
          score += r.score + r.tags.size
        end
      error(e) ->
        puts("recv: #{e}")
        System.exit(1)
    end
  end
  for r in readers
    _ = Task.await(r)
  end
  ms = [Time.monotonic_ms - started, 1].max.unwrap_or(1)
  puts("records=#{count} ms=#{ms} records_per_s=#{count * 1000 / ms} checksum=#{score}")
end
