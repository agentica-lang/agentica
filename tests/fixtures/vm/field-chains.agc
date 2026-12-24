# Chains of field reads whose result goes to a variable that the same statement reads: the variable holds the struct in
# the middle for a moment. The loops are hot, so the JIT compiles the same reads.
struct Node
  id: Int
  hops: List[Hop]
end

struct Hop
  next: Next
end

struct Next
  point: Node
end

struct Pair
  left: Int
  right: Int
end

struct Ring
  a: Pair
  b: Pair
end

struct World
  ring: Ring
  scale: Float
end

def chain(length: Int) -> Node
  node = Node(id: length, hops: [])
  for id in 1...length
    node = Node(id: length - id, hops: [Hop(next: Next(point: node))])
  end

  node
end

# p = p.next.point, with a List on the way: a value of a struct that holds itself directly cannot be built.
def last_id(p: Node) -> Int
  while p.hops.size > 0
    p = p.hops[0].next.point
  end

  p.id
end

def weigh(x: Int, ring: Ring, y: Int) -> Int = x * 100 + ring.b.left * 10 + y

def mixed(world: World, rounds: Int) -> String
  x = 1
  f = 0.5
  round = 0
  while round < rounds
    x = world.ring.a.left + x % 7 + world.ring.b.right
    x = x - world.ring.a.right
    x = weigh(world.ring.a.left, world.ring, x)
    f = f / 2.0 + world.scale
    ring = world.ring
    x = ring.b.left + x % 1000
    x = world.ring.b.right * ring.a.left + x
    round += 1
  end

  y = x
  y = world.ring.b.left
  "#{x} #{y} #{f}"
end

def main() -> Void
  puts(last_id(chain(3000)))
  world = World(ring: Ring(a: Pair(left: 3, right: 4), b: Pair(left: 5, right: 6)), scale: 1.5)
  puts(mixed(world, 3000))
end
