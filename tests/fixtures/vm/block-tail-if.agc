struct Rule
  apply: Fn[Int, String]
end

enum Shape
  Dot
  Circle(Int)
end

def twice(f: Fn[Int, Int]) -> List[Int] = [f.call(1), f.call(2)]

def checked(n: Int) -> Result[Int]
  if n > 2
    error("#{n} is too big")
  else
    ok(n * 10)
  end
end

def noisy(n: Int) -> Int
  puts("noisy #{n}")
  n
end

def nested(shapes: List[Shape], limit: Int) -> List[String]
  shapes.map do |shape|
    case shape
      Shape.Dot -> "dot"
      Shape.Circle(r) ->
        if r > limit
          case r % 2
            0 -> "big even"
            _ -> "big odd"
          end
        elsif r == limit
          return "limit"
        else
          "small #{r}"
        end
    end
  end
end

def countdown(n: Int) -> Int
  step: Fn[Int, Int] = ->(left) {
    if left == 0
      0
    else
      countdown(left - 1)
    end
  }

  step.call(n)
end

def silent(n: Int) -> Task[Void]
  task: Task[Void] = Task.spawn {
    if n > 5
      noisy(n)
    else
      _ = noisy(n + 1)
    end
  }

  task
end

# In a block that may be Void: a nested case, a nested if and a return.
def sized(n: Int) -> Task[String]
  Task.spawn do
    if n > 9
      case n % 2
        0 -> "even"
        _ ->
          if n > 20
            "big odd"
          else
            "odd"
          end
      end
    elsif n == 9
      return "nine"
    else
      "small"
    end
  end
end

def each_once[T](f: Fn[Int, T]) -> List[T] = [f.call(1), f.call(2)]

def main() -> Void
  words = ["a", "b"].map do |w|
    if w == "a"
      w.upcase
    else
      w
    end
  end

  puts(words)
  puts(
    [3, 1, 2].sort_by { |n|
      if n == 3
        0
      else
        n
      end
    },
  )

  sum = [1, 2, 3, 4].reduce(0) do |acc, n|
    if n % 2 == 0
      acc + n
    else
      acc
    end
  end

  puts(sum)
  puts(nested([Shape.Dot, Shape.Circle(1), Shape.Circle(5), Shape.Circle(8), Shape.Circle(9)], 5))

  tasks = Task.map([1, 2, 3], 2, 1000) do |n|
    if n == 1
      error("one")
    else
      value = try checked(n)
      ok(value + 1)
    end
  end

  puts(tasks.map { |r| r.unwrap_or(-1) })

  lazy: Lazy[Int] = [1, 2].lazy.map { |n|
    if n == 1
      try checked(n)
    else
      n
    end
  }

  puts(lazy.to_a)

  rule = Rule(
    apply: ->(n) {
      if n > 0
        "plus"
      else
        "minus"
      end
    },
  )

  puts(rule.apply(-1))
  puts(
    [1, 2].map do |n|
      if n == 1
        return "first"
      else
        "later"
      end
    end,
  )

  found = twice do |n|
    index = 0
    while index < 5
      index += 1
      next if index < n

      break
    end

    if index == 1
      index
    else
      index * 100
    end
  end

  puts(found)
  puts(countdown(3))

  Task.await(silent(3))
  sizes = [1, 9, 10, 11, 21].map do |n| Task.await(sized(n)) end
  puts(sizes)

  names = (1..3).map do |n|
    if n > 1
      n.to_s
    else
      "one"
    end
  end

  puts(names)

  half = some(4).map do |n|
    if n % 2 == 0
      n / 2
    else
      return -1
    end
  end

  puts(half)

  sign = ->(n: Int) {
    if n < 0
      "minus"
    else
      "plus"
    end
  }

  puts(sign.call(-3))
  puts(
    each_once do |n|
      if n == 1
        [n]
      else
        []
      end
    end,
  )

  mixed = Task.spawn do
    case half
      some(2) -> noisy(2)
      some(_) -> "other"
      none -> puts("none")
    end
  end

  Task.await(mixed)
  [1, 2].each do |n|
    if n == 1
      noisy(n)
    else
      puts("each #{n}")
    end
  end
end
