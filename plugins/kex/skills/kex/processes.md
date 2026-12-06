# Processes in Kex

State that outlives a call belongs to a process. Declare a record for the
state and a `serving` block for the messages the process handles;
`Process.spawn` starts it and returns a handle on which each slot is called
like a function. Coming from Elixir or Erlang: this is a GenServer, and the
table further down maps one onto the other.

```kex
record Counter do
  count : Integer = 0
end

serving Counter do
  # `slot`: the sender waits for the answer, the slot's value.
  slot current -> Integer = @count

  # `new` starts as a copy of the state; what it holds when the slot ends
  # becomes the next state.
  slot add(by: Integer) -> Integer do
    new.count = @count + by
    new.count
  end

  # `async slot`: the sender does not wait, and nothing comes back.
  async slot reset do
    new = New { count: 0 }
  end
end

main do
  let counter = Process.spawn(Counter {})
  counter.add(2)
  let total = counter.add(3).or(0)
  IO.printLine("total ${total}")
  counter.reset
  IO.printLine(counter.current.or(-1))
end
```

## If you know GenServer

A `serving` block is a GenServer: on the BEAM it compiles to an OTP
`gen_server`, and Erlang or Elixir code can call it as one. What changes is
that the protocol is declared and checked. There are no message tuples to
keep in step with the callbacks, and no separate client functions to write:
each `slot` is both the callback and the function a sender uses.

| GenServer | Kex |
|-----------|-----|
| `use GenServer` in a module | `serving Counter do` on a record |
| the state | the record: `@count`, `this` |
| `GenServer.start(Counter, state)` | `Process.spawn(Counter {})` |
| `handle_call` plus its client function | `slot name(args) -> T` |
| `handle_cast` plus its client function | `async slot name(args)` |
| `GenServer.call(pid, {:add, 2})` | `counter.add(2)`, answering `T or! MessageError` |
| `GenServer.cast(pid, :reset)` | `counter.reset` |
| `{:reply, value, new_state}` | the slot's value, with `new` as the next state |
| `{:noreply, new_state}` in `handle_cast` | an `async slot` assigning `new` |
| `{:noreply, new_state}` in `handle_call`, then `GenServer.reply(from, value)` | `-> Reply<T>`: `Deferred`, then `sender.answer(value)` |
| `{:stop, :normal, value, state}` | `-> Reply<T>`: `Conclude(value)` |
| `{:stop, :normal, state}` in `handle_cast` | `async slot … -> Async`: `Done` |
| a call's timeout argument | `counter.add(2, within: 1000)` or `within: 1.second` |
| an exit on timeout or a dead server | `Error(MessageError.Timeout)`, `Error(MessageError.NoProcess)`, `Error(MessageError.ServerCrashed)` |

```kex
record Counter do
  count : Integer = 0
end

serving Counter do
  slot current -> Integer = @count

  slot add(by: Integer) -> Integer do
    new.count = @count + by
    new.count
  end

  async slot reset do
    new = New { count: 0 }
  end

  # `Conclude(value)` answers the sender, then the server stops.
  slot finish -> Reply<Integer> = Conclude(@count)
end

main do
  let counter = Process.spawn(Counter {})
  IO.printLine(counter.add(2, within: 1000).or(0))
  let patient = counter.within(30000)   # or counter.within(30.second)
  IO.printLine(patient.current.or(0))
  IO.printLine(counter.finish.or(-1))
  match counter.current do
    Ok(n)    => IO.printLine(n)
    Error(_) => IO.printLine("gone")
  end
end
```

## A slot that can refuse

A server that validates answers a result, and its sender sees one: the value,
or a `SlotError` saying the request was refused (`Refused(reason)`) or the
message got no answer (`Failed(MessageError)`). Keep the decision in a `make` function that answers the next state or the
reason, and let the slot act on it:

```kex
type BankError = Insufficient(Integer) | Frozen

record Account do
  balance : Integer = 0
  frozen? : Bool = false
end

# The pure step answers the next state, or why there is none.
make Account do
  let withdrawn(amount: Integer) -> This or! BankError do
    return Error(Frozen) if @frozen?
    return Error(Insufficient(@balance)) if amount > @balance

    Ok(New { balance: @balance - amount })
  end

  # Two answers at once are a tuple.
  let deposited(amount: Integer) -> (This, Integer) do
    let total = @balance + amount
    (New { balance: total }, total)
  end
end

serving Account do
  # A slot that can refuse answers a result. Every exit is checked against
  # it, and `new` is installed whichever one is taken.
  slot withdraw(amount: Integer) -> Integer or! BankError do
    match this.withdrawn(amount) do
      Ok(account) => do
        new = account
        Ok(account.balance)
      end
      Error(error) => Error(error)
    end
  end

  slot deposit(amount: Integer) -> Integer do
    let (account, total) = this.deposited(amount)
    new = account
    total
  end

  async slot freeze do
    new.frozen? = true
  end
end

# A parameter list too long for the line breaks one parameter per line.
foul transfer(
  from: Server<Account>,
  to: Server<Account>,
  amount: Integer
) -> String do
  # One level: the withdrawal answered, was refused, or got no answer.
  match from.withdraw(amount) do
    Ok(left)                                    => do
      to.deposit(amount)
      "moved ${amount}, ${left} left"
    end
    Error(SlotError.Refused(Insufficient(has))) => "only ${has} available"
    Error(SlotError.Refused(Frozen))            => "account frozen"
    Error(SlotError.Failed(_))                  => "account unreachable"
  end
end

main do
  let ada = Process.spawn(Account { balance: 100 })
  let bob = Process.spawn(Account {})
  IO.printLine(transfer(ada, bob, 30))
  IO.printLine(transfer(ada, bob, 500))
  ada.freeze
  IO.printLine(transfer(ada, bob, 1))
  IO.printLine(bob.deposit(0).or(-1))
end
```

## Answering later: `Reply<T>` and `sender`

A slot that cannot always answer at once declares `-> Reply<T>` and says on
every path which it does: `Answer(value)` now, `Deferred` for later, or
`Conclude(value)` to answer and then stop. In such a slot `sender` is the
sender waiting for the answer: an ordinary value it may keep in its state,
and answer with `sender.answer(value)` when it can. Answering is an effect, so
the slot that does it is `foul`; keeping the sender is not.

```kex
record Fork do
  taken?  : Bool           = false
  waiting : [Sender<Bool>] = []
end

serving Fork do
  slot pickUp -> Reply<Bool> do
    if @taken?
      new.waiting = @waiting.push(sender)
      return Deferred
    end
    new.taken? = true
    Answer(true)
  end

  foul async slot putDown do
    match @waiting do
      [] => new.taken? = false
      [waiter | rest] => do
        waiter.answer(true)
        new.waiting = rest
      end
    end
  end
end

main do
  let fork = Process.spawn(Fork {})
  IO.printLine(fork.pickUp.or(false))
  let second = Task.start { fork.pickUp }
  fork.putDown
  IO.printLine(second.await(1000))
end
```

The sender still sees `Bool or! MessageError`: whether a slot answers now or
later is the slot's business.

## Starting and stopping: `starting` and `stopping`

`starting` runs once in the new process, before any message, and may set the
initial state through `new`; `Process.spawn` returns once it has run.
`stopping` runs once when the server stops, and may take why it stopped, a
`StopCause`: `Concluded`, `Shutdown` or `Crashed(crash)`. Neither has a
result type, and both are `foul` when they act on the world.

```kex
record Ledger do
  entries : [String] = []
end

serving Ledger do
  foul starting do
    IO.printLine("ledger open")
    new.entries = ["opening balance"]
  end

  async slot add(entry: String) do
    new.entries = @entries.push(entry)
  end

  slot close -> Reply<Integer> = Conclude(@entries.length)

  foul stopping(cause: StopCause) do
    match cause do
      Concluded      => IO.printLine("ledger closed with ${@entries.length} entries")
      Shutdown       => IO.printLine("ledger shut down")
      Crashed(crash) => IO.printLine("ledger crashed: ${crash}")
    end
  end
end

main do
  let ledger = Process.spawn(Ledger {})
  ledger.add("coffee")
  IO.printLine(ledger.close.or(0))
end
```

`stopping` does not run when the process is killed or its node goes down: it
is for tidying up (closing, logging), never for saving data.

## Named servers: `Supervisor.register` and `Server.of`

A handle from `Process.spawn` names one process. A server a supervisor
restarts is found by its type instead: `Supervisor.register(X)` starts it from
`X`'s field defaults (every field needs one) and registers it, again after each
restart, and `Server.of(X)` is a handle that reaches whichever server holds the
name. `as: name` registers a second server of a type, `key: k` one of many.

```kex
record Tally do
  count : Integer = 0
end

serving Tally do
  slot add(n: Integer) -> Integer do
    new.count = @count + n
    new.count
  end
end

main do
  let started = Supervisor.start(restart: :only_crashed) do
    Supervisor.register(Tally)
    Supervisor.register(Tally, as: :spare)
  end
  IO.printLine(started.ok?)
  IO.printLine(Server.of(Tally).add(2))
  IO.printLine(Server.of(Tally).add(3))
  IO.printLine(Server.of(Tally, as: :spare).add(1))
  IO.printLine(Server.of(Tally, as: :none).add(1))
end
```

That prints `true`, `2`, `5`, `1` and `Error(NoProcess)`: nothing
is registered under `:none`. The registry is the node's own.

## Slots with several clauses, and `::>`

A slot with one body carries its types in the `slot` line, as a function does
in its `let`. A slot written as several pattern-matching clauses takes a
declaration above them, with `::>`: the slot counterpart of a `make`'s `:>`.
It implies the receiver and the slot's own names (`new`, `self`, `sender`).
Whether the clauses are `slot` or `async slot`, `let` or `foul`, is written on
the clauses, never on the declaration, and all of them agree.

- `name ::> Args -> T` declares a slot whose sender waits for a `T`.
- `name ::> Args` declares an `async slot`: no `->`, since nothing is
  answered.

```kex
type Command = Increment(Integer) | Current

type Signal = Reset | Bump

record Tally do
  count : Integer = 0
end

serving Tally do
  apply ::> Command -> Integer
  slot apply(Increment(by)) do
    new.count = @count + by
    new.count
  end
  slot apply(Current) = @count

  signal ::> Signal
  async slot signal(Reset) do
    new = New { count: 0 }
  end
  async slot signal(Bump) do
    new.count = @count + 1
  end
end

main do
  let tally = Process.spawn(Tally {})
  IO.printLine(tally.apply(Increment(5)).or(0))
  tally.signal(Bump)
  IO.printLine(tally.apply(Current).or(0))
  tally.signal(Reset)
  IO.printLine(tally.apply(Current).or(-1))
end
```

## `make` and `serving` on one record

A record can have both. The `make` holds the logic as plain functions, which
can be called and tested without a process; the `serving` block calls them.
A `let` in a `serving` block is such a function too: pure, run in the
caller's process, never a message.

```kex
record Account do
  owner   : String
  balance : Integer = 0
  history : [Integer] = []
end

# `make`: plain functions on an Account value.
make Account do
  # `new` is a copy of the receiver whose fields can be assigned, for a
  # change that touches several of them.
  let deposited(amount: Integer) -> This do
    new.balance = @balance + amount
    new.history = [amount | @history]
    new
  end

  let rich? -> Bool = @balance > 100
end

# `serving`: what a process holding an Account handles. The same names work:
# `@balance`, `this`, `New`, `new`, and the functions from the `make` above.
serving Account do
  let fee(amount: Integer) -> Integer = amount / 100

  slot balance -> Integer = @balance

  slot deposit(amount: Integer) -> Integer do
    new = this.deposited(amount - fee(amount))
    new.balance
  end

  async slot rename(owner: String) do
    new.owner = owner
  end

  # A slot and a function on the same record cannot share a name.
  slot wealthy? -> Bool = this.rich?
end

main do
  let local = Account { owner: "Ada" }.deposited(50)
  IO.printLine("${local.balance} ${local.history}")

  let account = Process.spawn(Account { owner: "Ada" })
  account.deposit(70)
  IO.printLine(account.deposit(70).or(0))
  account.rename("Grace")
  IO.printLine(account.wealthy?.or(false))
end
```

## Functions of the server, and private slots

A `make Server<X>` block holds functions of the running server: they run in
the caller's process, like any function, and send `X`'s slots as messages.
Slots in a `private` block of the `serving` are part of how the server works,
not of what it offers: only `X`'s own code sends them, its `serving` and
`make` blocks and the module that declares it. From anywhere else, sending
one is an error.

```kex
record Ticket do
  issued : Integer = 0
end

serving Ticket do
  private do
    slot take -> Integer do
      new.issued = @issued + 1
      new.issued
    end
  end
end

make Server<Ticket> do
  # Two tickets, taken by the caller, one message each.
  foul takeTwo -> [Integer] = [this.take.or(0), this.take.or(0)]
end

main do
  let counter = Process.spawn(Ticket {})
  IO.printLine(counter.takeTwo)        # [1, 2]
end
```

## Rules

- A `slot`'s sender waits: declare what it answers, `-> T`, and `-> Void`
  when it answers nothing but the sender should know the message was
  handled. An `async slot`'s sender does not wait, and it has no result type.
- The slot's value is its answer, on every exit: the last expression and
  every `return`, checked as any function's are.
- `new` is the next state. It starts as a copy of `this`; assign its fields
  (`new.count = ...`) or all of it (`new = New { ... }`), and whatever it
  holds when the slot ends is installed, on every exit. A slot that never
  assigns it leaves the state as it was.
- `@count` always reads the state the message arrived with, also after
  `new.count` has been assigned.
- A slot that may answer later or stop the server says so: `-> Reply<T>`
  with `Answer(value)`, `Deferred` or `Conclude(value)`, and `sender` to
  answer later. An `async slot` that may stop it declares `-> Async` and
  ends with `Doing` or `Done`. A slot without these never stops it.
- A slot that can refuse answers `T or! E`, and its sender gets one level,
  `T or! SlotError<E>`: match `Ok(value)`, `Error(SlotError.Refused(reason))`
  and `Error(SlotError.Failed(_))`.
- Match a failed message as `Error(_)` unless the reason matters.
- `self` is the server's own handle, `Server<This>`: the process, not the
  state. Read a field as `@count`, never `self.count`. Through `self` a slot
  may send its own `async slot`s, but never wait on its own `slot`s.
- A slot is a message: call it on the `Server`, never on a state value. Put
  logic the slots share in a `make` or a `let` in the `serving` block.
- A server sends itself a message later with `self.after(1.second).refill`,
  which returns a `Timer` (`cancel`), and hears of a process ending with
  `self.watch(target, ~gone(target))`, which returns a `Watch` (`stop`). Both
  deliver one of its own `async slot`s; `~slot(args)` is that message. In a
  spec, `with Process.Timers = Mock.Timers {} do` and `Mock.Timers {}.fireAll`
  fire timers without sleeping.
- A server a supervisor restarts is registered with `Supervisor.register(X)`
  (`as: name`, `key: k`) and found with `Server.of(X)`, a handle that
  survives restarts. `X` starts from its field defaults.
- `foul` marks a slot that acts on the world: answering a stored sender,
  writing, printing. Keeping a sender in the state is not an effect.
- A slot and a function in a `make` for the same record cannot share a name.
- A slot in a `private` block of the `serving` is sent only by the record's
  own code: its `serving` and `make` blocks, `make Server<X>`, and its module.
- Do not put a declaration above a slot that has one body. A slot with
  several clauses is declared once with `::>`, and its clauses agree.
- A message to a `slot` answers `T or! MessageError`, because the process
  may be gone or slow: finish it with `.or(default)`, `.try` or `match`. A
  sender waits five seconds unless told otherwise: `counter.add(2, within:
  1000)` for one message, `counter.within(30000)` for a handle that always
  waits longer. A timeout is Integer milliseconds or a Duration:
  `within: 1.second`, `counter.within(30.second)`.
- Calling a slot is an effect: only `main` and `foul` functions may do it.
- Prefer `serving` to hand-written `send` and `receive`. `kex -s Process`
  lists the lower-level functions.
