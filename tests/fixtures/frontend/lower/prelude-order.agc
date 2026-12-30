# The files of the prelude go into the program in order of name, not in the order of the calls.
def main() -> Void
  names = ["a", "b"].map(&String.upcase)
  size = some(names.size).map { |n| n + 1 }
  puts("#{[1, 2].map(&Int.to_s)} #{size.unwrap_or(0)} #{names.first}")
end
