---
title: File, Dir y Path
weight: 2
description: Lee y escribe archivos, lista y crea directorios, y crea rutas.
source_hash: "b886ff8b9cc7"
---

Cada función de archivo recibe un tiempo de espera en milisegundos y devuelve un `Result`. Su valor predeterminado es 30000, y puede omitirse. `File.open` también toma `"read"` como modo predeterminado, y `File.each_line` y `File.foreach` toman 65536 como predeterminado de `buffer_bytes`.

- El texto es UTF-8. Una llamada de texto lee o escribe como máximo 1 MiB (`File.sha256` lee bytes en flujo y no tiene límite). Los archivos tienen los permisos del usuario que ejecuta el programa.
- Con `--deny-fs` (o `--sandbox`), cada llamada de esta página, salvo `Path.join`, `Lazy.write_lines` y `Lazy.write_bytes`, devuelve un error que empieza por `denied: --deny-fs`.
- Los archivos regulares usan un grupo de 4 hilos, compartido con las consultas DNS y la carga de certificados TLS, así que las llamadas esperan a que haya un hilo libre cuando se ejecutan muchas. Auméntalo (como máximo 1024) antes de que empiece el programa: `UV_THREADPOOL_SIZE=16 agentica app.agc`.
- Las tuberías, las FIFO y las terminales no usan el grupo y esperan en el bucle de eventos, así que su tiempo de espera siempre termina la espera. `File.read_text` de una tubería lee hasta que el escritor la cierra.
- Las llamadas de archivo aceptan archivos regulares y los enlaces simbólicos a ellos, y también FIFO, tuberías y dispositivos que pueden esperar. Rechazan los directorios, una ruta que no existe para una lectura, y una ruta que vuelve a abrir una tubería que la VM creó para sí misma. `File` es un nombre reservado, con los miembros `File.Handle` y `File.Info`; un handle de archivo es opaco.

## File.write_text {#filewrite_text}

```signature
File.write_text(path: String, text: String, timeout_ms: Int = 30000) -> Result[Void]
```

Crea o reemplaza un archivo con el texto.

```agentica {mode="check"}
def main() -> Void
  r = File.write_text("notes.txt", "first line\n", 1000)
  puts(r)
end
```

```text
ok()
```

## File.replace {#filereplace}

```signature
File.replace(path: String, data: Bytes, timeout_ms: Int = 30000) -> Result[Void]
```

Reemplaza un archivo regular existente con como máximo 16 MiB de bytes en un solo paso, así que un lector ve el archivo antiguo o el nuevo, nunca una parte ni ningún archivo. Úsalo para guardar un archivo que la gente edita, como hace `agentica fmt`.

```agentica {mode="check"}
def main() -> Void
  r = File.replace("notes.txt", "second draft\n".bytes, 1000)
  puts(r)
end
```

- Los bytes van a un archivo nuevo en la misma carpeta, que solo el propietario puede leer mientras se escribe; después toma los bits de permiso del archivo antiguo, se vacía en el disco y se renombra sobre él. Un fallo quita el archivo nuevo y deja el antiguo como estaba. Un proceso terminado a la fuerza durante la escritura puede dejar un archivo oculto `.agc-PID-N.tmp` en la carpeta. Escribir necesita permiso de escritura en la carpeta.
- Un enlace simbólico se sigue y sigue siendo un enlace: se reemplaza el archivo al que apunta. El archivo nuevo pertenece al usuario que ejecuta el programa, y un enlace físico al archivo antiguo conserva los bytes antiguos.
- El archivo debe existir y ser un archivo regular: una ruta que falta da `error("filesystem: cannot resolve path ...")`, y un directorio o una FIFO dan `error("filesystem: path does not refer to a regular file")`. Usa `File.write_text` para crear un archivo.
- En Windows, un archivo de solo lectura es un error, y no se escribe nada. De los atributos del archivo antiguo solo se conserva el bit de solo lectura: la ACL viene de la carpeta, y los atributos de oculto y de sistema se descartan.
- En POSIX la carpeta se vacía después de renombrar, pero un vaciado fallido no se informa. Cuando el archivo nuevo debe sobrevivir a un corte de luz, llama a [`Dir.sync`](/library/io-and-system/files/#dirsync) sobre su carpeta.

## File.copy {#filecopy}

```signature
File.copy(from: String, to: String, timeout_ms: Int = 30000) -> Result[Void]
```

Copia el archivo regular `from` en `to` con los bits de permiso de `from`, así que un programa guardado como `0o755` sigue siendo ejecutable. Quien lee `to` ve el archivo antiguo o la copia completa, nunca una parte. El archivo puede tener cualquier tamaño.

```agentica {mode="check"}
def main() -> Void
  File.write_text("tool.sh", "echo hi\n", 1000).unwrap!
  File.chmod("tool.sh", 0o755, 1000).unwrap!
  File.copy("tool.sh", "tool-backup.sh", 1000).unwrap!
  puts(File.stat("tool-backup.sh", 1000).unwrap!.mode)
end
```

- Los bytes van a un archivo nuevo en la carpeta de `to`, o en la carpeta del archivo que nombra un enlace en `to`. En POSIX solo el propietario puede leerlo mientras se escribe; después toma los bits de permiso de `from`, se vuelca al disco y se renombra sobre el destino, como hace `Path.replace`. La umask no se aplica, y setuid, setgid y sticky no se copian. En un sistema de archivos que no guarda bits de permiso (vfat, exFAT) el archivo nuevo conserva los bits que le dio el sistema. Un fallo borra el archivo nuevo y deja el destino como estaba. Un proceso terminado a mitad de la copia puede dejar un archivo oculto `.agc-PID-N.tmp` en esa carpeta. Copiar necesita permiso de escritura en esa carpeta.
- `to` se reemplaza cuando existe y se crea cuando no existe. Un enlace simbólico en `to` se sigue y sigue siendo un enlace, como con `File.replace` y `File.write_text`: el archivo al que apunta es el que se reemplaza, y un enlace roto da `io.not_found`. Una carpeta en `to`, también detrás de un enlace, da `io.is_directory`, y uno que no es un archivo regular (una FIFO, un dispositivo o un socket) da `io.exists`; entonces no se lee nada. Un enlace simbólico `from` se sigue. Un `from` que no es un archivo regular (una carpeta, una FIFO o un dispositivo) da `error("filesystem: path does not refer to a regular file")`, sin esperar.
- El archivo nuevo pertenece al usuario que ejecuta el programa. El propietario, las fechas y los demás atributos de `from` no se copian, y un enlace duro de `to` conserva los bytes antiguos. Copiar un archivo sobre sí mismo deja una copia de él.
- Los `details` de un error guardan `from` bajo `"path"` y `to` bajo `"to"`.
- Un tiempo de espera termina la copia: se detiene en su siguiente bloque de 64 KiB o antes del renombrado, borra el archivo nuevo y deja `to` como estaba; el volcado final al disco no se puede interrumpir. Lo mismo hace el fin del programa, que espera esa parada corta. Una tarea cancelada solo deja de esperar: su copia llega hasta el final.
- Windows conserva solo el bit de solo lectura de `from`, y rechaza con `io.permission` un `to` de solo lectura, dejándolo como estaba.

## File.append_text {#fileappend_text}

```signature
File.append_text(path: String, text: String, timeout_ms: Int = 30000) -> Result[Void]
```

Añade texto al final de un archivo. Crea el archivo si no existe.

## File.read_text {#fileread_text}

```signature
File.read_text(path: String, timeout_ms: Int = 30000) -> Result[String]
```

Lee un archivo entero como texto.

```agentica {mode="check"}
def main() -> Void
  case File.read_text("notes.txt", 1000)
    ok(text) -> puts("#{text.strip.split("\n").size} lines")
    error(message) -> IO.warn("cannot read: #{message}")
  end
end
```

## File.binread {#filebinread}

```signature
File.binread(path: String, timeout_ms: Int = 30000) -> Result[Bytes]
```

Lee un archivo entero como [`Bytes`](/library/data-structures/bytes/), como `File.binread` de Ruby: los bytes tal cual, sin decodificar. Abre, lee y cierra el archivo en un solo paso, así que cuesta un viaje al grupo de hilos de archivos donde `File.open`, `File.read_bytes` y `File.close` cuestan tres.

```agentica {mode="check"}
def main() -> Void
  case File.binread("logo.png", 1000)
    ok(data) -> puts("#{data.length} bytes")
    error(message) -> IO.warn("cannot read: #{message}")
  end
end
```

- Un archivo de más de 16 MiB es `error("filesystem: file exceeds 16777216 bytes", kind: "io.too_large")`; uno más grande se lee por partes con `File.open` y `File.read_bytes`.
- Una tubería o un FIFO se lee hasta que quien escribe lo cierra, y un dispositivo que informa tamaño 0 (`/dev/zero`), hasta el límite. Un directorio o una ruta que no existe es un error, como con `File.read_text`.

## File.sha256 {#filesha256}

```signature
File.sha256(path: String, timeout_ms: Int = 30000) -> Result[Bytes]
```

Calcula el hash de un archivo entero con SHA-256 y devuelve los 32 bytes del resumen criptográfico como un [`Bytes`](/library/data-structures/bytes/), los mismos bytes que da `OpenSSL.Digest.sha256` para el mismo contenido; `OpenSSL.Digest.hexencode` los escribe en hexadecimal. Lee el archivo en trozos de 64 KiB, así que un archivo que supera con mucho el límite de texto de 1 MiB también se puede calcular.

```agentica {mode="check"}
def main() -> Void
  case File.sha256("notes.txt", 1000)
    ok(digest) -> puts(OpenSSL.Digest.hexencode(digest))
    error(message) -> IO.warn("cannot hash: #{message}")
  end
end
```

- Solo se calculan los archivos regulares; los enlaces simbólicos se siguen. Una ruta que falta, un directorio, una FIFO, una tubería o un dispositivo dan `error("filesystem: path does not refer to a regular file")`, igual que `File.read_text`.
- `timeout_ms` cubre la llamada entera y debe ser positivo, si no `error("filesystem: timeout must be positive milliseconds")`. Cuando se agota, la llamada devuelve `error("filesystem: operation timed out")` y el hash en curso se descarta. Una tarea cancelada se quita de la misma forma.
- No hay instantánea: un escritor concurrente cambia el resumen criptográfico. Para verificar una descarga, escríbela con un nombre temporal, calcula su hash y después muévela a su sitio con `Path.rename` o `Path.replace`.

## File.stat {#filestat}

```signature
File.stat(path: String, timeout_ms: Int = 30000) -> Result[File.Info]
```

Devuelve un `File.Info`: `kind`, `size_bytes`, `modified_seconds`, `mode`, `user_id`, `group_id`. Un enlace simbólico se sigue.

- `kind` usa el nombre de `File::Stat#ftype` de Ruby: `"file"` (solo un archivo regular), `"directory"`, `"fifo"`, `"socket"`, `"characterSpecial"` (como `/dev/null`), `"blockSpecial"` o `"unknown"`. Windows da `"file"`, `"directory"`, `"link"` (`File.lstat` de un punto de reanálisis) y `"characterSpecial"` para `NUL`. Comprueba `kind == "file"` antes de leer una ruta que tú no creaste: una lectura de una FIFO puede esperar a un escritor.

- `mode` son los bits de permiso como un `Int`, con setuid, setgid y sticky: `rw-------` es 384 (octal 600).
- Windows no tiene bits de Unix ni ids de propietario: `mode` es solo el atributo de solo lectura (438 escribible, 292 de solo lectura; no dice nada sobre la ACL), y `user_id` y `group_id` son siempre 0, que no es el propietario.
- Para comprobar que una ruta existe (el `File.exist?` de Ruby), usa `File.stat(path, 1000).ok?`, o `File.lstat` cuando cuenta un enlace roto: no hay una llamada aparte, porque el resultado ya lo dice y una comprobación en disco necesita un tiempo de espera y un error.

```agentica {mode="check"}
def main() -> Void
  info = File.stat("notes.txt", 1000).unwrap!
  puts("#{info.kind}: #{info.size_bytes} bytes, mode #{info.mode}")
end
```

## File.lstat {#filelstat}

```signature
File.lstat(path: String, timeout_ms: Int = 30000) -> Result[File.Info]
```

Igual que `File.stat`, pero no sigue el enlace simbólico: `kind` es `"link"`, `size_bytes` es la longitud del texto del enlace, y los demás campos son los del propio enlace.

## File.chmod {#filechmod}

```signature
File.chmod(path: String, mode: Int, timeout_ms: Int = 30000) -> Result[Void]
```

Cambia los bits de permiso del archivo o directorio en `path`, en la forma que lee `File.stat`: `File.chmod(path, 0o755)` hace ejecutable un archivo. `mode` es octal, así que escribe `0o755` (`755` es `0o1363`). Va de 0 a 4095 (octal 7777, con setuid, setgid y sticky); otro valor da un error `argument`, y una ruta que no existe da `io.not_found`.

- Un enlace simbólico se sigue, así que cambia su destino.
- Unix: los bits van a `chmod(2)` tal como se dan, y la umask no se aplica. El sistema puede borrar setgid cuando no perteneces al grupo del archivo.
- Windows no tiene bits de Unix: en un archivo solo cuenta el bit de escritura del propietario. Con ese bit puesto el archivo es escribible (`File.stat` da 438), y sin él es de solo lectura (292). Los demás bits se ignoran. Un directorio recibe el mismo atributo, que Windows no hace cumplir, así que los archivos de su interior siguen siendo escribibles.
- Un tiempo de espera da un error, pero el cambio ya iniciado llega hasta el final.

```agentica {mode="check"}
def main() -> Void
  File.write_text("tool.sh", "echo hi\n", 1000).unwrap!
  File.chmod("tool.sh", 0o755, 1000).unwrap!
  puts(File.stat("tool.sh", 1000).unwrap!.mode)
end
```

## File.symlink {#filesymlink}

```signature
File.symlink(target: String, link: String, timeout_ms: Int = 30000) -> Result[Void]
```

Crea el enlace simbólico `link` cuyo texto es `target`, como el `File.symlink` de Ruby (primero el destino, después el enlace).

- El texto se guarda tal como se da, y `target` no tiene que existir: se crea un enlace a una ruta que no existe (un enlace roto), y funciona cuando el destino aparece. Un `target` relativo se lee desde la carpeta de `link`, no desde el directorio de trabajo, así que `File.symlink("a.txt", "dir/b.txt")` enlaza `dir/b.txt` con `dir/a.txt`.
- Nunca reemplaza nada: cuando `link` existe (un archivo, una carpeta u otro enlace, roto o no), la llamada falla con `io.exists` y nada cambia. Una carpeta que falta en `link` da `io.not_found`. Un `target` o un `link` vacío, con un NUL, y en Windows uno que empieza por `\\.\` o `\\?\` dan un error `argument`. Los `details` de un error guardan el `link` tal como se dio bajo `"path"` y el `target` bajo `"to"`.
- Windows crea el enlace con `CreateSymbolicLinkW` y la opción que deja crearlo a un usuario sin el privilegio (necesita el Modo de desarrollador activado; un administrador no necesita nada). Cuando el sistema lo rechaza por falta de ese derecho, o responde `ENOTSUP`, el error tiene la clase `io.unsupported`. Una `/` de `target` pasa a `\`. Un `target` que es una carpeta al hacer la llamada da un enlace de carpeta, y uno que aún no existe da un enlace de archivo, así que crea primero la carpeta.
- Un tiempo de espera da un error, pero la llamada ya iniciada llega hasta el final.

```agentica {mode="check"}
def main() -> Void
  File.write_text("model-v2.gguf", "weights", 1000).unwrap!
  File.symlink("model-v2.gguf", "model.gguf", 1000).unwrap!
  puts(File.readlink("model.gguf", 1000).unwrap!)
end
```

## File.readlink {#filereadlink}

```signature
File.readlink(path: String, timeout_ms: Int = 30000) -> Result[String]
```

Da el texto del enlace simbólico en `path` tal como se creó, sin comprobar que nombre algo, así que un enlace roto se lee bien. Una `path` que no es un enlace es un error `io.failed`, y una que no existe es `io.not_found`. El texto debe ser UTF-8: un enlace creado por otro programa con otros bytes es un error `text.encoding`, nunca un texto cambiado. El último nombre de `path` no se sigue, pero un enlace en una carpeta superior sí.

- Para distinguir un enlace de otros archivos, `File.lstat(path).unwrap!.kind == "link"` (una `path` que no existe es un error ahí).
- Windows da `/` por cada `\` del texto, que `File.symlink` vuelve a escribir como `\`: `File.symlink(File.readlink(a).unwrap!, b)` crea un enlace con el mismo texto en todos los sistemas.

```agentica {mode="check"}
def main() -> Void
  case File.readlink("model.gguf", 1000)
    ok(text) -> puts("model.gguf -> #{text}")
    error(e) -> puts(e.kind)
  end
end
```

## File.open y File.close {#fileopen-and-fileclose}

```signature
File.open(path: String, mode: String = "read", timeout_ms: Int = 30000) -> Result[File.Handle]
File.close(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Void]
```

Abre un archivo para trabajar en flujo.

| Modo | Significado |
|---|---|
| `"read"` | leer un archivo existente |
| `"write"` | crear el archivo, o vaciarlo |
| `"append"` | escribir al final del archivo |
| `"create_private"` | un archivo nuevo que solo tú puedes leer y escribir |
| `"temp"` | como `"create_private"`, y el archivo se borra al cerrar el handle salvo que su ruta se haya movido |

`"create_private"` falla cuando la ruta ya existe (también un enlace colgado) y nunca sigue un enlace, así que otro usuario no puede desviar la escritura. En Unix: modo 0600, o menos cuando la umask quita bits. En Windows: una DACL protegida que solo concede acceso al usuario actual; la creación falla salvo que el objeto abierto tenga ese propietario y esa DACL.

`"temp"` sirve para un archivo que no debe quedar a medias: escríbelo, muévelo a su nombre final con [`Path.replace`](/library/io-and-system/files/#pathreplace) mientras el handle sigue abierto, y cierra el handle. El cierre borra el archivo solo si su ruta aún nombra el archivo que creó el handle, así que un archivo movido, u otro archivo en esa ruta, se queda. Un handle que el programa nunca cierra (su tarea se cancela, falla o termina, o el programa termina) se cierra igual, así que un archivo a medias no se queda. Un programa que termina por SIGKILL o por un fallo deja el archivo. La comprobación de la ruta es de mejor esfuerzo: un proceso que cambie la ruta entre la comprobación y el borrado pierde el archivo que puso. `File.close` devuelve un error cuando el borrado falla por cualquier motivo salvo una ruta que ya no existe; el cierre implícito de una tarea cancelada no puede informarlo. Un sistema de archivos sin número de inodo rechaza la apertura.

`close` escribe los datos pendientes. Cerrar dos veces está bien. Los tiempos de espera son milisegundos positivos e incluyen la espera del bloqueo del handle: un tiempo de espera durante una E/S activa cierra el handle, y uno mientras se espera el bloqueo lo deja abierto.

- Un archivo pertenece a la tarea que lo abrió y se cierra, con sus datos escritos, cuando esa tarea termina. `Task.await` de esa tarea devuelve el control después de que se escriban los datos de un archivo regular (no un vaciado a una FIFO o a una tubería), así que un padre que espera a un auxiliar lee todo lo que este escribió. Un `close` sobre un archivo que ya se está cerrando espera a ese cierre.
- Al final del programa, la ejecución espera a que se escriban los archivos abiertos y a que la salida de `puts` e `IO.warn` llegue a su tubería o a su archivo, como máximo 30 segundos (`--flush-timeout MS` o `AGENTICA_FLUSH_TIMEOUT_MS`; el flag tiene prioridad). Cuando se acaba el tiempo, el código de salida se mantiene y el error estándar recibe una línea que dice que los datos del archivo podrían no escribirse.
- Ante `SIGINT`, `SIGTERM`, `SIGHUP`, `SIGUSR1` o `SIGUSR2` a los que el programa no se ha suscrito ([`System.subscribe`](/library/io-and-system/system/#systemsubscribe)): primero se detienen los procesos hijos, después se escriben los archivos y luego el programa termina por esa señal. `SIGQUIT` hace lo mismo y termina con código 131, sin volcado de núcleo. Una segunda señal lo termina de inmediato, cuando los hijos ya se hayan detenido. Con `agentica`, Ctrl-C llega directamente al programa; `agentica` espera 2 segundos, envía `SIGTERM`, espera 2 más y después lo mata.
- Una ruta que vuelve a abrir una de las tuberías internas del programa, o el descriptor que hay detrás de stdout o stderr (`/proc/self/fd/5`), da `error("filesystem: path does not refer to a regular file")`. Las tuberías que el programa recibió al empezar (stdin, stdout, stderr, un `<(...)` de la shell) se abren por ruta.
- Windows: las llamadas de archivo solo aceptan archivos regulares (y carpetas donde se pretende una carpeta); una tubería con nombre o un dispositivo se rechazan de inmediato con `io.unsupported`.

```agentica {mode="check"}
def main() -> Void
  file = File.open("out.txt", "write", 1000).unwrap!
  _ = File.write(file, "hello\n", 1000)
  closed = File.close(file, 1000)
  puts(closed.ok?)
end
```

## File.open con un bloque {#fileopen-with-a-block}

```signature
File.open(path: String, mode: String = "read", timeout_ms: Int = 30000) do |file| ... end -> Result[T]
```

Abre el archivo, llama al bloque con el handle, cierra el handle con `File.close(file, timeout_ms)` cuando termina el bloque, y devuelve el `Result` del bloque. Úsalo para leer o escribir un archivo a través de un handle; abre y cierra un handle a mano solo cuando deba sobrevivir a un bloque, como uno compartido con tareas.

```agentica {mode="check"}
def main() -> Void
  r = File.open("out.txt", "write", 1000) do |file|
    try File.write(file, "hello\n")
    try File.write(file, "world\n")
    ok(2)
  end

  puts(r)
end
```

- El bloque devuelve un `Result[T]`, y `try` funciona en él. `T` viene del tipo esperado de la llamada (`r: Result[List[String]] = File.open(...) do ...`), o si no, del bloque. Un bloque que nunca devuelve `ok` (solo devuelve `error(...)`) no fija ningún `T`, y el `error(...)` del bloque es `CHECK-RESULT-TYPE` hasta que la variable tenga un tipo: `r: Result[Int] = File.open(...) do ... end`.
- `timeout_ms` limita la apertura y el cierre, cada uno por su lado; no limita el bloque, así que la llamada entera puede tardar más que `timeout_ms`. Las llamadas dentro del bloque tienen sus propios tiempos de espera.
- Si la apertura falla, el bloque no se ejecuta y la llamada devuelve el error de apertura.
- El handle se cierra tanto si el bloque devuelve `ok` como si devuelve `error`, incluidos un `return` anticipado y un `try` fallido. Después de `ok(value)`, la llamada devuelve `ok(value)`, o el error de cierre si el cierre falla: el cierre escribe los datos pendientes, así que su error importa. Después de un error, la llamada devuelve el error del bloque y descarta un error de cierre.
- Un error de runtime en el bloque termina la tarea, y el handle se cierra con la tarea, como se dijo antes. Un handle que se guarda después del bloque (devuelto en el `Result`) está cerrado: una llamada sobre él da `error("filesystem: file handle is closed")`.

## File.write y File.flush {#filewrite-and-fileflush}

```signature
File.write(handle: File.Handle, text: String, timeout_ms: Int = 30000) -> Result[Void]
File.flush(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Void]
```

`write` añade texto a un archivo abierto. `flush` entrega al sistema operativo lo que está en búfer; tras un corte de luz los datos aún pueden faltar. Para esperar a que estén en el disco, usa `File.sync`.

```agentica {mode="check"}
def save_lines(path: String, lines: List[String]) -> Result[Void]
  file = try File.open(path, "write", 1000)
  for line in lines
    try File.write(file, line + "\n", 1000)
  end

  try File.flush(file, 1000)
  File.close(file, 1000)
end

def main() -> Void
  puts(save_lines("list.txt", ["a", "b"]))
end
```

## File.sync {#filesync}

```signature
File.sync(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Void]
```

Escribe lo que está en búfer y espera a que los datos del archivo estén en el disco, así que sobreviven a un corte de luz o a una caída del sistema. Es `fdatasync` en Linux, `F_FULLFSYNC` en macOS (o lo más cercano que dé el sistema de archivos) y `FlushFileBuffers` en Windows, y se ejecuta en el grupo de hilos como las demás llamadas sobre archivos regulares.

- El handle debe estar abierto para escritura (`"write"`, `"append"`, `"create_private"` o `"temp"`); un handle de lectura da `io.failed`, y uno cerrado `io.closed`.
- Una tubería, una FIFO o una terminal no tienen un disco detrás: la llamada da error (`EINVAL`) y no escribe la salida en búfer; la escribe el siguiente `File.flush` o `File.close`.
- Después de un error, el estado de los datos del archivo es desconocido: en Linux, un segundo `File.sync` puede dar `ok` aunque los datos se hayan perdido. Cierra el archivo y recupéralo; no lo reintentes confiando en el resultado.
- No sincroniza la carpeta, así que un archivo recién creado o renombrado aún puede faltar en ella tras un corte de luz; [`Dir.sync`](/library/io-and-system/files/#dirsync) sí lo hace.
- Un tiempo de espera agotado da un error y cierra el handle, como en las demás llamadas sobre un handle, pero la sincronización iniciada llega hasta el final.

```agentica {mode="check"}
def append_record(path: String, record: String) -> Result[Void]
  file = try File.open(path, "append", 1000)
  try File.write(file, record + "\n", 1000)
  try File.sync(file, 5000)
  File.close(file, 1000)
end

def main() -> Void
  puts(append_record("log.txt", "first"))
end
```

## File.truncate {#filetruncate}

```signature
File.truncate(handle: File.Handle, size: Int, timeout_ms: Int = 30000) -> Result[Void]
```

Escribe lo que está en búfer y después recorta el archivo a `size` bytes, o lo alarga con bytes cero cuando es más corto. Úsalo para quitar la cola rota de un registro, y después `File.sync` para que el nuevo tamaño perdure. Es `ftruncate` en POSIX y `SetFileInformationByHandle` con `FileEndOfFileInfo` en Windows.

- El handle debe estar abierto para escritura, como en `File.sync`; un handle de lectura da `io.failed`, uno cerrado `io.closed`, y una tubería, una FIFO o una terminal dan error (`EINVAL`). Un `size` negativo es un error `argument`.
- La posición del handle no se mueve: un handle `"append"` escribe en el nuevo final, y un handle `"write"` sigue donde estaba y deja bytes cero hasta ahí.
- Un tiempo de espera agotado da un error y cierra el handle, como en las demás llamadas sobre un handle, pero el recorte iniciado llega hasta el final.

```agentica {mode="check"}
def drop_tail(path: String, kept: Int) -> Result[Void]
  file = try File.open(path, "append", 1000)
  try File.truncate(file, kept, 1000)
  try File.sync(file, 5000)
  File.close(file, 1000)
end

def main() -> Void
  puts(drop_tail("log.txt", 0))
end
```

## File.try_lock {#filetry_lock}

```signature
File.try_lock(handle: File.Handle, timeout_ms: Int = 30000) -> Result[Bool]
```

Toma un bloqueo exclusivo sobre el archivo abierto, sin esperar. `ok(true)` significa que es tuyo (también si este handle ya lo tiene), y `ok(false)` que otro handle o proceso lo tiene.

- Termina cuando el handle se cierra, cuando termina la tarea que lo abrió o cuando termina el programa, aunque se haya terminado a la fuerza. Un hijo de `Process.spawn` no lo retiene. No hay ninguna llamada para desbloquear.
- Unix: consultivo (`flock`), así que solo detiene el código que también lo pide. Windows: `LockFileEx` sobre todo el rango, y el sistema operativo rechaza las lecturas y escrituras a través de otros handles.
- Funciona cualquier modo de handle. Solo se puede bloquear un archivo regular (una tubería, una FIFO o `/dev/null` dan error).

```agentica {mode="check"}
def main() -> Void
  file = File.open("app.lock", "append", 1000).unwrap!
  if File.try_lock(file, 1000).unwrap!
    puts("running alone")
  else
    puts("another copy is running")
  end

  _ = File.close(file, 1000)
end
```

## File.read_line {#fileread_line}

```signature
File.read_line(handle: File.Handle, timeout_ms: Int = 30000) -> Result[String]
```

Lee una línea sin su terminador (LF o CRLF; una última línea sin terminador también cuenta). El texto es UTF-8 estricto. Al final del archivo, o ante un UTF-8 no válido, devuelve un resultado de error. Recorre con `while line.ok?`, o usa `File.each_line`. En una tarea cancelada no toma nada y devuelve `error("task: cancelled")`, así que la línea queda para el siguiente lector de un handle que comparten varias tareas; `File.read_bytes` hace lo mismo.

## File.each_line {#fileeach_line}

```signature
File.each_line(path: String, buffer_bytes: Int = 65536, timeout_ms: Int = 30000) do |line| ... end -> Result[Void]
```

Llama al bloque con cada línea, sin su terminador (LF y CRLF; una última línea sin terminador también se pasa). El archivo nunca se lee entero, así que funciona un archivo más grande que la memoria, y también las FIFO y las tuberías. El archivo se cierra por cualquier vía de salida.

- El bloque devuelve un `Result[Void]`: `ok()` sigue, y un `error(...)` se detiene y es el resultado. `try` y `return error(...)` funcionan en el bloque.
- `buffer_bytes` es la línea más larga, contando su terminador: de 1024 a 16777216; si no, `RUNTIME-INVALID-COUNT` antes de abrir el archivo. Una línea más larga termina la llamada con `error("filesystem: line exceeds buffer_bytes")`.
- `timeout_ms` limita cada lectura, la apertura y el cierre, no la llamada entera. Debe ser positivo, si no `error("filesystem: timeout must be positive milliseconds")`. Una tubería sin datos termina la llamada con un error.
- El texto es UTF-8 estricto: los bytes no válidos terminan la llamada con un error.
- Para encadenar pasos sobre las líneas (`select`, `map`, `first(n)` ...), usa [`File.foreach`](/library/data-structures/lazy/#fileforeach), un `Lazy[String]` con las mismas lecturas. Para escribir las líneas de un `Lazy[String]` en un archivo, usa [`write_lines`](/library/data-structures/lazy/#write_lines).

```agentica {mode="check"}
def main() -> Void
  r = File.each_line("notes.txt", 4096, 1000) do |line|
    return error("comment found: #{line}") if line.start_with?("#")

    ok()
  end

  puts(r)
end
```

## File.read_bytes y File.write_bytes {#fileread_bytes-and-filewrite_bytes}

```signature
File.read_bytes(handle: File.Handle, max_bytes: Int, timeout_ms: Int = 30000) -> Result[Bytes]
File.write_bytes(handle: File.Handle, bytes: Bytes, timeout_ms: Int = 30000) -> Result[Void]
```

Ambos reciben y devuelven un [`Bytes`](/library/data-structures/bytes/). `read_bytes` lee de 1 a 1048576 bytes y devuelve bytes vacíos al final del archivo; `write_bytes` escribe como máximo 1048576 bytes por llamada.

```agentica {mode="check"}
def main() -> Void
  out = File.open("data.bin", "write", 1000).unwrap!
  _ = File.write_bytes(out, Bytes.from_list([0, 1, 255]).unwrap!, 1000)
  _ = File.close(out, 1000)
  input = File.open("data.bin", "read", 1000).unwrap!
  puts(File.read_bytes(input, 16, 1000).unwrap!.to_a)
end
```

```text
[0, 1, 255]
```

## File.seek {#fileseek}

```signature
File.seek(handle: File.Handle, offset: Int, timeout_ms: Int = 30000) -> Result[Void]
```

Mueve un handle de lectura a `offset` bytes desde el inicio del archivo, así que la siguiente `read_bytes` o `read_line` empieza ahí. Úsalo para leer una parte de un archivo grande, como un tensor de un checkpoint, sin leer lo que va antes.

```agentica {mode="check"}
def main() -> Void
  input = File.open("data.bin", "read", 1000).unwrap!
  File.seek(input, 2, 1000).unwrap!
  puts(File.read_bytes(input, 16, 1000).unwrap!.to_a)
end
```

- Un offset después del final es válido: la siguiente `read_bytes` devuelve bytes vacíos, como al final del archivo.
- Un offset negativo detiene el programa con `RUNTIME-INDEX-OUT-OF-RANGE` en el offset.
- Solo un handle abierto con `"read"` puede hacer seek; cualquier otro handle devuelve `error("filesystem: file handle is not open for reading")`. Una tubería, un FIFO o una terminal devuelve `error("filesystem: cannot seek a pipe, FIFO or terminal")`.

## Dir.list {#dirlist}

```signature
Dir.list(path: String, timeout_ms: Int = 30000) -> Result[List[String]]
```

Devuelve los nombres de un directorio, ordenados.

```agentica {mode="check"}
def main() -> Void
  for name in Dir.list(".", 1000).unwrap!
    puts(name)
  end
end
```

## Dir.mkdir {#dirmkdir}

```signature
Dir.mkdir(path: String, timeout_ms: Int = 30000) -> Result[Void]
```

Crea un directorio y los padres que falten. Un directorio que ya existe está bien.

## Dir.mkdir_private {#dirmkdir_private}

```signature
Dir.mkdir_private(path: String, timeout_ms: Int = 30000) -> Result[Void]
```

Crea un directorio al que solo tú puedes entrar, para un directorio temporal en un lugar compartido como `/tmp`. No crea padres, y una ruta que ya existe es un error, así que el éxito significa que el directorio es nuevo y tuyo. Unix: modo 0700, o menos cuando la umask quita bits. Windows: la comprobación de propietario y DACL de `File.open`.

```agentica {mode="check"}
def main() -> Void
  name = "/tmp/app-#{Random.int(0, 999999999)}"
  case Dir.mkdir_private(name, 1000)
    ok(_) -> puts("made #{name}")
    error(message) -> IO.warn("cannot make it: #{message}")
  end
end
```

## Dir.sync {#dirsync}

```signature
Dir.sync(path: String, timeout_ms: Int = 30000) -> Result[Void]
```

Espera a que las entradas de la carpeta estén en el disco, así que un archivo creado, borrado o renombrado en ella sigue ahí, o sigue sin estar, tras un corte de luz. En POSIX es `fsync` de la carpeta. Windows no tiene vaciado de carpeta: ahí la llamada solo comprueba que `path` es una carpeta.

- Una `path` que no existe da `io.not_found`, y una ruta que no es una carpeta `io.not_directory`. A diferencia de `Path.replace`, informa de una carpeta que no puede leer como `io.permission`. Un enlace simbólico a una carpeta se sigue.
- Después de un error, el estado de la carpeta es desconocido, como tras un `File.sync` fallido.

```agentica {mode="check"}
def add_segment(folder: String, name: String) -> Result[Void]
  file = try File.open(folder + "/" + name, "create_private", 1000)
  try File.sync(file, 5000)
  try File.close(file, 1000)
  Dir.sync(folder, 5000)
end

def main() -> Void
  puts(add_segment("/tmp", "segment-1"))
end
```

## Path.join {#pathjoin}

```signature
Path.join(list: List[String]) -> Result[String]
```

Une las partes con el separador del sistema.

```agentica
def main() -> Void
  puts(Path.join(["build", "reports", "a.txt"]))
end
```

```output
ok("build/reports/a.txt")
```

## Path.cwd and Path.resolve {#pathcwd-and-pathresolve}

```signature
Path.cwd() -> Result[String]
Path.resolve(path: String) -> Result[String]
```

`cwd` devuelve el directorio actual. `resolve` crea una ruta absoluta, sin seguir enlaces. Ninguna termina en `/` salvo en una raíz; `resolve` conserva una `/` final solo cuando la ruta termina en una.

## Path.real {#pathreal}

```signature
Path.real(path: String) -> Result[String]
```

Como `realpath` de POSIX: la ruta absoluta con cada enlace simbólico resuelto y los `.`, `..` y separadores repetidos quitados. A diferencia de `resolve`, lee el disco, así que la ruta debe existir (una ruta que falta, un bucle de enlaces o algo que no es un directorio dan error). Una ruta relativa empieza en el directorio de trabajo, y un `..` después de un enlace sigue el destino del enlace. Una ruta vacía o con NUL da el mismo error `filesystem: invalid path` que `File.stat`. La VM no pone límite de búfer a la ruta; se aplica el límite del propio sistema a su forma absoluta. Los bytes UTF-8 no válidos se convierten en U+FFFD. No tiene tiempo de espera; se ejecuta en el grupo de hilos de archivos y no detiene otras tareas.

Se ven las reglas propias del sistema:

- macOS falla con una ruta de 1024 bytes o más, y acepta una `/` después de un archivo (`file/` da el archivo); Linux y Windows dan error para ella.
- Windows quita `.` y `..` del texto escrito antes de seguir un enlace, así que `link/..` es la carpeta que contiene el enlace y `missing/..` no es un error. Un nombre bajo un archivo da ENOENT (Linux y macOS: ENOTDIR). El resultado empieza por una letra de unidad (`/` es la unidad del directorio de trabajo, como `C:/`). El binario activa las rutas largas en su manifiesto. Una ruta de 260 caracteres o más solo funciona cuando la máquina pone `LongPathsEnabled` a 1; si no, es un error, como lo es `Dir.mkdir` de una así.

```agentica
def main() -> Void
  puts(Path.real("/"))
  puts(Path.real("/does/not/exist").ok?)
end
```

```output
ok("/")
false
```

## Path.remove {#pathremove}

```signature
Path.remove(path: String, timeout_ms: Int = 30000) -> Result[Void]
```

Quita un archivo, un enlace simbólico o un directorio con todo lo que contiene. Una ruta que falta devuelve `ok()`.

- Nunca sigue un enlace: el propio enlace se quita, y lo que nombra se deja como está.
- Rechaza una raíz del sistema de archivos, un separador final, `.` y `..` (también como final de `dir/..`), y un árbol de más de 128 niveles de profundidad (que queda parcialmente quitado).
- Una llamada fallida conserva lo que ya quitó; el error nombra el elemento que falló con el error del sistema. Un tiempo de espera da un error, pero la eliminación ya iniciada llega hasta el final.
- Una ruta bajo un archivo (`file/child`) es un error (`Not a directory`), y también lo es un separador final en un enlace simbólico: `link/` nunca debe devolver `ok()`. Un fallo dentro del árbol nombra el elemento que falló.
- Unix cruza los puntos de montaje, como lo hace `rm -rf`. Windows quita las uniones y otros puntos de reanálisis sin recorrerlos, rechaza las raíces de unidad o de recurso compartido, la sintaxis de flujos de datos alternativos y los componentes que terminan en punto o en espacio, y falla en un sistema de archivos que no puede dar la ruta de un archivo abierto.

```agentica {mode="check"}
def main() -> Void
  puts(Path.remove("build", 5000))
  puts(Path.remove("old.log", 1000))
end
```

## Path.rename {#pathrename}

```signature
Path.rename(from: String, to: String, timeout_ms: Int = 30000) -> Result[Void]
```

Renombra un archivo, un enlace simbólico o un directorio a una ruta que todavía no existe, en un solo paso.

- Nunca reemplaza nada: cuando `to` existe (incluso un directorio vacío) la llamada falla y no cambia nada, así que dos programas que compiten por un nombre tienen exactamente un ganador.
- Un enlace simbólico se mueve como enlace.
- No vacía la carpeta. Cuando el nombre nuevo debe sobrevivir a un corte de luz, llama a [`Dir.sync`](/library/io-and-system/files/#dirsync) sobre la carpeta de `to`, y sobre la carpeta de `from` cuando es otra.
- Ambas rutas deben estar en un mismo sistema de archivos; no hay una copia de respaldo. Linux usa `renameat2` con `RENAME_NOREPLACE`, macOS `renameatx_np` con `RENAME_EXCL`, y Windows `MoveFileExW` sin flags, así que no reemplaza un destino ni copia entre volúmenes.
- En Windows, un renombrado puede fallar por un momento mientras un `Path.remove` en curso quita `to`, una carpeta que lo contiene o algo dentro de una carpeta que renombras y, en un sistema de archivos sin borrado POSIX (FAT, algunos recursos de red), mientras un programa todavía tiene abierto un `to` ya quitado: inténtalo de nuevo.

```agentica {mode="check"}
def main() -> Void
  _ = Dir.mkdir_private("/tmp/job-new", 1000)
  claimed = Path.rename("/tmp/job-new", "/tmp/job", 1000)
  puts(claimed.ok?)
end
```

## Path.replace {#pathreplace}

```signature
Path.replace(from: String, to: String, timeout_ms: Int = 30000) -> Result[Void]
```

Renombra el archivo regular `from` a `to` en un solo paso, reemplazando lo que hay en `to`, como hace `File.rename` de Ruby. Quien lee `to` ve el archivo antiguo o el nuevo, nunca ninguno de los dos, así que es el último paso para escribir un archivo completo: escribe un archivo nuevo junto a `to` y después reemplaza.

- Se reemplaza un archivo en `to`, y también un enlace simbólico: el propio enlace, nunca su destino (a diferencia de `File.replace`, que escribe a través de un enlace). Un `to` que falta se crea.
- Un directorio en `to` es un error `io.is_directory` y queda como estaba. Un directorio `from` también es `io.is_directory`, y un `from` que es un enlace simbólico u otro archivo que no es regular es `io.failed`.
- `from` se sincroniza con el disco antes de renombrar. En POSIX, la carpeta se vacía después, así que un corte de energía deja el archivo antiguo o el nuevo completo; Windows no tiene vaciado de carpeta. Una carpeta que el programa no puede abrir para lectura, o un sistema de archivos que no puede vaciar una carpeta, no tiene nada que vaciar, y la llamada da `ok`. Cualquier otro vaciado de la carpeta fallido, como un error de E/S (`io.failed`), es un error, aunque `to` ya nombra el archivo nuevo.
- El archivo nuevo conserva sus propios bits de permiso y su propietario. Ambas rutas deben estar en un mismo sistema de archivos; no hay una copia de respaldo. POSIX usa `rename`, y Windows `MoveFileExW` con `MOVEFILE_REPLACE_EXISTING`.
- En Windows, `from` se abre para escritura a fin de vaciarlo, así que un `from` de solo lectura, o uno que otro programa tiene abierto sin compartir la escritura, es `io.permission`. También se rechazan un `to` de solo lectura, un `to` que otro programa tiene abierto sin `FILE_SHARE_DELETE`, y un enlace de directorio o una unión en `to`.
- Un tiempo de espera da un error, pero no detiene un renombrado en curso, que entonces se completa entero.

```agentica {mode="check"}
def main() -> Void
  _ = File.write_text("/tmp/settings.json.new", "{}", 1000)
  puts(Path.replace("/tmp/settings.json.new", "/tmp/settings.json", 1000).ok?)
end
```
