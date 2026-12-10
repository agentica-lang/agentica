## A stepper that reads the bytes of a young value across turns: a regex search and an edit distance read their texts,
## and a gunzip step the bytes of its item, while an evacuation moves them (the `evac` hook of agc_stepper). Each
## value is made in the turn that starts its stepper, after the task took chunks. The check mode of a GC-stress
## build, which evacuates at every turn, faults on a pointer that did not move.

import Regex from "std/regex"

def churn(n: Int) -> Int
  t = 0
  for i in 0...n
    t += "junk-#{i}-padpadpad".size
  end
  t
end

def main() -> Void
  re = Regex.compile("w[0-9]+7 ").unwrap!
  warm = churn(3000) % 2
  puts(Regex.find_all("w16 w17 w27 w3 " * 600, re).size + warm)
  warm = churn(3000) % 2
  puts(("12345678" * 375).edit_distance("87654321" * 375) + warm)
  warm = churn(3000) % 2
  packed = Bytes.concat([("abcdefgh" * 100000).bytes].lazy.gzip.to_a.unwrap!)
  sizes = [packed].lazy.gunzip.map { |b| b.size + churn(500) % 2 }.reduce(warm) do |sum, n| sum + n end
  puts(sizes)
end
