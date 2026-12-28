## The groups of functions that reach each other in a graph of calls.

## The group of each node, named by one of its nodes: two nodes are in one group when each reaches the other. edges has
## the nodes that a node goes to, all of them in `nodes`.
def groups(nodes: List[Int], edges: Map[Int, List[Int]]) -> Map[Int, Int]
  against = reversed(nodes, edges)

  # Kosaraju: a walk against the edges from the node that a walk along them left last stays in the group of that node.
  found: Map[Int, Int] = {}
  for root in left_order(nodes, edges).reverse
    waiting = [root]
    at = 0
    while at < waiting.size
      node = waiting[at]
      at += 1
      next if found.has_key?(node)

      found = found.put(node, root)
      waiting = waiting.concat(against.get(node, []))
    end
  end

  found
end

## The graph with each edge the other way.
def reversed(nodes: List[Int], edges: Map[Int, List[Int]]) -> Map[Int, List[Int]]
  against: Map[Int, List[Int]] = {}
  for node in nodes
    for target in edges.get(node, [])
      against = against.put(target, against.get(target, []).push(node))
    end
  end

  against
end

## The nodes of `first` and those that they reach.
def reached(edges: Map[Int, List[Int]], first: List[Int]) -> Set[Int]
  found: Set[Int] = Set.new([])
  waiting = first
  at = 0
  while at < waiting.size
    node = waiting[at]
    at += 1
    next if found.include?(node)

    found = found.add(node)
    waiting = waiting.concat(edges.get(node, []))
  end

  found
end

private

# The nodes in the order a depth-first walk leaves them.
def left_order(nodes: List[Int], edges: Map[Int, List[Int]]) -> List[Int]
  left: List[Int] = []
  seen: Set[Int] = Set.new([])
  for root in nodes
    # A node that was entered is on the stack a second time, as -1 - node: it is left when that comes up.
    stack = [root]
    while stack.size > 0
      node = stack.last
      stack = stack.take(stack.size - 1)
      if node < 0
        left = left.push(-1 - node)
      elsif !seen.include?(node)
        seen = seen.add(node)
        stack = stack.push(-1 - node).concat(edges.get(node, []))
      end
    end
  end

  left
end
