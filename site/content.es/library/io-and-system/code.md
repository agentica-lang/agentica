---
title: Code (std)
weight: 3
description: El módulo std/code, que comprueba y ejecuta con límites código Agentica que un programa tiene como texto.
source_hash: "997184fc0eb9"
---

`std/code` está escrito en Agentica: `import Code from "std/code"`. Comprueba y ejecuta código que llega como texto, como el que un modelo de lenguaje escribe para una herramienta que ejecuta código.

El código se ejecuta en un proceso propio, un segundo `agentica` del mismo binario, y solo vuelve texto. Empieza sin acceso a los archivos, la red, otros programas ni el entorno, y con límites de tiempo, de salida y del heap de Agentica.

**Esto no es un contenedor.** El runtime rechaza las llamadas que `allow` deja fuera y aplica los límites, pero el sistema operativo no aísla el proceso, y parte de la memoria no tiene límite (mira `max_heap` más abajo). Ejecuta además el código hostil dentro de un contenedor o de un cgroup con un límite de memoria.

## Code.check {#codecheck}

```signature
Code.check(source: String) -> Result[Void]
```

Comprueba `source` como lo hace `agentica check`, y no ejecuta nada. El código sin `main` pasa. No lee ningún archivo, así que solo funcionan los imports de `std/`, y `source` tiene como máximo 16777216 bytes. Una comprobación que tarda más de 10 segundos es un error de clase `code.failed`. Un problema es un error de clase `code.check`: su mensaje es el diagnóstico con su ayuda, y sus `details` tienen `code`, `file` (`code.agc`), `line` y `column`.

```agentica
import Code from "std/code"

def main() -> Void
  source = <<~AGC
    def main() -> Void
      puts(1 + "a")
    end
  AGC

  case Code.check(source)
    ok(_) -> puts("fine")
    error(e) -> puts("#{e.details["code"]} at line #{e.details["line"]}")
  end
end
```

```output
CHECK-TYPE-MISMATCH at line 2
```

## Code.run {#coderun}

```signature
Code.run(source: String, timeout_ms: Int = 10000, max_heap: Int = 268435456, max_output: Int = 1048576, allow: List[Code.Access] = []) -> Result[Code.Outcome]
```

Ejecuta `source`, un programa con un `main` público, y espera a que termine.

- `timeout_ms` cubre la compilación y la ejecución, y es como mucho 1000000000.
- `max_heap` es el heap de Agentica más grande que el programa puede tener, en bytes (como mucho 1099511627776), contado como lo hace [`--max-heap`](/cli/#options). Los búferes nativos quedan fuera (sobre todo los de `OpenSSL.KDF.scrypt`, que pueden ocupar gigabytes), y también la compilación, que ese límite no detiene pero cuyo heap cuenta en cuanto el programa se ejecuta. Solo un límite del sistema los acota. Por debajo de unos 32 MiB, `max_heap` solo impide que el heap crezca.
- `source` tiene como mucho 16777216 bytes, y `max_output`, el máximo de bytes de salida, es como mucho 1048576. El resto se descarta mientras el código se ejecuta, así que la memoria del llamador queda acotada.
- `allow` indica lo que el código puede usar; mira [Accesos](#access).

La respuesta es un `Code.Outcome`:

| Campo | Contiene |
|---|---|
| `output: String` | lo que el código escribió en la salida estándar y después lo que escribió en el error estándar |
| `status: Int` | el código de salida: el de `System.exit`, 0 al final de `main`, 1 tras un fallo y -1 cuando un límite de tiempo o de salida detuvo el código o cuando el código de salida no se conoce |
| `problem: Optional[Code.Problem]` | por qué falló: `code`, `message` y `position: Optional[Code.Position]` (`file`, `line`, `column`) |

Un fallo del código es un `problem`, nunca un `error`, y la salida tiene lo que había impreso. Un `error` significa que el código no se pudo iniciar: una opción incorrecta (`argument`), un programa que se ejecuta con `--deny-run` (`denied.run`) o un inicio fallido (`code.failed` o una clase de [Process.spawn](/library/io-and-system/process/#processspawn)). Un `System.exit(3)` del código es un código de salida y no un problema.

- El problema de un código que no pasa la comprobación tiene el código de su diagnóstico, como `CHECK-TYPE-MISMATCH`, y una salida vacía. El problema de un fallo en ejecución tiene su código `RUNTIME-`, también si es el fallo de una tarea que ninguna otra tarea vio. Un mensaje tiene como máximo 4096 caracteres. Un fallo que `problem` no cuenta, como el de una tarea antes de un límite de tiempo o de un `System.exit`, es una línea de JSON en la salida.
- `RUNTIME-TIME-LIMIT`, `RUNTIME-OUTPUT-LIMIT` y `RUNTIME-HEAP-LIMIT` no tienen posición. Con el heap lleno, se pierde la salida que siga en un búfer. El código puede imitar un heap lleno, con el código de salida 70 y la línea que escribe el runtime.
- `RUNTIME-KILLED`, sin posición, significa que el sistema detuvo el código con una señal: el código de salida es 137 (SIGKILL, a menudo por su memoria), 139 (SIGSEGV) o 134 (SIGABRT). Un `System.exit(137)` del código se ve igual.
- La entrada estándar está vacía. Cuando `main` retorna, terminan las tareas que dejó en marcha.
- El código se detiene cuando se cancela la tarea que llamó a `Code.run` o termina el programa, y no se crea ningún archivo para él. Si el programa muere por `SIGKILL`, una compilación, o un código que cerró su canal con el padre, termina como mucho al cumplirse el límite de tiempo más 2 segundos desde que empezó. Un código que en ese momento aún calcula una constante no tiene límite de tiempo: sigue hasta que la constante está calculada.

```agentica
import Code from "std/code"

def main() -> Void
  source = <<~AGC
    def main() -> Void
      puts("start")
      puts([1, 2][5])
    end
  AGC

  done = Code.run(source).unwrap!
  puts(done.output)
  case done.problem
    some(problem) -> puts("#{problem.code}: #{problem.message}")
    none -> puts("status #{done.status}")
  end
end
```

```output
start

RUNTIME-INDEX-OUT-OF-RANGE: index 5 is outside a list of length 2
```

## Code.open, Code.enter y Code.close {#codeopen-codeenter-and-codeclose}

```signature
Code.open(timeout_ms: Int = 10000, max_heap: Int = 268435456, max_output: Int = 1048576, allow: List[Code.Access] = []) -> Result[Code.Session]
Code.enter(session: Code.Session, text: String) -> Result[Code.Entry]
Code.close(session: Code.Session) -> Void
```

Una sesión es un proceso que conserva los nombres, las funciones, los tipos y los imports de lo que se introdujo en ella. `open` toma las opciones de `Code.run`: `timeout_ms` y `max_output` son para cada fragmento, incluida la compilación, y `max_heap` es para toda la sesión. La compilación queda fuera de ese heap. Cada fragmento lo hace crecer, también uno que no deja nombres: con el valor por defecto, una sesión de fragmentos pequeños termina con `RUNTIME-HEAP-LIMIT` después de entre 1000 y 2000, así que abre una nueva de vez en cuando o sube `max_heap`.

`text` es un fragmento de como mucho 16777216 bytes: declaraciones, sentencias o ambas, sin `main`. La respuesta es un `Code.Entry`:

| Campo | Contiene |
|---|---|
| `value: Optional[String]` | lo que da la última expresión, como lo muestra `IO.inspect`; `none` cuando el fragmento termina en una declaración, una sentencia o una llamada `Void`, y cuando falló |
| `type: Optional[String]` | el tipo de ese valor |
| `output: String` | lo que la sesión escribió en la salida estándar y en el error estándar desde el fragmento anterior |
| `problem: Optional[Code.Problem]` | por qué falló el fragmento, con los códigos de `Code.run` |

- Un problema de la comprobación no cambia nada. Un fallo en ejecución conserva los efectos anteriores a él, pero ninguno de los nombres y declaraciones de su fragmento. La sesión sigue después de ambos.
- Un fragmento que supera un límite de tiempo, de heap o de salida tiene el problema que da `Code.run` y termina la sesión, igual que uno cuyo proceso detuvo el sistema. Un valor de más de `max_output` bytes también supera el límite, y también uno que ocupa más de 1 MiB como JSON, donde una comilla o una barra invertida cuenta hasta cuatro veces; queda cortado o es `none`.
- Un `System.exit` en el propio fragmento termina la sesión sin `problem`. Cuando lo llama otra tarea, incluida una que inició el fragmento, el fragmento que se ejecutaba tiene el problema `RUNTIME-TASK-CANCELLED`, cuyo mensaje tiene el código de salida.
- En una sesión cerrada o terminada, `enter` es un error de clase `code.closed`, cuyo mensaje dice por qué terminó; también lo recibe un fragmento que se ejecutaba cuando llegó `close`. Un texto demasiado grande es un error `argument`, y la sesión sigue.
- En una posición, `file` es `code.agc` para el propio fragmento, cuya primera línea es la 1, y `entry 3` para el texto del tercer fragmento que tomó la sesión. Un texto que termina dentro de una declaración o de una expresión es `SESSION-INCOMPLETE`.
- Un nombre conserva su tipo, salvo que se escriba uno nuevo: `x: String = "s"` después de `x = 1`. Los nombres que empiezan por `agc_entry_`, `agc_shown_` o `AgcEntry` dan `SESSION-RESERVED-NAME`.
- Un tipo o una función que se declara otra vez sustituye al anterior, y se descarta un nombre que guarda un valor del tipo anterior. También se descarta un nombre escrito con un alias de tipo (`n: Id = 4`) cuando el alias representa después otro tipo. Una estructura no puede pasar a ser un enum (`SESSION-KIND-CHANGE`).
- No se conserva un nombre cuyo tipo la sesión no puede escribir, ni tampoco el valor que tenía antes: un tipo de un archivo que la sesión no importa, o uno privado de un archivo importado. El nombre se conserva cuando se escribe con un alias que exporta un archivo importado (`x: Models.User = ...`).
- Un valor cuyo tipo nombra `Codec` (`Codec[User]`, `List[Codec[User]]`) no tiene `inspect` y se muestra con su tipo.
- Los fragmentos de varias tareas se ejecutan uno después de otro, y `timeout_ms` cuenta desde el inicio de cada uno. Cuando se cancela una tarea en `enter`, su fragmento sigue hasta su final o su límite, y el siguiente lo espera.
- Una tarea que inicia un fragmento sigue después de él. Lo que imprime está en la salida del fragmento que se ejecuta en ese momento, o del siguiente, y cuenta en su `max_output`. Su fallo es allí una línea de JSON, cuyas líneas cuentan desde el inicio de la sesión.
- La entrada estándar está vacía, y [Process.parent_send](/library/io-and-system/process/#processparent_read_line-and-processparent_send) no encuentra ningún canal.
- `close` termina la sesión y el fragmento que se ejecuta en ella. Cerrar dos veces no es un problema. Una sesión también termina con la tarea que la abrió, termine como termine, y cuando el programa muere.

```agentica
import Code from "std/code"

def show(entry: Code.Entry) -> Void
  case entry.problem
    some(problem) -> puts("#{entry.output}#{problem.code}: #{problem.message}")
    none -> puts("#{entry.output}#{entry.value.unwrap_or("-")} : #{entry.type.unwrap_or("-")}")
  end
end

def main() -> Void
  session = Code.open(timeout_ms: 5000).unwrap!
  for text in ["prices = [3, 4]", "prices.sum", "prices[5]", "puts(prices.size)\nprices.first"]
    show(Code.enter(session, text).unwrap!)
  end

  Code.close(session)
end
```

```output
- : -
7 : Int
RUNTIME-INDEX-OUT-OF-RANGE: index 5 is outside a list of length 2
2
3 : Int
```

## Accesos {#access}

| `Code.Access` | Permite |
|---|---|
| `Files` | `File`, `Dir` y `Path`, y los imports de archivos, desde el directorio de trabajo del llamador |
| `Net` | `TCP`, `UDP`, `TLS`, `DNS` y `std/http` |
| `Run` | `Process`: los programas que el código inicia no tienen ninguno de estos límites, y uno que deje en marcha puede seguir después de él. Si ese programa retiene los flujos de salida, se pierde el error estándar, el código de salida tras un `System.exit` o un heap lleno es -1 sin `problem`, y la salida que supera el límite se pierde entera |
| `Env` | `System.env`: el entorno del llamador |

- Una llamada no permitida le devuelve al código un `error` de la familia `denied` (mira [Clases de los builtins](/library/errors/error/#builtin-kinds)).
- Los imports de `std/` funcionan sin ningún acceso. El código nativo se rechaza siempre, ponga lo que ponga `allow` (`RUNTIME-NATIVE-DENIED`).
- Con `Files` o `Run` y sin `Env`, el proceso del código recibe del entorno solo `PATH`, así que no se encuentran los imports `pkg/` de la carpeta de bibliotecas del usuario (eso necesita `HOME`). En Windows recibe el entorno completo, que un programa que inicie puede leer.
- `Files` y `Run` llegan a todo lo que alcanza el usuario del llamador, también a otros procesos. Dáselos solo a código en el que confíes.

## Una herramienta que ejecuta código {#a-tool-that-runs-code}

Una herramienta de un servidor MCP o de un agente toma el código de sus argumentos y responde con un texto que el modelo puede usar:

```agentica
import Code from "std/code"

struct Arguments
  source: String
end

def run_code(arguments: String) -> Result[String]
  given = try JSON.decode(arguments, Arguments)
  done = try Code.run(given.source, timeout_ms: 5000, max_output: 20_000)
  case done.problem
    none -> ok(done.output)
    some(problem) ->
      line = problem.position&.line.unwrap_or(0)
      ok("#{done.output}#{problem.code} at line #{line}: #{problem.message}")
  end
end

def main() -> Void
  good = {"source": "def main() -> Void\n  puts((1..10).sum)\nend\n"}
  bad = {"source": "def main() -> Void\n  puts(10 / 0)\nend\n"}
  for call in [good, bad]
    puts(run_code(JSON.encode(call)).unwrap!)
  end
end
```

```output
55

RUNTIME-DIVISION-BY-ZERO at line 2: division by zero
```
