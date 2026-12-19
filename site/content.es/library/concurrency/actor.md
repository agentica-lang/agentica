---
title: Actor (std)
weight: 5
description: El módulo std/actor, una tarea que posee su estado y atiende los mensajes de un buzón, con cast, call, send, await, poll y give_up, stop y un tiempo de espera de recepción.
source_hash: "e6c25931be45"
---

`std/actor` está escrito en Agentica, sobre [Task](/library/concurrency/task/) y [Channel](/library/concurrency/channel/): `import Actor from "std/actor"`. Un actor es una tarea que posee su estado y atiende los mensajes de un buzón, uno a la vez, así que su estado no necesita bloqueo ni tabla `ATS`.

- Un `Actor.Behaviour[S, M]` es una estructura de funciones, el contrato de un actor, ya que Agentica no tiene traits: `init` crea el primer estado y `handle` recibe el estado y un mensaje y da el siguiente paso. `S` es el estado y `M` el tipo de mensaje, un enum propio.
- `Actor.start` lo ejecuta en una tarea propia y da un `Actor.Ref[S, M]`. Su `address` es el `Address[M]` del buzón: un dato que puede guardar una tabla, un mensaje o una estructura. `cast`, `call` y `send` reciben esa dirección; `stop` recibe el `Ref`.
- Un actor es un módulo con su nombre: `start` da su `Ref` como un alias exportado, y sus funciones reciben el `Ref` y envuelven `Actor.cast`, `Actor.call` y `Actor.stop`, así que el enum de mensajes queda privado y los llamadores nunca construyen un mensaje, como muestra la [guía de estilo](/style/#actors). Un único actor global puede, en cambio, guardar su dirección por nombre en una tabla constante ([Nombres y direcciones](#names-and-addresses)). La biblioteca no incluye un registro de nombres.
- No hay métodos: llama a `Actor.cast(address, message)`.

## Actor.start {#actorstart}

```signature
Actor.start(behaviour: Actor.Behaviour[S, M], options: Actor.Options = Actor.Options()) -> Actor.Ref[S, M]
Actor.Behaviour(init: Fn[S], handle: Fn[S, M, Actor.Step[S]], terminate: Optional[Fn[S, Void]] = none, timeout: Optional[Actor.Timeout[S]] = none)
Actor.Options(capacity: Int = 1024)
Actor.continue(state: S) -> Actor.Step[S]
Actor.done(state: S) -> Actor.Step[S]
```

Inicia el actor en una tarea propia. La tarea ejecuta `init` y después toma los mensajes del buzón en el orden en que llegaron, y entrega cada uno a `handle` junto con el estado. El handler termina con `Actor.continue(state)` para seguir con ese estado, o con `Actor.done(state)` para terminar el actor: entonces ya no atiende más mensajes y ejecuta `terminate` con el último estado. `capacity` es cuántos mensajes caben en el buzón antes de que `cast` y `call` esperen a que haya sitio (de 1 a 1048576; si no, `RUNTIME-INVALID-COUNT`).

La tarea posee el buzón, así que el buzón se cierra cuando el actor termina de cualquier forma: se detuvo, dio `done`, falló o se canceló. Un error de runtime en un handler es un fallo de la tarea del actor (consulta [Task](/library/concurrency/task/)): su diagnóstico se imprime de inmediato, `terminate` no se ejecuta y los mensajes que quedan en el buzón se pierden. Un fallo que nadie observa hace fallar la ejecución cuando `main` termina (`1 task crash was not observed`); `Actor.stop`, `Task.await(actor.task)` o un `Task.monitor` de `actor.task` lo observan.

La tarea del actor es hija de la tarea que llama a `start`: si esa tarea falla o se cancela, el actor también se cancela. Inicia un actor de larga vida desde `main` o desde un [supervisor](/library/concurrency/supervisor/).

Un `Ref` tiene tres campos: `address`, `inbox` (el `Channel[M]`) y `task`. Envía por `address`. El `inbox` existe solo para `Task.monitor`: nunca recibas de él, porque se llevaría un mensaje del actor.

## Actor.inbox {#actorinbox}

```signature
Actor.inbox() -> Channel[M]
```

El buzón del actor en ejecución, como el `self()` de Erlang: `init`, un handler, `terminate` o un tiempo de espera pueden vigilar una tarea y enviar el aviso a él, `Task.monitor(task, inbox) do |down| Msg.Down(down) end`, o entregar `inbox.address`. Nunca recibas de él. `M` viene del tipo esperado, `inbox: Channel[Msg] = Actor.inbox`, y no se comprueba: debe ser el tipo de mensaje del actor, o un valor enviado por él hace fallar el handler del actor con `RUNTIME-INTERNAL`. Si se llama fuera de la tarea de un actor, también en una tarea que el actor lanzó, es `RUNTIME-UNWRAP-ERROR` (`actor: not in an actor`).

## Actor.cast y Actor.call {#actorcast-and-actorcall}

```signature
Actor.cast(address: Address[M], message: M, timeout_ms: Int = 5000) -> Result[Void]
Actor.call(address: Address[M], timeout_ms: Int, make: Fn[Actor.Reply[R], M]) -> Result[R]
Actor.reply(to: Actor.Reply[R], value: R) -> Bool
```

`cast` pone un mensaje en el buzón y regresa; espera como máximo `timeout_ms` a que haya sitio cuando el buzón está lleno. `call` crea un `Actor.Reply[R]`, construye el mensaje alrededor de él con el bloque, lo envía y espera la respuesta, todo dentro de `timeout_ms`. Un `Reply` guarda el canal de respuesta y la tarea que llamó, como el `From` de Erlang, y va en el mensaje donde iría un canal; solo `send` y `call` crean uno, y `reply` es lo único que un handler hace con él. El handler responde con `Actor.reply(reply, value)`, que nunca espera: indica si el llamador recibe el valor, y cierra el canal. Una llamada tiene una sola respuesta, así que una segunda da `false`. Una llamada que se rinde cierra su canal de respuesta, así que un `reply` posterior da `false` y el valor sigue siendo del actor (un pool devuelve al trabajador a su lugar); una respuesta que llegó justo antes de que la llamada se rindiera la devuelve la propia llamada. Un llamador que ya terminó (volvió, falló o fue cancelado mientras esperaba) no puede leer la respuesta, así que `reply` también da `false` para él, y un recurso entregado en la respuesta, como una conexión o un id de canal, sigue siendo del actor, que puede liberarlo. Así, una respuesta nunca se pierde: o la llamada la devuelve, o `reply` da `false`. Un llamador cuenta como vivo mientras está cancelado pero todavía se desenrolla, hasta que ha terminado y ha cerrado lo que posee. El llamador es la tarea que ejecutó `send` o `call`, así que una solicitud entregada a otra tarea ya no se puede responder cuando termina la tarea que la envió. La única ventana que queda es un llamador que termina después de que `reply` dio `true`: eso es código del propio llamador, y el actor no lo ve. Un `Reply` no se puede construir a mano, así que prueba un handler mediante un actor vivo. Cada llamada tiene su propio canal de respuesta, así que una respuesta nunca llega a una llamada posterior. Un `timeout_ms` de 0 lo intenta una vez: `cast` envía solo cuando hay sitio, y `call(address, 0)` igual pone el mensaje en el buzón y, después, casi siempre da `actor: timeout`. Da a `call` un tiempo de espera mayor que 0. Un `timeout_ms` negativo de `cast`, `send` o `call` es `RUNTIME-INVALID-DURATION`, y `CHECK-INVALID-DURATION` cuando está escrito como número (o como una constante de uno).

Errores: `actor: timeout` (clase `channel.timeout`) cuando el buzón sigue lleno o la respuesta no llega a tiempo, `actor: gone` (clase `actor.gone`) cuando el actor termina sin responder después de entregarse el mensaje, y `address: gone` (clase `channel.gone`) cuando el buzón está cerrado o ya no es alcanzable. Una llamada a la dirección del propio actor desde su handler, o dos actores que se llaman entre sí, esperan hasta su tiempo de espera, ya que un actor atiende un mensaje de uno en uno; envía el trabajo a otra tarea.

El tipo de la respuesta viene del tipo esperado (el tipo de retorno de la función que devuelve la llamada, o una anotación), o si no, del bloque: en `Msg.Get(reply)`, el payload de la variante hace que `reply` sea un `Actor.Reply[Int]`, así que `puts(Actor.call(address, 1000) do |reply| Msg.Get(reply) end)` también funciona.

El ejemplo de abajo llama a `cast` y `call` desde `main` para mostrar la API; un actor real los envuelve en un módulo, como muestra la [guía de estilo](/style/#actors).

```agentica
import Actor from "std/actor"

enum Msg
  Add(Int)
  Get(Actor.Reply[Int])
end

def handle(count: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Add(n) -> Actor.continue(count + n)
    Msg.Get(reply) ->
      Actor.reply(reply, count)
      Actor.continue(count)
  end
end

def zero() -> Int = 0

def total(address: Address[Msg]) -> Result[Int] = Actor.call(address, 1000) do |reply| Msg.Get(reply) end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: &zero, handle: &handle))
  for n in 1..4
    _ = Actor.cast(actor.address, Msg.Add(n))
  end

  puts(total(actor.address))
  puts(Actor.stop(actor, 1000))
  puts(total(actor.address))
end
```

```output
ok(10)
ok()
error("address: gone", kind: "channel.gone")
```

## Actor.send y Actor.await {#actorsend-and-actorawait}

```signature
Actor.send(address: Address[M], make: Fn[Actor.Reply[R], M], timeout_ms: Int = 5000) -> Result[Actor.Request[R]]
Actor.await(request: Actor.Request[R], timeout_ms: Int) -> Result[R]
```

Las dos mitades de `call`, para solicitudes a varios actores a la vez: primero `send` a cada solicitud, y luego `await` a las respuestas en orden, así las esperas se solapan. `send` crea un `Actor.Reply[R]`, construye el mensaje alrededor de él con el bloque, espera como máximo `timeout_ms` a que haya sitio en el buzón y da un `Actor.Request[R]`; sus errores son los de `cast`. `await` espera como máximo `timeout_ms` la respuesta y mantiene las garantías de `call`: si el actor termina sin responder, `await` termina de inmediato con `actor: gone` (clase `actor.gone`); un await que se rinde cierra el canal de respuesta, así que un `reply` posterior da `false`, y una respuesta que llegó justo antes se devuelve. Una solicitud tiene una sola respuesta: un segundo `await` da `actor: timeout` de inmediato, un `await` posterior después de `actor: gone` da `actor: gone`, y el `await` de una solicitud a la que se renunció da `actor: given up` (clase `actor.given_up`), cosa que un timeout nunca hace. `call(address, timeout_ms) do ... end` es un `send` y un `await` dentro de un solo `timeout_ms`. `send` recibe `make` antes que `timeout_ms`, así que con la forma de bloque pasa el tiempo de espera por nombre: `Actor.send(address, timeout_ms: 100) do |reply| Msg.Get(reply) end`.

```agentica
import Actor from "std/actor"

enum Msg
  Work(Int, Actor.Reply[Int])
end

def handle(state: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Work(n, reply) ->
      Task.sleep(300)
      Actor.reply(reply, n * 10)
      Actor.continue(state)
  end
end

def main() -> Void
  behaviour: Actor.Behaviour[Int, Msg] = Actor.Behaviour(init: -> { 0 }, handle: &handle)
  shards = [Actor.start(behaviour), Actor.start(behaviour)]
  started = Time.monotonic_ms
  first = Actor.send(shards[0].address) do |reply| Msg.Work(1, reply) end
  second = Actor.send(shards[1].address) do |reply| Msg.Work(2, reply) end
  puts(Actor.await(first.unwrap!, 1000))
  puts(Actor.await(second.unwrap!, 1000))
  # Two calls one by one take at least 600 ms.
  puts(Time.monotonic_ms - started < 600)
  for shard in shards
    _ = Actor.stop(shard, 1000)
  end
end
```

```output
ok(10)
ok(20)
true
```

## Actor.poll {#actorpoll}

```signature
Actor.poll(request: Actor.Request[R], timeout_ms: Int) -> Result[Optional[R]]
```

Espera como máximo `timeout_ms` la respuesta de una solicitud y mantiene la solicitud abierta cuando se acaba el tiempo, para quien espera por tramos y hace otro trabajo o lee otro estado entre ellos (`await` se rinde en su plazo y cierra el canal de respuesta). `0` o menos no espera: toma una respuesta que ya está ahí. Da `ok(some(value))` con la respuesta, y entonces la solicitud termina: un `poll` o `await` posterior da `actor: timeout`, como después de un `await` que respondió. Da `ok(none)` cuando se acabó el tiempo: el `reply` del actor sigue dando `true` y un `poll`, `await` o `give_up` posterior sigue funcionando. Una solicitud la sondea la tarea que la envió, y esa tarea está viva mientras sondea, así que una respuesta que llega entre dos sondeos se guarda para el siguiente. Una solicitud pertenece a la única tarea que la envió y espera en ella: no se comparte entre tareas, porque `give_up` y `poll` leen dos canales uno tras otro. Si el actor termina sin responder, `poll` termina de inmediato con `actor: gone` (clase `actor.gone`), y las esperas posteriores también dan `actor: gone`. Una solicitud a la que se renunció da el error `actor: given up` (clase `actor.given_up`) de inmediato, así que no se confunde con un timeout.

```agentica
import Actor from "std/actor"

enum Msg
  Work(Int, Actor.Reply[Int])
end

def handle(state: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Work(n, reply) ->
      Task.sleep(100)
      Actor.reply(reply, n * 10)
      Actor.continue(state)
  end
end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: -> { 0 }, handle: &handle))
  sent = Actor.send(actor.address) do |reply| Msg.Work(4, reply) end
  request = sent.unwrap!
  tries = 0
  answer = Actor.poll(request, 0)
  # An actor that ended without answering closes the request with actor: gone, so the loop ends at once.
  while answer == ok(none) and tries < 50
    tries += 1
    answer = Actor.poll(request, 20)
  end

  puts(answer)
  puts(tries > 0)
  puts(Actor.poll(request, 0))
  other = Actor.send(actor.address) do |reply| Msg.Work(5, reply) end
  _ = Actor.give_up(other.unwrap!)
  puts(Actor.poll(other.unwrap!, 0))
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(some(40))
true
error("actor: timeout", kind: "channel.timeout")
error("actor: given up", kind: "actor.given_up")
ok()
```

## Actor.give_up {#actorgive_up}

```signature
Actor.give_up(request: Actor.Request[R]) -> Result[R]
```

Deja de esperar una solicitud y da lo que su actor respondió hasta ahora, para quien espera con su propio bucle, por ejemplo uno que también vigila una señal de vida, en lugar de con `await`. Primero cierra el canal de respuesta, así que el `reply` del actor da `false` a partir de entonces, y luego toma la respuesta que ya está ahí: una respuesta que llegó justo antes se devuelve, nunca se pierde. Si no hay ninguna da `actor: gone` (clase `actor.gone`) cuando el actor terminó sin responder, si no `actor: timeout` (clase `channel.timeout`); solo con `actor: timeout` se renuncia a la solicitud (así un `give_up`, `await` o `poll` posterior de ella da `actor: given up`, clase `actor.given_up`, mientras que después de `actor: gone` las esperas posteriores siguen dando `actor: gone`). Una solicitud cuya respuesta ya se tomó da `actor: timeout`. `await` se rinde del mismo modo cuando se acaba su tiempo: su propio error es el timeout, y la siguiente espera da `actor: given up`. Cerrar el canal de respuesta a mano sin esa última toma pierde una respuesta que llegó en el plazo.

```agentica
import Actor from "std/actor"

enum Msg
  Get(Actor.Reply[Int])
end

def handle(count: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Get(reply) ->
      Actor.reply(reply, count)
      Actor.continue(count)
  end
end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: -> { 7 }, handle: &handle))
  request = Actor.send(actor.address) do |reply| Msg.Get(reply) end
  Task.sleep(50)
  puts(Actor.give_up(request.unwrap!))
  puts(Actor.give_up(request.unwrap!))
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(7)
error("actor: timeout", kind: "channel.timeout")
ok()
```

## Actor.stop {#actorstop}

```signature
Actor.stop(actor: Actor.Ref[S, M], timeout_ms: Int) -> Result[Void]
```

Cierra el buzón y espera como máximo `timeout_ms` a que el actor termine: atiende los mensajes que ya están en su buzón (así una llamada que espera allí recibe su respuesta), ejecuta `terminate` y termina. Un `cast`, `call` o `send` después del cierre da `error("address: gone")`. Un actor que sigue en marcha pasado `timeout_ms` se cancela, y `stop` da `actor: timeout` (clase `task.timeout`). Un actor que falló da su error `task crashed: ...`, y detenerlo observa el fallo. Detener un actor que ya terminó da cómo terminó. `timeout_ms` debe ser mayor que 0; si no, `RUNTIME-INVALID-DURATION`, o `CHECK-INVALID-DURATION` cuando está escrito como número (o como una constante de uno).

Solo quien tiene el `Ref` puede detener el actor. Para detenerlo a través de una dirección, da al enum de mensajes una variante `Stop` cuyo handler dé `Actor.done(state)`.

## Nombres y direcciones {#names-and-addresses}

La forma estándar entrega al llamador un `Ref` (mira la [guía de estilo](/style/#actors)). Para llegar a un actor por nombre, por ejemplo uno global, un módulo guarda las direcciones de sus actores en una tabla `ATS` constante y envuelve los mensajes en sus propias funciones, así que el llamador nunca ve el enum. Quien busca el nombre en cada llamada llega al actor que tiene ese nombre en ese momento.

```agentica
import Actor from "std/actor"

module Counter
  def start(name: String, initial: Int) -> Result[Void]
    actor = Actor.start(Actor.Behaviour(init: -> { initial }, handle: &handle))
    return ok() if NAMES.put_new(name, actor.address)

    _ = Actor.stop(actor, 1000)
    error("counter: #{name} is taken")
  end

  def add(name: String, n: Int) -> Result[Void]
    address = try NAMES.get(name)
    Actor.cast(address, Msg.Add(n))
  end

  def get(name: String) -> Result[Int]
    address = try NAMES.get(name)
    Actor.call(address, 1000) do |reply| Msg.Get(reply) end
  end

  def stop(name: String) -> Result[Void]
    address = try NAMES.get(name)
    NAMES.delete(name)
    Actor.cast(address, Msg.Stop)
  end

  private

  NAMES: ATS[String, Address[Msg]] = ATS.new()

  enum Msg
    Add(Int)
    Get(Actor.Reply[Int])
    Stop
  end

  def handle(count: Int, msg: Msg) -> Actor.Step[Int]
    case msg
      Msg.Add(n) -> Actor.continue(count + n)
      Msg.Get(reply) ->
        Actor.reply(reply, count)
        Actor.continue(count)
      Msg.Stop -> Actor.done(count)
    end
  end
end

def main() -> Void
  _ = Counter.start("visits", 100)
  puts(Counter.start("visits", 0))
  _ = Counter.add("visits", 5)
  puts(Counter.get("visits"))
  puts(Counter.stop("visits"))
  puts(Counter.get("visits").ok?)
end
```

```output
error("counter: visits is taken")
ok(105)
ok()
false
```

## Actor.Timeout {#actortimeout}

```signature
Actor.Timeout(after_ms: Fn[S, Optional[Int]], handle: Fn[S, Actor.Step[S]], kind: Actor.TimeoutKind = Actor.TimeoutKind.Idle)
```

Un tiempo de espera de recepción despierta al actor cuando no llegó ningún mensaje a tiempo, sin ninguna tarea temporizadora. Después de `init` y después de cada mensaje (o tiempo de espera), el actor llama a `after_ms` con su estado: `some(ms)` espera como máximo ese tiempo al siguiente mensaje, y `none` espera sin límite. Si no llega ningún mensaje en ese tiempo, `handle` se ejecuta con el estado, en lugar de un mensaje, y da el siguiente paso igual que un handler de mensajes. Un mensaje vuelve a empezar la espera, como lo hace `receive ... after` en Erlang. Para un plazo que los mensajes no deben alargar, da al tiempo de espera `kind: Actor.TimeoutKind.Deadline` (abajo), o guarda el plazo en el estado y da lo que le queda: `some(deadline - Time.monotonic_ms)`. Una espera de 0 o menos toma solo un mensaje que ya está en el buzón, como `after 0` de Erlang: si no hay ninguno, `handle` se ejecuta de inmediato. Así, un plazo que pasó mientras se atendía un mensaje ejecuta el tiempo de espera a continuación. Un `after_ms` que siempre da 0 o menos mantiene ocupado al actor, igual que un bucle que nunca espera. Una detención o un fallo con una espera pendiente no deja nada, y un actor que un [supervisor](/library/concurrency/supervisor/) vuelve a iniciar espera desde su nuevo `init`.

```agentica
import Actor from "std/actor"

enum Msg
  Get(Actor.Reply[Int])
end

def handle(ticks: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Get(reply) ->
      Actor.reply(reply, ticks)
      Actor.continue(ticks)
  end
end

# Three ticks, 10 ms apart when no message comes, then no more.
def after_ms(ticks: Int) -> Optional[Int]
  return none if ticks == 3

  some(10)
end

def tick(ticks: Int) -> Actor.Step[Int] = Actor.continue(ticks + 1)

def main() -> Void
  timeout = Actor.Timeout(after_ms: &after_ms, handle: &tick)
  actor = Actor.start(Actor.Behaviour(init: -> { 0 }, handle: &handle, timeout: some(timeout)))
  Task.sleep(100)
  puts(Actor.call(actor.address, 1000) do |reply| Msg.Get(reply) end)
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(3)
ok()
```

El tipo es `Actor.TimeoutKind.Idle` (el predeterminado) o `Actor.TimeoutKind.Deadline`. `Idle` mide `after_ms` desde el último mensaje, así que un actor cuyo buzón nunca está vacío nunca ve su tiempo de espera: un latido, un lease o un reintento no se ejecutan mientras sigan llegando mensajes, aunque esos mensajes no hagan trabajo. Con `Deadline`, `after_ms` es un período: el plazo se fija a `after_ms` desde `init`, y de nuevo desde el final de cada ejecución de `handle`, y los mensajes no lo mueven. Cuando vence, `handle` se ejecuta antes del siguiente mensaje, aunque haya mensajes esperando, y se ejecuta una sola vez: el siguiente plazo sale de `after_ms` después de eso. Un período de 0 o menos cuenta como 1 ms (en `Idle`, 0 toma solo un mensaje que ya espera), así que los mensajes siguen teniendo su turno, y el mayor período es de unos 31 años. También se pregunta a `after_ms` después de cada mensaje: `none` borra el plazo pendiente, un período que termina antes del plazo pendiente lo adelanta (un latido negociado después del inicio surte efecto de inmediato), y uno más largo se aplica solo después de que el plazo pendiente haya pasado. Para alejar un plazo, como un lease que renueva un mensaje, haz que `after_ms` dé `none` y luego `some(ms)` (dos mensajes, o un mensaje y el tiempo de espera): el `none` borra el plazo pendiente y el siguiente `some` fija uno nuevo; o deja que el handler compruebe su estado e ignore un tic temprano. Un handler de mensajes que se ejecuta pasado el plazo retrasa el tiempo de espera, que se ejecuta justo después. `Actor.stop` cierra el buzón y el actor atiende los mensajes que quedan en él: un plazo vencido se ejecuta una vez antes de ellos, y ninguno se ejecuta cuando el buzón ya está vacío.

```agentica
import Actor from "std/actor"

enum Msg
  Busy(Int)
  Get(Actor.Reply[Int])
end

def handle(beats: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Busy(ms) ->
      Task.sleep(ms)
      Actor.continue(beats)
    Msg.Get(reply) ->
      Actor.reply(reply, beats)
      Actor.continue(beats)
  end
end

def every_20_ms(_beats: Int) -> Optional[Int] = some(20)

def beat(beats: Int) -> Actor.Step[Int] = Actor.continue(beats + 1)

def beats(address: Address[Msg]) -> Result[Int] = Actor.call(address, 5000) do |reply| Msg.Get(reply) end

def main() -> Void
  timeout = Actor.Timeout(after_ms: &every_20_ms, handle: &beat, kind: Actor.TimeoutKind.Deadline)
  actor = Actor.start(Actor.Behaviour(init: -> { 0 }, handle: &handle, timeout: some(timeout)))
  # 300 messages of 1 ms each keep the inbox busy for 300 ms or more.
  for _ in 1..300
    _ = Actor.cast(actor.address, Msg.Busy(1))
  end

  puts(beats(actor.address).unwrap! >= 3)
  puts(Actor.stop(actor, 1000))
end
```

```output
true
ok()
```

## Monitores y temporizadores {#monitors-and-timers}

No hay `select`: todo lo que un actor espera llega como una variante de su enum de mensajes. `Task.monitor(task, actor.inbox) do |down| Msg.Down(down) end` envía un aviso al buzón cuando la tarea termina; un aviso que encuentra el buzón lleno entra igual, por encima de su capacidad. Para despertar cuando no llegó ningún mensaje, da al comportamiento un [`Actor.Timeout`](#actortimeout); un temporizador que envía un mensaje propio es una tarea que duerme y luego lo envía a la dirección.

```agentica
import Actor from "std/actor"

enum Msg
  Down(TaskDown)
  Tick
  Seen(Actor.Reply[Int])
end

def handle(seen: Int, msg: Msg) -> Actor.Step[Int]
  case msg
    Msg.Down(_) -> Actor.continue(seen + 1)
    Msg.Tick -> Actor.continue(seen + 10)
    Msg.Seen(reply) ->
      Actor.reply(reply, seen)
      Actor.continue(seen)
  end
end

def zero() -> Int = 0

def tick(address: Address[Msg]) -> Result[Void]
  Task.sleep(10)
  Actor.cast(address, Msg.Tick)
end

# The notice and the tick come from tasks of their own: ask until both are in.
def seen(address: Address[Msg]) -> Result[Int]
  for _ in 1..100
    count: Int = try Actor.call(address, 1000) do |reply| Msg.Seen(reply) end
    return ok(count) if count == 11

    Task.sleep(10)
  end

  error("not seen")
end

def main() -> Void
  actor = Actor.start(Actor.Behaviour(init: &zero, handle: &handle))
  worker = Task.spawn do 42 end
  Task.monitor(worker, actor.inbox) do |down| Msg.Down(down) end
  timer = Task.spawn(&tick, actor.address)
  _ = Task.await(worker)
  _ = Task.await(timer)
  puts(seen(actor.address))
  puts(Actor.stop(actor, 1000))
end
```

```output
ok(11)
ok()
```
