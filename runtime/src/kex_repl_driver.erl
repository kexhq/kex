-module(kex_repl_driver).
-export([loop/0]).

%% Drives a persistent BEAM VM for the interactive `kex -R` REPL. The C++
%% side (src/main.cxx's beam-repl mode) keeps ONE `erl -noshell -eval
%% 'kex_repl_driver:loop()'` process alive for the whole session and talks
%% to it over stdin/stdout with a nonce-delimited protocol:
%%
%%   C++ -> driver:  "compile <nonce> <CoreFile>\n"
%%   C++ -> driver:  "load <nonce> <Module> <BeamFile>\n"
%%   C++ -> driver:  "eval <nonce> <Module>\n"
%%   C++ -> driver:  "quit\n"
%%
%%   driver -> C++:  "KEX_REPL_DONE <nonce> ok\n" | "... error\n"
%%
%% A failed `eval` writes "KEX_REPL_ERROR <nonce>\n" before its error, so the
%% C++ side can tell what the program printed from why it stopped.
%%
%% Program IO (IO.printLine / IO.inspect via kex_io) goes to the SAME stdout
%% BEFORE the sentinel; C++ reads until it sees the matching sentinel line and
%% treats everything above it as the command's output. The nonce (chosen fresh
%% per command by C++) makes the delimiter unforgeable by program output.
%%
%% Why this exists instead of shelling out to a fresh `erl` per line: a
%% persistent VM is what makes `p = spawn { ... }` on one line reachable from
%% `p.send(m)` on the next — the spawned process, any registered name, and any
%% ETS table survive across REPL inputs. Hot-loading the recompiled session
%% module via code:load_binary is BEAM's native code-upgrade path, not a re-run
%% from a cold VM each line.

loop() ->
    %% Pin UTF-8 on this node's I/O rather than inheriting it from the locale:
    %% under a non-UTF-8 LANG (a Linux CI runner, a bare container) `erl` writes
    %% `\x{2717}` for `✗` and mangles every non-ASCII byte, so the same session
    %% printed different text on different machines. The CLI runners in
    %% src/main.cxx do the same for one-shot programs.
    io:setopts(standard_io, [{encoding, unicode}]),
    io:setopts(standard_error, [{encoding, unicode}]),
    loop_lines().

loop_lines() ->
    case io:get_line("") of
        eof ->
            halt(0);
        {error, _} ->
            halt(1);
        Line ->
            handle(string:trim(Line, both, "\r\n")),
            loop_lines()
    end.

handle("quit") ->
    halt(0);
handle("info " ++ Nonce) ->
    io:format("~s", [erlang:system_info(system_version)]),
    sentinel(Nonce, ok);
handle(Cmd) ->
    case string:tokens(Cmd, " ") of
        ["compile", Nonce, CoreFile] ->
            compile_module(Nonce, CoreFile);
        ["load", Nonce, Mod, BeamFile] ->
            load_module(Nonce, Mod, BeamFile);
        ["eval", Nonce, Mod] ->
            eval_module(Nonce, Mod);
        ["exec", Nonce | Rest] ->
            exec_expr(Nonce, string:join(Rest, " "));
        _ ->
            io:format("bad driver command: ~ts~n", [Cmd]),
            halt(1)
    end.

%% Compiles Core Erlang and loads the result, both inside THIS VM.
%%
%% The REPL used to shell out to `erlc +from_core` for every line it ran —
%% a whole BEAM starting up to compile one small module, ~150 ms, which a
%% sampling profile put at 93% of the REPL's wall time (kexhq/kex#318).
%% The VM that compiles here is the one that will run the code anyway, so
%% the fork bought nothing.
%%
%% `return_errors`/`return_warnings` are what keep this usable: without
%% them the compiler prints its own diagnostics to stdout, which is the
%% stream the C++ side reads program output from, so a warning would arrive
%% in the middle of a value being printed. Warnings are dropped outright —
%% they analyze GENERATED Core Erlang and cannot point back at Kex source,
%% the same reason the erlc call passed -W0.
compile_module(Nonce, CoreFile) ->
    try compile:file(CoreFile, [from_core, binary, return_errors,
                                return_warnings]) of
        {ok, Mod, Bin} ->
            load_binary(Nonce, Mod, CoreFile, Bin);
        {ok, Mod, Bin, _Warnings} ->
            load_binary(Nonce, Mod, CoreFile, Bin);
        {error, Errors, _Warnings} ->
            io:format("~ts", [format_errors(Errors)]),
            sentinel(Nonce, error);
        Else ->
            io:format("compile failed: ~p~n", [Else]),
            sentinel(Nonce, error)
    catch
        _:Reason ->
            io:format("compile failed: ~p~n", [Reason]),
            sentinel(Nonce, error)
    end.

load_binary(Nonce, Mod, From, Bin) ->
    case code:load_binary(Mod, From, Bin) of
        {module, _} ->
            %% A module defined again may have changed its records.
            kex_io:register_module(Mod),
            sentinel(Nonce, ok);
        Else ->
            io:format("load failed: ~p~n", [Else]),
            sentinel(Nonce, error)
    end.

%% `compile:file` hands back errors as [{File, [{Location, Module, Desc}]}],
%% where Desc is opaque until its reporting module formats it.
format_errors(Errors) ->
    [format_error(File, Location, Mod, Desc)
     || {File, Descs} <- Errors, {Location, Mod, Desc} <- Descs].

format_error(File, Location, Mod, Desc) ->
    io_lib:format("~ts:~p: ~ts~n", [File, Location, Mod:format_error(Desc)]).

load_module(Nonce, Mod, BeamFile) ->
    try begin
        {ok, Bin} = file:read_file(BeamFile),
        code:load_binary(list_to_atom(Mod), BeamFile, Bin)
    end of
        {module, Loaded} ->
            kex_io:register_module(Loaded),
            sentinel(Nonce, ok);
        Else ->
            io:format("load failed: ~p~n", [Else]),
            sentinel(Nonce, error)
    catch
        _:Reason ->
            io:format("load failed: ~p~n", [Reason]),
            sentinel(Nonce, error)
    end.

%% The session module's main/0 wraps the entered expression in IO.inspect, so
%% its side effect (printing the value) is the result. A Kex runtime error
%% surfaces as error/exit with a String reason (printed verbatim); raw BEAM
%% terms fall back to ~p — mirrors the -R run path in main.cxx.
eval_module(Nonce, Mod) ->
    try apply(list_to_atom(Mod), main, []) of
        _ -> sentinel(Nonce, ok)
    catch
        error:Reason -> report(Nonce, Reason);
        exit:Reason  -> report(Nonce, Reason);
        %% A `.try` with no rescue around it. Uncaught, it ended the VM (and
        %% wrote erl_crash.dump), so every later input failed to load.
        throw:{kex_try_error, E} ->
            report(Nonce, unicode:characters_to_binary(
                [<<".try failed with no rescue handler: ">>, kex_io:to_string(E)]))
    end.

exec_expr(Nonce, Expr) ->
    try begin
        {ok, Tokens, _} = erl_scan:string(Expr ++ "."),
        {ok, Forms} = erl_parse:parse_exprs(Tokens),
        {value, _Val, _Bs} = erl_eval:exprs(Forms, erl_eval:new_bindings())
    end of
        {value, _, _} -> sentinel(Nonce, ok);
        Else ->
            io:format("exec failed: ~p~n", [Else]),
            sentinel(Nonce, error)
    catch
        _:Reason ->
            io:format("exec failed: ~p~n", [Reason]),
            sentinel(Nonce, error)
    end.

report(Nonce, Reason) ->
    Msg = case Reason of
        B when is_binary(B); is_list(B) -> B;
        _ -> io_lib:format("~p", [Reason])
    end,
    io:format("KEX_REPL_ERROR ~s~n~ts~n", [Nonce, Msg]),
    sentinel(Nonce, error).

sentinel(Nonce, Status) ->
    io:format("KEX_REPL_DONE ~s ~s~n", [Nonce, Status]),
    ok.
