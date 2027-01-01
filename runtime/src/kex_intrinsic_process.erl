%% Kex.Intrinsic.Process — BEAM primitive backend for process/concurrency
%% intrinsics. Thin wrappers over Erlang BIFs with Kex's message format.
%% Receiver is the first argument.
-module(kex_intrinsic_process).
-behaviour(gen_server).
-export(['send'/2, 'sendFrom'/2, 'link'/1, 'unlink'/1, 'monitor'/1, 'alive?'/1, 'await'/2,
          'demonitor'/1,
          self/0, exit/2, register/2, 'whereIs'/1, run/2, run/3, stream/2,
          spawn/1, 'spawnServing'/3, 'spawnServing'/4, server_call/4, server_cast/3, reply/2, flatten_slot/1,
          'serverOf'/2, 'serverProcess'/1, 'handleProcess'/1,
          delivery/2, deliver/1, 'sendAfter'/2, 'cancelTimer'/1, 'mockTimer'/1, 'timerId'/1, watch/3, 'watchSender'/3, unwatch/1]).
-export([init/1, handle_call/3, handle_cast/2, handle_info/2, code_change/3, terminate/2]).
%% Not behind a `Process.*` stdlib function yet: Tey's plugin host reaches it
%% as `BEAM.kex_intrinsic_process.converse(...)`.
-export([converse/4]).

%% Execute a program and capture its output with the streams KEPT APART, the
%% same result the tree walker produces.
%%
%% The walker reads two ordinary pipes. A BEAM port has no equivalent: it
%% carries ONE stream, so stderr either folds into stdout or escapes to the
%% emulator's own stderr, uncaptured. The nearest thing the VM can address is
%% a named pipe — nothing is written to disk, the bytes travel through the
%% kernel exactly as with any other pipe, and only the NAME lives in the
%% filesystem so that both sides can find it.
%%
%% The program and its arguments reach the shell as $0 and "$@", passed as
%% separate argv entries rather than interpolated into the script, so no
%% argument can be re-read as shell syntax.
%%
%% Without `mkfifo` or `sh` (Windows) the old merged capture stands in: one
%% combined stream in `stdout` beats losing stderr.
run(Command, Args) ->
    run_with(Command, Args, infinity).

%% Time-budgeted run: the child is killed when `TimeoutMs` (a Duration or
%% Integer milliseconds) passes with it still running, and the call answers
%% a timeout Error rather than the child's output. The budget bounds the
%% whole call.
run(Command, Args, TimeoutMs) ->
    case normalize_timeout(TimeoutMs) of
        {ok, Timeout} -> run_with(Command, Args, Timeout);
        {error, Message} -> {'Error', Message}
    end.

normalize_timeout(N) when is_integer(N), N >= 0 -> {ok, N};
normalize_timeout(N) when is_integer(N) -> {ok, 0};
normalize_timeout({'Measure', Nanos, _, {'Unit', _, time, _}}) when is_integer(Nanos) ->
    {ok, kex_intrinsic_time:nanos_ms(Nanos)};
normalize_timeout(_) ->
    {error, <<"System.run timeout must be a Duration or Integer milliseconds">>}.

run_with(Command, Args, Timeout) ->
    case os:find_executable(unicode:characters_to_list(Command)) of
        false -> {'Error', <<"executable not found: ", (unicode:characters_to_binary(Command))/binary>>};
        Executable ->
            Arguments = [unicode:characters_to_list(A) || A <- Args],
            case {os:find_executable("sh"), os:find_executable("mkfifo")} of
                {false, _} -> run_merged(Executable, Arguments, Timeout);
                {_, false} -> run_merged(Executable, Arguments, Timeout);
                {Shell, Mkfifo} ->
                    case make_fifo(Mkfifo) of
                        error -> run_merged(Executable, Arguments, Timeout);
                        {ok, Fifo} ->
                            run_split(Shell, Executable, Arguments, Fifo, Timeout)
                    end
            end
    end.

run_split(Shell, Executable, Arguments, Fifo, Timeout) ->
    %% The reader blocks opening the fifo until a writer appears, and the
    %% shell's `2>fifo` blocks until a reader appears: they release each
    %% other. Reading happens in its own process so the port's stdout is
    %% still being drained meanwhile — otherwise a child that filled one
    %% pipe while we waited on the other would stall.
    Collector = erlang:self(),
    Reader = erlang:spawn(fun() -> Collector ! {kex_stderr, erlang:self(), read_fifo(Fifo)} end),
    Script = "exec \"$0\" \"$@\" 2>'" ++ Fifo ++ "'",
    Port = open_port({spawn_executable, Shell},
                     [binary, exit_status, use_stdio, hide,
                      {args, ["-c", Script, Executable | Arguments]}]),
    Guard = kex_child_guard:protect(Port),
    Result = case collect_port(Port, [], deadline(Timeout)) of
        {ok, {Status, Out}} ->
            kex_child_guard:release(Guard),
            Err = await_stderr(Reader, Fifo),
            file:delete(Fifo),
            {'Ok', {'RunResult', Status, Out, Err}};
        timeout ->
            kill_runaway(Port, Reader, Fifo, Guard),
            {'Error', timeout_message(Timeout)}
    end,
    Result.

%% The budget is spent with the child still running: stop it, reclaim the
%% port, and leave no stray process behind. TERM first so a server gets to
%% close up; KILL after a short grace for anything ignoring TERM. There is
%% no BIF for signalling an arbitrary OS process (see kex_child_guard), so
%% this goes through `kill` the same way.
%%
%% The signal goes to the whole PROCESS GROUP, not just the direct child:
%% `erl_child_setup` puts every spawned child in its own group, and a child
%% that already forked (a shell running `sleep`, say) leaves the grandchild
%% holding the port's stdout open — which holds back EOF, which holds back
%% the exit_status this waits for. Killing only the direct child would stall
%% here until the grandchild exits on its own.
kill_runaway(Port, Reader, Fifo, Guard) ->
    OsPid = case erlang:port_info(Port, os_pid) of
        {os_pid, P} when is_integer(P) -> P;
        _ -> undefined
    end,
    signal_group(OsPid, "-TERM"),
    case wait_port_exit(Port, 100) of
        exited -> ok;
        running ->
            signal_group(OsPid, "-KILL"),
            wait_port_exit(Port, 2000)
    end,
    close_port(Port),
    flush_port(Port),
    case Reader of
        undefined -> ok;
        _ -> erlang:exit(Reader, kill)
    end,
    flush_stderr(),
    case Fifo of
        undefined -> ok;
        _ -> file:delete(Fifo)
    end,
    kex_child_guard:release(Guard),
    ok.

%% Signal the child's process group: `-Pid` names the group led by `Pid`.
%% The `--` keeps a negative id from being read as an option.
signal_group(OsPid, Signal) when is_integer(OsPid), OsPid > 0 ->
    try os:cmd("kill " ++ Signal ++ " -- -" ++ erlang:integer_to_list(OsPid)) of
        _ -> ok
    catch
        _:_ -> ok
    end;
signal_group(_, _) -> ok.

wait_port_exit(Port, Ms) ->
    receive
        {Port, {exit_status, _}} -> exited
    after Ms -> running
    end.

%% A port whose child has exited may already have closed itself — closing
%% twice raises badarg — so only close what is still open.
close_port(Port) ->
    case erlang:port_info(Port) of
        undefined -> ok;
        _ ->
            try erlang:port_close(Port) of
                _ -> ok
            catch
                _:_ -> ok
            end
    end.

%% The port is closed: nothing new can arrive, so drain what is left without
%% waiting. Stale port and stderr messages must not leak into this process's
%% mailbox and confuse a later receive.
flush_port(Port) ->
    receive
        {Port, _} -> flush_port(Port)
    after 0 -> ok
    end.

flush_stderr() ->
    receive
        {kex_stderr, _, _} -> flush_stderr()
    after 0 -> ok
    end.

deadline(infinity) -> infinity;
deadline(Ms) -> erlang:monotonic_time(millisecond) + Ms.

timeout_message(Ms) ->
    list_to_binary(["timed out after ", integer_to_list(Ms), "ms"]).

%% System.stream — run a program on THIS process's stdin, stdout and stderr,
%% answering only the exit code.
%%
%% `run/2` above captures both streams and can only answer once the child has
%% exited, so anything long-running shows nothing and then dumps everything at
%% the end — `tey test` and a package's own commands looked stalled for their
%% whole run (kexhq/kex#187).
%%
%% The child inherits the VM's own descriptors (`nouse_stdio`: the port talks
%% over fds 3 and 4, which nothing here uses), as the tree walker's forked
%% child does. Its output is this process's output, with its own buffering
%% and colour decisions, and it reads the terminal itself: a child that asks
%% whether it is talking to one is told yes, so a REPL run by `tey console`
%% has its line editing, completion and history. Relayed through a pipe it
%% had none of them, and its input was echoed back a line at a time.
%%
%% The VM must not read the terminal meanwhile. On OTP 27 a -noshell VM's
%% `user_drv_reader` waits on stdin the whole time, nothing having asked it
%% for input, and now and then a line typed for the child reached it first
%% and was gone: measured, 1 run in 20 to 60. Suspended while the child
%% runs, it lost none in 100. A suspension ends with the process that made
%% it, so one left behind by a crash does not keep the VM deaf.
stream(Command, Args) ->
    case os:find_executable(unicode:characters_to_list(Command)) of
        false -> {'Error', <<"executable not found: ", (unicode:characters_to_binary(Command))/binary>>};
        Executable ->
            Arguments = [unicode:characters_to_list(A) || A <- Args],
            Reader = suspend_terminal_reader(),
            Port = open_port({spawn_executable, Executable},
                             [exit_status, nouse_stdio, hide, {args, Arguments}]),
            %% A port's child is in its own process group and nothing
            %% reaps it, so it outlives this VM with its socket still bound:
            %% `tey run` exited and left the server it started serving. See
            %% kex_child_guard.
            Guard = kex_child_guard:protect(Port),
            Status = receive {Port, {exit_status, Exited}} -> Exited end,
            resume_terminal_reader(Reader),
            kex_child_guard:release(Guard),
            {'Ok', Status}
    end.

%% The VM's terminal reader, suspended, or `none` when there is none to
%% suspend (no terminal driver, or it went away first).
suspend_terminal_reader() ->
    case whereis(user_drv_reader) of
        undefined -> none;
        Reader ->
            try erlang:suspend_process(Reader) of
                true -> Reader
            catch error:badarg -> none
            end
    end.

resume_terminal_reader(none) -> ok;
resume_terminal_reader(Reader) ->
    try erlang:resume_process(Reader), ok
    catch error:badarg -> ok
    end.

%% Runs a child and holds a conversation with it over its stdin and stdout,
%% a line at a time: `First` is written to the child, then every line the
%% child prints is handed to `Handler`, and whatever `Handler` answers — unless
%% it answers nothing — is written back. Ends with the child's exit status.
%%
%% `run/2` only hears a child once it has exited and `stream/2` only relays
%% it, so neither can answer a child that asks for something and waits. That
%% is what a supervisor brokering a child's requests needs.
%%
%% The child's stderr is left alone: it is the child's own channel to the
%% terminal, and stdout is spoken for.
converse(Command, Args, First, Handler) ->
    case os:find_executable(unicode:characters_to_list(Command)) of
        false -> {'Error', <<"executable not found: ", (unicode:characters_to_binary(Command))/binary>>};
        Executable ->
            Arguments = [unicode:characters_to_list(A) || A <- Args],
            Port = open_port({spawn_executable, Executable},
                             [binary, exit_status, use_stdio, hide,
                              {line, 65536}, {args, Arguments}]),
            Guard = kex_child_guard:protect(Port),
            say_to_port(Port, First),
            Status = converse_with(Port, Handler, <<>>),
            kex_child_guard:release(Guard),
            {'Ok', Status}
    end.

%% A line longer than the port's buffer arrives in `noeol` pieces before its
%% `eol`; a request carrying a file's contents easily is.
converse_with(Port, Handler, Partial) ->
    receive
        {Port, {data, {noeol, Chunk}}} ->
            converse_with(Port, Handler, <<Partial/binary, Chunk/binary>>);
        {Port, {data, {eol, Chunk}}} ->
            say_to_port(Port, Handler(<<Partial/binary, Chunk/binary>>)),
            converse_with(Port, Handler, <<>>);
        {Port, {exit_status, Status}} ->
            Status
    end.

say_to_port(_Port, <<>>) -> ok;
say_to_port(Port, Line) ->
    %% Raises once the child has exited; there is then nobody to tell.
    try erlang:port_command(Port, [Line, <<"\n">>]) of
        _ -> ok
    catch
        _:_ -> ok
    end.

run_merged(Executable, Arguments, Timeout) ->
    Port = open_port({spawn_executable, Executable},
                     [binary, exit_status, use_stdio, stderr_to_stdout,
                      hide, {args, Arguments}]),
    Guard = kex_child_guard:protect(Port),
    Result = case collect_port(Port, [], deadline(Timeout)) of
        {ok, {Status, Out}} ->
            kex_child_guard:release(Guard),
            {'Ok', {'RunResult', Status, Out, <<>>}};
        timeout ->
            kill_runaway(Port, undefined, undefined, Guard),
            {'Error', timeout_message(Timeout)}
    end,
    Result.

make_fifo(Mkfifo) ->
    Path = fifo_path(),
    Port = open_port({spawn_executable, Mkfifo},
                     [binary, exit_status, use_stdio, hide, {args, ["-m", "600", Path]}]),
    case collect_port(Port, []) of
        {ok, {0, _}} -> {ok, Path};
        _            -> error
    end.

%% Unique per call: two runs at once must not read each other's stderr. No
%% quote character can reach the script, because the name is built here. The
%% name is random and the fifo only its owner's (`mkfifo -m 600`): in a shared
%% temporary directory another user who could guess the name, or open a fifo
%% left readable, would read the child's stderr in place of this program, or
%% make mkfifo fail and the call fall back to merged output (kexhq/kex#1247).
fifo_path() ->
    Directory = case os:getenv("TMPDIR") of
                    false -> "/tmp";
                    ""    -> "/tmp";
                    Value -> Value
                end,
    Name = "kex_process_stderr_" ++
           binary_to_list(binary:encode_hex(crypto:strong_rand_bytes(16))),
    filename:join(Directory, Name).

read_fifo(Fifo) ->
    case file:open(Fifo, [read, binary, raw]) of
        {ok, Handle} ->
            Data = read_fifo(Handle, []),
            file:close(Handle),
            Data;
        _ ->
            <<>>
    end.

read_fifo(Handle, Chunks) ->
    case file:read(Handle, 65536) of
        {ok, Chunk} -> read_fifo(Handle, [Chunk | Chunks]);
        _           -> iolist_to_binary(lists:reverse(Chunks))
    end.

%% The command has already exited here, so its stderr is complete. A reader
%% still parked in open/2 never saw a writer — the shell died before the
%% redirect — so open the write end briefly to hand it EOF rather than wait
%% on a process that cannot finish.
await_stderr(Reader, Fifo) ->
    receive
        {kex_stderr, Reader, Data} -> Data
    after 100 ->
        _ = erlang:spawn(fun() ->
                      case file:open(Fifo, [write, binary, raw]) of
                          {ok, Handle} -> file:close(Handle);
                          _            -> ok
                      end
                  end),
        receive
            {kex_stderr, Reader, Data} -> Data
        after 5000 ->
            erlang:exit(Reader, kill),
            <<>>
        end
    end.

collect_port(Port, Chunks) ->
    collect_port(Port, Chunks, infinity).

%% Deadline-bounded collect: `infinity` waits for the child the way the
%% untimed run always has; an integer deadline answers `timeout` instead.
%% The deadline is absolute — each loop waits only for what is left of the
%% budget, so a child that keeps trickling output still runs out of time.
collect_port(Port, Chunks, infinity) ->
    receive
        {Port, {data, Data}} -> collect_port(Port, [Data | Chunks], infinity);
        {Port, {exit_status, Status}} ->
            {ok, {Status, iolist_to_binary(lists:reverse(Chunks))}}
    end;
collect_port(Port, Chunks, Deadline) ->
    Timeout = max(0, Deadline - erlang:monotonic_time(millisecond)),
    receive
        {Port, {data, Data}} ->
            collect_port(Port, [Data | Chunks], Deadline);
        {Port, {exit_status, Status}} ->
            {ok, {Status, iolist_to_binary(lists:reverse(Chunks))}}
    after Timeout ->
        timeout
    end.

%% Raw BEAM messaging, plus the conventional sender-bearing {Pid, Payload} form.
'send'(Pid, Msg) -> erlang:send(Pid, Msg).
'sendFrom'(Pid, Msg) -> erlang:send(Pid, {erlang:self(), Msg}).

%% pid.link() — bidirectional exit propagation.
'link'(Pid) -> erlang:link(Pid).

%% pid.unlink() — remove the link.
'unlink'(Pid) -> erlang:unlink(Pid).

%% pid.monitor() — start monitoring, returns a reference for demonitor.
'monitor'(Pid) -> erlang:monitor(process, Pid).

%% pid.alive?() — check if the process is currently alive.
'alive?'(Pid) -> erlang:is_process_alive(Pid).

%% task.await(timeout) — await a task's result. The timeout is a Duration or
%% Integer milliseconds;
%% defaults to 'infinity' in Core Erlang's receive-after construct. Returns
%% {'Just', Value} on the normal 'kex_result' message, or 'None' on timeout.
'await'(Task, Timeout) -> kex_task:await(Task, kex_intrinsic_time:timeout_ms(Timeout)).

%% ref.demonitor() — stop monitoring. The receiver is the reference returned
%% by pid.monitor(). Returns 'true'.
'demonitor'(Ref) -> erlang:demonitor(Ref).

%% Process.self() — current process identifier.
self() -> erlang:self().

%% pid.kill(reason) (Kex.Intrinsic.Process.exit) — send an exit signal.
exit(Pid, Reason) -> erlang:exit(Pid, Reason).

%% Process.register(pid, name) — register a process under an atom name.
register(Pid, Name) -> erlang:register(Name, Pid).

%% Process.whereIs(name) — look up a registered process by name.
'whereIs'(Name) ->
    case erlang:whereis(Name) of
        undefined -> 'None';
        Pid -> {'Just', Pid}
    end.

%% A typed Kex Server<X> is represented by the ordinary Server record tuple.
%% The process itself is a real OTP gen_server; slot-specific code arrives as
%% a closure so this generic callback module can serve every Kex state type.
spawn(State) ->
    'spawnServing'(State, undefined, []).

'spawnServing'(State, Module, Slots) ->
    'spawnServing'(State, Module, Slots, #{}).

%% Ctx: the spawner's capability bindings (`with ... do`), which the server
%% keeps for its slots and hooks, as a process started inside the block does.
%%
%% Started unlinked: a slot that crashes ends the server, and its sender gets
%% `Error(ServerCrashed)` from the call, as under the walker. Linked, the
%% crash also killed a sender that does not trap exits (any process but the
%% one `main` runs in) before the call could answer (kexhq/kex#1238), and
%% left an `EXIT` message in the mailbox of one that does. The other half of
%% the link stays: the server watches its spawner and ends with it
%% (spawner_down/2). A supervisor links the servers it starts itself
%% (kex_supervisor:start_child/1).
'spawnServing'(State, Module, Slots, Ctx) ->
    Spawner = {erlang:self(), erlang:get(kex_supervisor) =:= true},
    case gen_server:start(?MODULE, {State, Module, Slots, Ctx, Spawner}, []) of
        {ok, Pid} -> {'Server', Pid, 5000};
        {error, Reason} -> erlang:error(Reason)
    end.

server_call({'Server', Pid, DefaultTimeout}, Function, Args, Timeout) ->
    Effective = kex_intrinsic_time:timeout_ms(
                  case Timeout of default -> DefaultTimeout; _ -> Timeout end),
    Request = list_to_tuple([Function | Args]),
    try gen_server:call(Pid, Request, Effective) of
        Reply -> {'Ok', Reply}
    catch
        exit:{timeout, _} -> {'Error', 'MessageError.Timeout'};
        exit:{noproc, _} -> {'Error', 'MessageError.NoProcess'};
        exit:_ -> {'Error', 'MessageError.ServerCrashed'}
    end.

server_cast({'Server', Pid, _DefaultTimeout}, Function, Args) ->
    gen_server:cast(Pid, list_to_tuple([Function | Args])).

%% Server.of(X), `as: name` or `key: k`: a handle on the name
%% Supervisor.register gave (kex_intrinsic_supervisor:register/3), which
%% gen_server reaches through kex_registry at each call.
'serverOf'(Name, Variant) -> {'Server', {via, kex_registry, {Name, Variant}}, 5000}.

%% The process behind a standard-library handle that is one (a socket, a
%% listener, a running HTTP server: `Linkable`), which every such handle
%% carries second: {Tag, Pid, ...}.
'handleProcess'(Handle) when is_tuple(Handle), tuple_size(Handle) >= 2,
                             is_pid(element(2, Handle)) ->
    element(2, Handle).

%% The process behind a server handle, for what needs a pid (link, monitor,
%% watch). A registered name with no server behind it is a process that has
%% already ended: a monitor on it reports it gone at once.
'serverProcess'({'Server', Pid, _Timeout}) when is_pid(Pid) -> Pid;
'serverProcess'({'Server', {via, Registry, Name}, _Timeout}) ->
    case Registry:whereis_name(Name) of
        Pid when is_pid(Pid) -> Pid;
        undefined -> ended()
    end.

ended() ->
    {Pid, Ref} = spawn_monitor(fun() -> ok end),
    receive {'DOWN', Ref, process, Pid, _} -> Pid end.

%% A slot that can refuse (`T or! E`): its sender sees one level,
%% `T or! SlotError<E>`, the refusal or a failed message.
flatten_slot({'Ok', {'Ok', Value}}) -> {'Ok', Value};
flatten_slot({'Ok', {'Error', Refusal}}) -> {'Error', {'SlotError.Refused', Refusal}};
flatten_slot({'Error', Failure}) -> {'Error', {'SlotError.Failed', Failure}}.

%% sender.reply(value): answers a sender a slot kept, after it returned
%% Deferred.
reply({'Sender', Pid, Tag}, Value) -> gen_server:reply({Pid, Tag}, Value), ok.

%% A message on its way to a server, as a timer holds it. A Message is the
%% request an `async slot` takes (`~slot(args)`), so delivering it is a cast.
delivery({'Server', Pid, _Timeout}, Message) -> {'Delivery', Pid, Message}.

deliver({'Delivery', Pid, Message}) -> gen_server:cast(Pid, Message).

%% The real Process.Timers: the message arrives as a cast after Ms.
'sendAfter'(Ms, {'Delivery', Pid, Message}) ->
    {'Timer', erlang:send_after(Ms, Pid, {'$gen_cast', Message})}.

'cancelTimer'({'Timer', Ref}) when is_reference(Ref) -> erlang:cancel_timer(Ref), ok;
'cancelTimer'(_) -> ok.

%% Mock.Timers' timers: an id it keeps, never a real timer.
'mockTimer'(Id) -> {'Timer', Id}.
'timerId'({'Timer', Id}) -> Id.
%% self.watch(target, message): this process monitors the target, and its
%% DOWN becomes the message (handle_info below). A target already gone
%% answers DOWN at once.
watch({'Server', _Self, _Timeout}, Pid, Message) ->
    Ref = erlang:monitor(process, Pid),
    erlang:put({kex_watch, Ref}, Message),
    {'Watch', Ref}.

'watchSender'(Server, {'Sender', Pid, _Tag}, Message) -> watch(Server, Pid, Message).

unwatch({'Watch', Ref}) ->
    erlang:demonitor(Ref, [flush]),
    erlang:erase({kex_watch, Ref}),
    ok.

init({State, Module, Slots}) ->
    init({State, Module, Slots, #{}});
init({State, Module, Slots, Ctx}) ->
    init({State, Module, Slots, Ctx, undefined});
init({State, Module, Slots, Ctx, Spawner}) ->
    case Spawner of
        {Pid, IsSupervisor} ->
            erlang:put(kex_serving_spawner, erlang:monitor(process, Pid)),
            IsSupervisor andalso erlang:put(kex_serving_supervisor, Pid);
        undefined -> ok
    end,
    erlang:put(kex_serving_context, Ctx),
    erlang:put(kex_serving_module, Module),
    erlang:put(kex_serving_slots, Slots),
    erlang:put(kex_serving_version, module_version(Module)),
    erlang:put(kex_serving_fields, record_fields(State)),
    Hooks = hooks(Module, State),
    %% A supervisor's shutdown reaches `stopping` only if exits are trapped.
    case lists:keymember(stopping, 1, Hooks) of
        true -> erlang:process_flag(trap_exit, true);
        false -> ok
    end,
    %% `starting` runs here, before any message; the spawner waits for it.
    case lists:keymember(starting, 1, Hooks) of
        true -> {ok, run_hook(Module, starting, State, [])};
        false -> {ok, State}
    end.

%% `stopping`, with why the server stopped: it ended itself (Conclude, Done),
%% its supervisor shut it down, or a slot crashed. It sees the state the server
%% ended with: after a crash, the one the crashing message arrived with.
terminate(Reason, State) ->
    Module = erlang:get(kex_serving_module),
    case lists:keyfind(stopping, 1, hooks(Module, State)) of
        {stopping, 1} -> run_hook(Module, stopping, State, [stop_cause(Reason)]), ok;
        {stopping, 0} -> run_hook(Module, stopping, State, []), ok;
        false -> ok
    end.

stop_cause(normal) -> 'Concluded';
stop_cause(shutdown) -> 'Shutdown';
stop_cause({shutdown, _}) -> 'Shutdown';
stop_cause({Error, Stack}) when is_list(Stack) -> crashed(Error);
stop_cause(Reason) -> crashed(Reason).

crashed(Error) ->
    Message = unicode:characters_to_binary(io_lib:format("~0p", [Error])),
    {'Crashed', {'Crash', Message}}.

%% The hooks a serving block declares for this state's type.
hooks(undefined, _State) -> [];
hooks(Module, State) ->
    Type = state_type(State),
    proplists:get_value(Type, module_attribute(Module, kex_serving_hooks), []).

%% Runs a hook with the arguments it declares, and answers the state it leaves
%% in `new`. A foul hook takes the capability context last.
run_hook(Module, Hook, State, Args) ->
    Type = state_type(State),
    Mangled = binary_to_atom(<<(atom_to_binary(Hook))/binary, "/", (atom_to_binary(Type))/binary>>),
    Candidates = [{F, A} || F <- [Mangled, Hook], A <- [[State | Args], [State | Args] ++ [context()]]],
    code:ensure_loaded(Module),
    case [{F, A} || {F, A} <- Candidates, erlang:function_exported(Module, F, length(A))] of
        [{F, A} | _] ->
            case erlang:apply(Module, F, A) of
                {kex_hook, _, Next} -> Next;
                _ -> State
            end;
        [] -> State
    end.

%% ---- Hot code reload ----------------------------------------------------
%%
%% The server loop is OTP's; each request reaches the slot through
%% `erlang:apply(Module, ...)`, a remote call, so a reloaded module's slot
%% bodies take effect on the next request with no help. Two things do need
%% help, and both are settled here, once per request, against whichever
%% version of the module is loaded NOW:
%%
%%  - The state was built by the old code. If the reload changed its record's
%%    fields, the state is rebuilt in the new layout by field name: a kept
%%    field keeps its value, a new one takes its declared default. Then, if
%%    the serving block declares an `upgrade` function, it runs once on that
%%    rebuilt state — the `code_change/3` of a hand-written gen_server.
%%  - The slot list was captured when the server started. A slot the reload
%%    added is looked up in the module's `kex_serving_slots` attribute.

module_version(undefined) -> undefined;
module_version(Module) ->
    case code:ensure_loaded(Module) of
        {module, Module} -> erlang:get_module_info(Module, md5);
        _ -> undefined
    end.

current(State0) ->
    Module = erlang:get(kex_serving_module),
    Version = module_version(Module),
    case erlang:get(kex_serving_version) of
        Version -> State0;
        _ ->
            %% A new version may lay its records out differently: its own
            %% entries replace the old ones before the state is migrated.
            kex_io:register_module(Module),
            erlang:put(kex_serving_version, Version),
            erlang:put(kex_serving_slots,
                       lists:usort(erlang:get(kex_serving_slots) ++
                                   attribute_slots(Module, State0))),
            upgrade(Module, migrate(Module, State0))
    end.

%% The field names of a record value, from the registry (kex_io:lookup/2).
record_fields(State) when is_tuple(State), tuple_size(State) > 0 ->
    kex_io:lookup(kex_display_records, element(1, State));
record_fields(_) -> undefined.

migrate(Module, State) ->
    Old = erlang:get(kex_serving_fields),
    New = record_fields(State),
    erlang:put(kex_serving_fields, New),
    if
        Old =:= undefined; New =:= undefined; Old =:= New -> State;
        length(Old) =/= tuple_size(State) - 1 -> State;
        true ->
            Tag = element(1, State),
            Values = maps:from_list(lists:zip(Old, tl(tuple_to_list(State)))),
            list_to_tuple([Tag | [field_value(Module, Tag, F, Values) || F <- New]])
    end.

field_value(Module, Tag, Field, Values) ->
    case Values of
        #{Field := Value} -> Value;
        _ ->
            Default = case erlang:function_exported(Module, '__kex_record_default', 2) of
                          true -> Module:'__kex_record_default'(Tag, Field);
                          false -> kex_no_default
                      end,
            case Default of
                kex_no_default -> erlang:error({kex_upgrade_field_without_default, Tag, Field});
                _ -> Default
            end
    end.

module_attribute(Module, Name) ->
    try Module:module_info(attributes) of
        Attributes -> proplists:get_value(Name, Attributes, [])
    catch _:_ -> []
    end.

%% A record's tag is its identity (`Store.Counter` inside a module), the
%% name the compiler keys serving metadata by.
state_type(State) when is_tuple(State), tuple_size(State) > 0,
                       is_atom(element(1, State)) ->
    element(1, State);
state_type(_) -> undefined.

attribute_slots(undefined, _State) -> [];
attribute_slots(Module, State) ->
    Type = state_type(State),
    proplists:get_value(Type, module_attribute(Module, kex_serving_slots), []).

upgrade(undefined, State) -> State;
upgrade(Module, State) ->
    Type = state_type(State),
    case lists:member(Type, module_attribute(Module, kex_serving_upgrade)) of
        false -> State;
        true ->
            Mangled = binary_to_atom(<<"upgrade/", (atom_to_binary(Type))/binary>>),
            Candidates = [{Mangled, [State]}, {Mangled, [State, #{}]},
                          {upgrade, [State]}, {upgrade, [State, #{}]}],
            case [{F, A} || {F, A} <- Candidates,
                            erlang:function_exported(Module, F, length(A))] of
                [{F, A} | _] -> erlang:apply(Module, F, A);
                [] -> State
            end
    end.

%% OTP release handling (`sys:change_code/4`) takes the same path as the
%% per-request check above.
code_change(_OldVsn, State, _Extra) -> {ok, current(State)}.

handle_call(Request, {Pid, Tag}, State0) ->
    State = current(State0),
    erlang:put(kex_serving_sender, {'Sender', Pid, Tag}),
    Result = invoke_slot(Request, State),
    erlang:erase(kex_serving_sender),
    case slot_result(Result, State, kex_slot) of
        {kex_slot, Answer, Next} -> {reply, Answer, Next};
        {kex_reply, {'Answer', Answer}, Next} -> {reply, Answer, Next};
        {kex_reply, 'Deferred', Next} -> {noreply, Next};
        {kex_reply, {'Conclude', Answer}, Next} -> {stop, normal, Answer, Next};
        {_, Other, _} -> erlang:error({invalid_slot_result, Other})
    end.

handle_cast(Request, State0) ->
    State = current(State0),
    case slot_result(invoke_slot(Request, State), State, kex_async) of
        {kex_async, _, Next} -> {noreply, Next};
        {kex_async_stop, 'Doing', Next} -> {noreply, Next};
        {kex_async_stop, 'Done', Next} -> {stop, normal, Next};
        {_, Other, _} -> erlang:error({invalid_slot_result, Other})
    end.

%% A slot leaves with {Kind, Value, New}, New being the `new` it held when it
%% ended (src/ir/lowering_function.cxx). A slot left by a failing `.try`
%% returns that Error instead, and keeps the state it started with.
slot_result({Kind, _, _} = Result, _State, _Default)
  when Kind =:= kex_slot; Kind =:= kex_reply; Kind =:= kex_async; Kind =:= kex_async_stop ->
    Result;
slot_result(Other, State, Default) -> {Default, Other, State}.

%% The spawner ended: see spawnServing/4.
handle_info({'DOWN', Ref, process, _Pid, Reason} = Down, State) when is_reference(Ref) ->
    case erlang:get(kex_serving_spawner) of
        Ref -> spawner_down(Reason, State);
        _ -> watched_down(Down, State)
    end;
%% Task.start monitors its worker and reports completion to the process that
%% started it. A slot that answers later through a Task does not await it: the
%% answer goes through sender.reply, so its bookkeeping is consumed here.
handle_info({kex_task_done, _Ref, _Result}, State) -> {noreply, State};
%% The supervisor that started it shuts it down. A server that traps exits
%% (it has `stopping`) gets that as a message, and ends with it.
handle_info({'EXIT', From, Reason}, State) ->
    case erlang:get(kex_serving_supervisor) of
        From -> {stop, Reason, State};
        _ -> {noreply, State}
    end;
%% Anything else is ignored: timers and watches arrive as their messages.
handle_info(_Message, State) -> {noreply, State}.

%% A watched process ended: the server receives the message it was given.
watched_down({'DOWN', Ref, process, _Pid, _Reason}, State) ->
    case erlang:erase({kex_watch, Ref}) of
        undefined -> {noreply, State};
        Message -> handle_cast(Message, State)
    end.

%% What the link to the spawner did, as gen_server treats the end of its
%% parent. A server trapping exits (it has `stopping`) stops however its
%% spawner ended, and runs `stopping`: a resolver a task opened ends with the
%% task (spec/net_dns_owner_beam.kex). Any other server outlives an ordinary
%% end and goes down with a crash, with the same reason, without `stopping`.
spawner_down(Reason, State) ->
    case erlang:process_info(erlang:self(), trap_exit) of
        {trap_exit, true} -> {stop, Reason, State};
        _ when Reason =:= normal -> {noreply, State};
        _ -> erlang:exit(erlang:self(), Reason), {noreply, State}
    end.

invoke_slot(Request, State) when is_tuple(Request), tuple_size(Request) >= 1 ->
    [Function | Args] = tuple_to_list(Request),
    Module = erlang:get(kex_serving_module),
    Slots = erlang:get(kex_serving_slots),
    PlainArgs = [State | Args],
    case lists:member(Function, Slots) of
        false -> erlang:error({unknown_serving_slot, Function});
        true ->
            % `function_exported/3` answers about the CURRENTLY LOADED code
            % only — unlike an ordinary call, it never triggers the autoloader
            % — so it reports `false` for a module nobody has called into yet,
            % indistinguishable from that arity genuinely not existing. A
            % `serving` block's own module is exactly a module nothing else in
            % the program necessarily calls: `Process.spawn` never references
            % it by name, only `kex_intrinsic_process` does, right here. That
            % false negative sent the very first call into every such process
            % down the "no capability context" branch instead, applying the
            % ARITY+1 form — which some OTHER module's same-named, actually
            % arity+1 function (a capability-threaded `foul` function elsewhere in
            % the build, sharing this bare name) answered instead, with a
            % receiver check that never matches this slot's own type
            % (kexhq/kex#377). `ensure_loaded/1` is a no-op once the module is
            % loaded, which every call after the first already leaves it.
            code:ensure_loaded(Module),
            case erlang:function_exported(Module, Function, length(PlainArgs)) of
                true -> erlang:apply(Module, Function, PlainArgs);
                false -> erlang:apply(Module, Function, PlainArgs ++ [context()])
            end
    end;
invoke_slot(Function, State) when is_atom(Function) ->
    invoke_slot({Function}, State);
invoke_slot(Request, _State) -> erlang:error({unknown_serving_request, Request}).

%% The capability bindings the server was started with.
context() ->
    case erlang:get(kex_serving_context) of
        undefined -> #{};
        Ctx -> Ctx
    end.
