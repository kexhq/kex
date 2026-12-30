%% Kex.Intrinsic.Type — what a VALUE is, structurally.
%%
%% The fallback behind `Type.of` for everything the checker could not pin
%% down. kex_io:value_type_name/1 answers the same question as a flat string
%% for display; this builds the `Type { name, args }` record instead, so the
%% answer can be taken apart. Both consult the same display registry, which is
%% what lets a tagged tuple be recognised as a record or an ADT variant.
-module(kex_intrinsic_type).
-export(['ofValue'/1, 'fieldsOf'/1, 'constructorsOf'/1, 'updateRecord'/3,
         'fieldLayoutsOf'/1, 'constructorLayoutsOf'/1, register_layouts/2,
         register_distinct/1, distinct_backing/1,
         'construct'/2, 'constructVariant'/3, 'recordValues'/1, 'recordField'/2]).

'updateRecord'(Record, Field, Value) when is_tuple(Record), tuple_size(Record) > 0 ->
    Tag = element(1, Record),
    case record_fields(Tag) of
        Fields when is_list(Fields) ->
            case index_of(Field, Fields, 2) of
                {ok, Index} -> setelement(Index, Record, Value);
                error -> erlang:error({unknown_record_field, Tag, Field})
            end;
        _ -> erlang:error({field_assignment_requires_record, Record})
    end;
'updateRecord'(Record, _Field, _Value) ->
    erlang:error({field_assignment_requires_record, Record}).

index_of(_Wanted, [], _Index) -> error;
index_of(Wanted, [Wanted | _], Index) -> {ok, Index};
index_of(Wanted, [_ | Rest], Index) -> index_of(Wanted, Rest, Index + 1).

%% A type value describes itself (`Type.of(as)` for `as: Type<User>`).
'ofValue'({'Type', _, _, _} = Type) -> Type;
'ofValue'(X) -> type_of(X).

%% `Type.values`: a record's field values in declaration order, which is its
%% tuple layout. A variant or a plain tuple is not a record, so it answers
%% None, exactly as `type_of` tells them apart.
'recordValues'(X) when is_tuple(X), tuple_size(X) > 0 ->
    Tag = element(1, X),
    Arity = tuple_size(X) - 1,
    case variant_metadata(Tag, Arity) of
        {Arity, _} -> 'None';
        _ ->
            case record_fields(Tag) of
                Fields when is_list(Fields), length(Fields) =:= Arity ->
                    {'Just', tl(tuple_to_list(X))};
                _ -> 'None'
            end
    end;
'recordValues'(_) -> 'None'.

%% The value of a record's field, or None when `X` is no record or has no such
%% field: what a test for `{ name: String }` asks.
'recordField'(X, Field) ->
    case 'recordValues'(X) of
        {'Just', _} ->
            case index_of(Field, record_fields(element(1, X)), 2) of
                {ok, Index} -> {'Just', element(Index, X)};
                error -> 'None'
            end;
        _ -> 'None'
    end.

type_of(X) when is_binary(X) -> named(<<"String">>);
type_of(X) when is_integer(X) -> named(<<"Integer">>);
type_of(X) when is_float(X) -> named(<<"Float">>);
type_of(true) -> named(<<"Bool">>);
type_of(false) -> named(<<"Bool">>);
type_of('Kex.Unit') -> named(<<"Void">>);
type_of({'Range', _, _}) -> named(<<"Range">>);
type_of({'Range', _, _, _}) -> named(<<"Range">>);
type_of({'Char', _}) -> named(<<"Char">>);
type_of([]) -> with(<<"List">>, [named(<<"?">>)]);
type_of(X) when is_list(X) -> with(<<"List">>, [element_type(X)]);
type_of(X) when is_map(X), map_size(X) =:= 0 -> named(<<"Map">>);
type_of(X) when is_map(X) ->
    %% Same rule as a list: report key/value types when every entry agrees.
    with(<<"Map">>, [element_type(kex_intrinsic_map:keys(X)),
                      element_type(kex_intrinsic_map:values(X))]);
type_of({'Just', V}) -> with(<<"Optional">>, [type_of(V)]);
type_of({'Some', V}) -> with(<<"Optional">>, [type_of(V)]);
type_of('None') -> with(<<"Optional">>, [named(<<"?">>)]);
type_of({'Ok', V}) -> with(<<"Result">>, [type_of(V), named(<<"?">>)]);
type_of({'Error', V}) -> with(<<"Result">>, [named(<<"?">>), type_of(V)]);
type_of(X) when is_tuple(X), tuple_size(X) > 0 ->
    Tag = element(1, X),
    Arity = tuple_size(X) - 1,
    case variant_metadata(Tag, Arity) of
        {Arity, Owner} -> named(atom_to_binary(Owner, utf8));
        _ ->
            case is_atom(Tag) andalso record_fields(Tag) of
                Fields when is_list(Fields), length(Fields) =:= Arity ->
                    named(atom_to_binary(Tag, utf8));
                _ ->
                    %% A plain tuple: its type IS its element types.
                    with(<<"Tuple">>, [type_of(E) || E <- tuple_to_list(X)])
            end
    end;
type_of(X) when is_atom(X) ->
    %% A nullary constructor lowers to a bare atom; the registry says which
    %% ADT it belongs to.
    case variant_metadata(X, 0) of
        {0, Owner} -> named(atom_to_binary(Owner, utf8));
        _ ->
            %% Empty records also lower to bare atoms. Their nominal tag is
            %% still their type, including its module qualification.
            %% A type token (or an empty record) names its registered type;
            %% an empty record not registered there keeps its own tag.
            case {type_token(atom_to_binary(X, utf8)), record_fields(X)} of
                {{'Type', <<"Atom">>, _, _}, []} -> named(atom_to_binary(X, utf8));
                {Token, _} -> Token
            end
    end;
type_of(X) when is_function(X) -> named(<<"Function">>);
type_of(X) when is_pid(X) -> named(<<"Process">>);
type_of(_) -> named(<<"Any">>).

%% A type's name used as a value (`select(as: User)`, `Type.of(Kind)`) is an
%% atom: the type it names, when one is registered under it (kexhq/kex#509).
%% A user's own atoms start lower case, so an upper-case one is a type
%% token, a constructor, or an empty record.
type_token(Name) ->
    case layout_entry(kex_record_layouts, Name) of
        {Key, _} -> named(atom_to_binary(Key, utf8));
        none ->
            case layout_entry(kex_adt_layouts, Name) of
                {Key, _} -> named(atom_to_binary(Key, utf8));
                none ->
                    case layout_entry(kex_distinct_types, Name) of
                        {_, Backing} -> Backing;
                        none -> named(<<"Atom">>)
                    end
            end
    end.

%% A list's element type, when every element agrees on it.
element_type([H | T]) ->
    Head = type_of(H),
    case lists:all(fun(E) -> type_of(E) =:= Head end, T) of
        true -> Head;
        false -> named(<<"Any">>)
    end.

'fieldsOf'(Name) ->
    case known_atom(Name) =/= none andalso record_fields(known_atom(Name)) of
        Fields when is_list(Fields) ->
            [atom_to_binary(F, utf8) || F <- Fields];
        _ -> [FieldName || {FieldName, _, _, _} <- 'fieldLayoutsOf'(Name)]
    end.

%% A sum type's constructor names, in declaration order.
'constructorsOf'(Name) ->
    [Tag || {Tag, _ArgTypes} <- 'constructorLayoutsOf'(Name)].

%% register_layouts/2 — called when a module loads, with each record's fields
%% (#{Tag => [{Name, Type, Optional, HasDefault, Default}, …]}, Default a
%% zero-argument fun computing the declared default, or `none`) and each sum type's
%% variants (#{Owner => [{Tag, [ArgType, …]}, …]}), in declaration order and
%% with the declared types as `Type` records. Only the compiler knows these;
%% they are what `Type.fields` and `Type.constructors` answer with.
register_layouts(Records, Adts) ->
    kex_io:register_entries(kex_record_layouts, Records),
    kex_io:register_entries(kex_adt_layouts, Adts).

%% register_distinct/1 — called when a module loads, with what each distinct
%% type is erased to (#{Name => Type}). A distinct type has no value of its
%% own at run time, so whatever names one there means its backing type.
register_distinct(Backings) ->
    kex_io:register_entries(kex_distinct_types, Backings).

%% The backing type of the distinct type named Name, or `none`.
distinct_backing(Name) when is_atom(Name) ->
    case layout_entry(kex_distinct_types, atom_to_binary(Name, utf8)) of
        {_, Backing} -> Backing;
        none -> none
    end;
distinct_backing(_) -> none.

'fieldLayoutsOf'(Name) ->
    [{FieldName, Type, Optional, HasDefault}
     || {FieldName, Type, Optional, HasDefault, _Default}
            <- field_layouts(layout(kex_record_layouts, Name))].

'constructorLayoutsOf'(Name) ->
    layout(kex_adt_layouts, Name).

%% A type's layout by the name `Type.of` reports. A type declared inside a
%% module is registered under one spelling ('Kex.Version') while a value may
%% report the other ("Version"): a qualified name also matches its bare last
%% segment, and a bare name the one qualified entry ending in it.
layout(Table, Name) ->
    case layout_entry(Table, Name) of
        {_Key, Found} -> Found;
        none -> []
    end.

%% layout/2 with the key it was found under: the record tag, or the sum
%% type's own name.
%%
%% Naming a type calls nothing in the unit that declares it, so that unit may
%% not be loaded yet: a miss loads those the program uses and looks again.
layout_entry(Table, Name) ->
    case loaded_entry(Table, Name) of
        none ->
            case kex_io:load_missing_units() of
                true -> loaded_entry(Table, Name);
                false -> none
            end;
        Entry -> Entry
    end.

loaded_entry(Table, Name) ->
    Generation = kex_io:generation(),
    case spelled_entry(Table, Name) of
        none ->
            Entry = suffix_entry(Table, Name),
            %% Looking for the suffix asks the modules loaded since the last
            %% ask, and asking is what makes the atoms of the types they
            %% declare: a name that was no atom above may be one now.
            case Entry =:= none andalso kex_io:generation() =/= Generation of
                true -> spelled_entry(Table, Name);
                false -> Entry
            end;
        Entry -> Entry
    end.

%% The entry registered as Name, or as its bare last segment.
spelled_entry(Table, Name) ->
    case known_entry(Table, Name) of
        none ->
            Bare = lists:last(binary:split(Name, <<".">>, [global])),
            case Bare =/= Name andalso known_entry(Table, Bare) of
                {_, _} = Found -> Found;
                _ -> none
            end;
        Entry -> Entry
    end.

%% The entry of Table registered as Name, or `none`. The name may come from
%% outside the program (a form field, a query parameter), so looking it up
%% makes no atom, which would never be freed: a type is registered under its
%% name's atom, so a name without one is no type's.
known_entry(Table, Name) ->
    case known_atom(Name) of
        none -> none;
        Key ->
            case kex_io:lookup(Table, Key) of
                undefined -> none;
                Found -> {Key, Found}
            end
    end.

known_atom(Name) ->
    try binary_to_existing_atom(Name, utf8) catch error:_ -> none end.

%% The one entry of Table whose key ends in ".Name", or `none`. Finding it
%% reads every persistent term, and a name no type is declared under misses
%% every time: distinct_backing/1 asks for each type name that is not a
%% distinct type, once per column of each row Harmat decodes, so a post in
%% Slick read every persistent term some 3,000 times. The answer is kept
%% with the registry's generation, and found again once a module has
%% registered since, as it may declare the type.
suffix_entry(Table, Name) ->
    Generation = kex_io:generation(),
    Memo = {kex_layout_suffix, Table, Name},
    case persistent_term:get(Memo, undefined) of
        {Generation, Entry} -> Entry;
        _ ->
            Suffix = <<".", Name/binary>>,
            Entry = case [{K, V} || {K, V} <- kex_io:entries(Table),
                                    ends_with(atom_to_binary(K, utf8), Suffix)] of
                        [Only] -> Only;
                        _ -> none
                    end,
            %% Not for a name nothing in the program spells: kept, each such
            %% name from outside stays for the life of the node.
            Entry =:= none andalso known_atom(Name) =:= none orelse
                persistent_term:put(Memo, {Generation, Entry}),
            Entry
    end.

%% A layout registered before defaults were published has four elements.
field_layouts(Fields) ->
    [case Field of
         {_, _, _, _, _} -> Field;
         {FieldName, Type, Optional, HasDefault} ->
             {FieldName, Type, Optional, HasDefault, none}
     end || Field <- Fields].

%% construct/2 — a record of the type named Name from #{FieldName => Value}
%% (kexhq/kex#487). A missing field takes its default, or None when optional;
%% a missing required field, an unknown key and a value of the wrong type are
%% each an error naming the field.
'construct'(Name, Values) when is_map(Values) ->
    case layout_entry(kex_record_layouts, Name) of
        none -> {'Error', <<"not a record type: ", Name/binary>>};
        {Tag, Layout} ->
            Fields = field_layouts(Layout),
            Known = [FieldName || {FieldName, _, _, _, _} <- Fields],
            case [K || K <- maps:keys(Values), not lists:member(K, Known)] of
                [Unknown | _] ->
                    {'Error', <<"unknown field ", (quoted(Unknown))/binary,
                                " for ", Name/binary>>};
                [] -> construct_fields(Tag, Name, Fields, Values, [])
            end
    end;
'construct'(_Name, _Values) ->
    {'Error', <<"expected a map of field values">>}.

construct_fields(Tag, _Name, [], _Values, []) -> {'Ok', Tag};
construct_fields(Tag, _Name, [], _Values, Acc) ->
    {'Ok', list_to_tuple([Tag | lists:reverse(Acc)])};
construct_fields(Tag, Name, [{Field, Type, Optional, _HasDefault, Default} | Rest],
                 Values, Acc) ->
    %% JSON's `null` (JSON.Null) in an optional field is as good as a field the
    %% document leaves out. The run time registers a sum type by its own name
    %% (kex_display_variants), so JSON.Null is the nullary `Null` of `Null`.
    Found = case maps:find(Field, Values) of
                {ok, 'Null' = Null} when Optional ->
                    case type_of(Null) =:= named(<<"Null">>) of
                        true -> error;
                        false -> {ok, Null}
                    end;
                Other -> Other
            end,
    case Found of
        {ok, Value} ->
            case accepts(Type, Value) of
                true -> construct_fields(Tag, Name, Rest, Values, [Value | Acc]);
                %% A present value for an optional field is that value: decoded
                %% JSON has no `Just` to write (kexhq/kex#561).
                false when Optional, element(2, Type) =:= <<"Optional">>,
                           element(3, Type) =/= [] ->
                    [Inner | _] = element(3, Type),
                    case accepts(Inner, Value) of
                        true -> construct_fields(Tag, Name, Rest, Values, [{'Just', Value} | Acc]);
                        false -> field_mismatch(Field, Name, Type, Value)
                    end;
                false -> field_mismatch(Field, Name, Type, Value)
            end;
        error when is_function(Default, 0) ->
            construct_fields(Tag, Name, Rest, Values, [Default() | Acc]);
        error when Optional ->
            construct_fields(Tag, Name, Rest, Values, ['None' | Acc]);
        error ->
            {'Error', <<"missing field ", (quoted(Field))/binary, " for ",
                        Name/binary>>}
    end.

field_mismatch(Field, Name, Type, Value) ->
    {'Error', <<"field ", (quoted(Field))/binary, " of ", Name/binary,
                " expects ", (type_name(Type))/binary, ", got ",
                (type_name(type_of(Value)))/binary>>}.

%% constructVariant/3 — the constructor Ctor of the sum type named Name,
%% applied to Args (kexhq/kex#509). Variant tags are bare at run time.
'constructVariant'(Name, Ctor, Args) when is_list(Args) ->
    case layout_entry(kex_adt_layouts, Name) of
        none -> {'Error', <<"not a sum type: ", Name/binary>>};
        {_Owner, Variants} ->
            case lists:keyfind(Ctor, 1, Variants) of
                false ->
                    {'Error', <<Name/binary, " has no constructor ", Ctor/binary>>};
                {Ctor, ArgTypes} when length(ArgTypes) =/= length(Args) ->
                    {'Error', <<Ctor/binary, " takes ",
                                (integer_to_binary(length(ArgTypes)))/binary,
                                " argument(s), got ",
                                (integer_to_binary(length(Args)))/binary>>};
                {Ctor, ArgTypes} ->
                    case [{T, A} || {T, A} <- lists:zip(ArgTypes, Args),
                                    not accepts(T, A)] of
                        [{T, A} | _] ->
                            {'Error', <<Ctor/binary, " expects ", (type_name(T))/binary,
                                        ", got ", (type_name(type_of(A)))/binary>>};
                        [] when Args =:= [] -> {'Ok', binary_to_atom(Ctor, utf8)};
                        [] -> {'Ok', list_to_tuple([binary_to_atom(Ctor, utf8) | Args])}
                    end
            end
    end.

%% Whether Value can stand where the declared Type is written. What cannot be
%% told at run time — a type parameter, an alias, a union, a trait — is
%% accepted; a known type has to match by name.
accepts({'Type', <<"Any">>, _, _}, _Value) -> true;
accepts({'Type', <<"Optional">>, Args, _}, Value) ->
    case Value of
        'None' -> true;
        {'Just', Inner} ->
            case Args of
                [Arg] -> accepts(Arg, Inner);
                _ -> true
            end;
        _ -> false
    end;
accepts({'Type', <<"List">>, [Element], _}, Value) when is_list(Value) ->
    lists:all(fun(E) -> accepts(Element, E) end, Value);
accepts({'Type', <<"Map">>, [KeyType, ValueType], _}, Value) when is_map(Value) ->
    lists:all(fun({K, V}) -> accepts(KeyType, K) andalso accepts(ValueType, V) end,
              kex_intrinsic_map:pairs(Value));
accepts({'Type', Name, _, _}, Value) ->
    {'Type', Actual, _, _} = type_of(Value),
    same_type(Name, Actual) orelse not checkable(Name).

same_type(Name, Name) -> true;
same_type(Declared, Actual) ->
    ends_with(Actual, <<".", Declared/binary>>) orelse
        ends_with(Declared, <<".", Actual/binary>>).

checkable(Name) ->
    lists:member(Name, [<<"String">>, <<"Integer">>, <<"Float">>, <<"Bool">>,
                        <<"Char">>, <<"List">>, <<"Map">>, <<"Range">>,
                        <<"Result">>, <<"Tuple">>, <<"Function">>]) orelse
        layout(kex_record_layouts, Name) =/= [] orelse
        layout(kex_adt_layouts, Name) =/= [].

type_name({'Type', Name, [], _}) -> Name;
type_name({'Type', Name, Args, _}) ->
    iolist_to_binary([Name, "<", lists:join(", ", [type_name(A) || A <- Args]), ">"]).

quoted(Field) when is_binary(Field) -> <<"\"", Field/binary, "\"">>;
% A key that is not a String reads as the walker shows it (`Just(admin?)`),
% not as an Erlang term.
quoted(Field) -> unicode:characters_to_binary(kex_io:to_string(Field)).

ends_with(Binary, Suffix) ->
    Size = byte_size(Binary) - byte_size(Suffix),
    Size >= 0 andalso binary:part(Binary, Size, byte_size(Suffix)) =:= Suffix.

record_fields(Tag) when is_atom(Tag) ->
    kex_io:lookup(kex_display_records, Tag);
record_fields(_) -> undefined.

variant_metadata(Tag, Arity) -> kex_io:variant_metadata(Tag, Arity).

named(Name) -> {'Type', Name, [], true}.
with(Name, Args) -> {'Type', Name, Args, true}.
