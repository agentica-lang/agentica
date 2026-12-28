# Names that C cannot have (its keywords, ? and !, a module block) or would share: one name in two files, one
# long start.
@Native(pure, file)

import Other from "other"

module Count
  def down(n: Int) -> Int
    return n if n <= 0

    down(n - 1) + 1
  end
end

def int(n: Int) -> Int
  return n if n <= 0

  int(n - 1) + 1
end

def odd?(n: Int) -> Bool
  return false if n == 0

  !odd?(n - 1)
end

def main!(n: Int) -> Int
  return Other.int(n) if n <= 0

  main!(n - 1) + Other.int(n) + int(n) + Count.down(n)
end

def a_name_with_more_than_forty_characters_in_1(n: Int) -> Int
  return n if n <= 0

  a_name_with_more_than_forty_characters_in_1(n - 1)
end

def a_name_with_more_than_forty_characters_in_2(n: Int) -> Int
  return n if n <= 0

  a_name_with_more_than_forty_characters_in_2(n - 1)
end

def main() -> Void
  puts(main!(3))
  puts(odd?(2))
  puts(a_name_with_more_than_forty_characters_in_1(1) + a_name_with_more_than_forty_characters_in_2(1))
end
