%% Kex.Intrinsic.Map — BEAM primitive backend for the map intrinsics.
%%
%% Maps are unordered; keys/values/entries expose a deterministic CANONICAL
%% order (sorted by key) because plain Erlang map order is non-deterministic
%% across VM invocations. The tree-walker sorts identically (src/interpreter/
%% stdlib/map.cxx). Receiver is the first argument.
-module(kex_intrinsic_map).
-export(['keys'/1, 'values'/1, 'entries'/1, 'merge'/2, 'has?'/2, 'put'/3, 'delete'/2,
          fromEntries/1, 'count'/1, 'get'/2, 'getWithDefault'/3]).

%% Build a map from a list of {K, V} pairs (used by Map's filter/reject/… which
%% enumerate entries then rebuild a map).
fromEntries(Pairs) -> maps:from_list(Pairs).

keys(M)      -> lists:sort(maps:keys(M)).
%% Canonical key order is the keys' term order: keys are unique, so sorting
%% them alone orders the entries, at about half the cost of sorting the pairs.
values(M)    -> [maps:get(K, M) || K <- lists:sort(maps:keys(M))].
entries(M)   -> [{K, maps:get(K, M)} || K <- lists:sort(maps:keys(M))].
merge(M, O)  -> maps:merge(M, O).
'has?'(M, K) -> maps:is_key(K, M).
put(M, K, V) -> maps:put(K, V, M).
delete(M, K) -> maps:remove(K, M).
%% size/1 — entry count backing Map.count. O(1) (the old prelude form built the
%% entries list then counted it — O(n)).
%% count/1 — entry count backing Map.count. O(1) (the old prelude form built the
%% entries list then counted it — O(n)).
'count'(M) -> maps:size(M).

%% get/2 — lookup returning Just(value) or None (matching the list.get semantics
%% used elsewhere in the prelude). Receiver is the first argument. The second
%% clause takes whatever is not `{ok, V}`, which is only `error`: so the case
%% takes every value, and a program inlines it without a `case_clause` raise
%% that would keep the copy from counting as one that cannot fail.
'get'(M, K) ->
    case maps:find(K, M) of
        {ok, V} -> {'Just', V};
        _ -> 'None'
    end.

%% getWithDefault/3 — lookup with fallback, returning the raw value.
'getWithDefault'(M, K, Default) ->
    maps:get(K, M, Default).
