---
title: GC
weight: 12
description: Trigger garbage collection, return free heap pages to the system, and read heap counters.
---

`GC` triggers garbage collection and reads heap counters. `GC.start` can pause all tasks several times, with longer pauses when more data is live, so call it at quiet moments such as the end of a large import rather than on every request. There is no `GC.enable` or `GC.disable`: tasks share one heap, so one task cannot turn off collection for the rest of the program.

## GC.start

```signature
GC.start() -> Void
```

Runs full collections until two in a row free no memory block (usually 3, at most 8) and returns free heap pages to the operating system, even when `AGENTICA_GC_UNMAP` is `off`. `GC.collect` is an alias of `GC.start`.

Each call charges a full scheduler turn, so a task that calls `GC.start` in a loop yields to other tasks and stops at `--max-steps`. In a build without libgc, `GC.start` does nothing. Returning pages requires libgc built with unmapping support (enabled in the vendored build on Linux, macOS and Windows; a system libgc build depends on the system package).

```agentica
def main() -> Void
  before = GC.stat
  GC.start
  after = GC.stat
  puts(after.count >= before.count)
end
```

```output
true
```

## GC.stat

```signature
GC.stat() -> GC.Stat
```

Reads the collector counters from one synchronized snapshot and returns a `GC.Stat` struct with three `Int` fields:

- `count`: total garbage collections completed so far. Each `GC.start` increases it by more than one.
- `heap_bytes`: mapped heap bytes currently held by the collector; excludes pages that have been returned to the operating system.
- `free_bytes`: bytes in wholly free blocks of the mapped heap. Partly used blocks do not count, so `heap_bytes - free_bytes` does not measure live data.

In a build without libgc, all three fields are `0`.

```agentica {mode="check"}
def main() -> Void
  stats: GC.Stat = GC.stat
  puts("collections=#{stats.count} heap=#{stats.heap_bytes} free=#{stats.free_bytes}")
end
```
