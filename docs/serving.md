# Typed Servers with `serving`

`serving` describes a process: the state it holds and how it handles each
message. `Process.spawn(state)` starts a process holding that state and
returns a `Server<State>` handle.

```kex
record ShoppingList do
  items : [String] = []
end

serving ShoppingList do
  slot items -> [String] = @items

  slot add(item: String) -> Integer do
    new.items = [item | @items]
    new.items.count
  end

  async slot clear do
    new.items = []
  end
end
```

A `slot`'s sender waits for the answer, the slot's value; an `async slot`'s
sender does not wait, and nothing comes back. Calling a slot on a
`Server<ShoppingList>` checks its name and arguments at compile time:

```kex
let groceries = Process.spawn(ShoppingList {})
groceries.add("coffee")              # Integer or! MessageError
groceries.clear                      # sent; returns at once
```

Sending is foul, whether the sender waits or not. Mailbox ordering guarantees
that a message a process waits on sees the effect of an `async slot` message
the same process sent before it.

## What a slot is

| Declared | The sender | The slot ends with |
|---|---|---|
| `slot f -> T` | waits; gets `T or! MessageError` | its answer, a `T` |
| `slot f -> T or! E` | waits; gets `T or! SlotError<E>`, one level | its answer, `Ok(v)` or `Error(e)` |
| `slot f -> Void` | waits until the message is handled | anything |
| `slot f -> Reply<T>` | waits; gets `T or! MessageError` | `Answer(value)`, `Deferred` or `Conclude(value)` |
| `async slot f` | does not wait | anything; nothing comes back |
| `async slot f -> Async` | does not wait | `Doing`, or `Done` to stop the server |

A slot whose sender waits always declares `->`; an `async slot` declares none,
or `-> Async`. The slot's value is checked on every exit, the last expression
and every `return`, by the rules every function's result follows.

## The next state: `new`

In every slot `new` is defined, like `this`: it starts as a copy of `this`, and
whatever it holds when the slot ends, on whichever exit, becomes the server's
next state. A slot that never assigns it leaves the state unchanged. `@field`
always reads the state the message arrived with.

```kex
slot add(item: String) -> Integer do
  new.items = [item | @items]       # one field
  new.items.count
end

async slot restart do
  new = New { items: [] }           # the whole state
end
```

A slot left by a failing `.try` answers its `Error` and keeps the state the
message arrived with.

## Implicit names

| Name | Where | What |
|---|---|---|
| `this`, `@field` | every slot | the state the message arrived with |
| `new` | every slot and hook | the next state |
| `self` | every slot and hook | the server's own handle, `Server<This>` |
| `sender` | a `-> Reply<T>` slot | the waiting sender, a `Sender<T>` |

`self` is the process, not the state: `self.items` is an error that points to
`@items`. A slot may send its own `async slot`s through `self`; waiting on one
of its own `slot`s would wait on itself, and the checker refuses it.

## Answering later and stopping

A `-> Reply<T>` slot says on every path whether it answers now
(`Answer(value)`), later (`Deferred`), or answers and stops the server
(`Conclude(value)`). `sender` is an ordinary value: it can be kept in the
state, handed to a `Task` or sent to another process, and answered with
`sender.answer(value)`, which is `foul`.

```kex
slot pop -> Reply<Job> do
  match @jobs do
    [job | rest] => do
      new.jobs = rest
      Answer(job)
    end
    [] => do
      new.waiting = @waiting.push(sender)
      Deferred
    end
  end
end

foul async slot push(job: Job) do
  match @waiting do
    [waiter | rest] => do
      waiter.answer(job)
      new.waiting = rest
    end
    [] => new.jobs = @jobs.push(job)
  end
end
```

An `async slot` that may stop the server declares `-> Async` and ends with
`Done`; `Doing` keeps it running. A slot whose result is neither `Reply<T>`
nor `Async` never stops the server.

## Starting and stopping

`starting` runs once in the new process, before the first message, and
`Process.spawn` returns once it has: a failure in it shows at the spawn. It
sees `this` (the state given to `spawn`), `new` and `self`, and may set the
initial state through `new`. Slow work belongs in a message to itself, so the
spawner is not held up.

`stopping` runs once when the server stops: after `Conclude(value)` or
`Done`, when its supervisor shuts it down, or when a slot crashes. It may take
why, a `StopCause`:

```kex
foul stopping(cause: StopCause) do
  match cause do
    Concluded      => IO.printLine("stopped at ${@count}")
    Shutdown       => IO.printLine("shut down")
    Crashed(crash) => IO.printLine("crashed: ${crash}")
  end
end
```

After an orderly stop it sees the final state; after a crash, the state the
crashing message arrived with. It does not run when the process is killed or
its node goes down, so it is for tidying up, never for saving data. A
supervisor's shutdown reaches it because a server with a `stopping` hook traps
exits. Neither hook has a result type, and neither can be called from outside.

## Timers and watches

Both deliver an ordinary message to one of the server's own `async slot`s.

**Timers.** `self.after(d)` is a view of the server that sends its `async slot`
messages after `d`, a `Duration` or Integer milliseconds. Sending one returns
a `Timer`, and `timer.cancel` stops it before it fires. There are no repeating
timers: a slot that should run again schedules itself.

```kex
foul async slot refill do
  new.remaining = @limit
  self.after(1.second).refill        # this server receives `refill` in 1 s
end
```

Timers go through the `Process.Timers` capability, so a test replaces it and
fires them itself instead of sleeping (`Mock` is for spec files):

```kex
with Process.Timers = Mock.Timers {} do
  let limiter = Process.spawn(RateLimiter { limit: 2, remaining: 0 })
  limiter.start
  Mock.Timers {}.fireAll             # delivers the pending refill now
end
```

**Watches.** `self.watch(target, message)` watches a `Process`, `Server` or
`Sender`: when it ends, this server receives `message`. A target that has
already ended sends it at once, so there is no race between checking and
watching. It returns a `Watch`, and `watch.stop` removes it.

The message is `~slot(args)`: one of the server's own `async slot`s with its
arguments, a `SlotMessage<This>`. It is data, not a function, so the server can
keep it, and it survives a code reload.

```kex
[] => do
  let watch = self.watch(sender, ~senderGone(sender))
  new.waiting = @waiting.push(Waiter { sender: sender, watch: watch })
  Deferred
end

async slot senderGone(gone: Sender<Job>) do
  new.waiting = @waiting.reject { |waiter| waiter.sender == gone }
end
```

Setting or cancelling a timer and setting or removing a watch are effects:
the slot doing it is `foul`. Every other message reaching the server is
ignored.

## Named servers

A handle `Process.spawn` returns names one process: when that process ends,
the handle reaches nothing. A server a supervisor restarts needs a name that
outlives it, and the type is the name:

```kex
Supervisor.start(restart: :only_crashed) do
  Supervisor.register(RateLimiter)            # named by its type
end

let limiter = Server.of(RateLimiter)           # Server<RateLimiter>
limiter.allowed?                               # Bool or! MessageError
```

`Supervisor.register(X)` is a child spec. Each time the supervisor starts the
child, the first time and after every crash, it builds `X` from its field
defaults, starts its server and registers it, so every field of `X` needs a
default (the `starting` hook does the rest of the setting up). `Server.of(X)`
is a handle on the name, not on one process: after a restart it reaches the
new server, and while none is registered its slots answer
`MessageError.NoProcess`.

Next to the one named by its type, `as: name` registers another server of the
same type, and `key: k` one of many:

```kex
Supervisor.register(Queue, as: :urgent)        # Server.of(Queue, as: :urgent)
Supervisor.register(Room, key: "north")        # Server.of(Room, key: "north")
```

The names live in the node's own registry: a server on another node is not
found by them.

## Declarations

A slot with one body carries its types in its `slot` line. A slot written as
several clauses takes one declaration above them, with `::>`: an implicit
`This` receiver plus the slot's implicit names. Whether the clauses are `slot`
or `async slot`, `let` or `foul`, is written on the clauses, and they agree.

```kex
apply ::> Command -> Integer
slot apply(Increment(by)) = @count + by
slot apply(Current) = @count

signal ::> Signal                  # an async slot's declaration has no `->`
async slot signal(Reset) do
  new = New { count: 0 }
end
async slot signal(Bump) do
  new.count = @count + 1
end
```

A `let` in a `serving` block is a pure function of `this`, as in a `make`: it
runs in the caller's process and is never sent to the server. A slot is never
called on a state value, only on the `Server`.

## Functions of the server, and private slots

A `make Server<X>` block declares functions of the running server. They run in
the caller's process like any function, and send `X`'s slots as messages; only
a slot's name is a message, so a function there may be named anything a slot
is not.

A slot declared in a `private` block of the `serving` belongs to how the server
works rather than to what it offers. Only `X`'s own code sends it: its
`serving` block, its `make` blocks (`make Server<X>` included), and, for a
record declared in a module, that module. Sending it from anywhere else is an
error (`KEXET-0557`). It is still a slot of the server: a supervisor starts
`X` with it, and an OTP process may send it.

```kex
serving Ticket do
  private do
    slot take -> Integer do
      new.issued = @issued + 1
      new.issued
    end
  end
end

make Server<Ticket> do
  foul takeTwo -> [Integer] = [this.take.or(0), this.take.or(0)]
end
```

`Net.HTTP.Client` is built this way: its pool lends connections through
private slots, and `get`, `post` and the rest are functions of
`Server<Client>`, run by each request's sender.

## Timeouts

A message a sender waits on uses the first applicable timeout:

1. a per-call `within:` argument;
2. the immutable handle returned by `server.within(milliseconds)`;
3. 5000 milliseconds.

```kex
groceries.add("coffee", within: 10_000)
let patient = groceries.within(30_000)
patient.items
```

Timeouts return `Error(MessageError.Timeout)`, a server that is gone
`Error(MessageError.NoProcess)`, and one that crashed while handling the
message `Error(MessageError.ServerCrashed)`: the cases of `MessageError`,
always written with their type. An `async slot` takes no `within:`.

A slot that can refuse, one answering `T or! E`, gives its sender one level
instead of two: `T or! SlotError<E>`, where `SlotError.Refused(e)` is the slot's
own error and `SlotError.Failed(m)` a message that got no answer, `m` being
the `MessageError`.

## Hot code reload

A server keeps running across a reload of the module that implements it:

- **Changed slots.** A slot's new body takes effect on the next message,
  because every message is dispatched to the currently loaded module.
- **New slots.** A slot the new version adds can be called on a server that
  was started before the slot existed.
- **Changed state record.** If the state record's fields changed, the live
  state is rebuilt in the new layout by field name before the next message.
  A kept field keeps its value, and a new field takes its declared default.
  A new field without a default cannot be filled in, so that message fails.
- **The `upgrade` hook.** If the serving block declares an `upgrade` function,
  it runs once on the rebuilt state, for anything a default cannot express.
  This is the `code_change/3` of a hand-written gen_server, and OTP's
  `sys:change_code` takes the same path.

```kex
record Counter do
  n : Integer
  step : Integer = 1     # new in this version: existing servers get 1
end

serving Counter do
  slot bump -> Integer do
    new.n = @n + @step
    new.n
  end

  # Runs once, on each live server, after this version is loaded.
  let upgrade -> Counter = Counter { n: @n, step: @n > 100 then 10 else 1 }
end
```

## Erlang and Elixir interoperability

On BEAM, a Kex server is an OTP `gen_server`, and a message is an ordinary
tuple of the slot's name and arguments. A foreign process sends
`{add, <<"coffee">>}` with `gen_server:call/2` to a `slot`, and the atom
`clear` with `gen_server:cast/2` to an `async slot`; a slot without arguments
is its bare name. The answer to a call is the slot's answer as is: `T` for a
`-> T` slot, and the `T` inside `Answer` or `Conclude` for a `-> Reply<T>` one.
Only slots are exposed; `let` helpers are not message handlers.

| Kex | OTP |
|---|---|
| `slot` → its value | `handle_call` → `{reply, Value, New}` |
| `Deferred`, `sender.answer(v)` | `{noreply, New}`, `gen_server:reply(From, V)` |
| `Conclude(v)` | `{stop, normal, V, New}` |
| `async slot` | `handle_cast` → `{noreply, New}` |
| `Done` | `{stop, normal, New}` |
| `starting` | `init/1` |
| `stopping(cause)` | `terminate/2`, with `trap_exit` set when the hook exists |
| `self.after(d).slot` | `erlang:send_after`, delivered as a cast |
| `self.watch(t, ~slot)` | `erlang:monitor`; its `DOWN` delivered as a cast |
| `Supervisor.register(X)` | a child spec starting `X` from its defaults |
| `Server.of(X)`, `as:`, `key:` | `{via, kex_registry, {X, Variant}}`, a node-local registry |

The design and its decisions are in kexhq/kex#1023.
