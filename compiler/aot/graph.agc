## The groups of functions that reach each other in a graph of calls.

## The group of each node, named by one of its nodes: two nodes are in one group when each reaches the other. edges has
## the nodes that a node goes to, all of them in `nodes`.
def groups(nodes: List[Int], edges: Map[Int, List[Int]]) -> Map[Int, Int]
  reversed: Map[Int, List[Int]] = {}
  for node in nodes
    for next_node in edges.get(node, [])
      reversed = reversed.put(next_node, reversed.get(next_node, []).push(node))
    end
  end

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
      waiting = waiting.concat(reversed.get(node, []))
    end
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
