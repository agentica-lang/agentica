## A file with no mark: only what a marked function calls is looked at.

struct Size
  width: Int
  unit: String = "m"
end

def scaled(n: Int, unit: String = "m") -> Int = n

def same(n: Int) -> Int = n

def text(n: Int) -> Int = "#{n}".length

def other(n: Int) -> Int = [n].size
