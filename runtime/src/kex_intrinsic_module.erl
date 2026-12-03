-module(kex_intrinsic_module).
%% `X.module` on BEAM (#857, #856): the compiler hands over what it knows of
%% the module (its public functions, each with the intrinsics it reaches), and
%% this judges each intrinsic against the runtime that is actually loaded. An
%% intrinsic is supported when its `kex_intrinsic_*` module exports it, and,
%% where that module has a probe (`kex_probe/1`), the probe says it is usable
%% now. An interop call (`BEAM.lists.reverse/1`) is supported when that
%% Erlang function exists. Nothing here lists features.
-export([describe/2, supports/2, usable/1, missing_application/1]).

describe(Name, Entries) ->
    Judged = [{{'Kex.FunctionInfo', F, A, S}, first_unavailable(Reached)}
              || {F, A, S, Reached} <- Entries],
    Functions = [Info || {Info, _} <- Judged],
    Missing = [{Info, Why} || {Info, {unavailable, Why}} <- Judged],
    WhyNot = case Missing of
                 [] -> 'None';
                 [{_, Why} | _] -> {'Just', Why}
             end,
    {'Kex.Module', Name, Functions, Missing =:= [], WhyNot, [Info || {Info, _} <- Missing]}.

supports({'Kex.Module', _, _, _, _, Unsupported}, Name) ->
    not lists:any(fun({'Kex.FunctionInfo', F, _, _}) -> F =:= Name end, Unsupported).

%% Whether each probed intrinsic, as {Module, Function}, is usable now: what
%% a literal `X.module.supports?(&.f)` folds to when the backend implements
%% everything `f` reaches and some of it asks the environment.
usable(Probes) ->
    lists:all(fun({Module, Function}) ->
                      code:ensure_loaded(Module),
                      probe(Module, Function) =:= ok
              end, Probes).

%% The first application of `Apps` this node cannot load, or `none`: a probe's
%% building block.
missing_application([]) -> none;
missing_application([App | Rest]) ->
    case code:lib_dir(App) of
        {error, _} -> App;
        _ -> missing_application(Rest)
    end.

first_unavailable([]) -> ok;
first_unavailable([Entry | Rest]) ->
    case reached(Entry) of
        skip -> first_unavailable(Rest);
        {ok, Reached} ->
            case unavailable(Reached) of
                ok -> first_unavailable(Rest);
                Unavailable -> Unavailable
            end
    end.

%% An intrinsic reached only under some backend: `@Interpreter X` under that
%% one, `@!Interpreter X` under every other.
reached(<<"@!", Rest/binary>>) ->
    [Backend, Name] = binary:split(Rest, <<" ">>),
    case Backend of
        <<"Beam">> -> skip;
        _ -> {ok, Name}
    end;
reached(<<"@", Rest/binary>>) ->
    [Backend, Name] = binary:split(Rest, <<" ">>),
    case Backend of
        <<"Beam">> -> {ok, Name};
        _ -> skip
    end;
reached(Name) -> {ok, Name}.

unavailable(Reached) ->
    [Path, ArityText] = binary:split(Reached, <<"/">>),
    Arity = binary_to_integer(ArityText),
    {Owner, Function} = split_last(Path),
    case Owner of
        <<"BEAM.", Module/binary>> ->
            case exported(binary_to_atom(Module, utf8), Function, Arity) of
                true -> ok;
                false -> {unavailable, <<"the BEAM has no function ", Module/binary, ":",
                                         Function/binary>>}
            end;
        Category ->
            Module = binary_to_atom(<<"kex_intrinsic_", (string:lowercase(Category))/binary>>, utf8),
            case exported(Module, Function, Arity) of
                false -> {unavailable, <<"the BEAM runtime has no intrinsic ", Path/binary>>};
                true -> probe(Module, binary_to_atom(Function, utf8))
            end
    end.

split_last(Path) ->
    Parts = binary:split(Path, <<".">>, [global]),
    {Owner, [Function]} = lists:split(length(Parts) - 1, Parts),
    {iolist_to_binary(lists:join(<<".">>, Owner)), Function}.

exported(Module, Function, Arity) ->
    case code:ensure_loaded(Module) of
        {module, Module} ->
            erlang:function_exported(Module, binary_to_atom(Function, utf8), Arity);
        _ -> false
    end.

probe(Module, Function) ->
    case erlang:function_exported(Module, kex_probe, 1) of
        true ->
            case Module:kex_probe(Function) of
                ok -> ok;
                {unavailable, Why} -> {unavailable, Why}
            end;
        false -> ok
    end.
