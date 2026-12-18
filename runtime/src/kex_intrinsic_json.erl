%% Kex.Intrinsic.Json — the BEAM fast path behind JSON.parse / JSON.stringify.
%%
%% src/stdlib/json.kex keeps the Kex implementation as the definition: it is
%% what the tree-walker runs, what parses JSONC, and what reports a precise
%% `JSON.Error` with a position. These answer only when they can give exactly
%% the value that implementation would, and `None` otherwise, so the Kex code
%% falls back to itself (kexhq/kex#333). They rely on OTP's `json` module,
%% new in OTP 27 — the oldest release Kex supports on BEAM (CMakeLists.txt
%% refuses to build against anything older).
-module(kex_intrinsic_json).
-export([decode/1, decodeCommented/1, locateError/2, encode/1]).

%% The process dictionary key `encode` keeps its record field names under
%% while it runs.
-define(FIELD_NAMES, kex_intrinsic_json_field_names).

%% decode(Text) -> Just(Value) | None.
%% A JSON.Value tree, the one json.kex's own parser builds: Object(map with
%% String (binary) keys), Array(list), Text, Int, Real, Flag and Null. OTP
%% builds arrays and objects through the callbacks below; a scalar is wrapped
%% as it is pushed into one, or as the whole document. Any failure is None:
%% the Kex parser then runs and produces the positioned error.
decode(Text) ->
    Bin = kex_io:to_string_bin(Text),
    Decoders = #{null => 'Null',
                 array_push => fun(Value, Acc) -> [tree_node(Value) | Acc] end,
                 array_finish => fun(Acc, Old) ->
                                         {{'Array', lists:reverse(Acc)}, Old}
                                 end,
                 object_push => fun(Key, Value, Acc) -> [{Key, tree_node(Value)} | Acc] end,
                 %% Last duplicate key wins, as `Map.put` in a loop does.
                 object_finish => fun(Acc, Old) ->
                                          {{'Object', maps:from_list(lists:reverse(Acc))}, Old}
                                  end},
    try json:decode(Bin, ok, Decoders) of
        {Value, ok, Rest} ->
            case only_whitespace(Rest) of
                true -> {'Just', tree_node(Value)};
                false -> 'None'
            end
    catch
        _:_ -> 'None'
    end.

%% A scalar as its JSON.Value case. Arrays, objects and null come wrapped
%% from the decoder's callbacks.
tree_node(Text) when is_binary(Text) -> {'Text', Text};
tree_node(Number) when is_integer(Number) -> {'Int', Number};
tree_node(Number) when is_float(Number) -> {'Real', Number};
tree_node(true) -> {'Flag', true};
tree_node(false) -> {'Flag', false};
tree_node(Value) -> Value.

%% decodeCommented(Text) -> Just(Value) | None. JSONC: `decode` after
%% blanking out `//` and `/* */` comments, which json.kex accepts wherever it
%% accepts whitespace. Without this `allowComments: true` always ran the Kex
%% parser, taking seconds on a few kilobytes (kexhq/kex#405). An unterminated
%% comment is None, and the Kex parser reports it with its position.
decodeCommented(Text) ->
    case strip_comments(kex_io:to_string_bin(Text), []) of
        {ok, Stripped} -> decode(Stripped);
        error -> 'None'
    end.

%% Comment markers inside a string literal are text, so strings are copied
%% through as they are, escapes included.
strip_comments(<<>>, Acc) ->
    {ok, iolist_to_binary(lists:reverse(Acc))};
strip_comments(<<$", _/binary>> = Bin, Acc) ->
    End = string_end(Bin, 1),
    strip_comments(binary:part(Bin, End, byte_size(Bin) - End),
                   [binary:part(Bin, 0, End) | Acc]);
strip_comments(<<"//", Rest/binary>>, Acc) ->
    case binary:match(Rest, <<"\n">>) of
        {At, _} -> strip_comments(binary:part(Rest, At, byte_size(Rest) - At), [$\s | Acc]);
        nomatch -> strip_comments(<<>>, [$\s | Acc])
    end;
strip_comments(<<"/*", Rest/binary>>, Acc) ->
    case binary:match(Rest, <<"*/">>) of
        {At, _} -> strip_comments(binary:part(Rest, At + 2, byte_size(Rest) - At - 2), [$\s | Acc]);
        nomatch -> error
    end;
strip_comments(Bin, Acc) ->
    case binary:match(Bin, [<<"\"">>, <<"/">>]) of
        {0, _} ->
            %% A lone `/`: not a comment, and not JSON either. Kept, so the
            %% decoder rejects it and the Kex parser explains why.
            <<Slash, Rest/binary>> = Bin,
            strip_comments(Rest, [Slash | Acc]);
        {At, _} ->
            strip_comments(binary:part(Bin, At, byte_size(Bin) - At),
                           [binary:part(Bin, 0, At) | Acc]);
        nomatch ->
            strip_comments(<<>>, [Bin | Acc])
    end.

%% The offset just past the closing quote of the string literal whose body
%% starts at From, or the end of Bin when it is unterminated.
string_end(Bin, From) when From >= byte_size(Bin) -> byte_size(Bin);
string_end(Bin, From) ->
    case binary:match(Bin, [<<"\\">>, <<"\"">>], [{scope, {From, byte_size(Bin) - From}}]) of
        {At, 1} ->
            case binary:at(Bin, At) of
                $" -> At + 1;
                _ -> string_end(Bin, At + 2)
            end;
        nomatch -> byte_size(Bin)
    end.

%% locateError(Text, AllowComments) -> Just(JSON.Error) | None. Why a text
%% `decode` refused, as the JSON.Error json.kex's own parser reports: the
%% same variant, text and character position, found by the same rules in the
%% same order. Running that parser to learn where a document goes wrong took
%% a hundred times longer than OTP's decoder took to refuse it
%% (kexhq/kex#1075). json_parsing_parity.kex and json.spec.kex hold the two
%% to each other. None for what this does not vouch for, invalid UTF-8 or a
%% document it finds no fault in, and json.kex's parser runs.
locateError(Text, AllowComments) ->
    Bin = kex_io:to_string_bin(Text),
    try document(Bin, AllowComments) of
        _ -> 'None'
    catch
        throw:{json_error, Error, Rest} ->
            Prefix = binary:part(Bin, 0, byte_size(Bin) - byte_size(Rest)),
            {'Just', erlang:append_element(Error, character_count(Prefix, 0))};
        throw:unsure -> 'None'
    end.

%% Each step takes the rest of the text and answers what follows the part it
%% read. A fault is thrown with the rest of the text at its position, and the
%% JSON.Error without its last field, that position.
fault(Error, At) -> throw({json_error, Error, At}).

document(Bin, C) ->
    case ignored(value(Bin, C), C) of
        <<>> -> ok;
        Rest -> fault({'TrailingInput'}, Rest)
    end.

value(Text, C) ->
    case ignored(Text, C) of
        <<>> = Rest -> fault({'UnexpectedEnd'}, Rest);
        <<$n, _/binary>> = Rest -> literal(Rest, <<"null">>);
        <<$t, _/binary>> = Rest -> literal(Rest, <<"true">>);
        <<$f, _/binary>> = Rest -> literal(Rest, <<"false">>);
        <<$", Rest/binary>> -> string_body(Rest);
        <<$[, Rest/binary>> -> array(Rest, C);
        <<${, Rest/binary>> -> object(Rest, C);
        <<B, _/binary>> = Rest when B =:= $-; B >= $0, B =< $9 -> number(Rest);
        Rest -> fault({'UnexpectedCharacter', character(Rest)}, Rest)
    end.

ignored(Text, false) -> whitespace(Text);
ignored(Text, true) -> comments(whitespace(Text)).

whitespace(<<B, Rest/binary>>) when B =:= $\s; B =:= $\t; B =:= $\n; B =:= $\r ->
    whitespace(Rest);
whitespace(Text) -> Text.

comments(<<"//", Rest/binary>>) ->
    case binary:match(Rest, <<"\n">>) of
        {At, _} -> comments(whitespace(binary:part(Rest, At, byte_size(Rest) - At)));
        nomatch -> <<>>
    end;
comments(<<"/*", Rest/binary>> = Start) ->
    case binary:match(Rest, <<"*/">>) of
        {At, _} -> comments(whitespace(binary:part(Rest, At + 2, byte_size(Rest) - At - 2)));
        nomatch -> fault({'UnterminatedComment'}, Start)
    end;
comments(Text) -> Text.

literal(Text, Literal) ->
    Size = byte_size(Literal),
    case Text of
        <<Literal:Size/binary, Rest/binary>> -> Rest;
        _ -> fault({'InvalidLiteral', Literal}, Text)
    end.

%% A string's body, from just past its opening quote.
string_body(<<>> = Rest) -> fault({'UnexpectedEnd'}, Rest);
string_body(<<$", Rest/binary>>) -> Rest;
string_body(<<$\\, Escaped/binary>> = Escape) -> string_body(string_escape(Escaped, Escape));
string_body(<<B, _/binary>> = Rest) when B < 32 -> fault({'UnexpectedCharacter', <<B>>}, Rest);
string_body(<<B, Rest/binary>>) when B < 128 -> string_body(Rest);
string_body(<<_/utf8, Rest/binary>>) -> string_body(Rest);
string_body(_) -> throw(unsure).

string_escape(<<>> = Rest, _) -> fault({'UnexpectedEnd'}, Rest);
string_escape(<<B, Rest/binary>>, _)
  when B =:= $"; B =:= $\\; B =:= $/; B =:= $b; B =:= $f; B =:= $n; B =:= $r; B =:= $t ->
    Rest;
string_escape(<<$u, Rest/binary>>, Escape) -> unicode_escape(Rest, Escape);
string_escape(Rest, Escape) -> fault({'InvalidEscape', character(Rest)}, Escape).

unicode_escape(Text, Escape) ->
    case hex_quad(Text, Escape) of
        {First, Rest} when First >= 16#d800, First =< 16#dbff ->
            case Rest of
                <<"\\u", Low/binary>> ->
                    case hex_quad(Low, Rest) of
                        {Second, After} when Second >= 16#dc00, Second =< 16#dfff -> After;
                        _ -> fault({'InvalidUnicodeEscape', <<"invalid low surrogate">>}, Rest)
                    end;
                _ ->
                    fault({'InvalidUnicodeEscape', <<"missing low surrogate">>}, Escape)
            end;
        {First, _} when First >= 16#dc00, First =< 16#dfff ->
            fault({'InvalidUnicodeEscape', <<"unexpected low surrogate">>}, Escape);
        {_, Rest} ->
            Rest
    end.

hex_quad(Text, Escape) -> hex_quad(Text, Escape, 4, 0).

hex_quad(Rest, _, 0, Value) -> {Value, Rest};
hex_quad(<<>> = Rest, _, _, _) -> fault({'UnexpectedEnd'}, Rest);
hex_quad(<<B, Rest/binary>>, Escape, Left, Value) when B >= $0, B =< $9 ->
    hex_quad(Rest, Escape, Left - 1, Value * 16 + B - $0);
hex_quad(<<B, Rest/binary>>, Escape, Left, Value) when B >= $a, B =< $f ->
    hex_quad(Rest, Escape, Left - 1, Value * 16 + B - $a + 10);
hex_quad(<<B, Rest/binary>>, Escape, Left, Value) when B >= $A, B =< $F ->
    hex_quad(Rest, Escape, Left - 1, Value * 16 + B - $A + 10);
hex_quad(Rest, Escape, _, _) ->
    fault({'InvalidUnicodeEscape', character(Rest)}, Escape).

array(Text, C) ->
    case ignored(Text, C) of
        <<$], Rest/binary>> -> Rest;
        Rest -> elements(Rest, C)
    end.

elements(Text, C) ->
    case ignored(value(Text, C), C) of
        <<$], Rest/binary>> -> Rest;
        <<$,, Next/binary>> ->
            case ignored(Next, C) of
                <<$], _/binary>> = Rest -> fault({'UnexpectedCharacter', <<"]">>}, Rest);
                Rest -> elements(Rest, C)
            end;
        <<>> = Rest -> fault({'UnexpectedEnd'}, Rest);
        Rest -> fault({'UnexpectedCharacter', character(Rest)}, Rest)
    end.

object(Text, C) ->
    case ignored(Text, C) of
        <<$}, Rest/binary>> -> Rest;
        Rest -> members(Rest, C)
    end.

members(<<$", Key/binary>>, C) ->
    AfterValue =
        case ignored(string_body(Key), C) of
            <<$:, Value/binary>> -> value(Value, C);
            NoColon -> fault({'UnexpectedCharacter', <<"expected :">>}, NoColon)
        end,
    case ignored(AfterValue, C) of
        <<$}, Rest/binary>> -> Rest;
        <<$,, Next/binary>> ->
            case ignored(Next, C) of
                <<$}, _/binary>> = Rest -> fault({'UnexpectedCharacter', <<"}">>}, Rest);
                Rest -> members(Rest, C)
            end;
        <<>> = Rest -> fault({'UnexpectedEnd'}, Rest);
        Rest -> fault({'UnexpectedCharacter', character(Rest)}, Rest)
    end;
members(Rest, _) ->
    fault({'UnexpectedCharacter', <<"expected object key">>}, Rest).

%% A number's text, as json.kex's parseNumber reads it: the text read so far
%% is what a fault names. A Float that does not fit is the one fault in text
%% of the right form, and Float.parse finds it with Float.fromDigits.
number(Start) ->
    Signed = case Start of <<$-, S/binary>> -> S; _ -> Start end,
    Whole =
        case Signed of
            <<$0, D, _/binary>> when D >= $0, D =< $9 ->
                fault({'InvalidNumber', read(Start, Signed, 2)}, Start);
            <<$0, Rest/binary>> -> Rest;
            <<D, _/binary>> when D >= $1, D =< $9 -> digits(Signed);
            _ -> fault({'InvalidNumber', read(Start, Signed, 0)}, Start)
        end,
    Fraction =
        case Whole of
            <<$., F/binary>> -> digits_after(Start, F);
            _ -> Whole
        end,
    After =
        case Fraction of
            <<E, X/binary>> when E =:= $e; E =:= $E ->
                Exponent = case X of <<P, Y/binary>> when P =:= $+; P =:= $- -> Y; _ -> X end,
                digits_after(Start, Exponent);
            _ -> Fraction
        end,
    case After =:= Whole of
        true -> After;
        false ->
            case kex_intrinsic_float:fromDigits(read(Start, After, 0)) of
                'None' -> fault({'InvalidNumber', read(Start, After, 0)}, Start);
                _ -> After
            end
    end.

digits_after(_Start, <<D, _/binary>> = Text) when D >= $0, D =< $9 -> digits(Text);
digits_after(Start, Text) -> fault({'InvalidNumber', read(Start, Text, 0)}, Start).

digits(<<D, Rest/binary>>) when D >= $0, D =< $9 -> digits(Rest);
digits(Rest) -> Rest.

%% The text from Start up to Rest, and Extra bytes beyond.
read(Start, Rest, Extra) ->
    binary:part(Start, 0, byte_size(Start) - byte_size(Rest) + Extra).

%% The character Text starts with, as a String: how json.kex names it.
character(<<C/utf8, _/binary>>) -> <<C/utf8>>;
character(_) -> throw(unsure).

character_count(<<>>, N) -> N;
character_count(<<B, Rest/binary>>, N) when B band 16#c0 =:= 16#80 -> character_count(Rest, N);
character_count(<<_, Rest/binary>>, N) -> character_count(Rest, N + 1).

only_whitespace(<<>>) -> true;
only_whitespace(<<C, Rest/binary>>) when C =:= $\s; C =:= $\t; C =:= $\n; C =:= $\r ->
    only_whitespace(Rest);
only_whitespace(_) -> false.

%% encode(Value) -> Just(Text) | None. Mirrors json.kex's `stringify` rule for
%% rule: object keys come out in canonical (sorted) order, a record's fields
%% in declaration order, and strings escape exactly the characters
%% `encodeString` does and nothing else. A value this fast path cannot name
%% faithfully (a plain tuple, an atom, a char, a constructor) answers None,
%% and json.kex walks it with the Type API instead.
encode(Value) ->
    try {'Just', iolist_to_binary(value(Value))}
    catch throw:unsupported -> 'None'
    after erase(?FIELD_NAMES)
    end.

value('None') -> <<"null">>;
%% An optional is JSON's nullable: `Just(x)` is `x`, as `None` is `null`.
value({'Just', V}) -> value(V);
value(true) -> <<"true">>;
value(false) -> <<"false">>;
value(V) when is_integer(V) -> integer_to_binary(V);
value(V) when is_float(V) -> kex_io:to_string_bin(V);
value(V) when is_binary(V) -> string(V);
value(V) when is_list(V) -> [$[, lists:join($,, [value(E) || E <- V]), $]];
value(V) when is_map(V) ->
    Fields = [[string(key(K)), $:, value(Item)] || {K, Item} <- lists:sort(maps:to_list(V))],
    [${, lists:join($,, Fields), $}];
%% A `Type` value is a record too, but `Type.of` answers the type it
%% describes rather than `Type`, so json.kex finds other fields (or none) for
%% it: left to json.kex.
value({'Type', _, _, _}) -> throw(unsupported);
value(V) when is_tuple(V), tuple_size(V) > 1, is_atom(element(1, V)) -> record(V);
value(_) -> throw(unsupported).

%% A record is an object of its fields, in declaration order: json.kex's
%% `Type.fieldValues` zipped with `Type.of(value).fields`, which is what
%% `recordValues` and `fieldLayoutsOf` answer. A record anywhere in a value
%% used to send all of it down that walk (kexhq/kex#1102).
record(V) ->
    case kex_intrinsic_type:'recordValues'(V) of
        {'Just', Values} ->
            Names = field_names(element(1, V), length(Values)),
            [${, lists:join($,, lists:zipwith(fun(Name, Item) -> [Name, $:, value(Item)] end,
                                              Names, Values)), $}];
        'None' -> throw(unsupported)
    end.

%% A record type's field names, encoded as JSON strings, looked up once per
%% type per `encode` rather than once per value. A layout that does not name
%% every field is left to json.kex.
field_names(Tag, Arity) ->
    Cache = case get(?FIELD_NAMES) of undefined -> #{}; Found -> Found end,
    case Cache of
        #{Tag := Names} when is_list(Names) -> Names;
        #{Tag := unsupported} -> throw(unsupported);
        _ ->
            Layout = kex_intrinsic_type:'fieldLayoutsOf'(atom_to_binary(Tag, utf8)),
            Names = case length(Layout) of
                        Arity -> [iolist_to_binary(string(Name)) || {Name, _, _, _} <- Layout];
                        _ -> unsupported
                    end,
            put(?FIELD_NAMES, Cache#{Tag => Names}),
            field_names(Tag, Arity)
    end.

%% json.kex's objectKey: a String key as-is; anything else by its text, minus
%% the leading colon an atom's text carries.
key(K) when is_binary(K) -> K;
%% An atom's own name: its text form quotes one that is not a plain
%% identifier (`:"two words"`), and those quotes are not part of the key.
key(K) when is_atom(K) -> atom_to_binary(K, utf8);
key(K) ->
    case kex_io:to_string_bin(K) of
        <<$:, Rest/binary>> -> Rest;
        Text -> Text
    end.

%% Byte-wise is exact: every byte escaped is ASCII, and no byte of a UTF-8
%% multi-byte sequence is below 128.
string(S) -> [$", escape(S, S, 0, 0, []), $"].

%% Runs that need no escape are copied as slices of the original binary, the
%% way OTP's json does; one list cell per byte made strings the slowest part
%% of encoding. Start and Len are the run so far, Orig the whole string.
escape(<<C, R/binary>>, Orig, Start, Len, Acc) when C >= 32, C =/= $", C =/= $\\ ->
    escape(R, Orig, Start, Len + 1, Acc);
escape(<<C, R/binary>>, Orig, Start, Len, Acc) ->
    escape(R, Orig, Start + Len + 1, 0, [escaped(C), binary_part(Orig, Start, Len) | Acc]);
escape(<<>>, Orig, 0, _, []) -> Orig;
escape(<<>>, Orig, Start, Len, Acc) -> lists:reverse(Acc, [binary_part(Orig, Start, Len)]).

escaped($") -> <<"\\\"">>;
escaped($\\) -> <<"\\\\">>;
escaped(8) -> <<"\\b">>;
escaped(12) -> <<"\\f">>;
escaped($\n) -> <<"\\n">>;
escaped($\r) -> <<"\\r">>;
escaped($\t) -> <<"\\t">>;
escaped(C) ->
    Hex = string:lowercase(integer_to_binary(C, 16)),
    Pad = binary:copy(<<"0">>, 4 - byte_size(Hex)),
    <<"\\u", Pad/binary, Hex/binary>>.
