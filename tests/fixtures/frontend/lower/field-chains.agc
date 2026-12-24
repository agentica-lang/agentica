# In a chain of field reads each read writes the destination of the chain; a struct bound to a name keeps its register.
struct Point
  x: Float
  y: Float
end

struct Tower
  at: Point
end

struct World
  tower: Tower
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

def main() -> Void
  world = World(tower: Tower(at: Point(x: 1.0, y: 2.0)))
  puts(far(world.tower) + kept(world.tower) + three(world))
end
