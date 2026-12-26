%% Kex.Intrinsic.Fun — function-application primitives.
%%
%% applyItem/2 is the auto-splat used by Enumerable's default HOFs: a block may
%% be written `{ |x| }` over elements (List/Range) or `{ |k, v| }` over pairs
%% (Map). When the item is a 2-tuple and the block takes 2 args, spread it.
%%
%% applyIndexed/3 is the same idea for the indexed HOFs (eachIndexed /
%% mapIndexed). The index is always the LAST argument, so `|entry, I|` gets the
%% whole item and `|K, V, I|` gets a Map entry spread. A 1-arity block ignores
%% the index.
-module(kex_intrinsic_fun).
-export([applyFlexible/2, applyItem/2, applyIndexed/3, applyPredicate/2, truthy/1,
         patternMismatch/2, located/2, located/3, placed/2, internalError/2,
         convertTo/2, convertTo/3, items/1, threadState/3, threadStates/3]).

%% How many frames of a trace internalError/2 shows.
-define(SHOWN_FRAMES, 6).

%% The modules that start a program, whose frames internalError/2 leaves out.
-define(RUNNER_MODULES, [erl_eval, init, escript, kex_escript]).

%% A statement passing a block that reassigns variables of the code it is
%% written in, for a callee the compiler did not copy (ir/passes/specialize):
%% `Block` takes those variables' values after its own arguments and answers
%% {Value, State}; `Statement` runs the call, given the block as the callee
%% calls it. The state lives in this process's dictionary for the call.
%% Answers {StatementValue, FinalState}.
threadState(Block, Initial, Statement) ->
    threadStates([Block], Initial, Statement).

%% The same for a statement passing several such blocks (`xs.map { … }.each
%% { … }`, each reassigning): every block takes the union of their variables
%% and they share one state, so each sees what the one before it left, in the
%% order the callees run them. `Statement` takes the blocks in `Blocks`' order.
threadStates(Blocks, Initial, Statement) ->
    Key = make_ref(),
    put(Key, Initial),
    Called = [stateStep(Block, Key) || Block <- Blocks],
    try apply(Statement, Called) of
        Value -> {Value, get(Key)}
    after
        erase(Key)
    end.

stateStep(Block, Key) ->
    {arity, Arity} = erlang:fun_info(Block, arity),
    Step = fun(Args) ->
        {Value, State} = apply(Block, Args ++ [get(Key)]),
        put(Key, State),
        Value
    end,
    case Arity - 1 of
        0 -> fun() -> Step([]) end;
        1 -> fun(A) -> Step([A]) end;
        2 -> fun(A, B) -> Step([A, B]) end;
        3 -> fun(A, B, C) -> Step([A, B, C]) end;
        4 -> fun(A, B, C, D) -> Step([A, B, C, D]) end;
        5 -> fun(A, B, C, D, E) -> Step([A, B, C, D, E]) end;
        6 -> fun(A, B, C, D, E, F) -> Step([A, B, C, D, E, F]) end
    end.

%% A `Type` VALUE names its target too: `x.to(Type.of(y))`. Its name is a
%% binary, so it routes back through the atom-keyed clauses below.
%% The common targets by their name, without making an atom of it first.
convertTo(V, {'Type', <<"Integer">>, _Args, _Pure}) -> kex_intrinsic_number:to_integer(V);
convertTo(V, {'Type', <<"Float">>, _Args, _Pure}) -> kex_intrinsic_number:to_float(V);
convertTo(V, {'Type', <<"String">>, _Args, _Pure}) -> convertTo(V, 'String');
convertTo(V, {'Type', Name, _Args, _Pure}) -> convertTo(V, binary_to_atom(Name, utf8));
convertTo({'Binary', V}, 'String') ->
    case unicode:characters_to_binary(V, utf8, utf8) of
        Valid when is_binary(Valid) -> {'Just', Valid};
        _ -> 'None'
    end;
convertTo(V, 'String') -> kex_io:to_string_optional(V);
convertTo(V, 'Integer') -> kex_intrinsic_number:to_integer(V);
convertTo(V, 'Float') -> kex_intrinsic_number:to_float(V);
%% A Bool is its own; nothing else is one (no text is read as a Bool).
convertTo(V, 'Bool') when is_boolean(V) -> {'Just', V};
convertTo(_, 'Bool') -> 'None';
%% A sized integer takes an Integer inside its range and answers None for
%% anything else, alike for every width (the walker's sizedIntegerRange).
convertTo(V, T) when T =:= 'Byte'; T =:= 'UInt8'; T =:= 'UInt16'; T =:= 'UInt32';
                     T =:= 'UInt64'; T =:= 'Int8'; T =:= 'Int16'; T =:= 'Int32';
                     T =:= 'Int64' ->
    {Low, High} = sized_range(T),
    case is_integer(V) andalso V >= Low andalso V =< High of
        true -> {'Just', V};
        false -> 'None'
    end;
convertTo(V, 'Binary') when is_binary(V) -> {'Just', {'Binary', V}};
convertTo({'Binary', V}, 'Binary') -> {'Just', {'Binary', V}};
convertTo({'Range', _, _} = Range, 'List') -> {'Just', kex_intrinsic_range:items(Range)};
convertTo({'Range', _, _, _} = Range, 'List') -> {'Just', kex_intrinsic_range:items(Range)};
convertTo(V, 'List') when is_list(V) -> {'Just', V};
%% Runtime-tagged values are not tuples, even though they are tuples here —
%% the walker keeps them as separate types and answers None. They are never
%% in the record/variant registries, so they need their own clauses.
convertTo({'Binary', _}, 'List') -> 'None';
convertTo({'Char', _}, 'List') -> 'None';
convertTo({'Stream', _}, 'List') -> 'None';
convertTo({'Feed', _}, 'List') -> 'None';
convertTo({'Type', _, _, _}, 'List') -> 'None';
convertTo({'FileHandle', _, _}, 'List') -> 'None';
convertTo({'MockFileHandle', _}, 'List') -> 'None';
convertTo({'Server', _, _}, 'List') -> 'None';
%% A tuple converts to its elements. Records and variants stay None, or
%% their tag leaks in as an element: records use the same registry guard as
%% spreadable/2, and variants match a registered tag AND arity the way
%% kex_io:inspect_tuple_string/1 does.
convertTo(V, 'List') when is_tuple(V) ->
    case is_record_term(V) orelse is_variant_term(V) of
        true -> 'None';
        false -> {'Just', tuple_to_list(V)}
    end;
%% `"ok".to(Atom)` finds an atom that already EXISTS and never makes one:
%% atoms are never freed, so creating them from untrusted text can exhaust the
%% atom table. `Atom.from` is the creating form.
convertTo(V, 'Atom') when is_binary(V) ->
    try binary_to_existing_atom(V, utf8) of
        Atom -> {'Just', Atom}
    catch error:badarg -> 'None'
    end;
convertTo(V, 'Atom') when is_atom(V), V =/= true, V =/= false, V =/= 'None',
                          V =/= 'Kex.Unit' ->
    {'Just', V};
%% A distinct type is erased to its backing type, and converts as that does.
convertTo(V, T) when is_atom(T) ->
    case kex_intrinsic_type:distinct_backing(T) of
        none -> 'None';
        Backing -> convertTo(V, Backing)
    end;
convertTo(_, _) -> 'None'.

sized_range('Byte') -> {0, 255};
sized_range('UInt8') -> {0, 255};
sized_range('UInt16') -> {0, 65535};
sized_range('UInt32') -> {0, 4294967295};
sized_range('UInt64') -> {0, 18446744073709551615};
sized_range('Int8') -> {-128, 127};
sized_range('Int16') -> {-32768, 32767};
sized_range('Int32') -> {-2147483648, 2147483647};
sized_range('Int64') -> {-9223372036854775808, 9223372036854775807}.

%% Base-aware Integer <-> String, `.to(String, radix: 16)`. Only that pair is
%% base dependent; anything else with a radix is a conversion that was not
%% meant, so it fails rather than silently ignoring the base.
convertTo(V, {'Type', Name, _Args, _Pure}, Radix) ->
    convertTo(V, binary_to_atom(Name, utf8), Radix);
convertTo(V, 'String', Radix)
  when is_integer(V), is_integer(Radix), Radix >= 2, Radix =< 36 ->
    %% integer_to_list/2 uppercases digits above 9; the walker's GMP get_str
    %% lowercases them, and the two have to agree.
    {'Just', unicode:characters_to_binary(string:lowercase(integer_to_list(V, Radix)))};
convertTo(V, 'Integer', Radix) when is_binary(V) ->
    case kex_intrinsic_integer:parse_in_base(V, Radix) of
        {ok, N} -> {'Just', N};
        error   -> 'None'
    end;
convertTo(_, _, _) -> 'None'.

%% A Kex call of a function VALUE whose arity differs from the argument count.
%% Emitted code tries `apply F(Args...)` first when `is_function(F, N)` holds;
%% this is the other case. A captured partial application (`~greet("Hello")`)
%% is one fun over every remaining argument, the shape Erlang callers such as
%% the HTTP server expect, so Kex code that fills it in over several calls
%% lands here:
%%
%%   - fewer arguments than the fun takes: a fun over the rest;
%%   - more: apply what it takes, then apply its result to the rest (a
%%     function returning a function, called with both groups at once).
%%
%% A value that is not a fun is applied anyway, so it fails as `badfun` just as
%% a direct call would.
applyFlexible(F, Args) when is_function(F) ->
    {arity, N} = erlang:fun_info(F, arity),
    Count = length(Args),
    if
        Count =:= N -> erlang:apply(F, Args);
        %% One tuple for a block of as many parameters is spread across them,
        %% as the walker does and as applyItem already did for the list HOFs.
        %% Generic stdlib code such as Optional's and Result's `map` calls the
        %% block with one value, so `found.map { |name, _| name }` came back as
        %% a partial application (or a function_clause from `flatMap`).
        Count =:= 1, N > 1 ->
            [Only] = Args,
            case spreadable(Only, N) of
                true -> erlang:apply(F, tuple_to_list(Only));
                false -> partial(F, Args, N - Count)
            end;
        %% A block of no parameters ignores what it is handed (`3.times { … }`),
        %% unless what it answers is a function to feed the arguments to.
        N =:= 0 ->
            case F() of
                G when is_function(G) -> applyFlexible(G, Args);
                Value -> Value
            end;
        Count > N ->
            {Now, Rest} = lists:split(N, Args),
            applyFlexible(erlang:apply(F, Now), Rest);
        true -> partial(F, Args, N - Count)
    end;
applyFlexible(F, Args) ->
    erlang:apply(F, Args).

%% Erlang funs have a fixed arity, so the remaining count picks the clause.
partial(F, Got, 1) -> fun(A) -> erlang:apply(F, Got ++ [A]) end;
partial(F, Got, 2) -> fun(A, B) -> erlang:apply(F, Got ++ [A, B]) end;
partial(F, Got, 3) -> fun(A, B, C) -> erlang:apply(F, Got ++ [A, B, C]) end;
partial(F, Got, 4) -> fun(A, B, C, D) -> erlang:apply(F, Got ++ [A, B, C, D]) end;
partial(F, Got, 5) -> fun(A, B, C, D, E) -> erlang:apply(F, Got ++ [A, B, C, D, E]) end;
partial(F, Got, 6) ->
    fun(A, B, C, D, E, G) -> erlang:apply(F, Got ++ [A, B, C, D, E, G]) end;
partial(F, Got, _) ->
    erlang:error({badarity, {F, Got}}).

%% A block of one parameter takes the whole item, whatever it is: nothing to
%% look up. This is the case nearly every `map`, `filter` and `each` is, once
%% per element.
applyItem(F, Item) when is_function(F, 1) ->
    F(Item);
applyItem(F, Item) ->
    {arity, N} = erlang:fun_info(F, arity),
    case spreadable(Item, N) of
        true  -> erlang:apply(F, tuple_to_list(Item));
        false -> F(Item)
    end.

applyIndexed(F, Item, _I) when is_function(F, 1) ->
    F(Item);
applyIndexed(F, Item, I) ->
    {arity, N} = erlang:fun_info(F, arity),
    case spreadable(Item, N - 1) of
        true -> erlang:apply(F, tuple_to_list(Item) ++ [I]);
        false when N =:= 1 -> F(Item);
        false -> F(Item, I)
    end.

%% A value a `let` pattern does not match (`let Ok(x) = ...` handed an
%% `Error`): a fault that says what the value was, as the walker's does.
patternMismatch(Where, Value) ->
    Shown = unicode:characters_to_binary(kex_io:inspect_plain(Value)),
    erlang:error(<<Where/binary, "runtime error: pattern mismatch — got "/utf8, Shown/binary>>).

%% A fault's reason as it leaves a call the program wrote into library code
%% (the emitter's locatedCall, Call::faultSite in src/ir/ir.hxx): one that
%% names no place yet (`Math.sqrt: undefined result (NaN)`, or a fault raised
%% inside the stdlib, `runtime error: division by zero`) names the call's,
%% `app.kex:3:5: runtime error: Math.sqrt: undefined result (NaN)`, as the
%% walker's Evaluator::locatedFault does. One that names a place already, from
%% a call further in, and a failed `assert`, which the testing DSL reports with
%% its case, are left as they are. Only ever called on a fault. The site comes
%% as the list of its UTF-8 bytes, which is far less code to emit at every
%% call than a binary literal.
located(<<"assertion failed", _/binary>> = Reason, _Site) ->
    Reason;
located(Reason, Site) when is_list(Site) ->
    located(Reason, list_to_binary(Site));
located(Reason, Site) ->
    case re:run(Reason, "^.*?:[0-9]+:[0-9]+: runtime error: ", [{capture, none}]) of
        match -> Reason;
        nomatch -> <<Site/binary, ": runtime error: ", (unplaced(Reason))/binary>>
    end.

%% As located/2, for a call that kept its try because it may be a tail call
%% (the emitter's locatedCall): a call further in that carried its site as
%% its line, still on the stack in Trace, names the place first, as its own
%% try used to.
located(Reason, Site, Trace) ->
    case placedAlready(Reason) of
        true -> Reason;
        false ->
            case innermostSite(Trace) of
                none -> located(Reason, Site);
                Inner -> located(Reason, Inner)
            end
    end.

%% A fault's reason as a `rescue`, a program's runner or the test runner
%% catches it: one that names no place yet is given the site of the innermost
%% call the program wrote into library code that was still running, read off
%% Trace (the emitter's atSite), as located/2 does. A fault from code no such
%% call was running, and anything other than a String, is left as it is.
placed(Reason, Trace) when is_binary(Reason) ->
    case placedAlready(Reason) of
        true -> Reason;
        false ->
            case innermostSite(Trace) of
                none -> Reason;
                Site -> located(Reason, Site)
            end
    end;
placed(Reason, _Trace) ->
    Reason.

%% What a program's runner says of a fault that is no Kex failure (a raw BEAM
%% error such as `function_clause`, which the checker or codegen should have
%% stopped): the reason, the place in the program the innermost call it wrote
%% was at, and the top frames of Trace, so the report says where it happened.
internalError(Fault, Trace) ->
    Site = case innermostSite(Trace) of
        none -> [];
        Place -> [<<"\n  at ">>, Place]
    end,
    Frames = [[<<"\n  in ">>, frame(Frame)] || Frame <- lists:sublist(ownFrames(Trace), ?SHOWN_FRAMES)],
    unicode:characters_to_binary(
        [<<"Internal error: ">>, io_lib:format("~tp", [Fault]), Site, Frames]).

frame({Module, Function, Arity, Location}) ->
    Count = case is_list(Arity) of
        true -> length(Arity);
        false -> Arity
    end,
    Called = io_lib:format("~tw:~tw/~w", [Module, Function, Count]),
    case {proplists:get_value(file, Location), proplists:get_value(line, Location)} of
        {File, Line} when is_list(File), is_integer(Line) ->
            [Called, io_lib:format(" (~ts:~w)", [File, Line])];
        _ -> Called
    end;
frame(Other) ->
    io_lib:format("~tp", [Other]).

placedAlready(<<"assertion failed", _/binary>>) -> true;
placedAlready(Reason) when is_binary(Reason) ->
    re:run(Reason, "^.*?:[0-9]+:[0-9]+: runtime error: ", [{capture, none}]) =:= match;
placedAlready(_) -> true.

%% The site of the innermost frame in Trace that a Kex module's call carried
%% as its line ('__kexSites'/0 numbers them), among the frames inside the
%% catcher. A trace goes on past the catcher, into its callers, whose sites
%% are calls the fault never left: those are the frames the catcher's own
%% stack ends with, and are cut off first.
innermostSite(Trace) ->
    {current_stacktrace, Here} = erlang:process_info(self(), current_stacktrace),
    Callers = case lists:dropwhile(fun({M, _, _, _}) -> M =:= ?MODULE end, Here) of
        [_Catcher | Rest] -> Rest;
        [] -> []
    end,
    firstSite(inside(Trace, Callers)).

%% The frames of Trace the program ran: those of the modules that start it (the
%% `-eval` runner's `erl_eval` and `init`, an escript's) are dropped.
ownFrames(Trace) ->
    [Frame || {Module, _, _, _} = Frame <- Trace, not lists:member(Module, ?RUNNER_MODULES)].

inside(Trace, []) ->
    Trace;
inside(Trace, Callers) ->
    inside(Trace, Callers, []).

inside([], _Callers, Kept) ->
    lists:reverse(Kept);
inside([Frame | Rest], Callers, Kept) ->
    case Rest =/= [] andalso sameStart(Rest, Callers) of
        true -> lists:reverse([Frame | Kept]);
        false -> inside(Rest, Callers, [Frame | Kept])
    end.

%% Two traces that agree as far as the shorter goes, both cut at the VM's
%% backtrace depth.
sameStart([], _) -> true;
sameStart(_, []) -> true;
sameStart([{M, F, A, L} | As], [{M, F, B, L} | Bs]) when is_integer(A), A =:= B -> sameStart(As, Bs);
sameStart(_, _) -> false.

firstSite([]) ->
    none;
firstSite([{Module, _, _, Location} | Rest]) ->
    case proplists:get_value(line, Location) of
        Line when is_integer(Line), Line > 0 ->
            case erlang:function_exported(Module, '__kexSites', 0) of
                true ->
                    Sites = Module:'__kexSites'(),
                    case Line =< tuple_size(Sites) of
                        true -> list_to_binary(element(Line, Sites));
                        false -> firstSite(Rest)
                    end;
                false -> firstSite(Rest)
            end;
        _ -> firstSite(Rest)
    end.

unplaced(<<"runtime error: ", Message/binary>>) -> Message;
unplaced(Message) -> Message.

%% Kex truthiness (Crystal semantics): only
%% `false`, `None` and `()` are falsy — every other value is truthy. The tree
%% walker has always worked this way; without this the BEAM predicates below
%% demanded a real boolean and died with `bad_filter`/`case_clause` on a block
%% that returned, say, an `Optional`.
truthy(false) -> false;
truthy('None') -> false;
truthy('Kex.Unit') -> false;
truthy(_) -> true.

%% applyItem/2 for a value used as a CONDITION rather than kept.
applyPredicate(F, Item) -> truthy(applyItem(F, Item)).

%% Should `Item` be spread across a block of `N` parameters?
%%
%% Only a genuine tuple of exactly N elements, and only for N > 1 — a
%% single-parameter block always receives the whole item.
%%
%% RECORDS AND VARIANTS ARE EXCLUDED, and that is the whole subtlety: a record
%% is also a tuple here (`{'Point', 1, 2}`), so without the check a
%% two-parameter block over a list of one-field records got the tag and the
%% field rather than an error. The walker has RecordValue and TupleValue as
%% separate types and rejects it, so this was a silent backend divergence.
%% Variants (`{'Ok', 1}`) are the same: the walker spreads only TupleValue, so
%% `[Ok(1)].map { |tag, v| ... }` must not hand the tag to the first parameter.
%% The registries kex_io:register_display/2 fills are what make these
%% distinguishable at all — a bare `{a, 1}` and a record are otherwise the
%% same term.
spreadable(Item, N) when is_tuple(Item), N > 1, tuple_size(Item) =:= N ->
    not is_record_term(Item) andalso not is_variant_term(Item);
spreadable(_, _) ->
    false.

is_record_term(Item) ->
    case element(1, Item) of
        Tag when is_atom(Tag) ->
            kex_io:lookup(kex_display_records, Tag) =/= undefined;
        _ ->
            false
    end.

is_variant_term(Item) ->
    Arity = tuple_size(Item) - 1,
    case kex_io:variant_metadata(element(1, Item), Arity) of
        {Arity, _} -> true;
        _ -> false
    end.

%% Normalize an Enumerable receiver to the item representation used by Kex
%% callbacks. Maps yield {Key, Value} pairs, a String its Chars, a Range its
%% items.
items(M) when is_map(M) -> kex_intrinsic_map:pairs(M);
items(S) when is_binary(S) -> kex_intrinsic_string:chars(S);
items(L) -> kex_intrinsic_list:as_list(L).
