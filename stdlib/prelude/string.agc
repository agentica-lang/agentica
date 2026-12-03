## The String methods of the compiler prelude (see list.agc).

private

def chars(s: String) -> List[String] = s.split("")

# The slices of at most 1024 characters are all cut before the first call, while s holds the task's UTF-8 cursor: a
# block that reads another string moves it, and a slice cut after that would walk from an end of s.
def each_char(s: String, block: Fn[String, Void]) -> Void
  slices: List[String] = []
  start = 0
  while start < s.length
    size = (s.length - start).clamp(0, 1024)
    slices = slices.push(s.slice(start, size))
    start += size
  end
  for slice in slices
    for c in slice.split("")
      block.call(c)
    end
  end
end

def empty(s: String) -> Bool = s.length == 0
