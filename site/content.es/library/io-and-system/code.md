---
title: Code (std)
weight: 3
description: El módulo std/code, que comprueba y ejecuta con límites código Agentica que un programa tiene como texto.
source_hash: "909b623fb56a"
---

`std/code` está escrito en Agentica: `import Code from "std/code"`. Comprueba y ejecuta código que llega como texto, como el que un modelo de lenguaje escribe para una herramienta que ejecuta código.

El código se ejecuta en un proceso propio, un segundo `agentica` del mismo binario, y solo vuelve texto. Empieza sin acceso a los archivos, la red, otros programas ni el entorno, y con límites de tiempo, de salida y del heap de Agentica.

**Esto no es un contenedor.** El runtime rechaza las llamadas que `allow` deja fuera y aplica los límites, pero el sistema operativo no aísla el proceso, y parte de la memoria no tiene límite (mira `max_heap` más abajo). Ejecuta además el código hostil dentro de un contenedor o de un cgroup con un límite de memoria.

## Code.check {#codecheck}

```signature
Code.check(source: String) -> Result[Void]
```

Comprueba `source` como lo hace `agentica check`, y no ejecuta nada. El código sin `main` pasa. Un problema es un error de clase `code.check`: su mensaje es el diagnóstico con su ayuda, y sus `details` tienen `code`, `file` (`code.agc`), `line` y `column`.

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

- El problema de un código que no pasa la comprobación tiene el código de su diagnóstico, como `CHECK-TYPE-MISMATCH`, y una salida vacía. El problema de un fallo en ejecución tiene su código `RUNTIME-`, también si es el fallo de una tarea que ninguna otra tarea vio. Un mensaje tiene como máximo 4096 caracteres. Un fallo que el `problem` no cuenta, como el de una tarea antes del límite de tiempo o de un `System.exit`, es una línea de JSON en la salida.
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

## Accesos {#access}

| `Code.Access` | Permite |
|---|---|
| `Files` | `File`, `Dir` y `Path`, y los imports de archivos, desde el directorio de trabajo del llamador |
| `Net` | `TCP`, `UDP`, `TLS`, `DNS` y `std/http` |
| `Run` | `Process`: los programas que el código inicia no tienen ninguno de estos límites, y uno que deje en marcha puede seguir después de él. Si ese programa retiene los flujos de salida, se pierde el error estándar, el código de salida tras un `System.exit` o un heap lleno es -1 sin `problem`, y la salida que supera el límite se pierde entera |
| `Env` | `System.env`: el entorno del llamador |

- Una llamada no permitida le devuelve al código un `error` de la familia `denied` (mira [Clases de los builtins](/library/errors/error/#builtin-kinds)).
- Los imports de `std/` funcionan sin ningún acceso. El código nativo se rechaza con cualquier acceso (`RUNTIME-NATIVE-DENIED`).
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
