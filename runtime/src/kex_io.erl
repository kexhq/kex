-module(kex_io).
-export([atom_name/1, print_line/1, print/1, print_error/1, print_error_raw/1, variant_metadata/2,
           print_binary/1, print_error_binary/1, read_line/0, read_char/0, prompt/2, line_editor_shell/2,
           inspect/1, inspect_rendered/2, inspect_repl/1, inspect_value/1, inspect_plain/1, inspect_typed/2, to_string/1, to_string_optional/1,
           to_string_bin/1, env_map/0, register_display/2,
           mock_start/0, mock_input/1, mock_output/0, mock_clear/0,
           mock_stop/0, value_type_name/1, call_field_or_fail/4, call_field_or_fail/5,
           register_function_owners/1, dispatch_function/3, dispatch_function/4,
           function_owner/1, register_entries/2, entries/1, lookup/2,
           register_module/1, generation/0, load_missing_units/0]).

%% The registry: what the compiler knows about a program's types, which the
%% runtime needs to display a value, dispatch on its type and answer
%% `Type.fields`. Each module that has entries answers them from
%% `__kex_registry/0`; nothing is registered until a lookup misses.

%% What a key no loaded module has is kept as, in place of its entry.
-define(ABSENT, kex_registry_absent).

%% The registry's counters: the loaded modules the last ask saw, and how
%% many times entries were stored (generation/0).
-define(LOADED, 1).
-define(GENERATION, 2).
-define(COUNTERS, 2).

%% register_entries/2 — stores each of Entries as its own persistent term,
%% {Table, Key}. A table held as one term was put again on every module load,
%% and replacing a persistent term makes the VM check every process for the
%% old value: a module loaded while a process held a large heap collected
%% that heap. A new key costs nothing global, and putting a value equal to
%% the stored one changes nothing.
register_entries(Table, Entries) ->
    maps:foreach(fun(Key, Value) -> persistent_term:put({Table, Key}, Value) end, Entries),
    changed().

%% entries/1 — every entry registered in Table, for the rare lookup that is
%% not by key.
entries(Table) ->
    ask_loaded(),
    [{Key, Value} || {{T, Key}, Value} <- persistent_term:get(), T =:= Table,
                     Value =/= ?ABSENT].

%% lookup/2 — Key's entry in Table, or `undefined`. A miss first asks the
%% modules loaded since the last miss for their entries; one that still
%% misses is kept as ?ABSENT, so asking again is one read. Many lookups miss
%% by design (a record asked for as a variant first, a plain tuple's tag),
%% and each rescanned every loaded module: json-roundtrip, which shows a
%% record per item, ran 2.6 times slower.
%%
%% A module that declares the key later puts its entry over the mark. One
%% loaded after the mark is asked only on another key's miss, so a value
%% built outside any Kex module whose tag a later module declares keeps
%% reading as undeclared until then.
lookup(Table, Key) ->
    case persistent_term:get({Table, Key}, undefined) of
        ?ABSENT -> undefined;
        undefined ->
            ask_loaded(),
            case persistent_term:get({Table, Key}, undefined) of
                undefined ->
                    persistent_term:put({Table, Key}, ?ABSENT),
                    undefined;
                Found -> Found
            end;
        Found -> Found
    end.

%% register_module/1 — stores Module's entries, again after a reload has
%% replaced it: kex_intrinsic_code, kex_intrinsic_node and the REPL call it
%% once they load a module.
register_module(Module) ->
    _ = case erlang:function_exported(Module, '__kex_registry', 0) of
        true -> maps:foreach(fun register_table/2, Module:'__kex_registry'());
        false -> ok
    end,
    persistent_term:put({kex_registry_asked, Module}, true).

%% The entries a module has for types it declares replace what is there; those
%% for types it only builds values of (`built`) fill in only what nothing has
%% said yet, so the declaring module's always wins.
register_table(built, Tables) ->
    maps:foreach(fun(Table, Entries) ->
                         maps:foreach(fun(Key, Value) -> fill_entry(Table, Key, Value) end,
                                      Entries)
                 end, Tables);
register_table(Table, Entries) ->
    register_entries(Table, Entries).

fill_entry(Table, Key, Value) ->
    case persistent_term:get({Table, Key}, undefined) of
        undefined -> persistent_term:put({Table, Key}, Value), changed();
        ?ABSENT -> persistent_term:put({Table, Key}, Value), changed();
        _ -> ok
    end.

%% Asks each loaded module not asked yet. Nothing to do while the count of
%% loaded modules is the one the last ask saw; it is kept in an atomic, not a
%% persistent term, which replacing would cost every process a scan.
ask_loaded() ->
    Seen = asked_count(),
    prelude_loaded(Seen),
    Loaded = erlang:loaded(),
    Count = length(Loaded),
    case atomics:get(Seen, ?LOADED) of
        Count -> ok;
        _ ->
            [register_module(M) || M <- Loaded,
                                   not persistent_term:get({kex_registry_asked, M}, false)],
            atomics:put(Seen, ?LOADED, Count)
    end.

%% The prelude declares the types the runtime itself builds values of
%% (`Kex.Module` and `Kex.FunctionInfo` from `X.module`, `Kex.LoadedModule`).
%% A VM loads it when a program first calls into it, which a REPL may not
%% have done when such a value is shown: the miss was kept as ?ABSENT, and
%% `Supervisor.module` showed raw tuples until something else asked again.
%% Loaded before the first ask, once per VM; a 0 in ?LOADED means no ask yet.
prelude_loaded(Seen) ->
    case atomics:get(Seen, ?LOADED) of
        0 -> _ = code:ensure_loaded(kex_prelude), ok;
        _ -> ok
    end.

%% generation/0 — how many times entries were stored. An answer worked out
%% from the entries holds while this stays the same. It does not ask the
%% modules loaded since: listing them costs as much as the answer saves. A
%% module loaded later is asked on the next miss, as lookup/2's marks are.
generation() ->
    atomics:get(asked_count(), ?GENERATION).

changed() ->
    atomics:add(asked_count(), ?GENERATION, 1).

asked_count() ->
    case persistent_term:get(kex_registry_asked_count, undefined) of
        undefined ->
            Seen = atomics:new(?COUNTERS, []),
            persistent_term:put(kex_registry_asked_count, Seen),
            Seen;
        Seen -> Seen
    end.

%% register_function_owners/1 — each compiled unit reports which BEAM module
%% owns the functions of the record tags it defines. Capability substitution
%% needs this: the call site lives in one unit (the stdlib) while the value
%% replacing it is implemented in another (the test), so the override cannot
%% name a local function at compile time (kexhq/kex#181).
register_function_owners(Owners) when is_map(Owners) ->
    register_entries(kex_function_owners, Owners).

%% function_owner/1 — the module a unit registered as owning the functions of
%% this value's record tag, or `undefined`. A call whose receiver type is only
%% known at run time picks, by it, between dispatchers of several units.
function_owner(Receiver) when is_tuple(Receiver), tuple_size(Receiver) > 0 ->
    lookup(kex_function_owners, element(1, Receiver));
function_owner(_) ->
    undefined.

%% dispatch_function/3 — apply a function to a value whose implementing module is
%% only known at runtime. The failure message matches the one every other
%% dispatch path raises, so the two backends stay identical.
dispatch_function(Receiver, Function, Args) ->
    dispatch_function(Receiver, Function, Args, <<>>).

%% dispatch_function/4 — the same, for a call the checker resolved to one of
%% several same-arity overloads: `Key` spells that overload's parameter types
%% (`String`), and the stand-in's implementation of it is named after its type
%% and those (`take/FakeTake,String`). Without it two such overloads had no
%% runtime name to tell them apart, and the call died `undef`
%% (kexhq/kex#623).
dispatch_function(Receiver, Function, Args, Key) ->
    case receiver_tag(Receiver) of
        undefined -> undefined_function(Receiver, Function, <<>>);
        Tag ->
            case lookup(kex_function_owners, Tag) of
                undefined -> undefined_function(Receiver, Function, <<>>);
                Module -> apply_owned(Module, Tag, Receiver, Function, Args, Key)
            end
    end.

%% A record's tag: its first element, or the atom itself for a record with
%% no fields (`FakeTake {}` is just `'FakeTake'`).
receiver_tag(Receiver) when is_tuple(Receiver), tuple_size(Receiver) > 0 ->
    element(1, Receiver);
receiver_tag(Receiver) when is_atom(Receiver), Receiver =/= true,
                            Receiver =/= false, Receiver =/= undefined ->
    Receiver;
receiver_tag(_) ->
    undefined.

apply_owned(Module, Tag, Receiver, Function, Args, Key) ->
    Arity = length(Args) + 1,
    Plain = binary_to_atom(Function, utf8),
    %% A function name several record types share is compiled once per
    %% type (`size/Files`), behind one dispatcher that lives in just
    %% ONE of their modules, not necessarily this record's: adding
    %% `FS.FileInfo`'s `size` field moved `size`'s dispatcher into
    %% `Kex.FS`, and a `with FS.File = Mock.Files {...}` call died
    %% `undef` in `Kex.Mock`. The type's own implementation is always
    %% in its module, so use it when the plain name is not there.
    %%
    %% That implementation is named after the type's qualified
    %% identity, which is the record's tag (`size/Mock.Files`): two
    %% modules may each declare a `Files`, and the short name alone
    %% would not say whose `size` this is (kexhq/kex#476). A type
    %% that is still named by its last segment alone is looked for
    %% under that name next. The selected overload's own
    %% implementation, when the call names one, comes first.
    _ = code:ensure_loaded(Module),
    Qualified = atom_to_binary(Tag, utf8),
    Short = lists:last(binary:split(Qualified, <<".">>, [global])),
    Overloads = case Key of
        <<>> -> [];
        _ -> [binary_to_atom(<<Function/binary, "/", Type/binary, ",", Key/binary>>, utf8)
              || Type <- [Qualified, Short]]
    end,
    Candidates = Overloads ++
        [Plain | [binary_to_atom(<<Function/binary, "/", Type/binary>>, utf8)
                  || Type <- [Qualified, Short]]],
    Name = case [Candidate || Candidate <- Candidates,
                              erlang:function_exported(Module, Candidate, Arity)] of
        [Found | _] -> Found;
        [] -> Plain
    end,
    erlang:apply(Module, Name, [Receiver | Args]).

%% call_field_or_fail/4 — the receiver dispatcher's last resort. A record field
%% may hold a function, and `d.fetch(url)` should call it; the function keeps
%% precedence, so this runs only after no clause matched the receiver. The
%% walker does the same in its own dispatch fallback (kexhq/kex#176).
%%
%% The field is read by NAME through the layout registry register_display/2
%% already populates, because the reason this call is unresolved is that
%% lowering does not know the receiver's type.
%%
%% A function of the receiver's type comes first: the caller may be a generic
%% function whose unit was compiled before the one implementing its trait for
%% this type. Context is the capability context a foul one takes.
call_field_or_fail(Receiver, Field, Args, LocPrefix) ->
    call_field_or_fail(Receiver, Field, Args, LocPrefix, #{}).

call_field_or_fail(Receiver, Field, Args, LocPrefix, Context) ->
    Written = length(Args) + 1,
    case trait_function(type_keys(Receiver), binary_to_atom(Field, utf8), Written) of
        {Module, Function, Written} -> erlang:apply(Module, Function, [Receiver | Args]);
        {Module, Function, _} -> erlang:apply(Module, Function, [Receiver | Args] ++ [Context]);
        undefined -> call_field(Receiver, Field, Args, LocPrefix)
    end.

%% trait_function/3 — {Module, Function, Arity} of what a type of this program
%% implements a trait's function with, by the first of Keys that has one, or
%% `undefined`. A unit is loaded when it is first called, so a miss loads those
%% the program uses, once for each type and function.
trait_function(Keys, Name, Written) ->
    case registered_function(Keys, Name, Written) of
        undefined ->
            Asked = {kex_trait_asked, hd(Keys), Name, Written},
            case persistent_term:get(Asked, false) of
                true -> undefined;
                false ->
                    load_used_units(),
                    persistent_term:put(Asked, true),
                    registered_function(Keys, Name, Written)
            end;
        Found -> Found
    end.

registered_function([], _Name, _Written) -> undefined;
registered_function([Key | Rest], Name, Written) ->
    case lookup(kex_trait_functions, {Key, Name, Written}) of
        undefined -> registered_function(Rest, Name, Written);
        {Modules, Own, Arity} ->
            %% The type's own implementation where several share the name;
            %% a dispatcher otherwise, which only this type reaches.
            Candidates = [{M, F} || F <- [Own, Name], M <- Modules],
            Exported = [{M, F, Arity} || {M, F} <- Candidates,
                                         code:ensure_loaded(M) =:= {module, M},
                                         erlang:function_exported(M, F, Arity)],
            case Exported of
                [Found | _] -> Found;
                [] -> registered_function(Rest, Name, Written)
            end
    end.

%% The names a unit's `make` blocks may be registered under for this value,
%% narrowest first (Lowering::traitFunctionEntries). `'_'` is a `make` for a
%% trait, which takes any value.
type_keys(X) when is_binary(X) -> ['String', '_'];
type_keys(X) when is_integer(X) -> ['Integer', 'Number', '_'];
type_keys(X) when is_float(X) -> ['Float', 'Number', '_'];
type_keys(X) when is_boolean(X) -> ['Bool', '_'];
type_keys('Kex.Unit') -> ['Void', '_'];
type_keys(X) when is_atom(X) -> [{X, 0}, X, 'Atom', '_'];
type_keys(X) when is_list(X) -> ['List', '_'];
type_keys(X) when is_map(X) -> ['Map', '_'];
type_keys(X) when is_pid(X) -> ['Process', 'Task', '_'];
type_keys(X) when is_reference(X) -> ['Reference', '_'];
type_keys(X) when is_tuple(X), tuple_size(X) > 0, is_atom(element(1, X)) ->
    [{element(1, X), tuple_size(X) - 1}, element(1, X), 'Tuple', '_'];
type_keys(X) when is_tuple(X) -> ['Tuple', '_'];
type_keys(_) -> ['_'].

%% load_missing_units/0 — load_used_units/0, and whether there was anything to
%% load. Nothing is looked for again until another module has registered, so a
%% name no type has costs a read once the program is loaded.
load_missing_units() ->
    Before = generation(),
    case persistent_term:get(kex_units_loaded_at, undefined) of
        Before -> false;
        _ ->
            load_used_units(),
            After = generation(),
            persistent_term:put(kex_units_loaded_at, After),
            After =/= Before
    end.

%% Loads the program's units the loaded ones use, and those they use.
load_used_units() ->
    Unloaded = [Unit || {Unit, true} <- entries(kex_used_units),
                        not erlang:module_loaded(Unit),
                        code:ensure_loaded(Unit) =:= {module, Unit}],
    case Unloaded of
        [] -> ok;
        _ -> load_used_units()
    end.

call_field(Receiver, Field, Args, LocPrefix)
  when is_tuple(Receiver), tuple_size(Receiver) > 0 ->
    Tag = element(1, Receiver),
    Fields = case is_atom(Tag) of
        true -> lookup(kex_display_records, Tag);
        false -> undefined
    end,
    case Fields of
        L when is_list(L) ->
            Wanted = binary_to_atom(Field, utf8),
            case index_of(Wanted, L, 2) of
                {ok, Index} when Index =< tuple_size(Receiver) ->
                    case element(Index, Receiver) of
                        F when is_function(F) -> erlang:apply(F, Args);
                        _ -> undefined_function(Receiver, Field, LocPrefix)
                    end;
                _ -> undefined_function(Receiver, Field, LocPrefix)
            end;
        _ -> undefined_function(Receiver, Field, LocPrefix)
    end;
call_field(Receiver, Field, _Args, LocPrefix) ->
    undefined_function(Receiver, Field, LocPrefix).

undefined_function(Receiver, Field, LocPrefix) ->
    erlang:error(iolist_to_binary(
        [LocPrefix, <<"runtime error: undefined function: ">>, Field,
         <<" for ">>, value_type_name(Receiver)])).

index_of(_Wanted, [], _N) -> error;
index_of(Wanted, [Wanted | _], N) -> {ok, N};
index_of(Wanted, [_ | T], N) -> index_of(Wanted, T, N + 1).

%% register_display/2 — called once at main start with the compiling module's
%% record layouts (#{Tag => [field, …]} in declaration order) and ADT payload
%% variant arities (#{Tag => Arity}). Only the compiler knows these; without
%% them a record and a plain tuple are the same term, so to_string falls back
%% to tuple rendering.
register_display(Records, Variants) ->
    register_entries(kex_display_records, Records),
    register_entries(kex_display_variants, Variants).

%% IO.printLine(x) — print x followed by a newline to stdout.
print_line(X) ->
    case mock_active() of
        true -> mock_append(X, <<"\n">>);
        false -> io:format("~ts~n", [to_string(X)]), 'Kex.Unit'
    end.

%% IO.print(x) — print x without a trailing newline.
print(X) ->
    case mock_active() of
        true -> mock_append(X, <<>>);
        false -> io:format("~ts", [to_string(X)]), 'Kex.Unit'
    end.

%% IO.printError / IO.warn / IO.warning — print to stderr.
print_error(X) ->
    case mock_active() of
        true -> mock_append(X, <<"\n">>);
        false -> io:format(standard_error, "~ts~n", [to_string(X)]), 'Kex.Unit'
    end.

%% `IO.error.print(x)` — stderr WITHOUT the trailing newline, which
%% print_error/1 always adds. Not part of the IO capability surface
%% (kexhq/kex#139).
print_error_raw(X) ->
    case mock_active() of
        true -> mock_append(X, <<>>);
        false -> io:format(standard_error, "~ts", [to_string(X)]), 'Kex.Unit'
    end.

print_binary(Bin) when is_binary(Bin) ->
    case mock_active() of
        true -> mock_append(Bin, <<>>);
        false -> io:put_chars(Bin), 'Kex.Unit'
    end.

print_error_binary(Bin) when is_binary(Bin) ->
    case mock_active() of
        true -> mock_append(Bin, <<>>);
        false -> io:put_chars(standard_error, Bin), 'Kex.Unit'
    end.

%% IO.readLine — read a line from stdin.
%% Both answer `String?` — `{'Just', Bin}` or `'None'` at end of input — as
%% io.kex has always declared. They used to answer the line ITSELF, tagging
%% only `None`, so the type was really `String | None`: `match ... Just(x)`
%% matched nothing, and only `.or(...)` worked, because `Optional.or`'s
%% catch-all returns whatever it is handed (kexhq/kex#197).
read_line() ->
    case mock_active() of
        true -> mock_take_line();
        false -> line_result(io:get_line(""))
    end.

line_result(eof) -> 'None';
line_result({error, _}) -> 'None';
line_result(Line) -> {'Just', unicode:characters_to_binary(string:trim(Line, trailing, "\n"))}.

%% IO.prompt — writes Prompt and reads the answer typed next to it. When stdin
%% and stdout are a terminal, the line goes through Erlang's own line editor
%% (edlin): arrow keys, Home/End, history, Ctrl-R search, and Tab completing
%% the word before the cursor from Completions. Anywhere else (a pipe, a
%% file, Mock.IO) it is IO.print then IO.readLine.
%%
%% A program runs under `erl -noshell`, whose group leader reads lines with no
%% editing at all. The editor belongs to the interactive shell's group, so
%% the first prompt starts one (shell:start_interactive/1, OTP 26+) around a
%% "shell" that only idles, and reads from that group from then on. Output
%% keeps going through the original group leader, which still reaches the
%% terminal. In this mode Ctrl-D is edlin's delete-forward rather than the
%% end of input, and `+Bi` makes Ctrl-C do nothing: a program that prompts
%% should offer a command to quit.
prompt(Prompt, Completions) ->
    case mock_active() of
        true ->
            print(Prompt),
            mock_take_line();
        false ->
            case line_editor() of
                none ->
                    print(Prompt),
                    read_line();
                Editor ->
                    ok = io:setopts(Editor, [{expand_fun, completer(Completions)}]),
                    line_result(io:get_line(Editor, Prompt))
            end
    end.

%% The editing group, started by the first prompt, or `none` when stdin or
%% stdout is not a terminal (or this OTP cannot start one).
line_editor() ->
    case persistent_term:get(kex_line_editor, undefined) of
        undefined ->
            global:trans({kex_line_editor, self()}, fun start_line_editor/0, [node()]);
        Editor ->
            Editor
    end.

start_line_editor() ->
    case persistent_term:get(kex_line_editor, undefined) of
        undefined ->
            Editor = start_line_editor(io:getopts(user)),
            persistent_term:put(kex_line_editor, Editor),
            Editor;
        Editor ->
            Editor
    end.

start_line_editor(Opts) when is_list(Opts) ->
    Terminal = lists:member({stdin, true}, Opts) andalso lists:member({stdout, true}, Opts),
    if
        Terminal ->
            %% Starting the shell prints its slogan and a newline. The slogan
            %% moves the cursor up a line, so the newline lands where the
            %% cursor was and the program's output stays as it was.
            application:set_env(stdlib, shell_slogan, "\e[A"),
            Ref = make_ref(),
            try shell:start_interactive({?MODULE, line_editor_shell, [self(), Ref]}) of
                ok ->
                    receive {Ref, Editor} -> Editor after 5000 -> none end;
                _ ->
                    none
            catch
                error:undef -> none
            end;
        true ->
            none
    end;
start_line_editor(_) ->
    none.

%% Run by the new group as its shell: tells the first prompt which group that
%% is, then idles, since the group goes with its shell.
line_editor_shell(Requester, Ref) ->
    spawn(fun() ->
        Requester ! {Ref, group_leader()},
        receive after infinity -> ok end
    end).

%% edlin's expand_fun: gets the text before the cursor, reversed, and answers
%% what to insert and which candidates to list. The word being completed is
%% the run of characters back to whitespace or a bracket, quote or comma.
completer(Completions) ->
    Words = lists:usort([unicode:characters_to_list(W) || W <- Completions]),
    fun(Before) ->
        Prefix = lists:reverse(lists:takewhile(fun word_char/1, Before)),
        case [W || W <- Words, lists:prefix(Prefix, W)] of
            [] ->
                {no, "", []};
            [Only] ->
                {yes, lists:nthtail(length(Prefix), Only) ++ " ", []};
            Matches ->
                case lists:nthtail(length(Prefix), common_prefix(Matches)) of
                    "" -> {no, "", Matches};
                    More -> {yes, More, []}
                end
        end
    end.

word_char(C) ->
    not lists:member(C, " \t\n()[]{}\"'`,;").

common_prefix([First | Rest]) ->
    lists:foldl(fun(W, Acc) -> shared(Acc, W) end, First, Rest).

shared([C | A], [C | B]) -> [C | shared(A, B)];
shared(_, _) -> [].

%% IO.get — read one Unicode character, sharing the mock input queue used by
%% read_line/0. The terminal fallback asks the IO server for one character.
%% `String?` on the same terms as read_line/0 (kexhq/kex#197).
read_char() ->
    case mock_active() of
        true -> mock_take_char();
        false ->
            case io:get_chars("", 1) of
                eof -> 'None';
                {error, _} -> 'None';
                Chars -> {'Just', unicode:characters_to_binary(Chars)}
            end
    end.

%% Mock.IO state lives in a process that the mocking process installs as its
%% GROUP LEADER, not in the process dictionary (issue #141). The dictionary is
%% per-process and starts empty in a spawned process, so a child's output
%% escaped the buffer and hit the real stdout, while the tree walker — whose
%% mock flag is an Evaluator member every fiber shares — captured it. The
%% group leader is exactly Erlang's own answer to "where does this process's
%% IO go", and it IS inherited by spawn, so a child now writes into the
%% buffer its parent opened, on both backends.
%%
%% The server also proxies the real io protocol: anything that talks to the
%% group leader directly (io:format from kex_test's reporter, crash reports,
%% the REPL) is forwarded verbatim to the leader we displaced, so mocking
%% Kex-level IO does not swallow the runner's own output. The io server
%% answers From/ReplyAs itself, so forwarding the message unchanged is all
%% the relay needs to be.
mock_start() ->
    case mock_server() of
        undefined ->
            Parent = group_leader(),
            Starter = self(),
            Pid = spawn(fun() ->
                put(kex_mock_io_server, true),
                Starter ! {kex_mock_io_ready, self()},
                mock_loop(Parent, <<>>, [])
            end),
            %% Wait for the marker to be in place before anyone can look for
            %% it: mock_server/0 probes the leader's dictionary, and a fresh
            %% process has not necessarily run its first instruction yet. Skip
            %% the handshake and the starting process itself can lose the race
            %% with its own server, cache "not mocked" for it, and print to
            %% the real terminal for the rest of the mock's life.
            receive {kex_mock_io_ready, Pid} -> ok after 5000 -> ok end,
            group_leader(Pid, self()),
            erase(kex_mock_io_plain),
            put(kex_mock_io_leader, Pid),
            'Kex.Unit';
        _Pid ->
            %% Already mocking (a nested start, or a `before` block that runs
            %% per example): reuse the buffer's owner and start it empty
            %% rather than stacking a second leader nobody will restore.
            mock_clear()
    end.

mock_input(Lines) ->
    mock_call({input, [to_string_bin(L) || L <- Lines]}),
    'Kex.Unit'.

mock_output() ->
    case mock_call(output) of
        no_mock -> <<>>;
        Out -> Out
    end.

mock_clear() ->
    mock_call(clear),
    'Kex.Unit'.

mock_stop() ->
    case mock_server() of
        undefined -> 'Kex.Unit';
        Pid ->
            Orig = case mock_call(orig_leader) of
                no_mock -> whereis(user);
                L -> L
            end,
            case is_pid(Orig) andalso is_process_alive(Orig) of
                true -> group_leader(Orig, self());
                false -> ok
            end,
            Pid ! kex_mock_io_stop,
            erase(kex_mock_io_leader),
            erase(kex_mock_io_plain),
            'Kex.Unit'
    end.

mock_active() -> mock_server() =/= undefined.

%% The mock server for THIS process, or undefined when its output is real.
%% Probed through the leader's dictionary marker (a request/reply handshake
%% would have to time out against a genuine io server, on every single
%% print), and then cached against the leader's pid: the cache is only ever
%% consulted for the leader currently installed, and installing or restoring
%% one changes that pid, so a stale entry cannot be believed.
mock_server() ->
    GL = group_leader(),
    case get(kex_mock_io_leader) of
        GL when is_pid(GL) ->
            case is_process_alive(GL) of
                true -> GL;
                %% The server died (its starter stopped the mock while this
                %% process still had it as a leader) — re-probe rather than
                %% keep talking to a dead pid.
                false -> erase(kex_mock_io_leader), mock_server_probe(GL)
            end;
        _ ->
            case get(kex_mock_io_plain) of
                GL -> undefined;
                _ -> mock_server_probe(GL)
            end
    end.

%% A leader on another node is never a mock: a process `Node.spawn` started
%% keeps the leader of the node that spawned it, so its output goes back
%% there, and `process_info` raises `badarg` for a pid that is not local
%% (kexhq/kex#1544). A mock server is always local to its test, so the cached
%% branch above, which calls `is_process_alive`, only ever sees local pids.
mock_server_probe(GL) ->
    IsMock = is_pid(GL) andalso node(GL) =:= node() andalso
        case erlang:process_info(GL, dictionary) of
            {dictionary, D} -> proplists:get_value(kex_mock_io_server, D) =:= true;
            _ -> false
        end,
    case IsMock of
        true -> put(kex_mock_io_leader, GL), GL;
        false -> put(kex_mock_io_plain, GL), undefined
    end.

mock_call(Request) ->
    case mock_server() of
        undefined -> no_mock;
        Pid ->
            Ref = make_ref(),
            Mon = erlang:monitor(process, Pid),
            Pid ! {kex_mock_io, self(), Ref, Request},
            receive
                {kex_mock_io_reply, Ref, Reply} ->
                    erlang:demonitor(Mon, [flush]),
                    Reply;
                {'DOWN', Mon, process, Pid, _} -> no_mock
            end
    end.

mock_loop(Orig, Out, In) ->
    receive
        {io_request, _From, _ReplyAs, _Req} = Msg ->
            Orig ! Msg,
            mock_loop(Orig, Out, In);
        {kex_mock_io, From, Ref, orig_leader} ->
            From ! {kex_mock_io_reply, Ref, Orig},
            mock_loop(Orig, Out, In);
        {kex_mock_io, From, Ref, Request} ->
            {Reply, Out2, In2} = mock_handle(Request, Out, In),
            From ! {kex_mock_io_reply, Ref, Reply},
            mock_loop(Orig, Out2, In2);
        kex_mock_io_stop -> ok;
        _Other -> mock_loop(Orig, Out, In)
    end.

mock_handle({append, Bin}, Out, In) -> {'Kex.Unit', <<Out/binary, Bin/binary>>, In};
mock_handle({input, Lines}, Out, In) -> {'Kex.Unit', Out, In ++ Lines};
mock_handle(output, Out, In) -> {Out, Out, In};
mock_handle(clear, _Out, _In) -> {'Kex.Unit', <<>>, []};
mock_handle(take_line, Out, [Line | Rest]) -> {Line, Out, Rest};
mock_handle(take_line, Out, []) -> {'None', Out, []};
mock_handle(take_char, Out, [Line | Rest]) ->
    case unicode:characters_to_list(Line) of
        [Char | More] ->
            Next = case More of
                [] -> Rest;
                _ -> [unicode:characters_to_binary(More) | Rest]
            end,
            {unicode:characters_to_binary([Char]), Out, Next};
        _ -> mock_handle(take_char, Out, Rest)
    end;
mock_handle(take_char, Out, []) -> {'None', Out, []}.

mock_append(X, Suffix) ->
    Text = to_string_bin(X),
    mock_call({append, <<Text/binary, Suffix/binary>>}),
    'Kex.Unit'.

%% The queue answers 'None' when it is empty, which is already the Optional's
%% empty case — wrapping THAT would produce `Just(None)`.
mock_take_line() ->
    case mock_call(take_line) of
        no_mock -> 'None';
        'None' -> 'None';
        Line -> {'Just', Line}
    end.

mock_take_char() ->
    case mock_call(take_char) of
        no_mock -> 'None';
        'None' -> 'None';
        Char -> {'Just', Char}
    end.

%% IO.inspect — print "<value> : <Type>" with ANSI colours, returns value.
-define(GRAY,  color("\e[90m")).
-define(RESET, color("\e[0m")).
-define(CYAN,  color("\e[36m")).
-define(YELL,  color("\e[33m")).
-define(GREEN, color("\e[32m")).
-define(WHITE, color("\e[97m")).

color(Code) ->
    case kex_intrinsic_console:'enabled?'() of
        true -> Code;
        false -> ""
    end.

inspect(X) ->
    case mock_active() of
        true -> mock_append(inspect_value(X), <<"\n">>), X;
        false ->
            put(kex_inspect_stderr, true),
            try inspect_real(X)
            after erase(kex_inspect_stderr)
            end
    end.

%% The Inspectable implementation owns value rendering; IO only adds the
%% established diagnostic type suffix and chooses the output stream.
inspect_rendered(X, Rendered) ->
    Type = value_type_name(X),
    case mock_active() of
        true ->
            mock_append(Rendered,
                        unicode:characters_to_binary([" : ", Type, "\n"])),
            X;
        false ->
            put(kex_inspect_stderr, true),
            try
                %% Spaces sit OUTSIDE the coloured spans, byte-for-byte as the
                %% tree walker writes them (src/interpreter/stdlib/io.cxx).
                inspect_format("~ts " ++ ?GRAY ++ ":" ++ ?RESET ++ " " ++
                               ?CYAN ++ "~ts" ++ ?RESET ++ "~n",
                               [Rendered, Type]),
                X
            after erase(kex_inspect_stderr)
            end
    end.

%% The BEAM REPL historically prefixes evaluated values with `=>`, while
%% IO.inspect in a program matches the tree walker and prints only the value.
%% Keep that presentation concern at the REPL boundary instead of baking it
%% into the public IO operation.
inspect_repl('Kex.Unit') -> 'Kex.Unit';
inspect_repl(ok) -> ok;
inspect_repl(X) ->
    io:format(?GRAY ++ "=> " ++ ?RESET),
    inspect_real(X).

inspect_format(Format) -> inspect_format(Format, []).
inspect_format(Format, Args) ->
    case get(kex_inspect_stderr) of
        true -> io:format(standard_error, Format, Args);
        _ -> io:format(Format, Args)
    end.

%% REPL-only inspection with the compiler's semantic type. Runtime tuples
%% erase phantom parameters, so value_type_name/1 cannot recover typestate.
inspect_typed('Kex.Unit', _Type) -> 'Kex.Unit';
inspect_typed(ok, _Type) -> ok;
inspect_typed(X, Type) ->
    io:format(?GRAY ++ "=> " ++ ?RESET ++ "~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "~ts" ++ ?RESET ++ "~n",
              [inspect_string(X), Type]),
    X.

inspect_real(X) when is_integer(X) ->
    inspect_format(?YELL ++ "~p" ++ ?RESET
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Integer" ++ ?RESET ++ "~n", [X]), X;
%% format_float/1, not ~g: ~g rendered 3.0e11 as "3.00000e+11" in the BEAM
%% REPL while the walker REPL and every non-REPL path printed
%% "300000000000.0" for the same value.
inspect_real(X) when is_float(X) ->
    inspect_format(?YELL ++ "~ts" ++ ?RESET
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Float" ++ ?RESET ++ "~n", [format_float(X)]), X;
inspect_real(true) ->
    inspect_format(?YELL ++ "true" ++ ?RESET
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Bool" ++ ?RESET ++ "~n"), true;
inspect_real(false) ->
    inspect_format(?YELL ++ "false" ++ ?RESET
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Bool" ++ ?RESET ++ "~n"), false;
inspect_real('Kex.Unit') ->
    'Kex.Unit';
inspect_real(ok) ->
    ok;
inspect_real('None') ->
    inspect_format(?WHITE ++ "None" ++ ?RESET
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Optional" ++ ?RESET ++ "~n"), 'None';
inspect_real(X) when is_atom(X) ->
    Name = atom_name(X),
    case upper_initial(Name) of
        true ->
            inspect_format("~ts"
                      ++ " " ++ ?GRAY ++ ":" ++ ?RESET
                      ++ " " ++ ?CYAN ++ "~ts" ++ ?RESET ++ "~n",
                      [Name, nullary_type_name(X)]);
        _ ->
            inspect_format("~ts"
                      ++ " " ++ ?GRAY ++ ":" ++ ?RESET
                      ++ " " ++ ?CYAN ++ "Atom" ++ ?RESET ++ "~n", [atom_literal(Name)])
    end,
    X;
inspect_real(X) when is_binary(X) ->
    inspect_format("~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "String" ++ ?RESET ++ "~n", [inspect_string(X)]), X;
inspect_real(X) when is_list(X) ->
    inspect_format("~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "~ts" ++ ?RESET ++ "~n",
              [inspect_string(X), list_type_name(X)]), X;
inspect_real({'Char', C}) ->
    inspect_format("~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Char" ++ ?RESET ++ "~n",
              [inspect_string({'Char', C})]), {'Char', C};
inspect_real(X) when is_tuple(X), tuple_size(X) >= 1,
                   (element(1, X) =:= 'Just' orelse element(1, X) =:= 'Ok' orelse
                    element(1, X) =:= 'Error' orelse element(1, X) =:= 'Some') ->
    inspect_format("~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "~ts" ++ ?RESET ++ "~n",
              [inspect_string(X), value_type_name(X)]), X;
inspect_real(X) when is_tuple(X) ->
    inspect_format("~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "~ts" ++ ?RESET ++ "~n",
              [inspect_string(X), value_type_name(X)]), X;
%% A Process has no structure to show: the walker's `#Process<n>`, with the
%% pid's own numbers, and its type like every other result (kexhq/kex#744).
inspect_real(X) when is_pid(X) ->
    inspect_format("~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Process" ++ ?RESET ++ "~n",
              [inspect_string(X)]), X;
inspect_real(X) when is_map(X) ->
    inspect_format("~ts"
              ++ " " ++ ?GRAY ++ ":" ++ ?RESET
              ++ " " ++ ?CYAN ++ "Map" ++ ?RESET ++ "~n",
              [inspect_string(X)]), X;
inspect_real(X) ->
    inspect_format("~p~n", [X]), X.

%% UFCS value.inspect() — return the colored representation as a String.
inspect_value(X) -> unicode:characters_to_binary(inspect_string(X)).

%% The same rendering as inspect_string/1 with the ANSI escapes removed, so a
%% value can be turned into a plain String (Kex's `.inspect`) without keeping a
%% second, drifting copy of the formatting rules.
inspect_plain(X) -> strip_ansi(lists:flatten(inspect_string(X))).

strip_ansi([]) -> [];
strip_ansi([$\e, $[ | Rest]) -> strip_ansi(drop_until_m(Rest));
strip_ansi([C | Rest]) -> [C | strip_ansi(Rest)].

drop_until_m([]) -> [];
drop_until_m([$m | Rest]) -> Rest;
drop_until_m([_ | Rest]) -> drop_until_m(Rest).

%% inspect_string/1 and the helpers below answer a deep char list, flattened
%% once by whoever takes the text: flattening at every level copied a value's
%% text once per level it is nested in, so turning a 40,000 deep list into
%% text took 18 s (kexhq/kex#1390).
%%
%% A Char renders as 'c' wherever it appears — on its own, inside a list, or
%% nested in a Just. Without this clause it reached the generic tuple
%% formatter and a [Char] printed as [(:Char, 104), (:Char, 105)].
%% Opaque runtime values print as the walker prints them, not as the tuple or
%% pid that implements them here (kexhq/kex#744).
inspect_string({'Stream', F}) when is_function(F) -> ?GRAY ++ "<Stream>" ++ ?RESET;
inspect_string(X) when is_pid(X) -> ?GRAY ++ "#Process" ++ pid_to_list(X) ++ ?RESET;
inspect_string({'Char', C}) when is_integer(C) ->
    ?GREEN ++ "'" ++ escape_literal([C], $') ++ "'" ++ ?RESET;
%% Escaped as a literal is written, so the text reads back as this String:
%% `"a\"b"`, not `"a"b"`.
inspect_string(X) when is_binary(X) ->
    ?GREEN ++ "\"" ++ escape_literal(unicode:characters_to_list(X), $") ++ "\"" ++ ?RESET;
%% `()`, the value a `Void` function answers, as the walker writes it; without
%% this it reached the atom clause and showed as `:"Kex.Unit"`.
%% A slot's `sender` holds gen_server's reply tag, an improper `[alias | Ref]`
%% list on OTP 24+ that the list clause below cannot walk: printing one
%% crashed the server (kexhq/kex#1019). Shown as the walker shows it.
inspect_string({'Sender', Pid, Tag}) when is_pid(Pid) ->
    "Sender { pid: " ++ ?GRAY ++ "#Process" ++ pid_to_list(Pid) ++ ?RESET ++
        ", ref: " ++ ?GRAY ++ ref_text(Tag) ++ ?RESET ++ " }";
inspect_string('Kex.Unit') -> ?GRAY ++ "()" ++ ?RESET;
inspect_string(X) when is_integer(X) -> ?YELL ++ integer_to_list(X) ++ ?RESET;
inspect_string(true) -> ?YELL ++ "true" ++ ?RESET;
inspect_string(false) -> ?YELL ++ "false" ++ ?RESET;
inspect_string('None') -> ?GRAY ++ "None" ++ ?RESET;
inspect_string(X) when is_list(X) ->
    "[" ++ lists:join(", ", [inspect_string(E) || E <- X]) ++ "]";
inspect_string(X) when map_size(X) =:= 0 -> "{}";
inspect_string(X) when is_map(X) ->
    Pairs = [map_key_string(K) ++ ": " ++ inspect_string(V)
             || {K, V} <- kex_intrinsic_map:entries(X)],
    "{ " ++ lists:join(", ", Pairs) ++ " }";
inspect_string(X) when is_atom(X) ->
    case variant_metadata(X, 0) of
        {0, _Owner} -> constructor_name(X);
        _ -> ?GREEN ++ atom_literal(atom_to_list(X)) ++ ?RESET
    end;
%% A range shows as it is written, `1..10`, as the walker shows it; the
%% generic tuple clauses below printed its representation, `(:Range, 1, 10)`.
inspect_string({'Range', _, _} = R) ->
    to_string(R);
inspect_string({'Range', _, _, _} = R) ->
    to_string(R);
inspect_string({'FileHandle', _Device, Path}) ->
    "<FileHandle: " ++ inspect_string(Path) ++ ">";
inspect_string({'Binary', Bin}) when is_binary(Bin) ->
    "#Binary<" ++ integer_to_list(byte_size(Bin)) ++ " bytes>";
%% A Rational inspects as `(n/d)` and a Complex as `(re+imi)`, as their
%% inspectValue does, nested in another value too; the walker does the same
%% (Value::inspect).
inspect_string({'Rational.Rational', N, D}) when is_integer(N), is_integer(D) ->
    ?YELL ++ "(" ++ integer_to_list(N) ++ "/" ++ integer_to_list(D) ++ ")" ++ ?RESET;
inspect_string({'Complex.Complex', Re, Im}) when is_number(Re), is_number(Im) ->
    %% By the text, as Complex.showValue: a negative zero keeps its sign.
    ImText = to_string(Im),
    Sign = case ImText of [$- | _] -> ""; _ -> "+" end,
    ?YELL ++ "(" ++ to_string(Re) ++ Sign ++ ImText ++ "i)" ++ ?RESET;
inspect_string({'MockFileHandle', Path}) ->
    "<FileHandle: " ++ inspect_string(Path) ++ ">";
%% Credential-bearing networking values stay redacted even when a selective
%% import leaves their optional Inspectable implementation out of scope.
inspect_string(Headers = {'Net.HTTP.Headers', _}) ->
    unicode:characters_to_list(kex_intrinsic_nethttp:redactedHeaders(Headers));
inspect_string(URI = {'URI.URI', _}) ->
    unicode:characters_to_list(kex_intrinsic_uri:redacted(URI));
inspect_string(URL = {'URI.URL', _}) ->
    unicode:characters_to_list(kex_intrinsic_uri:redacted(URL));
inspect_string(X) when is_tuple(X), tuple_size(X) >= 1,
                       (element(1, X) =:= 'Just' orelse element(1, X) =:= 'Ok' orelse
                        element(1, X) =:= 'Error' orelse element(1, X) =:= 'Some') ->
    [Tag | Args] = tuple_to_list(X),
    atom_to_list(Tag) ++ "(" ++
        lists:join(", ", [inspect_string(A) || A <- Args]) ++ ")";
%% A record renders as `Tag { field: value, … }`, the same shape to_string/1
%% already produced — inspect_string/1 consulted only the VARIANT table, so
%% every record (prelude ones included, e.g. ParseError) fell through to the
%% raw tuple form showing its type tag as an atom.
inspect_string(X) when is_tuple(X), tuple_size(X) >= 2,
                       is_atom(element(1, X)) ->
    Tag = element(1, X),
    Arity = tuple_size(X) - 1,
    case lookup(kex_display_records, Tag) of
        %% Fields in declaration order, the record's own layout; the walker
        %% keeps the same order (recordFieldOrder in value.cxx).
        Fields when is_list(Fields), length(Fields) =:= Arity ->
            Pairs = lists:zip([atom_to_list(F) || F <- Fields],
                              lists:seq(2, tuple_size(X))),
            Body = [F ++ ": " ++ inspect_string(element(I, X)) || {F, I} <- Pairs],
            ?CYAN ++ atom_to_list(Tag) ++ ?RESET ++
                " { " ++ lists:join(", ", Body) ++ " }";
        _ -> inspect_tuple_string(X)
    end;
inspect_string(X) when is_tuple(X) -> inspect_tuple_string(X);
inspect_string(X) -> unicode:characters_to_list(to_string(X)).

%% A map literal writes an atom key bare — `{ a: 1 }` — so the atom's own colon
%% must not be doubled onto the `key: value` separator. `{ :a: 1 }` is not
%% syntax the parser accepts, which defeats the point of inspect ("the type as
%% it is written in source"). Non-atom keys render as themselves.
map_key_string(K) when is_atom(K), K =/= true, K =/= false, K =/= 'None',
                       K =/= 'Kex.Unit' ->
    ?GREEN ++ atom_name(K) ++ ?RESET;
map_key_string(K) -> inspect_string(K).

%% `()`, the value a `Void` function answers (Map's `each`), has no tag to look
%% up: it is the empty tuple, written as such.
inspect_tuple_string({}) -> "()";
inspect_tuple_string(X) ->
    Tag = element(1, X),
    Arity = tuple_size(X) - 1,
    case variant_metadata(Tag, Arity) of
        {Arity, _Owner} -> inspect_variant_string(X);
        _ ->
            "(" ++ lists:join(", ",
                [inspect_string(E) || E <- tuple_to_list(X)]) ++ ")"
    end.

nullary_type_name(X) ->
    case variant_metadata(X, 0) of
        {0, Owner} -> atom_to_list(Owner);
        _ ->
            case X of
                'Less' -> "Ordering";
                'Equal' -> "Ordering";
                'Greater' -> "Ordering";
                _ ->
                    %% An uppercase atom with no registered owner ADT is not
                    %% necessarily a constructor at all — a bare reference to
                    %% a MODULE name (`Bits`, with no call on it) lowers to
                    %% exactly this shape too, and "Variant" used to be
                    %% guessed here regardless. That is not a real Kex type:
                    %% every actual variant's type is its owning ADT
                    %% ("Ordering" for `Less`), never the word "Variant"
                    %% itself. "Atom" is the honest answer — it claims
                    %% nothing this code cannot back up — and is already
                    %% what a genuinely lowercase atom reports.
                    "Atom"
            end
    end.

%% variant_metadata/2 — {Arity, Owner} for a constructor of this tag and
%% arity, or undefined. A tag two types share (JSON's `InvalidEscape(String,
%% Integer)`, URI's nullary `InvalidEscape`) is registered under `{Tag,
%% Arity}` for each of them, as well as once under the bare tag, which only
%% one of them can own; the shape is what tells them apart.
variant_metadata(Tag, Arity) when is_atom(Tag) ->
    case lookup(kex_display_variants, {Tag, Arity}) of
        undefined -> lookup(kex_display_variants, Tag);
        Shape -> Shape
    end;
variant_metadata(_, _) -> undefined.

%% How a constructor shows: `On`, whatever module declares it ('Lamps.On').
constructor_name(Tag) ->
    lists:last(string:split(atom_to_list(Tag), ".", all)).

%% An atom's own text, or a nullary constructor's name.
atom_name(X) ->
    case variant_metadata(X, 0) of
        {0, _Owner} -> constructor_name(X);
        _ -> atom_to_list(X)
    end.

inspect_variant_string(X) ->
    [Tag | Args] = tuple_to_list(X),
    constructor_name(Tag) ++ "(" ++ lists:join(", ",
        [inspect_string(A) || A <- Args]) ++ ")".

%% A list's element type as the checker writes a list literal's: the distinct
%% element types in the order they first appear, joined into a union
%% (`["x", 1]` is a `[String | Integer]`), the walker's elementTypeName in
%% src/interpreter/value.cxx. Two that differ only in what one element could
%% show of a generic type's arguments (`Just(1)` and `None`) are one type.
list_type_name([]) -> "[?]";
list_type_name(Elements) ->
    Names = lists:foldl(fun(E, Acc) -> add_element_type(value_type_name(E), Acc) end,
                        [], Elements),
    "[" ++ lists:flatten(lists:join(" | ", lists:reverse(Names))) ++ "]".

add_element_type(Name, Seen) ->
    Base = type_base(Name),
    case lists:splitwith(fun(S) -> type_base(S) =/= Base end, Seen) of
        {_, []} -> [Name | Seen];
        {Before, [Same | After]} ->
            case lists:member($<, Same) of
                true -> Seen;
                false -> Before ++ [Name | After]
            end
    end.

type_base(Name) -> lists:takewhile(fun(C) -> C =/= $< end, Name).

value_type_name({'Stream', F}) when is_function(F) -> "Stream";
value_type_name(X) when is_pid(X) -> "Process";
value_type_name(X) when is_binary(X) -> "String";
value_type_name(X) when is_integer(X) -> "Integer";
value_type_name(X) when is_float(X) -> "Float";
value_type_name(true) -> "Bool";
value_type_name(false) -> "Bool";
value_type_name({'Sender', Pid, _Tag}) when is_pid(Pid) -> "Sender";
value_type_name({'Range', _, _}) -> "Range";
value_type_name({'Range', _, _, _}) -> "Range";
value_type_name({'Char', _}) -> "Char";
value_type_name({'Binary', Bin}) when is_binary(Bin) -> "Binary";
value_type_name(X) when is_list(X) -> list_type_name(X);
value_type_name(X) when is_map(X) -> "Map";
value_type_name({'Just', V}) -> "Optional<" ++ value_type_name(V) ++ ">";
value_type_name({'Some', V}) -> "Optional<" ++ value_type_name(V) ++ ">";
value_type_name({'Ok', V}) -> "Result<" ++ value_type_name(V) ++ ", ?>";
value_type_name({'Error', V}) -> "Result<?, " ++ value_type_name(V) ++ ">";
%% `()`: no tag to look up (the interpreter names it the same).
value_type_name({}) -> "Tuple";
value_type_name('Kex.Unit') -> "Void";
value_type_name(X) when is_tuple(X) ->
    Tag = element(1, X),
    Arity = tuple_size(X) - 1,
    case variant_metadata(Tag, Arity) of
        {Arity, Owner} -> atom_to_list(Owner);
        _ ->
            %% A record is a tagged tuple whose tag and field count match a
            %% registered layout; its type is the tag. Without this the REPL
            %% reported the lowered representation ("Tuple", or
            %% "Result<?, Tuple>") for every record.
            case is_atom(Tag) andalso lookup(kex_display_records, Tag) of
                Fields when is_list(Fields), length(Fields) =:= Arity ->
                    atom_to_list(Tag);
                _ -> "Tuple"
            end
    end;
%% A nullary constructor lowers to a bare atom, so its type has to come from
%% the variant registry — otherwise every one of them reported "Atom", and
%% containers holding them reported "[Atom]" / "Optional<Atom>".
value_type_name(X) when is_atom(X) -> nullary_type_name(X);
value_type_name(_) -> "Any".

%% Any Kex value as a Kex String VALUE (UTF-8 binary) — what `.to(String)`
%% and toString-style conversions return. to_string/1 below stays a charlist
%% because its output feeds io:format/iolists, not user code.
to_string_bin(X) when is_binary(X) -> X;
to_string_bin(X) -> unicode:characters_to_binary(to_string(X)).

%% Universal `value.to(String)` conversion. Keep the Optional construction
%% behind a runtime call so Core Erlang does not fold a subsequent
%% Just/None match and warn that the failure branch is unreachable.
to_string_optional(X) -> {'Just', to_string_bin(X)}.

%% Internal: convert any Kex value to a printable charlist.
to_string({'Stream', F}) when is_function(F) -> "<Stream>";
to_string(X) when is_pid(X) -> "#Process" ++ pid_to_list(X);
to_string({'Range', {'Char', A}, {'Char', B}}) -> [$', A, $', $., $., $', B, $'];
to_string({'Range', A, B}) -> to_string(A) ++ ".." ++ to_string(B);
%% A stepped range shows as it is written: `(1..10).by(2)`.
to_string({'Range', A, B, Step}) ->
    "(" ++ to_string({'Range', A, B}) ++ ").by(" ++ integer_to_list(Step) ++ ")";
to_string(X) when is_binary(X)  -> unicode:characters_to_list(X);
to_string({'Char', C})          -> [C];
%% A compound value shows as it inspects: what it holds is written the way
%% inspect writes it, strings in quotes (`["a"]`, `Error(Bad("x"))`). Only a
%% value on its own shows as its text. The walker's Value::toString is the same.
to_string(X) when is_list(X) -> inspect_plain(X);
% Kex's None is capitalized at the source level (an UpperIdentifier, like
% the interpreter's NoneValue prints as "None") — every other atom (Kex's
% own lowercase :atoms, true/false) prints as its literal name, so this
% needs its own clause before the general is_atom one below. A real,
% reproduced bug otherwise: IO.printLine(None) printed "none" under BEAM
% but "None" under the tree-walker.
to_string('None')               -> "None";
to_string('Kex.Unit')           -> "()";
to_string('true')               -> "true";
to_string('false')              -> "false";
% A Kex `:atom` literal (always lowercase-first — see the lexer) prints
% WITH its leading colon, matching src/interpreter/value.cxx's AtomValue
% toString (`":" + name`). Capitalized atoms are instead ADT nullary
% constructors (Just/Ok/Less/JsonNull/...) or type names, which print bare
% — so first-letter case is what distinguishes the two here. true/false
% (Kex booleans, handled just above) are the only lowercase atoms that are
% NOT `:atoms` and so are excluded. A real, reproduced bug otherwise: an
% atom argument interpolated into a string printed as `database` instead
% of `:database` (spec/optional_parens_do.kex).
to_string(X) when is_atom(X) ->
    S = atom_name(X),
    case lower_initial(S) of
        true -> atom_literal(S);
        false -> S
    end;
to_string(X) when is_integer(X) -> integer_to_list(X);
to_string(X) when is_float(X)   -> format_float(X);
to_string(X) when is_map(X) -> inspect_plain(X);
to_string({'Binary', Bin}) when is_binary(Bin) ->
    "#Binary<" ++ integer_to_list(byte_size(Bin)) ++ " bytes>";
to_string(X) when is_tuple(X) -> inspect_plain(X);
% A function shows as the walker shows one: nothing a program could read in
% its Erlang form (`#Fun<Kex.Factory.0.50542265>`) is the same on both.
to_string(F) when is_function(F) -> "<function>";
to_string(X)                    -> lists:flatten(io_lib:format("~p", [X])).

%% Float display — the same algorithm as src/interpreter/value.cxx's
%% formatFloat, digit for digit, since the spec suite diffs walker output
%% against BEAM output. Both render the shortest digit string that reads back
%% as the same double; neither can use its platform default, because
%% `float_to_list(X, [short])` spells 2000000.0 as "2.0e6" while C++'s
%% shortest `to_chars` spells it "2e+06".
%% Signed zero, without arithmetic — `1.0 / 0.0` is a badarith on BEAM.
format_float(X) when X == 0.0 ->
    case float_to_list(X, [short]) of
        [$- | _] -> "-0.0";
        _        -> "0.0"
    end;
format_float(X) ->
    S = float_to_list(X, [short]),
    {Sign, Rest} = case S of
        [$- | R] -> {"-", R};
        _        -> {"", S}
    end,
    %% Reduce to `Digits * 10^Power`, the one shape both backends agree on
    %% regardless of how their shortest-round-trip primitive spelled it.
    {MantS, Exp0} = case string:split(Rest, "e") of
        [M, E] -> {M, list_to_integer(E)};
        [M]    -> {M, 0}
    end,
    {Whole, Frac} = case string:split(MantS, ".") of
        [W, F] -> {W, F};
        [W]    -> {W, ""}
    end,
    %% Canonicalize, so "20 * 10^5" and "2 * 10^6" render identically.
    {Digits, Power} = strip_trailing_zeros(Whole ++ Frac, Exp0 - length(Frac)),
    Mag = abs(X),
    case Mag < 1.0e-4 orelse Mag >= 1.0e16 of
        true  -> Sign ++ sci_float(Digits, Power);
        false -> Sign ++ plain_float(Digits, Power)
    end.

strip_trailing_zeros(Digits, Power) when length(Digits) > 1 ->
    case lists:last(Digits) of
        $0 -> strip_trailing_zeros(lists:droplast(Digits), Power + 1);
        _  -> {Digits, Power}
    end;
strip_trailing_zeros(Digits, Power) ->
    {Digits, Power}.

sci_float([D | Rest], Power) ->
    Frac = case Rest of
        [] -> "0";
        _  -> Rest
    end,
    [D] ++ "." ++ Frac ++ "e" ++ integer_to_list(Power + length(Rest)).

plain_float(Digits, Power) when Power >= 0 ->
    %% Whole number — keep it visibly a float ("2" -> "2000000.0").
    Digits ++ lists:duplicate(Power, $0) ++ ".0";
plain_float(Digits, Power) ->
    Shift = -Power,
    case length(Digits) > Shift of
        true ->
            {W, F} = lists:split(length(Digits) - Shift, Digits),
            W ++ "." ++ F;
        false ->
            "0." ++ lists:duplicate(Shift - length(Digits), $0) ++ Digits
    end.


%% ENV — a real Map<String,String> value (see
%% src/interpreter/stdlib/env.cxx), a snapshot of the process environment.
%% Built fresh on every reference (matches how ENV is compiled — see
%% core_erlang.cxx's UpperIdentifier handling) rather than once at startup;
%% cheap enough, and avoids needing a global to seed.
%% The environment as Kex sees it: the real one, with Mock.ENV's overlay
%% applied. Read per call rather than snapshotted so a mock set mid-run takes
%% effect, which is what a test expects.
env_map() ->
    Base = maps:from_list([split_env_entry(E) || E <- os:getenv()]),
    Overlay = case erlang:get(kex_mock_env) of undefined -> #{}; M -> M end,
    Unset = case erlang:get(kex_mock_env_unset) of undefined -> []; L -> L end,
    maps:without(Unset, maps:merge(Base, Overlay)).

split_env_entry(E) ->
    case string:split(E, "=") of
        [K, V] -> {unicode:characters_to_binary(K), unicode:characters_to_binary(V)};
        [K]    -> {unicode:characters_to_binary(K), <<>>}
    end.

%% A Kex atom as it is written: `:name` (or `:b@localhost`) when a bare atom
%% can spell it, and `:"b@host.example.com"` when it takes the quoted form (the lexer's
%% lexAtom / lexQuotedAtom). Matches the walker's AtomValue display.

%% Case as the lexer reads it (src/common/name_case.hxx): Unicode letter
%% categories, not just ASCII, so `:árvíz` is an atom spelled bare and `Φ` a
%% constructor's name, as they are in source.
%% `unicode_util:category/1` is newer than OTP 27, which Kex supports; where it
%% is missing, case mapping says whether a letter is uppercase (`Φ` lowercases
%% to `φ`), and any character outside ASCII counts as a letter, as the lexer
%% takes one in a name.
is_letter(C) ->
    case has_categories() of
        true -> element(1, unicode_util:category(C)) =:= letter;
        false -> C >= 128
    end.

has_categories() ->
    _ = code:ensure_loaded(unicode_util),
    erlang:function_exported(unicode_util, category, 1).

upper_initial([C | _]) when C < 128 -> C >= $A andalso C =< $Z;
upper_initial([C | _]) ->
    case has_categories() of
        true -> unicode_util:category(C) =:= {letter, uppercase};
        false -> string:lowercase([C]) =/= [C]
    end;
upper_initial([]) -> false.

lower_initial([C | _]) when C < 128 -> C >= $a andalso C =< $z;
lower_initial([C | _] = S) -> is_letter(C) andalso not upper_initial(S);
lower_initial([]) -> false.
atom_literal(S) ->
    Bare = lists:all(fun(C) -> (C >= $a andalso C =< $z) orelse
                              (C >= $A andalso C =< $Z) orelse
                              (C >= $0 andalso C =< $9) orelse
                              C =:= $_ orelse C =:= $@ orelse
                              (C >= 128 andalso is_letter(C))
                     end, S)
           andalso lists:last(S) =/= $@
           andalso string:find(S, "@@") =:= nomatch,
    case Bare of
        true -> [$: | S];
        false -> ":\"" ++ escape_literal(S, $") ++ "\""
    end.

%% The characters of a Kex literal quoted by Quote (`"` for a String, `'` for
%% a Char), with the lexer's escape set: the quote, a backslash and the
%% control characters are escaped, and so is a `$` opening an interpolation.
%% The same rule as kex::escapedLiteral (src/common/string_utils.hxx).
escape_literal(Chars, Quote) -> escape_literal(Chars, Quote, []).

escape_literal([], _Quote, Acc) -> lists:reverse(Acc);
escape_literal([$\\ | T], Q, Acc) -> escape_literal(T, Q, "\\\\" ++ Acc);
escape_literal([$\n | T], Q, Acc) -> escape_literal(T, Q, "n\\" ++ Acc);
escape_literal([$\r | T], Q, Acc) -> escape_literal(T, Q, "r\\" ++ Acc);
escape_literal([$\t | T], Q, Acc) -> escape_literal(T, Q, "t\\" ++ Acc);
escape_literal([27 | T], Q, Acc) -> escape_literal(T, Q, "e\\" ++ Acc);
escape_literal([0 | T], Q, Acc) -> escape_literal(T, Q, "0\\" ++ Acc);
escape_literal([Q | T], Q, Acc) -> escape_literal(T, Q, [Q, $\\ | Acc]);
escape_literal([$$, ${ | T], $" = Q, Acc) -> escape_literal(T, Q, "{$\\" ++ Acc);
escape_literal([C | T], Q, Acc) when C < 16#20; C =:= 16#7F ->
    Hex = string:right(integer_to_list(C, 16), 2, $0),
    escape_literal(T, Q, lists:reverse("\\x" ++ Hex) ++ Acc);
escape_literal([C | T], Q, Acc) -> escape_literal(T, Q, [C | Acc]).

%% The reference in a sender's tag: `[alias | Ref]` on OTP 24+, else the bare
%% reference.
ref_text([_ | Ref]) when is_reference(Ref) -> ref_to_list(Ref);
ref_text(Ref) when is_reference(Ref) -> ref_to_list(Ref);
ref_text(Other) -> lists:flatten(io_lib:format("~p", [Other])).
