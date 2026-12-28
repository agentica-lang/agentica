## A file with no mark: only what a marked function calls is looked at.

def same(n: Int) -> Int = n

def text(n: Int) -> Int = "#{n}".length

def other(n: Int) -> Int = [n].size
