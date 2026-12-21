---
title: GC
weight: 12
description: Ejecuta el recolector de basura, devuelve al sistema las páginas libres del heap y lee contadores del heap.
source_hash: "c4b2de5be40e"
---

`GC` ejecuta el recolector de basura y lee contadores del heap. `GC.start` puede pausar todas las tareas varias veces, con pausas más largas cuantos más datos activos haya, así que llámalo en momentos tranquilos como el final de una importación grande y no en cada solicitud. No existe `GC.enable` ni `GC.disable`: las tareas comparten un mismo heap, de modo que una tarea no puede desactivar la recolección para el resto del programa.

## GC.start {#gcstart}

```signature
GC.start() -> Void
```

Ejecuta recolecciones completas hasta que dos seguidas no liberan ningún bloque de memoria (normalmente 3, como máximo 8) y devuelve las páginas libres del heap al sistema operativo, incluso cuando `AGENTICA_GC_UNMAP` está en `off`. `GC.collect` es un alias de `GC.start`.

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

- `count`: cantidad total de recolecciones de basura completadas hasta el momento. Cada llamada a `GC.start` lo incrementa en más de uno.
- `heap_bytes`: bytes del heap mapeados que mantiene el recolector; excluye las páginas devueltas al sistema operativo.
- `free_bytes`: bytes en bloques totalmente libres del heap mapeado. Los bloques parcialmente ocupados no cuentan, así que `heap_bytes - free_bytes` no mide el tamaño de los datos activos.

En una compilación sin libgc, los tres campos valen `0`.

```agentica {mode="check"}
def main() -> Void
  stats: GC.Stat = GC.stat
  puts("collections=#{stats.count} heap=#{stats.heap_bytes} free=#{stats.free_bytes}")
end
```
