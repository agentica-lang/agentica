---
title: Línea de comandos
weight: 3
description: Cada comando, opción y caché del programa agentica.
source_hash: "25178f1605c0"
---

El programa `agentica` ejecuta, comprueba y consulta programas de Agentica. Cada sección de abajo es un comando o un grupo de opciones. Para tu primer programa, mira [Primeros pasos](/getting-started/). `agentica COMMAND --help` (o `-h`) imprime el uso y las opciones de un comando, y `agentica --help` la lista de comandos y las opciones que van antes de ellos.

## Ejecutar {#run}

`agentica FILE.agc` comprueba un programa y lo ejecuta. Las palabras que van después del nombre del archivo llegan al programa a través de `System.args()`:

```agentica {mode="check"}
def main() -> Void
  for name in System.args()
    puts("Hello, #{name}!")
  end
end
```

```sh
agentica greet.agc Ana Bob    # prints one greeting per name
```

## Comprobar y errores {#check-and-errors}

`agentica check hello.agc` comprueba los tipos sin ejecutar y escribe `check ok`. `agentica check src tests/util.agc` comprueba varios archivos y carpetas a la vez (ver abajo). Cada ejecución comprueba primero, así que un error de tipos la detiene antes de cualquier salida. `check` acepta un archivo sin `main`; una ejecución o `compile` necesita `def main() -> Void`. El comprobador se detiene en el primer error:

```agentica {expect="CHECK-TYPE-MISMATCH"}
def main() -> Void
  count = 1 # count is an Int
  count = "two" # error: a String does not fit
  puts(count)
end
```

```text
bad.agc:3:11 error[CHECK-TYPE-MISMATCH]
expected Int, found String

3 |   count = "two"
  |           ^^^^^
  = help: convert it with s.to_i!
```

- Código de salida `1`: el programa tiene un error. Código de salida `2`: un comando incorrecto o un archivo que no se puede leer.
- Los códigos empiezan con `LEX-`, `PARSE-`, `CHECK-`, `RUNTIME-` o `LINT-` (las sugerencias de [`lint`](#suggest-style-changes)). Un error de ejecución también imprime la pila de llamadas. Ver [Diagnósticos](/reference/diagnostics/).
- `--ai` y `--json` imprimen el mismo error para las herramientas: `{"code":"CHECK-TYPE-MISMATCH","file":"bad.agc","range":{...},...}`. Una advertencia, que no es un error (`PKG-NATIVE-UNBUILT`), es un objeto JSON con `"warning": true`, o un bloque de `--ai` que empieza con `warning`.
- Una ruta de archivo imprime `check ok`, o su primer diagnóstico; con `--json`, `{"ok":true}` o el diagnóstico. Una carpeta, ninguna ruta o varias rutas terminan con un recuento (`check ok: 3 files`, o `check failed: 1 of 3 files` y código de salida 1), y cada archivo con error imprime su primer diagnóstico (con `--ai`, bajo el nombre del archivo). Con `--json` la salida es un objeto en la salida estándar, `{ok, checked, failed, files}`, con `{file, ok, diagnostic}` para cada archivo.
- Un problema de un archivo importado se muestra una vez: en el resultado de ese archivo si es una de las rutas; si no, en el primer importador. Los demás importadores no se cuentan como fallidos, y con `--json` su resultado es `{file, ok: false, imports}`.
- Una carpeta omite las carpetas ocultas, `agc_libs/`, `_build/`, la carpeta `deps/` de un proyecto y los enlaces simbólicos a archivos, igual que lo hace `symbol`; `build/` no se omite. Una ruta que no existe, o una carpeta sin ningún archivo `.agc`, es `QUERY-USAGE` y termina con el código de salida 2, y no se comprueba ningún archivo. Un archivo que no se puede leer es `QUERY-USAGE` en su resultado y hace que el código de salida sea 2; los demás archivos se comprueban igualmente.

## Sugerir cambios de estilo {#suggest-style-changes}

```sh
agentica lint src    # PATH is a file or a folder, default .; --json prints one document; --strict exits 1 for any suggestion
```

```text
src/orders.agc:12:5 LINT-STRING-APPEND-IN-LOOP this loop grows a String with +, which copies the text on every pass
  help: push the pieces on a List and join them once after the loop: parts = parts.push(piece), parts.join("")
lint: 1 suggestion in 1 of 12 files
```

`lint` sugiere cambios según la [guía de estilo](/style/). Solo analiza cada archivo, así que las importaciones no tienen que existir y no lee tipos. Una sugerencia no es un error: lo que siempre está mal (una importación sin usar, código inalcanzable) sigue siendo un error de `check`. Cada línea es `file:line:column CODE message`, con la forma de escribirlo en la línea siguiente. Códigos de salida: `0` con o sin sugerencias; `1` con `--strict` y cualquier sugerencia (para CI), o cuando un archivo no se puede analizar (se imprime su primer diagnóstico, y la última línea dice `lint failed: 1 of 2 files could not be parsed`); `2` para una llamada incorrecta o un archivo que no se puede leer. `--json` imprime un objeto: `ok`, `checked`, `suggestions` y `files`, con un resultado por archivo con sus `suggestions` (cada una tiene `code`, `message`, `help`, `file` y `range`, como un diagnóstico) o su `diagnostic`; los archivos que no se pudieron analizar o leer son los que tienen un `diagnostic`. Las reglas, en el orden de la guía:

| Código | Sugiere |
|---|---|
| `LINT-PRIVATE-DOC` | ningún comentario `##` en una función, estructura o enum privado |
| `LINT-REPEATED-QUALIFIED-NAME` | `import {Value} from "db"` para un nombre como `Db.Value` que un archivo escribe veinte veces o más |
| `LINT-IF-CHAIN` | `case` para un encadenamiento de `if` de tres o más ramas que comparan una variable con literales |
| `LINT-NEGATED-ELSE` | el caso positivo primero, no `if not x` con un `else` |
| `LINT-BOOL-COMPARE` | `if done`, no `if done == true` |
| `LINT-SINGLE-PIPE` | una llamada simple, no `x \|> f()` con un solo paso |
| `LINT-NESTED-CALL` | un pipe para tres llamadas anidadas en primera posición, `h(g(f(x)))`, cuando las dos externas son funciones del archivo, de uno de sus bloques de módulo o de un módulo que importa, no integrados; un `try` se queda en su paso (`\|> try h()`) |
| `LINT-LAMBDA-CHAIN` | un pipe hacia métodos, `xs \|> map(->(x) { ... }) \|> sum()`, para un encadenamiento de métodos de tres o más pasos desde el primero que pasa una lambda; un nombre sin argumentos cuenta solo como último paso |
| `LINT-TO-S-CONCAT` | interpolación, no `"n=" + n.to_s` |
| `LINT-STRING-APPEND-IN-LOOP` | `push` y un solo `join`, no `s = s + piece` en un bucle `for` o `while`, que copia el texto en cada iteración |
| `LINT-NESTED-WRAPPER` | una sola capa, no un `Result[Result[T]]` ni un `Optional[Optional[T]]` que escribe la firma de una función (parámetros y resultado, también dentro de un `List` u otro tipo), un campo de estructura o un alias de tipo; `try` sobre el valor interno, o un error propio, lo aplana, y no se marca un anidamiento que viene de un genérico (`task.await`, `list.first`) ni el tipo de una variable local; no sigue un alias |
| `LINT-OPTIONAL-TO-A` | `value.to_a`, no un `case` con las ramas `some(x) -> [x]` y `none -> []` |

También marca una posible errata que `check` no puede marcar como error: `LINT-ERROR-KIND` es un texto literal de `is_a?` o `kind_of?` cuya primera parte es una familia de los integrados y de `std/` (`io`, `net`, `http`, `archive`, ...) pero que no es esa familia ni una de sus [clases](/library/errors/error/), como `e.is_a?("io.notfound")`; la ayuda nombra la clase más cercana. Se marca una clase de una familia integrada que el archivo no crea con `kind:`, así que una clase nueva como `error("x", kind: "number.negative")` se conoce en su archivo. No se marcan una familia propia (`db.constraint`) ni una clase calculada en runtime.

### Funciones que merecen una marca {#lint-aot}

`agentica lint --aot [PATH...]` imprime, en lugar de las sugerencias de estilo, qué funciones sin marca podrían ser [funciones compiladas](#compiled-functions):

```text
src/stats.agc:12:1 LINT-AOT-FITS checksum fits @Native(pure): mark it, measure, and keep the mark if it pays
src/stats.agc:30:14 LINT-AOT-NEARLY spread nearly fits @Native(pure), but it calls int.pow, which has no C
```

- `LINT-AOT-FITS`: la función sirve y tiene un bucle o una recursión, suyos o de lo que llama. Una función a la que solo llaman otras listadas o marcadas no se lista, porque el C de quien la llama la incluye.
- `LINT-AOT-NEARLY`: la función tiene un bucle o una recursión y un solo motivo en contra de la marca, que se muestra en su lugar. Con dos o más motivos no se lista.

Que una función sirva no siempre la hace más rápida: una que hace poco trabajo en cada llamada no gana nada, así que márcala, mide y conserva la marca si compensa. Quedan fuera las funciones genéricas, `main`, los tests, `std/` y los paquetes descargados. Cada archivo tiene que pasar la comprobación, como con `agentica check`; el que no la pasa se muestra y los demás siguen. No arranca ningún compilador de C ni cambia ningún archivo. `--strict` y `--json` funcionan como arriba, y los dos códigos cuentan como sugerencias.

## Consultar un integrado {#look-up-a-builtin}

```sh
agentica help String.split    # `agentica help` alone lists commands and namespaces
```

```text
string.split(separator: String) -> List[String]
Split text; an empty separator gives characters.
```

Un tipo integrado también funciona: `agentica help File.Info` imprime su declaración, su descripción y sus campos (o las variantes de un enum), igual que `help std/MODULE.NAME` imprime una estructura. `agentica help --json` imprime todos los integrados y tipos integrados como un solo arreglo JSON, ordenados por nombre; un tipo tiene un `kind` (`struct`, `enum` u `opaque`) y sus `fields` o `variants`, y una función no tiene `kind`.

## Leer la API de un módulo {#read-a-modules-api}

```sh
agentica doc std/queue    # a file path works too; --json prints one JSON object
```

Imprime las declaraciones exportadas en el orden del código fuente, cada una con su firma y su documentación `##`, y los campos de una estructura o las variantes de un enum. Solo lee el archivo, así que las importaciones del módulo no tienen que existir. Las declaraciones privadas (después de `private`) no se incluyen.

```sh
agentica doc . -o doc     # a Markdown page for each module of the folder, and doc/index.md
```

Con una carpeta, `doc` escribe una página Markdown por cada módulo que contiene en la carpeta que sigue a `-o` (`doc/` sin ella), en la ruta del módulo con `.md` en lugar de `.agc`, y un `index.md`: el `README.md` de la carpeta cuando lo hay, y luego cada módulo con el primer párrafo de su documentación. Una página tiene la documentación del módulo y luego cada exportación bajo un encabezado con su nombre, su firma, su documentación, sus campos o variantes, una línea "See:" y un enlace a la línea de su código fuente. La línea "See:" enlaza los nombres que escribe la firma: una exportación del módulo, de un módulo de la carpeta que este importa, o de un módulo de `std/`, a su página de este sitio. Se omiten los archivos de prueba (`*_test.agc`), las carpetas `test/`, `tests/`, `specs/` y `fixtures/`, la carpeta de salida, y lo que `check` omite en una carpeta (las carpetas ocultas, `_build/`, el `deps/` de un proyecto). Las páginas son Markdown simple, legible en GitHub, o el contenido de un generador de sitios estáticos. Una ejecución sobrescribe las páginas del mismo nombre, un `index.md` incluido, y no toca los demás archivos de la carpeta de salida, así que la página de un módulo quitado permanece hasta que la quites; el README se copia tal cual, así que sus enlaces relativos parten de la carpeta de salida. Un módulo que no pasa el análisis léxico o sintáctico es la respuesta (código de salida 1), y no se escribe nada. Se rechaza una carpeta de salida que contiene módulos de la carpeta, un módulo `index.agc` en su nivel superior, y una carpeta que solo tiene pruebas (`QUERY-USAGE`, código de salida 2). Con `--json` delante, `doc` imprime `{"out": OUT, "pages": N}`.

Para aprender un módulo, `agentica help std/queue` lista sus exportaciones con la primera frase de cada documentación (como máximo unos 100 caracteres), y `agentica help std/queue.pop` imprime la firma y toda la documentación de una exportación (también los campos de una estructura o las variantes de un enum). `--json` imprime un objeto JSON, con el primer párrafo entero como `summary`. Un módulo o un nombre que no existe es `QUERY-NOT-FOUND` (código de salida 2); para un nombre ofrece la exportación más parecida.

## Consultar el código {#query-the-code}

`outline`, `type-at`, `symbol` y `refs` responden preguntas sobre el código, para editores y agentes. Ninguno de ellos ejecuta el programa. Cada uno imprime texto, o un objeto JSON con `--json`. Códigos de salida: `0` respondido; `1` el código tiene un error (su primer diagnóstico es la respuesta); `2` una pregunta incorrecta o un archivo que no se puede leer. Los códigos `QUERY-` son `QUERY-USAGE` (argumentos o archivo incorrectos), `QUERY-NO-EXPRESSION` (no hay expresión en la posición), `QUERY-NOT-FOUND` y `QUERY-AMBIGUOUS-NAME`; ver [Diagnósticos](/reference/diagnostics/).

## Listar las declaraciones de un archivo {#list-a-files-declarations}

```sh
agentica outline src/orders.agc    # --json prints one JSON object; std/queue works too
```

```text
src/orders.agc:3:1 struct Order
src/orders.agc:4:3 field Order.id: Int
src/orders.agc:8:1 def total(order: Order) -> Int
src/orders.agc:14:1 private def round_cents(value: Float) -> Int
```

`outline` analiza su archivo, así que las importaciones no tienen que existir. Un archivo que vuelve a exportar un nombre (`export Url.parse`) también se enlaza, así que se lista la declaración original con su documentación, y también un archivo con `@Derive(...)` encima de una estructura, así que la estructura lista sus métodos derivados (`derived value Dot.to_row from Orm.row`; `derived` en `--json`, cada uno con su `name`, `kind` `value` o `type`, `group` y `signature`); un archivo que no se enlaza no lista ninguno de los dos, y una importación que el archivo no usa no impide el enlace, mientras que un módulo que importa y que no se enlaza (por ejemplo, con una importación sin usar propia) sí lo impide. Cada línea empieza con `file:line:column`, como `rg`; las declaraciones privadas también se listan, con `private` delante, y una reexportación se escribe `export Alias.name`. `--json` añade la documentación `##`, la firma, `exported`, los tramos y los campos o variantes; un bloque de módulo (clase `module`) lista sus declaraciones bajo `items`.

## Tipo en una posición {#type-at-a-position}

```sh
agentica type-at src/orders.agc:22:14    # --json for one object; --stdin FILE:LINE:COL reads FILE from standard input
```

```text
src/orders.agc:22:9-22:19 user.email: String
src/models.agc:4:3 field email
```

La línea y la columna cuentan desde 1, en puntos de código (un emoji ocupa una columna). La primera línea es el tipo de la expresión y su tramo; la siguiente es su definición (para un integrado, su firma). `type-at` comprueba el archivo y lo que importa, pero no necesita `main`. Un tipo de otro archivo se escribe por el alias de importación (`Models.User`), y uno de un bloque de módulo por el nombre del bloque (`Counter.State`, o `Agents.Counter.State` mediante un alias), salvo dentro de su propio bloque. Una variable local, un parámetro o una variable de bucle tiene un tipo y una definición en el punto donde se vincula. Un nombre de tipo en una anotación o en un argumento de tipo (`Models.User`) tiene `kind` `type` y como definición la estructura, enum o alias que nombra; un tipo integrado (`Int`, `List`) no tiene ninguna. Un integrado (`split` en `xs.split(",")`) no tiene definición; con `--json` tiene `kind` `builtin` y, bajo `help`, el objeto de `agentica help NAME --json`. Un alias de módulo (`Models` en `Models.make()`, o en su línea `import`) tiene `kind` `module` y como definición el archivo importado, en su inicio.

## Buscar un nombre {#find-a-name}

```sh
agentica symbol Models.User.email src/    # PATH is a file or a folder, default .
```

```text
src/models.agc:4:3 field User.email: String
```

NAME se escribe como lo escribe el código: `total`, `User.email`, `Level.Info`, `Models.User` mediante el alias de importación de un archivo bajo PATH, `Counter.start` o `Agents.Counter.start` para una exportación de un bloque de módulo, `std/queue.pop` o un integrado (`Map.get`). Un nombre suelto lista todos los módulos que lo declaran, también las declaraciones privadas (un nombre privado de un bloque de módulo solo se encuentra como nombre suelto). Los archivos bajo PATH se enlazan entre sí; uno que no se enlaza aparece en `skipped` y los demás siguen respondiendo. `--json` añade `kind`, `module`, `exported`, `signature`, `doc` y los tramos a cada coincidencia.

## Buscar referencias {#find-references}

```sh
agentica refs Models.User.email src/    # or: agentica refs src/models.agc:4:3 src/
```

```text
src/models.agc:4:3 definition field User.email: String
src/orders.agc:22:14 read in total
src/report.agc:31:5 construct in sample
```

La primera línea es la declaración. Cada una de las demás líneas es un uso, con su clase (`call`, `value`, `type`, `construct`, `read`, `pattern`, `binding`, `import` para su nombre en una lista de importación, `export` para su nombre en una reexportación (`export Models.make`), `argument` para el nombre de un argumento con nombre en una llamada, `verbose` de `check(gen, verbose: true)`, `attribute` para un grupo de derivación en `@Derive(...)` o `@Derivation(...)` (un uso de cada función del grupo, definido por la primera), o `qualifier` para el nombre de un bloque de módulo escrito antes de uno de sus nombres, `Counter` de `Counter.start(1)`) y la función en la que está. Los usos de un alias (`create(` tras `import {make as create}`) son llamadas de `make`; el nombre de la lista de importación es el `make` y no el alias, así que un renombrado compara el texto del span con el nombre antiguo y deja en paz los usos del alias. Un grupo de derivación con el nombre de una de sus funciones (`@Derivation(key)` encima de `def key`) tiene ese nombre en sus atributos, así que renombrar la función a través de `refs` también renombra el grupo en cada atributo. La posición puede estar en un uso o en la declaración. Dos campos con un mismo nombre en dos estructuras nunca se mezclan. Un nombre al que responden varias declaraciones es `QUERY-AMBIGUOUS-NAME`; su ayuda lista cada una como `FILE:LINE:COL` para la forma con posición. Con `--json` la respuesta es un objeto, `{version, command, query, definition, builtin, references, skipped}`.

## Opciones {#options}

| Opción | Hace |
|---|---|
| `--max-steps N` | se detiene tras `N` pasos (`RUNTIME-STEP-LIMIT`). Cada planificador toma los pasos por lotes, así que el límite puede saltar un poco tarde; `--schedulers 1` mantiene el conteo exacto |
| `--max-heap SIZE` | termina la ejecución cuando la memoria del programa crecería más allá de `SIZE`: bytes, o un número con `K`, `M` o `G` (`256M`), hasta `1024G`. La ejecución termina con una línea que contiene `RUNTIME-HEAP-LIMIT` (un objeto JSON con `code` y `message` bajo `--json`) y con el código de salida 70; la salida que aún está en un búfer se pierde, como cuando se acaba la memoria. El límite se aplica al heap recolectado de todo el proceso, que empieza en 32M y contiene lo que usó compilar el programa, así que un tamaño menor solo evita que crezca. Cuenta la memoria de `JSON.parse`, y también la de las llamadas de [`OpenSSL.KDF`](/library/text-and-data/crypto/#password-hashing), pero una de estas que no cabe al hacerla da un error y la ejecución sigue. Un [búfer propio](/library/io-and-system/native/types/#owned-buffers-and-typed-memory) de `Native.memory_pointer` o `Native.from_string` cuenta hasta que se libera; uno que no cabe detiene su tarea con `RUNTIME-INVALID-COUNT`. Otros búferes fuera del heap (archivos, sockets, zlib) no cuentan |
| `--max-depth N` | permite que las llamadas se aniden `N` niveles en cada tarea, de 1 a 1000000 (predeterminado 10000), antes de `RUNTIME-STACK-OVERFLOW`. Una función pequeña ocupa hasta 200 bytes por cada llamada anidada. Una tarea guarda como máximo 16.777.216 valores, así que una de más de 16 registros puede detenerse antes de un `N` muy grande, con el mismo error. Un valor incorrecto termina con el código 2. Los callbacks que llama C mantienen [su propio límite](/library/io-and-system/native/types/) |
| `--seed N` | hace que `Random` repita los mismos números |
| `--flush-timeout MS` | espera como máximo `MS` ms a los datos de archivos, la salida, las liberaciones de memoria nativa y los búferes de escritura de los sockets cerrados al final, y después avisa. Por defecto 30000, como máximo 86400000. Variable de entorno `AGENTICA_FLUSH_TIMEOUT_MS` |
| `--schedulers N` | hilos planificadores, de 1 a 1024; de forma predeterminada, uno por núcleo lógico. Variable de entorno `AGENTICA_SCHEDULERS` (un valor vacío cuenta como no definido). `--schedulers 1` ejecuta una tarea cada vez, en un orden fijo. Un valor incorrecto termina con el código de salida 2; `agentica test` solo toma la variable de entorno |
| `--jit MODE` | `off`, `on` (predeterminado) o `always`: compila las operaciones compatibles a código máquina en x86-64 (Linux, macOS y Windows) y arm64 (Linux y macOS); una llamada entre funciones compiladas es una llamada nativa. En otros sistemas, cualquier modo ejecuta el intérprete; la salida y el conteo de pasos no cambian. El propio compilador también se ejecuta con el JIT en una compilación larga, salvo que este flag o la variable de entorno sea `off`. Variable de entorno `AGENTICA_JIT`; `agentica test` solo toma la variable de entorno |
| `--aot=off` | no compila ni carga el C de las funciones marcadas con `@Native(pure)` ([Funciones compiladas](#compiled-functions)). `--aot=on` es el valor predeterminado |
| `--coverage FILE` | escribe la cobertura de líneas de la ejecución en `FILE` como LCOV (`SF`, `FN`, `FNDA`, `DA` y sus totales). Cuenta los archivos del programa y los paquetes que se leen en su sitio (miembros del workspace y dependencias `path`), no `std/` ni los paquetes descargados; el archivo de un paquete se nombra como en los diagnósticos, como `pkg/tools@path/tools.agc`. Una línea es una que empieza una sentencia o una expresión en la que el programa puede dar un paso; su conteo es la mayor cantidad de veces que se ejecutó una de ellas (con `--max-steps`, el paso que detiene la ejecución cuenta como ejecutado). El informe se escribe al terminar la ejecución, también una fallida. Un archivo que no se puede escribir hace fallar la ejecución (`RUNTIME-INTERNAL`) o, tras un fallo, añade una línea de advertencia. El JIT está desactivado en la ejecución. `agentica test` acepta `--coverage` sin archivo ([Cobertura](/library/testing/#coverage)) |
| `--deny-run` | hace que `Process.spawn` y los demás inicios devuelvan un error que empieza con `denied: --deny-run` |
| `--deny-net` | hace que las conexiones y las escuchas de `TCP` y `TLS` (también `std/http`) devuelvan un error que empieza con `denied: --deny-net` |
| `--deny-fs` | hace que cada llamada a `File`, `Dir` y `Path`, salvo `Path.join`, y `Lazy.write_lines` y `Lazy.write_bytes`, devuelva un error que empieza con `denied: --deny-fs` |
| `--deny-env` | hace que `System.env` devuelva un error que empieza con `denied: --deny-env`; la configuración regional de los textos de error sigue a `LANG` |
| `--deny-native` | rechaza un programa que declara un bloque `extern` o llama a un integrado `Native.*` antes de ejecutarse (`RUNTIME-NATIVE-DENIED`, código de salida 2). Cada flag `--deny-*` lo activa |
| `--sandbox` | todos los flags `--deny-*`: úsalo para ejecutar código en el que no confías. Un programa que puede iniciar procesos se salta un solo flag; usa `--sandbox`, o añade `--deny-run`. `agentica test` los da a los archivos de prueba, a los programas de pasos y a los programas probados, no a su ejecutor |
| `--native-build[=NAMES]` | compila los módulos nativos `NAMES` (`a,b`; todos los módulos sin `=`) desde el código fuente y nunca usa sus archivos precompilados. Variable de entorno `AGENTICA_NATIVE_BUILD` (`all` o `a,b`); ambas tienen prioridad sobre el `[native_policy]` del manifiesto (ver [módulos nativos](/library/io-and-system/native/modules/)) |
| `--native-prebuilt-only[=NAMES]` | usa solo los archivos precompilados de los módulos nativos `NAMES` y nunca los compila; uno que no tiene archivo en la caché es `PKG-NATIVE-BUILD`. Variable de entorno `AGENTICA_NATIVE_PREBUILT_ONLY`. Un módulo en los dos flags, o en las dos variables, es un error de uso (código de salida 2) |
| `--dump`, `--dump-ir` | imprimen el árbol comprobado o el IR del lowering en lugar de ejecutar |
| `--no-cache` | compila el programa de nuevo y no guarda su bytecode (ver [Caché de bytecode](#bytecode-cache)); `check` y `type-at` no leen ni escriben la caché de comprobación (ver [Caché de comprobación](#check-cache)) |

Un flag tiene prioridad sobre su variable de entorno.

Varias variables no tienen flag. `AGENTICA_GC_HEAP` (predeterminado `32M`: bytes, o un número con `K`, `M` o `G`; `0` para el tamaño propio del recolector, sin suelo ni crecimiento a partir de los datos vivos; un valor incorrecto termina con el código de salida 2) fija el heap con el que arranca el recolector de basura: uno más grande se detiene menos veces y usa más memoria. El propio `GC_INITIAL_HEAP_SIZE` del recolector tiene prioridad sobre ella cuando está definido. `GC_FREE_SPACE_DIVISOR` (la VM usa 2; 3 usa menos memoria, 1 va más rápido) fija a qué velocidad crece el heap. Tras cada recolección, la VM deja además asignar cerca del doble de los datos vivos antes de la siguiente (como mucho 256 MiB, y menos con un divisor mayor), así que un programa que mantiene muchos datos vivos recolecta menos veces, con un heap de unas tres veces esos datos; `--max-heap` sigue poniéndole un límite. `AGENTICA_PERF_MAP=1` pone nombre a las funciones compiladas para `perf` de Linux (ver [Perfil](/library/testing/profile/#linux-perf)).

`AGENTICA_JIT_GENERATOR=asmjit` (experimental) hace que el JIT escriba su código máquina con la biblioteca AsmJit en lugar de su propio generador, en todos los modos de `--jit` que compilan. La salida y el conteo de pasos no cambian. Solo funciona en Linux x86-64 y arm64; en otro sistema, en un binario compilado sin AsmJit o con otro valor, el programa no arranca y el código de salida es 2. Vacía cuenta como no definida.

Tras un pico de memoria, el recolector devuelve al sistema las páginas del heap que ya no se usan. En cada recolección, libera las páginas de los bloques que llevan libres más de 6 recolecciones. Define `AGENTICA_GC_UNMAP` con otro número (de 1 a 65534) para cambiar la espera: esperar más ahorra el coste de volver a asignar las páginas si el programa las reutiliza pronto. `off` (o `0`) conserva las páginas hasta que el programa termina o llama a `GC.start`. `off` también evita dos fallos que terminan el programa: devolver páginas que él mismo bloqueó (`mlockall`) y volver a asignarlas en un equipo Windows con poca memoria de confirmación libre. Un valor incorrecto termina con el código de salida 2. `GC_UNMAP_THRESHOLD` tiene prioridad. Si la libgc del sistema se compiló sin esta función, ignora el ajuste.

`AGENTICA_GC_YOUNG` controla cómo asignan memoria las tareas. El valor predeterminado `all` se aplica cuando la variable no está definida o está vacía en las compilaciones con libgc. Usa `off` para desactivar la asignación en trozos por tarea. En Linux y macOS, `check` también detecta accesos a trozos liberados. Las compilaciones sin libgc usan `off` de forma predeterminada.

## Comandos {#commands}

| Comando | Hace |
|---|---|
| `check [PATH...]` | comprueba cada archivo `.agc` de los archivos y carpetas indicados, o de la carpeta actual si no hay PATH; ver [Comprobar y errores](#check-and-errors) |
| `check --stdin FILE` | comprueba el texto de la entrada estándar como si `FILE` lo contuviera, para un búfer de editor que no está guardado. `FILE` no tiene que existir, pero su carpeta es donde se encuentran las importaciones, `agentica.toml` y `agc_libs/`; los demás archivos vienen del disco. Con `--json`, el diagnóstico nombra `FILE` |
| `lint [PATH...]` | sugiere cambios de estilo; ver [Sugerir cambios de estilo](#suggest-style-changes). Con `--aot`, lista las [funciones que merecen una marca `@Native(pure)`](#lint-aot) |
| `fmt [PATH...]`, `fmt --check`, `fmt -`, `fmt --tree FILE` | da formato a los archivos en su sitio, lista los archivos que cambiaría, da formato a la entrada estándar, o imprime el árbol de análisis; ver [Formato](#format) |
| `outline --stdin FILE` | lista las declaraciones del texto de la entrada estándar como si `FILE` lo contuviera, igual que lo hace `check --stdin FILE` |
| `type-at --stdin FILE:LINE:COL`, `refs --stdin FILE:LINE:COL` | responden por el texto de la entrada estándar, como si `FILE` lo contuviera |
| `symbol NAME --stdin FILE`, `refs NAME --stdin FILE` | buscan en ese texto como un archivo más, el primero |
| `type-at --partial`, `refs FILE:LINE:COL --partial` | responden aunque algunas funciones no comprueben, a partir de las que sí lo hacen y del enlazado: el JSON tiene `"partial": true` y `diagnostics`, y el código de salida es 0. `refs` lo acepta para una posición sin PATH. `outline` acepta la opción y la ignora |
| `init [NAME]` | empieza un proyecto en la carpeta de trabajo: escribe `agentica.toml` y, si no existe, `main.agc`; ver [Paquetes](/tour/modules/#packages) |
| `install`, `add NAME URL --tag TAG` (o `OWNER/REPO` para una URL de GitHub, `--ref COMMIT`, `--version REQUIREMENT`, `--subdir DIR` o `--workspace`, `--group test`), `update [NAME]` | mantienen `deps/` y `agentica.lock`; ver [Paquetes](/tour/modules/#packages) |
| `native source NAME` | imprime la clave de origen del módulo nativo NAME del proyecto (su tabla `build` y los archivos de `native/`), la API nativa del binario y la URL de cada destino de su tabla `prebuilt`; con `--json`, un objeto con `source`, `api` y `urls` |
| `compile FILE -o OUT` | escribe bytecode de la VM; para ejecutarlo en otra máquina, distribúyelo con el paquete [`release`](https://www.agentica-lang.com/packages/release/). Una biblioteca nativa que el programa nombra por su ruta en la caché de paquetes (un `build` o un archivo precompilado) da el aviso `PKG-NATIVE-STORED`: cópiala junto a OUT, donde `run` busca primero |
| `compile [FILE...]` | rellena la [caché de bytecode](#bytecode-cache) como lo haría una ejecución con las mismas opciones, así que la siguiente ejecución arranca de inmediato, e imprime `compiled FILE` o `fresh FILE` por cada archivo; sin FILE, cada `main.agc` bajo la carpeta de trabajo fuera de las carpetas `tests/` y `fixtures/`, buscado como lo busca `check`. Con `--json` cada archivo es una línea `{"file":...,"state":"compiled"}` (o `"fresh"`). Un programa que no compila o una carpeta que no se puede leer se informa (con `--json`, como un diagnóstico en stderr) y los demás sí se compilan; el código de salida es entonces 1, o 2 para un archivo o carpeta que no se puede leer |
| `build --exe [--no-source] FILE.agc [-o OUT]` | escribe un archivo ejecutable que ejecuta el programa sin Agentica; ver [Compilar un ejecutable](#build-an-executable) |
| `run [OPTIONS] -- FILE.agcb [ARGS...]` | ejecuta bytecode; `run` debe ser la primera palabra. Opciones: las de arriba salvo `--dump*`, más `--source-root DIR`, `--ai`, `--json` y `--program-name PATH` (lo que devuelve `System.program_name`; de forma predeterminada, el archivo). Una biblioteca nativa que el programa nombra por su ruta (un `file` o un `build` de `[native]`) se abre primero desde la carpeta del `.agcb`, por su nombre de archivo; si ese archivo no abre, se prueba la ruta guardada. Cuando `Native.load` no puede abrir una, la ejecución termina con un aviso que la nombra. Guarda el `.agcb` en una carpeta en la que solo tú puedas escribir: una biblioteca allí se carga antes que su ruta guardada. `run --version` lista las bibliotecas enlazadas |
| `--version` | imprime la versión |

## Funciones compiladas {#compiled-functions}

`agentica FILE.agc`, `agentica test`, `agentica compile` y [`agentica build --exe`](#build-an-executable) compilan las funciones marcadas con `@Native(pure)` ([cuáles](/reference/semantics/#compiled-code)) como C con el compilador de C del sistema, que se busca como para un [módulo nativo](/library/io-and-system/native/modules/) (`CC`), y el programa ejecuta el código máquina. `agentica check` nunca arranca el compilador. Un programa sin marcas no compila nada.

- **Caché.** La biblioteca se guarda en la caché de paquetes, bajo `aot-build/`, y se compila de nuevo cuando cambian el C, las palabras, la versión o los flags del compilador, o el sistema. El C solo depende de las funciones marcadas y de lo que llaman, así que una edición en otro sitio rara vez compila algo en C. Un compilador reemplazado en la misma ruta se detecta cuando el programa se compila de nuevo. Un elemento que ninguna compilación ha creado ni usado durante 30 días se borra.
- **`compile -o`.** `compile FILE.agc -o OUT.agcb` pone la biblioteca junto a OUT, como `OUT.agcb.aot.so` (`.aot.dll` en Windows, `.aot.dylib` en macOS), y borra la de una compilación anterior. Imprime cuántas funciones marcadas compiló. `run -- OUT.agcb` carga la biblioteca de ahí cuando es un archivo normal (no un enlace) del usuario de `OUT.agcb`; Windows no da propietario, así que ahí solo se comprueba el tipo. Copia las dos juntas. La biblioteca se ejecuta en el sistema donde se compiló, con la misma versión de Agentica; sin ella, o en otro sitio, el programa se ejecuta como bytecode. Guárdalas en una carpeta en la que solo tú puedas escribir, porque la biblioteca es código nativo.
- **Avisos.** Son advertencias en stderr (con `--json`, un objeto por línea), se imprimen cuando se compila el programa, así que no en una ejecución que lo lee de la [caché de bytecode](#bytecode-cache), y no cambian el código de salida. `AOT-UNSUPPORTED`: una función marcada no sirve, con su lugar y el motivo. `AOT-UNBUILT`: no hay compilador de C, ha fallado o ha tardado más de 60 segundos, o la biblioteca no se puede escribir; `AGENTICA_VM_TRACE=aot` muestra lo que dijo. Tras una compilación fallida, cada ejecución lo intenta de nuevo, hasta que funcione o `--aot=off` lo detenga; sin ningún compilador, las siguientes ejecuciones no dicen nada hasta que haya uno. `AOT-DENIED`: cualquier flag `--deny-*` o `--sandbox`, que no compilan ni cargan nada. `BUILD-AOT`: consulta [Compilar un ejecutable](#build-an-executable). `test` imprime una sola vez una advertencia que no señala un lugar de un archivo. `AOT-DENIED` no se imprime cuando las únicas funciones marcadas están en `std/` o en paquetes descargados, ni `AOT-UNBUILT` cuando no hay compilador de C; `BUILD-AOT` sigue las dos reglas.
- **Qué gana.** Un bucle largo o una recursión profunda sobre números, también los de una `List[Int]`, una `List[Float]` o un `Bytes` que lee o analiza. Una función diminuta que otro código llama millones de veces no gana nada con la marca. [`agentica lint --aot`](#lint-aot) lista las funciones que sirven. Un bucle largo necesita un `Task.pass` de vez en cuando, o las demás tareas esperan por él.
- **Traza.** `AGENTICA_VM_TRACE=aot` escribe qué se compiló, si la VM tomó la biblioteca y por qué no, y cuántas veces se ejecutó.

## Compilar un ejecutable {#build-an-executable}

```sh
agentica build --exe greet.agc                                          # writes greet (greet.exe on Windows)
agentica --max-heap 512M --deny-run build --exe app.agc -o dist/app     # with fixed options
./dist/app Ana --version                                                # every word goes to the program
```

`build --exe [--no-source] FILE.agc [-o OUT]` escribe un solo archivo que ejecuta el programa en una máquina sin Agentica. Funciona en Linux, macOS y Windows y crea un archivo para el sistema en el que se ejecuta. OUT es por defecto el nombre de FILE sin `.agc`, en la carpeta actual; en Windows se añade `.exe` cuando falta. El comando imprime `built app (29.2 MB)`, o con `--json` un objeto con `ok`, `file`, `size`, `agentica` (la versión) y `system_libraries`. El mismo binario, el mismo programa y las mismas opciones dan los mismos bytes; en macOS también cuenta el nombre de OUT, porque la firma lo contiene. Un OUT que ya existe se reemplaza, en Linux y macOS también uno de solo lectura; si OUT es un enlace, se reemplaza el enlace, no el archivo al que lleva.

- **Opciones.** Las opciones antes de `build` que limitan un programa quedan fijas en el archivo: `--max-steps`, `--max-heap`, `--max-depth`, `--seed`, `--flush-timeout`, `--schedulers`, `--jit`, las opciones `--deny-*` y `--sandbox`. No limitan la compilación. Una opción fija tiene prioridad sobre su variable. Las demás variables de [Opciones](#options) actúan como en cualquier ejecución, y también las del recolector (`GC_*`), `SSL_CERT_FILE` y `SSL_CERT_DIR`.
- **Qué hay dentro.** Una copia del binario `agentica`, las opciones, el bytecode del programa, sus paquetes y `std/`, y el código máquina de las funciones compiladas. El bytecode contiene el texto del código fuente, comentarios incluidos, así que un error muestra su línea, y cualquiera que tenga el archivo puede leerlo. Un archivo fuente fuera de la carpeta del programa lleva el nombre que le da su import. El programa lee otros archivos, como plantillas e imágenes, del disco.
- **Funciones compiladas.** `build` compila las funciones marcadas con `@Native(pure)` como [una ejecución](#compiled-functions) y pone su código máquina en el archivo, así que el ordenador que lo ejecuta no necesita un compilador de C, y no se escribe nada en su disco. El código funciona en todos los procesadores de 64 bits del mismo tipo (Apple silicon desde el M1): `-march=native` en `CC` no tiene efecto aquí, pero en Apple silicon sigue activo, y con un procesador más nuevo que el M1 el archivo puede quedar sin código máquina. Con una opción que añade instrucciones, como `-mavx2`, no se incluye código máquina. Donde el sistema no deja que un programa cree memoria ejecutable, como con `MemoryDenyWriteExecute` de systemd, las funciones se ejecutan como bytecode, con los mismos resultados. Con `--aot=off`, una opción `--deny-*` o `--sandbox` antes de `build`, no se inicia ningún compilador y el archivo solo tiene bytecode.
- **`--no-source`.** Quita del bytecode el texto del programa, de sus paquetes y de `std/`, comentarios incluidos; un error conserva su código, archivo, línea, columna y pila, y no muestra la línea del código. No es secreto: los nombres de archivos, funciones, campos y variantes de enum, el texto de las constantes de cadena y la longitud de cada línea siguen en el archivo, y cualquiera puede leerlos.
- **Dónde se ejecuta.** Un archivo compilado con un binario de release se ejecuta en Linux con glibc 2.28 o posterior (no en Alpine), en macOS 12 o posterior con el mismo tipo de procesador (Intel o Apple silicon), o en Windows 10 o posterior. Un archivo compilado con un `agentica` que compilaste tú necesita las bibliotecas que tu binario enlaza. TLS usa los certificados del sistema.
- **No compatible.** `std/code` y `std/bdd` (`BUILD-CODE`), una biblioteca nativa que es un archivo propio, de una entrada `file`, `build`, `prebuilt` o de descarga de `[native]` (`BUILD-NATIVE`), salvo que sea opcional, código nativo con una opción `--deny-*` fija o `--sandbox`, que lo rechazan (`BUILD-NATIVE-DENIED`), y una llamada a un `host module` (`BUILD-HOST`). `--native-build` y `--native-prebuilt-only` son aquí un error de uso.
- **Módulos nativos opcionales.** Un módulo con `optional = true` se deja fuera, con la advertencia `BUILD-OPTIONAL-NATIVE`, y no se compila. En el archivo compilado, `Native.load` de ese módulo da un error en todas las máquinas, así que el paquete usa su otro camino, como cuando el módulo no se puede compilar.
- **Advertencias.** `BUILD-SYSTEM-LIBRARY` nombra una biblioteca del sistema que el programa abre: cada máquina que ejecuta el archivo la necesita. `BUILD-SELF` marca `System.executable()`, que da el archivo compilado, no `agentica`. `BUILD-AOT`: el archivo no tiene código máquina para las funciones marcadas con `@Native(pure)` y las ejecuta como bytecode, con el motivo: no hay compilador de C, una compilación que ha fallado (`AGENTICA_VM_TRACE=aot` muestra lo que dijo), opciones de `CC` para procesadores más nuevos, un compilador cuyo código no puede ir en un archivo (clang en Windows), una opción `--deny-*` fija o `--sandbox`, o un archivo que sería demasiado grande. `AOT-UNSUPPORTED` nombra una función que no sirve; las demás se compilan.
- **Otros errores.** `BUILD-OUTPUT`: OUT es una carpeta, un archivo fuente del programa, un `agentica.toml` o `agentica.lock`, o el `agentica` en ejecución, o no se puede escribir; un OUT anterior queda entonces como estaba. `BUILD-SIZE`: el programa ocupa más de 256 MiB. `BUILD-BASE`: el binario en ejecución no se puede copiar, o cambió durante la compilación. El código de salida es 1 para un problema del programa y 2 para cualquier otro.
- **macOS.** El archivo lleva una firma ad hoc, sin identidad. macOS detiene un programa que alguien descarga con un navegador, salvo que esté notarizado: cada usuario debe permitirlo a mano en los ajustes del sistema, en Privacidad y seguridad ([los pasos de Apple](https://support.apple.com/en-us/102445)). Puedes firmar el archivo de nuevo con tu propia identidad, `codesign --force --sign IDENTITY app`; eso solo no quita el bloqueo. Todavía no se admite la notarización de estos archivos.
- **Después de compilar.** No ejecutes `strip`, `objcopy` ni `upx` sobre el archivo: en Linux `strip` quita el programa, y el archivo entonces solo imprime un error. Firma un archivo de Windows después de compilarlo. Windows puede advertir sobre un archivo sin firma que no conoce. Distribuye la carpeta `licenses/` de la descarga de Agentica con tu archivo, y compila de nuevo para obtener una corrección de seguridad de una biblioteca incluida, como OpenSSL.

## Formato {#format}

```sh
agentica fmt src         # format in place; PATH is a file or a folder, default .
agentica fmt --check .   # list the files fmt would change; exit 1 if there is one
agentica fmt - < a.agc   # format standard input to standard output
```

`fmt` da formato a cada archivo `.agc` de los archivos y carpetas indicados, buscados como los busca `check` (`agc_libs/` se omite salvo que lo nombres); un archivo que ya tiene formato no se escribe. La disposición es la de la [guía de estilo](/style/):

- Una sentencia por línea, sangría de dos espacios, y una llamada, lista, mapa o cabecera `def` en una línea cuando cabe; si no, un elemento por línea con una coma final. Una sentencia que ocupa varias líneas va seguida de una línea vacía, salvo que a continuación venga un comentario que cierra su bloque.
- Un encadenamiento de dos o más `|>` que es una sentencia completa, un valor de una vinculación o un valor de retorno ocupa una etapa por línea aunque quepa, entre paréntesis cerrados por un `)` solo. Un encadenamiento de métodos en ese lugar que el código escribe con un `.` al principio de cada línea se une cuando cabe, y si no, mantiene esa forma.
- Un `if` sin `elsif` ni `else`, sin comentario y con un solo `return`, `break` o `next` de una línea se escribe como la guarda que representa (`return x if c`) cuando cabe en la línea; una guarda que no cabe o que ocupa varias líneas se escribe como `if`.
- Un `def` cuyo cuerpo es un solo valor, con un resultado distinto de `Void` y sin comentario desde su línea `def` hasta su línea `end`, se escribe como un def de una línea (`def f() -> Int = value`) cuando cabe; un def de una línea que no cabe, o cuyo valor ocupa líneas propias, se escribe como un `def` con `end`, con una línea vacía a cada lado. Las líneas vacías alrededor de un def se conservan como están.
- En un def cuyo resultado no es `Void` (ni un alias de `Void` del mismo archivo), un último `return value` (también el último de una rama de un último `if` con `else`, o de una rama de un último `case`) se escribe como el valor suelto; un valor de `try` o de `case` conserva su `return`.
- Los comentarios conservan sus palabras y su orden; una línea `#` más ancha que el ancho se corta en varias líneas. Los finales de línea CRLF pasan a LF.

El `[style]` del `agentica.toml` más cercano a cada archivo fija el ancho (`max_line_width`, 119 si no existe), y `blank_line_after_end = true` añade la línea vacía después de cada `end` suelto que pide `check`; un valor incorrecto es `PKG-MANIFEST-INVALID`. `fmt` nunca parte un nombre ni una cadena, y deja un comentario final en la última línea de una sentencia, así que una línea puede quedar demasiado larga (`CHECK-LINE-TOO-LONG`).

- Un archivo que no se puede analizar imprime su diagnóstico, se deja como está y hace que el código de salida sea 1; con `fmt -` no se imprime nada en la salida estándar. Un archivo nombrado en la línea de comandos se formatea sea cual sea su extensión; un nombre que empieza con `-` se escribe `./-x.agc`. Una opción desconocida, una ruta que no existe o una carpeta sin ningún archivo `.agc` es `FMT-USAGE` y código de salida 2, y no se escribe ningún archivo.
- `fmt --check` no escribe nada; un archivo CRLF cuenta como cambiado. `fmt -` usa el `[style]` de la carpeta de trabajo.
- `fmt --tree FILE` imprime el árbol de análisis sin posiciones, sin la marca de guarda de un `if`, sin la marca de un `def` de una línea y sin la marca de una última expresión que da el valor de su def, y con las palabras de los comentarios, que el formato nunca cambia.

## Caché de bytecode {#bytecode-cache}

`agentica FILE.agc`, `agentica compile` y `agentica test` guardan el programa compilado de cada archivo raíz en `_build/bytecode/` y lo leen de nuevo mientras las fuentes sean las mismas.

- Cada elemento de la caché guarda el SHA-256 de cada archivo fuente (también `agentica.toml` y `agentica.lock`), cómo se encontró cada importación, y la versión y la compilación del binario. El elemento de un programa con un módulo nativo, o con funciones marcadas que se compilaron o no tuvieron compilador, guarda además el compilador de C con el que se compilan (tal como lo encuentran `CC` y `PATH`) y las variables `CC`, `CPATH`, `C_INCLUDE_PATH`, `CPLUS_INCLUDE_PATH` y `LIBRARY_PATH`. Cualquier cambio vuelve a compilar el programa y reemplaza el elemento.
- Los tres guardan también allí la forma compilada de cada archivo importado, un elemento que comparten, así que tras una edición solo compilan los archivos que esta cambia: el editado, y los que lo importan cuando les muestra algo distinto (una firma, un tipo, una constante). El programa es el mismo que uno compilado entero. Un archivo con un módulo nativo, un bloque de módulo o una plantilla, o que llama a una plantilla, se compila cada vez. `build --exe` no usa estos elementos.
- La primera compilación de un proyecto los escribe todos, así que tarda algo más, y también puede tardar más una edición que cambia lo que ven todos los archivos. Un trabajo de CI que empieza con la carpeta vacía y compila una sola vez no gana nada con ellos: usa ahí `--no-cache`.
- `_build/` está en la carpeta del proyecto (el `agentica.toml` más cercano) o, para un archivo fuera de un proyecto, junto al archivo. Una compilación que escribe elementos de archivos importados borra además los que se escribieron hace más de 30 días y que su programa no usa; nada borra los demás elementos antiguos. Borra la carpeta cuando quieras, y pon `_build/` en tu `.gitignore`.
- El elemento es bytecode que se ejecuta con tus permisos, así que solo se usa cuando `_build/`, `_build/bytecode/` y el archivo son carpetas y archivos reales (sin enlaces) de tu propiedad, sin el bit de escritura para el grupo ni para los demás. La caché crea la carpeta con modo 0700. Una carpeta que no pasa las comprobaciones se omite sin ningún mensaje, así que `/tmp` es un mal lugar para ella. Una carpeta que creas tú misma debe pasar `chmod go-w DIR`. En Windows solo se aplican las comprobaciones de enlace y de tipo de archivo.
- `agentica test` compila juntos los archivos de test de una carpeta que no están en la caché, y guarda una entrada para cada uno: un cambio en un archivo de test vuelve a compilar solo ese archivo, y un cambio en un módulo compartido escribe de nuevo el programa de cada archivo que lo lee. `--jobs` ejecuta los archivos a la vez, pero no los compila a la vez.
- `AGENTICA_BUILD_DIR` da el nombre de otra carpeta en lugar de `_build/`. `--no-cache` no lee ni escribe la caché en una sola ejecución. `--dump`, `--dump-ir`, `compile FILE -o OUT` con un flag `--deny-*` o `--sandbox`, y `run -- FILE.agcb` no la usan, y un programa que no compila, o cuyas [funciones marcadas](#compiled-functions) no se pudieron compilar, no se guarda en caché. El front end de una ejecución usa la caché incluso con `--deny-*`.
- Si una ejecución se detiene con `invalid bytecode` desde un elemento de la caché, borra `_build/bytecode/`.
- Una carpeta `src/` creada junto a módulos de un paquete en su sitio (un miembro de un workspace o una dependencia `path`) que la caché ya tiene no se ve: borra `_build` una vez.
- Cuando una ejecución compila su programa y el error estándar es una terminal, imprime antes `Compiling FILE…` allí, y cuando termina el número de módulos, cuántos de ellos compiló si los demás salieron de la caché, y el tiempo; no en un acierto de caché, no con `--ai` o `--json`, y no cuando el error estándar es un archivo o una tubería.

## Caché de comprobación {#check-cache}

`agentica check` y `agentica type-at` guardan lo que aprenden de cada archivo que comprueban, y de cada uno que este importa, en `_build/check/`, y una compilación que usa la [caché de bytecode](#bytecode-cache) también la lee y la escribe. Así, un editor que los ejecuta en cada pulsación de tecla no vuelve a comprobar las mismas importaciones. Un archivo se vuelve a comprobar cuando cambia su texto, o lo que le muestran los archivos que importa: firmas, tipos, constantes, los cuerpos de las funciones genéricas, importaciones. Una edición dentro de otro cuerpo, o de una función privada, solo comprueba el archivo editado. La respuesta, con sus diagnósticos y tramos incluidos, es la misma que da una ejecución sin caché. Una ejecución sobre una carpeta o varios archivos comprueba juntos los archivos de un proyecto, así que un módulo que muchos de ellos importan se comprueba una sola vez, también con `--no-cache`.

- `check` también recuerda cada archivo que pasó la comprobación. Mientras su texto, lo que muestran sus importaciones, el manifiesto, el bloqueo y los paquetes sean los mismos, y todo archivo que importa también pase, `check` de varios archivos responde `ok` por él tras leer los archivos, sin analizarlo ni comprobarlo. `check` de ese archivo solo hace lo mismo cuando nada de lo que importa cambió; tras una edición en un archivo que importa, comprueba ese archivo y el editado. Un archivo con un problema se comprueba de nuevo cada vez, y `type-at` siempre comprueba su archivo. Un único archivo que no importa nada no se recuerda.
- La carpeta tiene un elemento por archivo, que una edición reemplaza. Los elementos de archivos borrados, y los de un `agentica.toml` o `agentica.lock` anterior, se quedan hasta que borres `_build/check/`.
- Sigue las reglas de la caché de bytecode: la misma elección de carpeta, las mismas comprobaciones de propiedad, y `--no-cache` la desactiva. Un elemento dañado se ignora. `outline`, `refs` y `symbol` no la usan.
- La primera ejecución tras un cambio escribe los elementos; las siguientes los leen.

## Pruebas {#test}

```sh
agentica test                                    # test/ and specs/
agentica test test/ports_test.agc --only port    # only tests whose name has "port"
agentica test --jobs 1                           # one scenario or test file at a time
agentica test --max-steps 5000000                # 5,000,000 steps for each test
agentica test --test-timeout-ms 120000           # 2 minutes for each test and each scenario
agentica test --format progress                  # a character for each test, then the failures
agentica test --timing                           # and the time of each file and the slowest scenarios
agentica test --coverage                         # and the line coverage in coverage/lcov.info
agentica test --isolate                          # each scenario in a process of its own
```

Ejecuta los archivos `*_test.agc` ([Pruebas](/library/testing/test/)) y las especificaciones `.feature` ([BDD](/library/testing/bdd/)). `--jobs N` (de 1 a 1024; el valor predeterminado es el número de núcleos de la CPU, como máximo 4) ejecuta hasta `N` trabajos a la vez: cada escenario de un archivo de característica (cada fila de un Scenario Outline) y cada archivo de prueba es un trabajo. Cada uno de los `N` huecos ejecuta sus escenarios en un proceso trabajador mientras pasen; `--isolate` ejecuta cada escenario en un proceso propio, lo que además vuelve a ejecutar el `main` del programa de pasos para cada uno ([BDD](/library/testing/bdd/)). El informe mantiene el orden de los archivos y de los escenarios de cada archivo. Los escenarios o archivos que comparten un puerto, una ruta o una base de datos necesitan `--jobs 1`. Cada hueco tiene su propio proceso y su propio `--max-heap`, así que `N` trabajos pueden usar `N` veces la memoria, y un `N` alto hace más probables los tiempos de espera por prueba con la CPU cargada. `--max-steps N` (después de `test`, una vez: un entero positivo, o `unlimited`; por encima de 1,000,000,000,000 cuenta como ese valor) es el presupuesto de pasos de cada prueba de un archivo de pruebas y de cada paso de un escenario, más `N` para el arranque de cada archivo o escenario; el valor predeterminado es 1,000,000. Una prueba que gasta su presupuesto falla con `RUNTIME-STEP-LIMIT`. Las pruebas de un archivo de pruebas comparten un presupuesto (`N` por el número de pruebas, más uno). `agentica --max-steps N test` también aplica el número. `--max-heap SIZE` y `--max-depth N` (cada uno después de `test` o antes, una vez) fijan el límite de memoria y cuántos niveles se anidan las llamadas en los archivos de prueba, el programa de pasos y los programas bajo prueba, para cada proceso ([Opciones](#options)). `--test-timeout-ms N` (después de `test`, una vez, de 1 a 86,400,000) da a cada prueba de un archivo de pruebas y a cada escenario `N` milisegundos en lugar de 30,000; una prueba que lo supera falla con `RUNTIME-TEST-TIMEOUT`, y un escenario con `RUNTIME-BDD-TIMEOUT`. `--format NAME` (después de `test`, una vez) elige el informe de texto: `documentation`, el predeterminado, imprime una línea por cada prueba y escenario (`PASS`, `FAIL` con el diagnóstico y la salida, `SKIP`, `NOT RUN`); `progress` imprime un carácter por cada uno en el orden del informe (`.` pasó, `F` falló, `S` omitido, `N` no ejecutado, `E` para un archivo que falló entero, antes de las marcas de sus pruebas) y después los fallos y las pruebas no ejecutadas completos; `failures` imprime solo esos. Los dos dejan fuera las pruebas que pasan y las omitidas, y su salida; la línea de totales, el código de salida, `--timing` y `--coverage` no cambian, y `--json` ignora un `--format` válido. `--timing` añade, antes de los totales, el tiempo de la ejecución (tiempo de reloj, menor que la suma de los archivos con `--jobs`), una línea por cada archivo con la suma de los tiempos de sus escenarios y su número de escenarios, y los 5 escenarios más lentos, en milisegundos; no cambia nada en `--json`. El informe `--json` siempre tiene `duration_ms` (un campo adicional, con cualquier flag): en el informe, el tiempo de reloj de la ejecución; en cada archivo, la suma de los tiempos de sus escenarios; y en cada escenario, su propio tiempo. `--coverage` escribe la cobertura de líneas del código fuente que ejecutaron las pruebas en `coverage/lcov.info` ([Cobertura](/library/testing/#coverage)).

## Soporte para editores {#editor-support}

- [agc-tmlanguage](https://github.com/agentica-lang/agc-tmlanguage) es una gramática TextMate para archivos `.agc`, probada con vscode-textmate, el resaltador de sintaxis de VS Code y Shiki.
- [tree-sitter-agentica](https://github.com/agentica-lang/tree-sitter-agentica) es una gramática de tree-sitter con consultas de resaltado. La [configuración de Neovim](https://github.com/agentica-lang/agc-tmlanguage/blob/main/docs/neovim.md) la usa.
- [agc-lsp](https://github.com/agentica-lang/agc-lsp) es un servidor de lenguaje con diagnósticos, autocompletado, información al pasar el cursor, ir a la definición, referencias, renombrado, formato y ayuda de firmas. Tiene una [configuración para Neovim](https://github.com/agentica-lang/agc-lsp/blob/main/editors/nvim/agentica.lua) y una extensión de VS Code, Agentica LSP (`agentica-lang.agentica-lsp`).
