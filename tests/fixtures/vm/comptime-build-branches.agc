# T.build: the last statement of a copy gives the field through a case or an if with else, nested too, and inside a
# trailing comptime if; every branch gives the field's type, or every branch a Result of it.

struct Pair
  a: Int
  b: Int
end

struct Row
  name: String
  size: Int
end

def from_case[T](m: Map[String, Int]) -> Result[T]
  T.build do |field|
    case m.get(field.name, 0)
      0 -> error("zero #{field.name}")
      _ -> ok(m.get(field.name, 0))
    end
  end
end

def from_if[T](m: Map[String, Int]) -> Result[T]
  T.build do |field|
    comptime if field.type == Int
      n = m.get(field.name, 0)
      if n == 0
        error("zero #{field.name}")
      elsif n < 0
        ok(-n)
      else
        ok(n)
      end
    else
      error("not an Int")
    end
  end
end

def nested[T](m: Map[String, Int]) -> Result[T]
  T.build do |field|
    comptime if field.type == Int
      x = m.get(field.name, 0)
      case x
        0 -> error("zero #{field.name}")
        _ ->
          if x > 100
            error("big #{field.name}")
          else
            ok(x * 10)
          end
      end
    else
      ok(field.name)
    end
  end
end

def main() -> Void
  r1: Result[Pair] = from_case({"a": 1, "b": 2})
  puts(r1)
  r2: Result[Pair] = from_case({"a": 1})
  puts(r2)
  r3: Result[Pair] = from_if({"a": -3, "b": 4})
  puts(r3)
  r4: Result[Pair] = from_if({"a": 5})
  puts(r4)
  r5: Result[Row] = from_if({"name": 1})
  puts(r5)
  r6: Result[Row] = nested({"size": 2})
  puts(r6)
  r7: Result[Row] = nested({"size": 200})
  puts(r7)
  r8: Result[Row] = nested({})
  puts(r8)
  plain = Pair.build do |field|
    if field.name == "a"
      1
    else
      case field.name
        "b" -> 2
        _ -> 3
      end
    end
  end
  puts(plain)
end
