def main() -> Void
  began = Time.monotonic_ms()
  counts: Map[String, Int] = {}
  items: List[Int] = []
  length = 0
  round = 0
  while round < 60000
    word = "w#{round * 31 % 97}"
    counts = counts.put(word, counts.get(word, 0) + 1)
    items = items.push(word.length + round % 7)
    length += "#{word}=#{items[round]}".length
    round += 1
  end
  total = 0
  for item in items
    total += item
  end
  IO.warn("ms #{Time.monotonic_ms() - began}")
  puts("words #{counts.size} #{length} #{total}")
end
