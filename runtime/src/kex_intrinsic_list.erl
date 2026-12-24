%% Kex.Intrinsic.List — BEAM primitive backend for the list intrinsics.
%%
%% The ONLY place Core Erlang list BIFs are named for the stdlib. The typed
%% list stdlib lives in src/stdlib/list.kex, which calls
%% `Kex.Intrinsic.List.<fn>`; the compiler maps that module path to a plain
%% cross-module call here. Adding a primitive is a one-line function.
-module(kex_intrinsic_list).
-export([reverse/1, sort/1, sort/2, uniq/1, flatten/1, take/2, drop/2, splitAt/2, zip/2, push/2,
         sum/1, product/1, indexOf/2, at/2, foldLeft/3, min/1, max/1, length/1,
         first/1, last/1,
         join/1, join/2, partition/2, member/2, as_list/1,
         map/2, filter/2, each/2, find/2, flatMap/2, reject/2,
         'all?'/2, 'any?'/2, count/2,
         minBy/2, maxBy/2, sortKeyed/1,
         get/2, get/3]).

%% as_list/1 — a Range receiver as its list of items; a list as it is. A
%% String is not a list: its functions take its `chars` (src/stdlib/string.kex).
as_list({'Range', _, _} = R) -> kex_intrinsic_range:items(R);
as_list({'Range', _, _, _} = R) -> kex_intrinsic_range:items(R);
as_list(L) -> L.

%% Receiver is always the first argument (Kex UFCS convention).
reverse(L) -> lists:reverse(L).

%% sort/1 — ascending NATURAL order, which for a type with a `Comparable`
%% implementation means that type's own `compare`, not Erlang term order over
%% the record tuple (kexhq/kex#283). See kex_compare.
%%
%% Only a tagged value can declare an order of its own — a record or an ADT
%% variant, so a tuple or a bare atom. A list with none of those cannot
%% dispatch anywhere, and takes the BIF straight, which is what keeps sorting
%% numbers and strings as fast as it was.
sort(L) ->
    Items = as_list(L),
    case lists:any(fun kex_compare:taggable/1, Items) of
        false -> lists:sort(Items);
        true  -> lists:sort(fun kex_compare:less_or_equal/2, Items)
    end.

%% `sortBy`'s `{Key, Element}` pairs by their keys alone, in the order `sort`
%% gives the keys. Stable, as `lists:keysort/2` is.
sortKeyed(L) ->
    Pairs = as_list(L),
    case lists:any(fun({Key, _}) -> kex_compare:taggable(Key) end, Pairs) of
        false -> lists:keysort(1, Pairs);
        true  -> lists:sort(fun({A, _}, {B, _}) -> kex_compare:less_or_equal(A, B) end, Pairs)
    end.

%% sort/2 — custom comparator. Kex passes (list, fun), Erlang's lists:sort/2
%% takes (fun, list), so swap the argument order.
%%
%% The comparator answers an Ordering, as `compare` does. `lists:sort/2`
%% wants an `=<`, which keeps equal elements in their order: anything but
%% 'Greater'. A strict `<` would swap every pair it considers equal.
sort(L, Fun) ->
    lists:sort(fun(A, B) -> Fun(A, B) =/= 'Greater' end, as_list(L)).

%% Order-preserving, keeping the FIRST occurrence — `uniq` is a filter, not a
%% sort, so lists:usort/1 is the wrong primitive here.
%% A number or measure is a duplicate by Kex `==`, as on the walker and in
%% `contains?`: `[-0.0, 0.0].uniq` and `[1, 1.0].uniq` keep one element. Any
%% other element is compared exactly, a number inside it included, so a list
%% of tuples costs what it always did. Each element is looked up by its key,
%% so the scan stays linear.
%% A plain number in a list that also holds a value of a `Numeric` type is
%% keyed as one of that type (`[Rational.of(2, 2), 1].uniq` keeps one), the
%% first such value's: Kex `==` lifts it so (kexhq/kex#1490).
%% A value whose type has its own `compare` is a duplicate when it compares
%% Equal to one kept before, which no key shows: those alone are compared
%% with each kept one of their kind, and the rest keep the keyed scan.
uniq(L) ->
    Items = as_list(L),
    uniq_seen(Items, #{}, [], [], numeric_like(Items)).
uniq_seen([], _Seen, _Declared, Acc, _Like) -> lists:reverse(Acc);
uniq_seen([H | T], Seen, Declared, Acc, Like) ->
    Value = lifted(H, Like),
    case kex_compare:declares_compare(Value) of
        true ->
            case lists:any(fun(Kept) -> kex_intrinsic_number:eq(Kept, Value) end, Declared) of
                true -> uniq_seen(T, Seen, Declared, Acc, Like);
                false -> uniq_seen(T, Seen, [Value | Declared], [H | Acc], Like)
            end;
        false ->
            Key = eq_key(Value),
            case maps:is_key(Key, Seen) of
                true -> uniq_seen(T, Seen, Declared, Acc, Like);
                false -> uniq_seen(T, Seen#{Key => true}, Declared, [H | Acc], Like)
            end
    end.

lifted(X, Like) when is_number(X), Like =/= none -> kex_compare:lifted(X, Like);
lifted(X, _Like) -> X.

%% The first element a plain number lifts into, when the list holds both; none
%% otherwise. A list of numbers alone, or of records alone, is not searched.
numeric_like(Items) ->
    case lists:any(fun is_number/1, Items) of
        false -> none;
        true -> first_numeric(Items)
    end.
first_numeric([]) -> none;
first_numeric([H | T]) when is_tuple(H) ->
    case kex_compare:lifted(0, H) of
        0 -> first_numeric(T);
        _ -> H
    end;
first_numeric([_ | T]) -> first_numeric(T).

%% The key Kex `==` gives a number or measure: a whole Float is its Integer
%% (so -0.0 is 0), a measure its dimension and canonical quantity.
eq_key(X) when is_float(X) ->
    case trunc(X) of
        I when I == X -> I;
        _ -> X
    end;
eq_key({'Measure', Canonical, _, {'UnitDefinition', _, Dimension, _}}) ->
    {'Measure', Dimension, eq_key(Canonical)};
eq_key(X) -> X.
%% Exactly one level, as documented: lists:flatten/1 would flatten every level.
flatten(L) -> lists:append(as_list(L)).
%% A negative count takes nothing and drops nothing, as the interpreter does.
%% take/2, drop/2 and splitAt/2 walk only the first N cells: no length/1 of the
%% whole list, and one pass for splitAt where take and drop are two. An N past
%% the end is the whole list, and one below 1 is none of it, as the walker
%% clamps.
%% A list, as nearly every call hands them, goes straight to the walk.
take(L, N) when is_list(L) -> take_n(L, N);
take(L, N) -> take_n(as_list(L), N).
take_n([X | Xs], N) when N > 0 -> [X | take_n(Xs, N - 1)];
take_n(_, _) -> [].
drop(L, N) when is_list(L) -> drop_n(L, N);
drop(L, N) -> drop_n(as_list(L), N).
drop_n([_ | Xs], N) when N > 0 -> drop_n(Xs, N - 1);
drop_n(L, _) -> L.
splitAt(L, N) -> split_n(as_list(L), N, []).
split_n([X | Xs], N, Front) when N > 0 -> split_n(Xs, N - 1, [X | Front]);
split_n(L, _, Front) -> {lists:reverse(Front), L}.
zip(L, R)  -> zip_short(as_list(L), as_list(R)).
zip_short([], _) -> [];
zip_short(_, []) -> [];
zip_short([A|As], [B|Bs]) -> [{A, B} | zip_short(As, Bs)].
push(L, X) -> as_list(L) ++ [X].
sum(L)     -> lists:sum(as_list(L)).
product(L) -> list_product(as_list(L)).
indexOf(L, X) -> index_of(X, as_list(L)).
at(L, I)   -> list_at(L, I).
get(L, I)  -> list_at(L, I).
get(L, I, Default) -> list_get(L, I, Default).
%% foldLeft/3 — the universal left fold backing Enumerable.reduce (and so every
%% HOF derived from it). Kex's reducer takes (acc, elem); Erlang's lists:foldl
%% takes fun(elem, acc), so swap the argument order at the boundary.
foldLeft(L, Acc, Fun) -> lists:foldl(fun(Elem, A) -> Fun(A, Elem) end, Acc, as_list(L)).

%% partition/2 — splits into {Matching, NonMatching} per predicate. Kex is
%% receiver-first; Erlang's lists:partition is fun-first, so swap.
partition(L, Fun) ->
    lists:partition(fun(X) -> kex_intrinsic_fun:applyPredicate(Fun, X) end, as_list(L)).

%% member/2 — element membership check, backing `.in?` on Integer/Float/Char.
%% Element is the receiver, container is the arg.
%% Membership is Kex `==` (kex_intrinsic_number:eq): `[1.minute].contains?(60.second)`
%% and `[1].contains?(1.0)` hold, as they do on the walker. An exact match
%% answers first.
member(Elem, Container) ->
    Items = as_list(Container),
    lists:member(Elem, Items) orelse
        lists:any(fun(Item) -> kex_intrinsic_number:eq(Item, Elem) end, Items).

%% first/1, last/1 — the first/last element wrapped in Just, or None for [].
%% Backing for the prelude's `first`/`last` (pattern-based impls hit the
%% one-element-pattern semantics; a direct primitive is simpler and O(1)/O(n)).
first([])      -> 'None';
first([X | _]) -> {'Just', X}.
last([])       -> 'None';
last(L)        -> {'Just', lists:last(L)}.

%% min/1, max/1 — the smallest/largest element wrapped in Just, or None for [].
%% lists:min/max crash on the empty list, so guard here (the prelude's old
%% recursive impl was non-tail and returned this same Just/None form).
min([]) -> 'None';
min([H | T])  -> {'Just', lists:foldl(fun kex_compare:min/2, H, T)}.
max([]) -> 'None';
max([H | T])  -> {'Just', lists:foldl(fun kex_compare:max/2, H, T)}.

%% length/1 — element count, backing List.count (was a non-tail `1 + xs.count`
%% recursion in the prelude). String.count is its `chars`' count: codepoints,
%% where `string:length/1` would count grapheme clusters (a `\r\n` as one).
length(L) -> erlang:length(L).

%% join/1,2 — string join for [String|Char] lists, producing a String (UTF-8
%% binary). Tagged Chars normalize to their codepoints; binaries and nested
%% lists are chardata already. The old prelude form was non-tail recursive
%% (`x + sep + xs.join(sep)`).
%% One walk builds the text with its separators: a String goes in as it is,
%% without a call to convert it, and `lists:join/2` no longer walks the
%% converted list again.
join(L) -> iolist_to_binary(joined(as_list(L), [])).
join(L, Sep) -> iolist_to_binary(joined(as_list(L), kex_io:to_string_bin(Sep))).

joined([], _Sep) -> [];
joined([E | Rest], Sep) -> [join_text(E) | joined_rest(Rest, Sep)].

joined_rest([], _Sep) -> [];
joined_rest([E | Rest], Sep) -> [Sep, join_text(E) | joined_rest(Rest, Sep)].

join_text(E) when is_binary(E) -> E;
join_text(E) -> kex_io:to_string_bin(E).

%% list_at/2 — `list[i]`, `list.at(i)`, `list.get(i)`: the element wrapped in
%% Just, or None when the index is out of range — the same shape Map.get's
%% 2-arg form answers with.
%% One walk to the index: `length/1` first walked the whole list on every
%% call, and `lists:nth/2` walked it again.
list_at(List, Idx) when is_integer(Idx), Idx >= 0 -> at_walk(List, Idx);
list_at(_List, _Idx) -> 'None'.

at_walk([Element | _], 0) -> {'Just', Element};
at_walk([_ | Rest], N) -> at_walk(Rest, N - 1);
at_walk(_, _) -> 'None'.

%% list_get/3 — `list.get(i, default)`, the total form: the raw element, or
%% Default when the index is out of range.
list_get(List, Idx, Default) when is_integer(Idx), Idx >= 0 -> get_walk(List, Idx, Default);
list_get(_List, _Idx, Default) -> Default.

get_walk([Element | _], 0, _Default) -> Element;
get_walk([_ | Rest], N, Default) -> get_walk(Rest, N - 1, Default);
get_walk(_, _, Default) -> Default.

%% list.indexOf(value) -> Just(index) | None (0-based). A number or measure is
%% found by Kex `==`, as `uniq` keys it; anything else exactly. No
%% lists:indexOf/2 BIF.
index_of(Value, List) when is_number(Value) -> index_of_number(Value, List, 0);
index_of({'Measure', _, _, {'UnitDefinition', _, _, _}} = Value, List) -> index_of(Value, List, 0);
index_of(Value, List) ->
    case kex_compare:declares_compare(Value) of
        true -> index_of(Value, List, 0);
        false -> index_of_exact(Value, List, 0)
    end.
%% A number is `==` only to a number, and Erlang's `==` is Kex's there.
index_of_number(_Value, [], _I) -> 'None';
index_of_number(Value, [H | _], I) when H == Value -> {'Just', I};
index_of_number(Value, [H | Rest], I) when is_tuple(H) ->
    case kex_intrinsic_number:eq(H, Value) of
        true -> {'Just', I};
        false -> index_of_number(Value, Rest, I + 1)
    end;
index_of_number(Value, [_ | Rest], I) -> index_of_number(Value, Rest, I + 1).
index_of_exact(_Value, [], _I) -> 'None';
index_of_exact(Value, [Value | _], I) -> {'Just', I};
index_of_exact(Value, [_ | Rest], I) -> index_of_exact(Value, Rest, I + 1).
index_of(_Value, [], _I) -> 'None';
index_of(Value, [H | Rest], I) ->
    case kex_intrinsic_number:eq(H, Value) of
        true -> {'Just', I};
        false -> index_of(Value, Rest, I + 1)
    end.

%% list.product — no lists:product/1 BIF.
list_product(List) -> lists:foldl(fun(E, A) -> A * E end, 1, List).

%% HOF intrinsics — BIF-backed versions that override the Enumerable trait's
%% reduce-based defaults.
%% Each HOF routes its block through kex_intrinsic_fun:applyItem/2 so that
%% 2-param blocks (`{ |k, v| ... }`) auto-splat pair elements (e.g. when
%% mapping over Map.entries), matching the Enumerable trait defaults and
%% the interpreter's block invocation.
map(L, Fun)    -> [kex_intrinsic_fun:applyItem(Fun, I) || I <- as_list(L)].
filter(L, Fun) -> lists:filter(fun(X) -> kex_intrinsic_fun:applyPredicate(Fun, X) end, as_list(L)).
each(L, Fun)   -> lists:foreach(fun(X) -> kex_intrinsic_fun:applyItem(Fun, X) end, as_list(L)), {}.
flatMap(L, Fun) ->
    lists:flatmap(fun(X) -> kex_intrinsic_fun:applyItem(Fun, X) end, as_list(L)).
reject(L, Fun) -> lists:filter(fun(X) -> not kex_intrinsic_fun:applyPredicate(Fun, X) end, as_list(L)).
'all?'(L, Fun)  -> lists:all(fun(X) -> kex_intrinsic_fun:applyPredicate(Fun, X) end, as_list(L)).
'any?'(L, Fun)  -> lists:any(fun(X) -> kex_intrinsic_fun:applyPredicate(Fun, X) end, as_list(L)).
find(L, Fun)   ->
    case lists:search(fun(X) -> kex_intrinsic_fun:applyPredicate(Fun, X) end, as_list(L)) of
        {value, V} -> {'Just', V};
        false      -> 'None'
    end.
count(L, Fun)  -> erlang:length(lists:filter(fun(X) -> kex_intrinsic_fun:applyPredicate(Fun, X) end, as_list(L))).

%% The KEY a `minBy`/`maxBy` block answers is compared the same way `sort` and
%% `min` compare elements: through the key type's own `compare` when it
%% declares one.
minBy(L, F) -> extreme_by(as_list(L), F, fun kex_compare:less/2).
maxBy(L, F) -> extreme_by(as_list(L), F, fun kex_compare:greater/2).

extreme_by([], _F, _Wins) -> 'None';
extreme_by([H | T], F, Wins) ->
    Seed = {H, kex_intrinsic_fun:applyItem(F, H)},
    {Best, _} = lists:foldl(fun(I, {B, BK}) ->
        K = kex_intrinsic_fun:applyItem(F, I),
        case Wins(K, BK) of true -> {I, K}; false -> {B, BK} end
    end, Seed, T),
    {'Just', Best}.
