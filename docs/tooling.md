# Tooling

## REPL

Built-in interactive REPL, foul by default. `kex` with no file launches the
BEAM-backed REPL; `kex -i` launches the tree-walk one:

```
$ kex

Kex Interactive 0.3.0 (beam) — press Ctrl+C to exit (type /help ENTER for commands)

kex> 1 + 2
=> 3 : Int

kex> let name = "John"
=> "John" : String

kex> name.count
=> 4 : Int

kex> name.
# tab completion shows: .count .upperCase .lowerCase .split .trim .reverse ...
```

### Features

- **Type display** — shows the type of every result
- **Tab completion** — UFCS-powered (type `.` to see all available functions)
- **Multi-line** — detects `do` without `end`, continues on next line
- **History** — arrow keys, searchable
- **Module loading** — load project files into the session

### Commands

REPL commands use a `/` prefix (use `/help` for the full list):

```
kex> /help                # show all commands (also: /h)
kex> /clear               # clear the terminal screen
kex> /load myfile.kex     # load a module from file
kex> /unload MyModule     # unload a previously loaded module
kex> /reload              # reload all loaded modules
kex> /reset               # clear all bindings
kex> /with FS.File = fake # replace a capability for the rest of the session
kex> /with                # list the session's replaced capabilities
kex> /without FS.File     # stop replacing it
kex> /set <opt>           # enable a feature
kex> /unset <opt>         # disable a feature
kex> /complete prefix     # show completions for a prefix
kex> /exit                # exit (also: /quit, /q, Ctrl+C)
```

## File Extension

`.kex`

## CLI

```
kex <file.kex>              # type-check and run on the BEAM (default)
kex <file.kex> --no-check   # skip type checking and run directly
kex                         # start the interactive BEAM REPL (no file)
kex -c <file.kex>           # compile to BEAM via Core Erlang
kex -R <file.kex>           # run with the tree-walk interpreter
kex -i                      # start the interactive tree-walk REPL
kex -e <code>               # run <code> and exit
kex --init <file.kex>       # boot the REPL from a file
kex -U <Module>             # `using Module` first, for -e or the REPL
kex -C <file.kex>           # run semantic analysis only
kex --features <file.kex>   # what the program reaches that BEAM lacks (-R: the walker)
kex -E <file.kex>           # emit Core Erlang (.core) without invoking erlc
kex -s <file.kex>           # print the file's public signatures
kex -s                      # list every type and module of the standard library
kex -s List                 # everything a type or module offers
kex -s List.find            # one function in full, with its examples
kex --skill                 # the guide to writing Kex, for an AI agent
kex --skill errors          # one topic of it
kex --test-json <spec.kex>  # report describe/it as JSON records, with locations
kex --test-list <spec.kex>  # list the cases as JSON, running none of them
kex --test-only <name> ...  # run one case, or one describe (repeatable)
kex --sname a --cookie secret <file.kex>
                            # run as the distributed node a@<host>
kex --name a@host.example.com --cookie secret <file.kex>
                            # the same, with a fully-qualified host name
```

The two backends trade startup for speed. The tree-walk interpreter (`-R`,
`-i`) is running in tens of milliseconds; the BEAM first spends most of a fifth
of a second booting the VM and loading Erlang's compiler, then runs the
program several times faster. So `-R` usually finishes first for a script, a
one-liner or anything else short, and the BEAM for anything that computes for
more than a fraction of a second, as well as for long-running services and
distributed nodes. On a script that builds n log lines, parses each into a
record, filters them, groups them by path and prints a sorted report (an
Apple-silicon Mac, release build, OTP 29):

| n      | `-R`   | BEAM   |
|--------|--------|--------|
| 100    | 22 ms  | 144 ms |
| 1,000  | 47 ms  | 162 ms |
| 10,000 | 308 ms | 199 ms |

Past that the gap widens faster than the work grows: the interpreter's lists
are arrays, so `[x | rest]` copies `rest`, and a list built or taken apart a
cons at a time costs time quadratic in its length.

`-e`/`--eval` runs code and exits, as `ruby -e`, `python -c` and `elixir -e`
do: no banner, no prompt, and no `=> value` echo, only what the code prints.
Each `-e` is entered in order, as its own lines, so a block may span several
lines. The status is 1 when a line fails to check or raises, and the lines
after it do not run. It takes Kex code only: a `/` command (`/complete`,
`/help`, `/exit`, ...) belongs to the interactive REPL, and under `-e` it is an
error. It takes no file.

It runs on the tree-walk interpreter, the quick start (see above), when that
supports everything the code reaches, as `--features -R` would report: a
one-line `-e` then starts in about 20 ms, with no VM to boot and no Erlang
compiler to load. Code it does not support, such as a `BEAM.` call, runs on
BEAM as a file does. `-r` runs it on BEAM regardless, for a long computation
the interpreter would be slow at, and `-R` on the interpreter:

```
kex -e 'IO.printLine("Hello, world")'
kex -e 'let n = 6 * 7' -e 'IO.printLine(n)'
kex -e 'IO.printLine(BEAM.lists.reverse([1, 2, 3]))'   # needs BEAM: runs there
kex -re 'IO.printLine((1..10_000_000).sum)'           # BEAM, for the speed
```

`-U`/`--using <Module>` enters `using Module` before anything else, so the
module's names are there bare. It is repeatable, and works for `-e`, `--init`
and a plain REPL alike:

```
kex -U FS -e 'IO.printLine(File.read("notes.txt").or(""))'
kex -U Regex                # a REPL with Regex's names in scope
```

`--init <file>` boots a REPL session from a file: its lines are entered as if
typed, before the first prompt, so its bindings, definitions and spawned
processes are there when the session starts. Their values are not printed, as
a typed line's is: a boot file shows only what it prints itself, its `/with`
lines and its errors. A failing line ends the session with status 1 rather than
leaving it half booted. Add `-i` for the tree-walk REPL. `-e` after `--init`
runs its code in the booted session, then exits.

`/with` keeps a capability replaced for the rest of the session, as if every
later input were inside `with Capability = value do ... end`. The value is
evaluated once and checked against the capability when it is set. It boots
from `--init` like any other line, so an app console can hand every query its
connection. With `config/console.kex`:

```
using App.Console
let conn = App.Console.boot()
/with Harmat.Connection = conn
```

```
kex --init config/console.kex
```

`kex` gates on type checking by default. Use `--no-check` to skip the
type-checker (useful when iterating on code that type-checks correctly at
runtime but has incomplete annotations).

`--sname`, `--name` and `--cookie` start the BEAM VM as a named node, so it
can reach other nodes and they can reach it. See "Clustering" in
[concurrency.md](concurrency.md).

The three `--test-*` flags are for tools reading a spec run rather than people:
one JSON record per case, carrying the file and line of the `it` and of the
failure. `docs/testing.md` documents the record shape; the VS Code test
explorer is built on them.

`-s` given a name instead of a `.kex` file is the standard library's help. It
reads the stdlib sources this compiler loads, so it describes exactly the
library a program is checked against: signatures, the first sentence of each
doc comment in a listing, the whole comment for one function, the `using` a
name needs, and the functions a type gets from its traits. `kex -s find` looks a
bare name up on every type; quote a name that ends in `?`, or leave the `?`
off.

`--skill` prints a guide for a model writing Kex for the first time: what
differs from Ruby and Elixir, and the look-up / check / run loop built on `-s`
and `-C`. Its text is the Markdown under `plugins/kex/skills/kex/`, built into
the binary;
`SKILL.md` is the guide and every other file there is a topic, printed by
`kex --skill <topic>`. The output of `kex --skill` is a complete `SKILL.md`,
so it can be saved as an agent skill:

```
kex --skill > .claude/skills/kex/SKILL.md
```

Every ```` ```kex ```` block in those files is a whole program, and
`skill_test` checks and runs each one, so an example that stops compiling
fails the build rather than misleading a reader. `--help` points at `--skill`
in its first lines, which is where an agent that has just met `kex` looks.

The same plugin (`plugins/kex/`) also registers `kex --lsp` as the language
server for `.kex` files. Claude Code then shows the checker's diagnostics after
each edit, and its LSP tool answers hover, go-to-definition and
find-references from the checker's own resolution. It starts whichever `kex` is
first on `PATH`, so when working on the compiler itself, put the freshly built
one first.
