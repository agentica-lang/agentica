## A table of entries that the writer interns: the constants, the struct updates, the builtins or the JSON types. The
## spans have a table of their own (Spans.Table). An entry is found by a text key, and the table keeps the bytes of its
## entries in the order they were added, which is the order of the section in the file.

import Wire from "bytecode_bytes"

## The entries added so far, and how many. index maps a key to the number of its entry.
struct Pool
  index: Map[String, Int]
  chunks: Wire.Chunks
  count: Int
end

## A pool and the number of an entry of it.
struct Interned
  pool: Pool
  id: Int
end

## A pool with no entry.
def empty() -> Pool = Pool(index: {}, chunks: Wire.start(), count: 0)

## The pool with a new entry for the key, numbered pool.count of the pool before.
def add(pool: Pool, key: String, bytes: List[Int]) -> Pool
  Pool(index: pool.index.put(key, pool.count), chunks: Wire.add(pool.chunks, bytes), count: pool.count + 1)
end

## The number of the entry for the key, or none when the pool has no such entry. Callers build the
## bytes of an entry only after this gives none, so a key that is already there costs no bytes.
def find(pool: Pool, key: String) -> Optional[Int] = pool.index.get(key)

## The entry for the key, added when it is new: its number, and the pool that holds it.
def intern(pool: Pool, key: String, bytes: List[Int]) -> Interned
  found = find(pool, key)
  return Interned(pool: pool, id: found.unwrap!) if found.some?

  Interned(pool: add(pool, key, bytes), id: pool.count)
end
