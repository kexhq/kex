%% kex_compare — the ordering behind the no-argument `sort`, `min` and `max`.
%%
%% Those three used to be `lists:sort/1` and friends outright, which is Erlang
%% TERM order. For numbers, strings and chars term order IS the language's
%% order, so nothing looked wrong; for a record it compares the tuple field by
%% field, ignoring a `Comparable` implementation entirely. "Ascending natural
%% order" then meant "by whichever field happens to come first", which even
%% looks plausible when that is the field you meant (kexhq/kex#283).
%%
%% The tree walker has always dispatched here — `compareVia` in
%% src/interpreter/stdlib/list.cxx calls the receiver's `compare` for a record
%% or variant — so this is the two backends agreeing, not a new feature.
%%
%% The owning module of a record tag comes from the registry each compiled
%% unit populates through kex_io:register_function_owners/1. A type with no
%% `compare` of its own, or one whose comparison does not answer an `Ordering`,
%% falls back to term order exactly as before.
-module(kex_compare).
-export([lifted/2, equal/2, declares_compare/1, compare/2, less/2, less_or_equal/2, greater/2, min/2, max/2, taggable/1]).

%% 'Less' | 'Equal' | 'Greater', the Ordering ADT's nullary variants.
%%
%% A plain number beside a value of a `Numeric` type is compared as one of that
%% type, `fromNumber(1)`, as `<` between them is (kexhq/kex#1412). In term
%% order every number came before every rational.
compare(A, B) when is_number(A), is_tuple(B) -> compare_as_is(lifted(A, B), B);
compare(A, B) when is_tuple(A), is_number(B) -> compare_as_is(A, lifted(B, A));
compare(A, B) -> compare_as_is(A, B).

compare_as_is(A, B) ->
    case declared_ordering(A, B) of
        undefined -> structural(A, B);
        Ordering -> Ordering
    end.

%% No declared order of its own: a tuple or a list orders by its elements,
%% each by its own `compare`, as the walker's `compareVia` does. Term order
%% put `(Large, 1)` before `(Small, 2)` by the constructors' names, though
%% `Size`'s `compare` ranks Small first (kexhq/kex#1413). A record of a type
%% without `compare` is a tuple too: its tag, then its fields in turn, which
%% is term order unless a field declares an order. Tuples of different sizes
%% keep term order, which compares the size first.
structural(A, B) when is_tuple(A), is_tuple(B), tuple_size(A) =:= tuple_size(B) ->
    elements(A, B, 1, tuple_size(A));
structural([X | Xs], [Y | Ys]) ->
    case compare(X, Y) of
        'Equal' -> structural(Xs, Ys);
        Ordering -> Ordering
    end;
structural(A, B) when A < B -> 'Less';
structural(A, B) when A > B -> 'Greater';
structural(_, _) -> 'Equal'.

elements(_, _, I, Size) when I > Size -> 'Equal';
elements(A, B, I, Size) ->
    case compare(element(I, A), element(I, B)) of
        'Equal' -> elements(A, B, I + 1, Size);
        Ordering -> Ordering
    end.

%% Whether a value may hold one that declares an order of its own: a record
%% or an ADT variant, which is a tuple or a bare atom, at any depth of a
%% list. A list of numbers or strings has none, and `sort` takes the BIF
%% straight, which keeps it as fast as it was.
taggable(X) when is_tuple(X); is_atom(X) -> true;
taggable(X) when is_list(X) -> lists:any(fun taggable/1, X);
taggable(_) -> false.

less(A, B) -> compare(A, B) =:= 'Less'.

%% Whether two values of one type with its own `compare` are equal by it, or
%% `undefined` when no such type holds both: a variant and another of its
%% type are asked too, whichever of them is the bare atom.
equal(A, B) when is_atom(A) orelse tuple_size(A) > 0, is_atom(B) orelse tuple_size(B) > 0 ->
    case same_type(tag(A), tag(B), A, B) of
        undefined -> undefined;
        Ordering -> Ordering =:= 'Equal'
    end;
equal(_, _) -> undefined.

%% Whether X is, or holds at any depth, a value of a type with its own
%% `compare`: only then can `==` find it equal to a different term, so only
%% then do `uniq` and `indexOf` give up their exact, keyed scans for it.
declares_compare(X) when is_tuple(X), tuple_size(X) > 0 ->
    own_compare(X) orelse lists:any(fun declares_compare/1, tl(tuple_to_list(X)));
declares_compare(X) when is_atom(X) -> own_compare(X);
declares_compare([H | T]) -> declares_compare(H) orelse declares_compare(T);
declares_compare(X) when is_map(X) ->
    lists:any(fun declares_compare/1, maps:keys(X) ++ maps:values(X));
declares_compare(_) -> false.

own_compare(X) ->
    case tag(X) of
        Tag when is_atom(Tag) ->
            case owner(Tag) of
                undefined -> false;
                Module -> exported(Module, <<"compare">>, X, 2) =/= undefined
            end;
        _ -> false
    end.
%% lists:sort/2 wants an `=<` ordering function: returning false for equal
%% elements makes the sort UNSTABLE (equal elements come back reversed), which
%% is not what either backend's stable sort promises.
less_or_equal(A, B) -> compare(A, B) =/= 'Greater'.
greater(A, B) -> compare(A, B) =:= 'Greater'.

min(A, B) -> case less(B, A) of true -> B; false -> A end.
max(A, B) -> case greater(B, A) of true -> B; false -> A end.

%% Two values of the SAME tagged type, compared by that type's own `compare`.
%% Different tags have no declared order between them, so they keep term
%% order — which is what makes a heterogeneous list sort deterministically.
declared_ordering(A, B)
  when is_tuple(A), tuple_size(A) > 0, is_tuple(B), tuple_size(B) > 0 ->
    same_type(element(1, A), element(1, B), A, B);
%% A NULLARY ADT variant is a bare atom, so there is no tuple to read a tag
%% off — the atom IS the tag. `Low`/`Medium`/`High` sort by their type's
%% `compare` this way instead of alphabetically.
declared_ordering(A, B) when is_atom(A), is_atom(B) ->
    same_type(A, B, A, B);
declared_ordering(_, _) -> undefined.

%% Both tags must belong to one type before its `compare` is asked: the
%% registry maps every variant of an ADT to the same module, so two DIFFERENT
%% variants of one type do reach it, while unrelated tags do not.
same_type(TagA, TagB, A, B) when is_atom(TagA), is_atom(TagB) ->
    case owner(TagA) of
        undefined -> undefined;
        Module ->
            case owner(TagB) of
                Module -> dispatch(Module, A, B);
                _ -> undefined
            end
    end;
same_type(_, _, _, _) -> undefined.

%% `Number` as a value of the type of `Like`, or itself when that type is no
%% `Numeric` one. `Like` is the receiver, as in `z.fromNumber(2)`.
lifted(Number, Like) when tuple_size(Like) > 0, is_atom(element(1, Like)) ->
    case owner(element(1, Like)) of
        undefined -> Number;
        Module ->
            _ = code:ensure_loaded(Module),
            case exported(Module, <<"fromNumber">>, Like, 2) of
                undefined -> Number;
                Name -> Module:Name(Like, Number)
            end
    end;
lifted(Number, _) -> Number.

owner(Tag) ->
    kex_io:lookup(kex_function_owners, Tag).

dispatch(Module, A, B) ->
    case exported(Module, <<"compare">>, A, 2) of
        undefined -> undefined;
        Name ->
            try ordering(Module:Name(A, B))
            catch _:_ -> undefined
            end
    end.

%% A module whose `make` blocks give several types a `compare` names each
%% one after its type (`compare/Rational.Rational`), as kex_io's
%% apply_owned/6 finds them, and has no plain `compare`: looking for that
%% alone left a rational in term order, numerator first, so `sort` put 1/2
%% before 1/4 (kexhq/kex#1412). The type's own one comes first, by its
%% qualified tag and then its last segment; then the plain name.
%% The answer is kept per module and tag, since `==` asks for every pair of
%% unequal tagged values and the names are built from binaries. It holds
%% until the registry next changes, which a module (re)load does.
exported(Module, Function, Value, Arity) ->
    Key = {?MODULE, exported, Module, Function, tag(Value), Arity},
    Generation = kex_io:generation(),
    case persistent_term:get(Key, unknown) of
        {Generation, Found} -> Found;
        _ ->
            Found = find_exported(Module, Function, Value, Arity),
            persistent_term:put(Key, {Generation, Found}),
            Found
    end.

find_exported(Module, Function, Value, Arity) ->
    _ = code:ensure_loaded(Module),
    Qualified = atom_to_binary(tag(Value), utf8),
    Short = lists:last(binary:split(Qualified, <<".">>, [global])),
    Names = [<<Function/binary, "/", Type/binary>> || Type <- [Qualified, Short]] ++ [Function],
    Exported = [Name || Name <- [binary_to_atom(N, utf8) || N <- Names],
                        erlang:function_exported(Module, Name, Arity)],
    case Exported of
        [] -> undefined;
        [First | _] -> First
    end.

tag(Value) when is_tuple(Value) -> element(1, Value);
tag(Value) -> Value.

ordering('Less') -> 'Less';
ordering('Equal') -> 'Equal';
ordering('Greater') -> 'Greater';
%% Anything else — a crash from a module whose `compare` only answers for
%% OTHER types, a value that is not an Ordering — means "no declared order",
%% and term order takes over exactly as it did before.
ordering(_) -> undefined.
