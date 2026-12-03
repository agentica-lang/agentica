## The String methods of the compiler prelude (see list.agc).

private

def chars(s: String) -> List[String] = s.split("")

# Characters go in slices of at most 1024: a block that reads another string cannot make each step walk from the start.
def each_char(s: String, block: Fn[String, Void]) -> Void
  start = 0
  while start < s.length
    size = (s.length - start).clamp(0, 1024)
    for c in s.slice(start, size).split("")
      block.call(c)
    end
    start += size
  end
end

def empty(s: String) -> Bool = s.length == 0
