---
title: GC
weight: 12
description: Ejecuta el recolector de basura, devuelve al sistema las páginas libres del heap y lee contadores del heap.
source_hash: "42fa184b6648"
---

`GC` ejecuta el recolector de basura y lee contadores del heap. `GC.start` detiene todas las tareas mientras se ejecuta, durante más tiempo cuanto más datos activos haya, así que llámalo en momentos tranquilos como el final de una importación grande y no en cada solicitud. No existe `GC.enable` ni `GC.disable`: las tareas comparten un mismo heap, de modo que una tarea no puede desactivar la recolección para el resto del programa.

## GC.start {#gcstart}

```signature
GC.start() -> Void
```

Ejecuta una recolección de basura completa y devuelve las páginas libres del heap al sistema operativo, incluso cuando `AGENTICA_GC_UNMAP` está en `off`. `GC.collect` es un alias de `GC.start`.

Cada llamada cobra un turno completo del planificador, de modo que una tarea que llama a `GC.start` en un bucle cede el paso a otras tareas y se detiene con `--max-steps`. En una compilación sin libgc, `GC.start` no hace nada. Devolver páginas requiere libgc compilado con soporte de desmapeo (activado en la compilación integrada en Linux, macOS y Windows; en libgc del sistema depende del paquete del sistema).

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

## GC.stat {#gcstat}

```signature
GC.stat() -> GC.Stat
```

Lee los contadores del recolector desde una instantánea sincronizada y devuelve una estructura `GC.Stat` con tres campos `Int`:

- `count`: cantidad total de recolecciones de basura completadas hasta el momento.
- `heap_bytes`: bytes del heap mapeados que mantiene el recolector; excluye las páginas devueltas al sistema operativo.
- `free_bytes`: bytes libres dentro del heap mapeado, listos para reutilizar; excluye las páginas devueltas al sistema operativo.

En una compilación sin libgc, los tres campos valen `0`.

```agentica {mode="check"}
def main() -> Void
  stats: GC.Stat = GC.stat
  puts("collections=#{stats.count} heap=#{stats.heap_bytes} free=#{stats.free_bytes}")
end
```
