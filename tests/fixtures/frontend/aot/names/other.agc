## Another function of the same name.

def int(n: Int) -> Int
  return 1 if n <= 0

  int(n - 2) + 1
end
