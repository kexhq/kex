%% Kex.Intrinsic.Map — BEAM primitive backend for the map intrinsics.
%%
%% Maps are unordered; keys/values/entries expose a deterministic CANONICAL
%% order (sorted by key) because plain Erlang map order is non-deterministic
%% across VM invocations. The tree-walker sorts identically (src/interpreter/
%% stdlib/map.cxx). Receiver is the first argument.
%%
%% Two keys are one when Kex `==` holds between them: 1 and 1.0, 0.0 and -0.0,
%% `1.minute` and `60.second`, also inside a list or a tuple. Erlang's maps
%% compare keys exactly, so an entry is stored under its key's canonical/1
%% form. The key as it was written is kept beside the value when it is another
%% term: `#{1 => {'$kex_key', 1.0, V}}` is `{ 1.0: V }`. Nearly every key is
%% its own canonical form, and its entry is a plain `#{K => V}`.
%%
%% Whatever reads the entries of a Kex map goes through this module: `maps`
%% shows the stored form. Only a map whose keys are all strings or atoms, such
%% as one of options, may be read with `maps`.
-module(kex_intrinsic_map).
-export(['keys'/1, 'values'/1, 'entries'/1, 'merge'/2, 'has?'/2, 'put'/3, 'delete'/2,
          fromEntries/1, 'count'/1, 'get'/2, 'getWithDefault'/3]).
-export([canonical/1, value/1, pairs/1, toErlang/1, fromErlang/1]).

-define(IS_EXACT(K), (is_integer(K) orelse is_binary(K) orelse is_atom(K))).

%% The one term that stands for every key `==` to K.
canonical(K) when ?IS_EXACT(K) -> K;
canonical(K) when is_float(K) -> number(K);
canonical(K) ->
    case is_canonical(K) of
        true -> K;
        false -> rebuilt(K)
    end.

%% A whole Float is its Integer, which makes -0.0 and 0.0 one too.
number(K) ->
    case trunc(K) of
        I when I == K -> I;
        _ -> K
    end.

is_canonical(K) when ?IS_EXACT(K) -> true;
is_canonical(K) when is_float(K) -> trunc(K) /= K;
is_canonical({A, B}) -> is_canonical(A) andalso is_canonical(B);
is_canonical({'Measure', _, _, {'Unit', _, _, _}}) -> false;
is_canonical(K) when is_tuple(K) -> elements_canonical(K, tuple_size(K));
is_canonical([H | T]) -> is_canonical(H) andalso is_canonical(T);
is_canonical(K) when is_map(K) -> lists:all(fun is_canonical/1, maps:values(K));
is_canonical(_) -> true.

elements_canonical(_, 0) -> true;
elements_canonical(K, I) -> is_canonical(element(I, K)) andalso elements_canonical(K, I - 1).

rebuilt({'Measure', Quantity, _, {'Unit', _, Dimension, _}}) ->
    {'Measure', Dimension, canonical(Quantity)};
rebuilt(K) when is_tuple(K) -> list_to_tuple([canonical(E) || E <- tuple_to_list(K)]);
rebuilt([H | T]) -> [canonical(H) | canonical(T)];
rebuilt(K) when is_map(K) -> maps:map(fun(_, Stored) -> canonical(value(Stored)) end, K).

%% The value of a stored entry, and the key it was written with.
value({'$kex_key', _, V}) -> V;
value(V) -> V.
written(_, {'$kex_key', K, _}) -> K;
written(K, _) -> K.

%% The entries as written, in no particular order.
pairs(M) -> [{written(K, Stored), value(Stored)} || {K, Stored} <- maps:to_list(M)].

%% What an Erlang function is passed for a Kex map, and the Kex map for what
%% one answers: Erlang has the keys as they are written.
toErlang(M) -> maps:from_list(pairs(M)).
fromErlang(M) when is_map(M) -> fromEntries(maps:to_list(M));
fromErlang(Other) -> Other.

%% Build a map from a list of {K, V} pairs (used by Map's filter/reject/… which
%% enumerate entries then rebuild a map). The first spelling of a key stays,
%% with the last value.
fromEntries(Pairs) ->
    case lists:all(fun({K, _}) -> is_canonical(K) end, Pairs) of
        true -> maps:from_list(Pairs);
        false -> lists:foldl(fun({K, V}, M) -> put(M, K, V) end, #{}, Pairs)
    end.

%% Canonical key order is the keys' term order: keys are unique, so sorting
%% them alone orders the entries, at about half the cost of sorting the pairs.
keys(M)      -> lists:sort([written(K, Stored) || {K, Stored} <- maps:to_list(M)]).
values(M)    -> [value(maps:get(canonical(K), M)) || K <- keys(M)].
entries(M)   -> [{K, value(maps:get(canonical(K), M))} || K <- keys(M)].

merge(M, O) ->
    maps:merge_with(fun(K, Old, New) ->
                            case written(K, Old) of
                                K -> value(New);
                                Written -> {'$kex_key', Written, value(New)}
                            end
                    end, M, O).

'has?'(M, K) -> maps:is_key(canonical(K), M).

%% No other key is `==` to a string or an atom, so nothing is looked up first.
put(M, K, V) when is_binary(K); is_atom(K) -> maps:put(K, V, M);
put(M, K, V) ->
    Key = canonical(K),
    case M of
        #{Key := {'$kex_key', Written, _}} -> M#{Key := {'$kex_key', Written, V}};
        #{Key := _} -> M#{Key := V};
        _ when Key =:= K -> M#{Key => V};
        _ -> M#{Key => {'$kex_key', K, V}}
    end.

delete(M, K) -> maps:remove(canonical(K), M).

%% count/1 — entry count backing Map.count. O(1) (the old prelude form built the
%% entries list then counted it — O(n)).
'count'(M) -> maps:size(M).

%% get/2 — lookup returning Just(value) or None (matching the list.get semantics
%% used elsewhere in the prelude). Receiver is the first argument. The last
%% clause takes whatever is not `{ok, V}`, which is only `error`: so the case
%% takes every value, and a program inlines it without a `case_clause` raise
%% that would keep the copy from counting as one that cannot fail.
'get'(M, K) ->
    case maps:find(canonical(K), M) of
        {ok, {'$kex_key', _, V}} -> {'Just', V};
        {ok, V} -> {'Just', V};
        _ -> 'None'
    end.

%% getWithDefault/3 — lookup with fallback, returning the raw value.
'getWithDefault'(M, K, Default) ->
    value(maps:get(canonical(K), M, Default)).
