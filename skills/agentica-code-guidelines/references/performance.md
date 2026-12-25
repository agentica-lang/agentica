# Performance rules

Clear code comes first: change a function for speed only when a profile shows
that it is hot, and keep the change only if the measurement improves; the
exceptions are in "Repeated work". The costs, the profiler and its report are
in `agentica-programming` `references/performance.md`; this file adds the
bad/good code. Find the work done for each item before you change anything: a
closure called for each character, a table built on each call, a call for each
token.

## Tables built once

A table that does not depend on the arguments is a module constant.

```ruby
# bad
def vowel?(c: String) -> Bool = c == "a" or c == "e" or c == "i" or c == "o" or c == "u"
```

```ruby
# good
VOWELS = Set.new(["a", "e", "i", "o", "u"])

def vowel?(c: String) -> Bool = VOWELS.include?(c)
```

A key-to-value `if` chain is a `Map` constant read with `get`:
`NAMES.get(letter, "unknown")`.

## Strings

Build text with `push` and one `join`; `s = s + piece` in a loop copies the
text each time (quadratic). A `List` grown with `+` is the same. Code that reads
untrusted input (a parser, a stream) gets a test with a large input and a time
bound, which a quadratic copy fails.

```ruby
# bad
s = s + "ab"
```

```ruby
# good
parts = parts.push("ab")    # in the loop
return parts.join("")       # once, after it
```

## Repeated work

These two need no profile, as the good code stays simple. For each loop, and
each block of `map`, `select` or `any?`, ask how often it runs with ten times
the items.

A search in a list inside another loop costs n x m: put the keys in a `Set` (or
a `Map`) once, before the loop.

```ruby
# bad
gone = before.select { |a| not after.any? { |b| b.id == a.id } }
```

```ruby
# good
alive = Set.new(after.map { |b| b.id })
gone = before.select { |a| not alive.include?(a.id) }
```

When an unchanged item adds nothing to the result and few items change, skip
the unchanged ones first.

```ruby
# bad
for i in 0...before.size
  lost = lost + [before[i].hp, 0].max.unwrap! - [after[i].hp, 0].max.unwrap!
end
```

```ruby
# good
for i in 0...before.size
  next if after[i].hp == before[i].hp
  lost = lost + [before[i].hp, 0].max.unwrap! - [after[i].hp, 0].max.unwrap!
end
```

Stop there: a cache or an index that must be kept in step with the data needs
a profile that asks for it.
