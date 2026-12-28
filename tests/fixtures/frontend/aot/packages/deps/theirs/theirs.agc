@Native(pure, file)

## A package with a mark for its whole file: one function that fits and one that does not.

def same(n: Int) -> Int = n * 1

def text(n: Int) -> Int = "#{n}".length
