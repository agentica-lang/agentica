def main() -> Void
  puts("before")
  ms = 0
  puts(Task.map([1], 2, ms) do |n| ok(n) end)
  puts("after")
end
