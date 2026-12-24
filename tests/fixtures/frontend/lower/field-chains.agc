# In a chain of field reads each read writes the destination of the chain; a struct bound to a name keeps its register.
struct Point
  x: Float
  y: Float
end

struct Tower
  at: Point
  run: Fn[Int, Int]
end

struct World
  tower: Tower
end

struct Line
  from: Point
  to: Point
end

struct Link
  next: Step
end

struct Step
  point: Link
end

def far(tower: Tower) -> Float = tower.at.x + tower.at.y

def kept(tower: Tower) -> Float
  at = tower.at
  x = at.x
  x + at.y
end

def three(world: World) -> Float = world.tower.at.x

def same_variable(p: Link) -> Link
  p = p.next.point
  p
end

def calls(world: World) -> Int
  n = 1
  n = world.tower.run(n)
  n + [world.tower.run(3)].size
end

def comptime_fields(line: Line) -> Float
  sum = 0.0
  last = 0.0
  comptime for field in Line.members
    last = line[field].x
    sum += line[field].y
  end

  sum + last
end

# The call that gives the codec keeps its window; only the reads after it write the variable.
def codec_members(codecs: Fn[Codec[Point]]) -> Int
  fields = Tower.members
  fields = codecs.call().members
  fields.size
end

def main() -> Void
  world = World(tower: Tower(at: Point(x: 1.0, y: 2.0), run: ->(n) { n + 1 }))
  puts(far(world.tower) + kept(world.tower) + three(world))
  puts(calls(world))
  puts(comptime_fields(Line(from: world.tower.at, to: world.tower.at)))
  puts(codec_members(-> { Point.codec }))
end
