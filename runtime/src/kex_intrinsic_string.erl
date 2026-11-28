%% Kex.Intrinsic.String — BEAM primitive backend for the string intrinsics.
%% A Kex String is a UTF-8 binary; a Char is a bare codepoint integer. Thin
%% wrappers over the `string`/`unicode` BIFs (which preserve the binary
%% representation); the typed string stdlib lives in the Kex prelude
%% (src/stdlib/string.kex). Receiver is the first argument.
-module(kex_intrinsic_string).
-export([upperCase/1, lowerCase/1, trim/1, trimStart/1, trimEnd/1, find/2, split/1, split/2, split/3, replace/3, chars/1, fromChars/1, count/1, take/2, drop/2, at/2,
          'startsWith?'/2, 'endsWith?'/2, 'contains?'/2, fromCodepoint/1,
          bytes/1, fromBytes/1, graphemeCount/1,
          byteSize/1, byteAt/2, bytePart/3]).

%% upperCase/lowerCase also take a Char ({'Char', N}) — Char in, Char out
%% ('h'.upperCase → 'H'). A Char cannot expand, so it takes the SIMPLE
%% mapping (kex_unicode_case): `ß` stays `ß` as a Char, while the String
%% "ß" upcases to "SS" through the full mapping below. Same split as the
%% walker's.
%%
%% string:to_upper/1 used to back the Char path, but it is the pre-Unicode
%% function and only maps ISO-8859-1 — 'α'.upperCase and 'а'.upperCase were
%% silent no-ops on BEAM while the walker mapped them.
upperCase({'Char', C}) -> {'Char', kex_unicode_case:simple_upper(C)};
upperCase(C) when is_integer(C) -> kex_unicode_case:simple_upper(C);
upperCase(S) -> string:uppercase(S).
lowerCase({'Char', C}) -> {'Char', kex_unicode_case:simple_lower(C)};
lowerCase(C) when is_integer(C) -> kex_unicode_case:simple_lower(C);
lowerCase(S) -> string:lowercase(S).
%% trim/1, trimStart/1, trimEnd/1 — strip what `Char.space?` calls whitespace,
%% so the trims and the predicate never disagree (string:trim's own set leaves
%% NBSP behind).
trim(S) -> trimEnd(trimStart(S)).
trimStart(S) ->
    Cps = unicode:characters_to_list(S),
    unicode:characters_to_binary(lists:dropwhile(fun kex_unicode_category:is_space/1, Cps)).
trimEnd(S) ->
    Rev = lists:reverse(unicode:characters_to_list(S)),
    Kept = lists:dropwhile(fun kex_unicode_category:is_space/1, Rev),
    unicode:characters_to_binary(lists:reverse(Kept)).

%% find/2 — the codepoint index of the first occurrence of Sub, as Just, or
%% None. binary:match answers a BYTE offset, so count the codepoints before it.
find(S, <<>>) when is_binary(S) -> {'Just', 0};
find(S, Sub) ->
    case binary:match(S, Sub) of
        nomatch -> 'None';
        {Pos, _} -> {'Just', erlang:length(unicode:characters_to_list(binary:part(S, 0, Pos)))}
    end.

%% chars/1 — the string's characters as a real [Char] (tagged tuples).
chars(S) -> [{'Char', C} || C <- unicode:characters_to_list(S)].

%% fromChars/1 — the String of a [Char], the way back from chars/1 for the
%% String functions that work on the characters (src/stdlib/string.kex).
fromChars(Chars) -> unicode:characters_to_binary([C || {'Char', C} <- Chars]).

%% The String operations that need no [Char]: what a scanner calls in a
%% loop. By codepoint, as `chars` counts (string:length/1 counts grapheme
%% clusters, a `\r\n` as one).
count(S) -> erlang:length(unicode:characters_to_list(S)).
take(_S, N) when N =< 0 -> <<>>;
take(S, N) -> unicode:characters_to_binary(lists:sublist(unicode:characters_to_list(S), N)).
drop(S, N) when N =< 0 -> S;
drop(S, N) ->
    Cs = unicode:characters_to_list(S),
    unicode:characters_to_binary(lists:nthtail(min(N, erlang:length(Cs)), Cs)).
%% The character at a 0-based index, in Just, or None past either end.
at(S, I) when is_integer(I), I >= 0 ->
    Cs = unicode:characters_to_list(S),
    case I < erlang:length(Cs) of
        true -> {'Just', {'Char', lists:nth(I + 1, Cs)}};
        false -> 'None'
    end;
at(_S, _I) -> 'None'.

%% bytes/1 — the string's UTF-8 encoding, one integer per byte. `chars` is the
%% TEXT view and this is the STORAGE view: "é" is one Char and two bytes.
bytes(S) when is_binary(S) -> binary_to_list(S);
bytes(_) -> [].

%% The STORAGE view without materialising it. `bytes` builds a list, so
%% `s.bytes.count` on a megabyte costs a million cons cells just to answer a
%% number; these three answer from the binary itself.
byteSize(S) when is_binary(S) -> byte_size(S);
byteSize(_) -> 0.

%% Out of range is 'None', matching `at` on every other indexed type rather
%% than the badarg binary:at/2 would raise.
byteAt(S, I) when is_binary(S), is_integer(I), I >= 0, I < byte_size(S) ->
    {'Just', binary:at(S, I)};
byteAt(_, _) -> 'None'.

%% Clamped rather than raising: a slice past the end yields what is there,
%% the way `take`/`drop` already behave.
bytePart(S, Off, Len) when is_binary(S), is_integer(Off), is_integer(Len) ->
    Size = byte_size(S),
    Start = min(max(Off, 0), Size),
    Count = min(max(Len, 0), Size - Start),
    binary:part(S, Start, Count);
bytePart(_, _, _) -> <<>>.

%% graphemeCount/1 — the string's length in extended grapheme clusters
%% (Unicode UAX #29): `"e\x{301}"` (e + combining acute) and `"\r\n"` each
%% count as one, where `count` (codepoints, via
%% kex_intrinsic_list:length/1) counts two. `string:length/1` IS the
%% grapheme-cluster count on BEAM — it is the wrong primitive for `count`
%% (see kex_intrinsic_list:length/1's comment) but the right one here.
graphemeCount(S) -> string:length(S).

%% fromBytes/1 — the inverse. A String is TEXT, so bytes outside 0..255 or a
%% malformed UTF-8 sequence answer None rather than building a binary that
%% would decode to replacement characters.
fromBytes(Values) when is_list(Values) ->
    case lists:all(fun(B) -> is_integer(B) andalso B >= 0 andalso B =< 255 end,
                   Values) of
        false -> 'None';
        true ->
            Bin = list_to_binary(Values),
            case unicode:characters_to_binary(Bin, utf8, utf8) of
                Valid when is_binary(Valid) -> {'Just', Valid};
                _ -> 'None'
            end
    end;
fromBytes(_) -> 'None'.

fromCodepoint(Value)
  when is_integer(Value), Value >= 0, Value =< 16#10ffff,
       not (Value >= 16#d800 andalso Value =< 16#dfff) ->
    {'Just', unicode:characters_to_binary([Value])};
fromCodepoint(_) -> 'None'.

%% split/1 — Ruby's bare `split`: the runs of non-whitespace, where
%% whitespace is what `Char.space?` and `trim` call it. No empty fields.
split(S) -> [unicode:characters_to_binary(W) || W <- words(unicode:characters_to_list(S))].

words(Cps) ->
    case lists:dropwhile(fun kex_unicode_category:is_space/1, Cps) of
        [] -> [];
        Rest ->
            {Word, Tail} = lists:splitwith(fun(C) -> not kex_unicode_category:is_space(C) end, Rest),
            [Word | words(Tail)]
    end.

%% split/2 and split/3 follow Ruby, for a String separator as for a Regex:
%% "" gives no fields, trailing empty fields are dropped unless Limit is
%% non-zero, and a positive Limit caps the field count, leaving the rest of
%% the string unsplit in the last field.
%% A Regex separator dispatches to the regex engine, so `str.split(re)` and
%% `str.split(",")` share one UFCS name — mirroring the same branch in
%% src/interpreter/stdlib/string.cxx. Constructing a Regex needs `using Regex`,
%% so that clause is unreachable without it.
split(S, Sep) -> split(S, Sep, 0).

split(S, {'Regex.Regex', _} = Regex, Limit) -> kex_intrinsic_regex:split(S, Regex, Limit);
split(<<>>, _Sep, _Limit) -> [];
%% An empty separator is the string form of `.chars`: one field per character.
split(S, <<>>, Limit) ->
    Chars = [<<C/utf8>> || C <- unicode:characters_to_list(S)],
    case Limit > 0 andalso length(Chars) > Limit of
        true ->
            {Head, Tail} = lists:split(Limit - 1, Chars),
            Head ++ [iolist_to_binary(Tail)];
        false -> Chars
    end;
%% By codepoint, as every String function counts. `string:split/3` works on
%% grapheme clusters, so a combining mark or the `\r` of a `\r\n` pair hid a
%% separator the walker found. Both sides are valid UTF-8, so a byte match
%% can only start and end on codepoint boundaries.
split(S, Sep, Limit) when Limit > 0 -> split_capped(S, Sep, Limit);
split(S, Sep, 0) -> drop_trailing_empty(binary:split(S, Sep, [global]));
split(S, Sep, _Negative) -> binary:split(S, Sep, [global]).

split_capped(S, _Sep, 1) -> [S];
split_capped(S, Sep, Limit) ->
    case binary:split(S, Sep) of
        [Field, Rest] -> [Field | split_capped(Rest, Sep, Limit - 1)];
        Whole -> Whole
    end.

drop_trailing_empty(Fields) ->
    lists:reverse(lists:dropwhile(fun(F) -> F =:= <<>> end, lists:reverse(Fields))).

%% Global literal replacement. Empty pattern follows Ruby's boundary
%% semantics: "abc".replace("", "-") => "-a-b-c-".
replace(S, <<>>, Replacement) ->
    Chars = unicode:characters_to_list(S),
    iolist_to_binary(
      [Replacement,
       [[unicode:characters_to_binary([C]), Replacement] || C <- Chars]]);
replace(S, Pattern, Replacement) ->
    binary:replace(S, Pattern, Replacement, [global]).

'startsWith?'(S, Pre) ->
    Sz = byte_size(Pre),
    byte_size(S) >= Sz andalso binary:part(S, 0, Sz) =:= Pre.
'endsWith?'(S, Suf) ->
    Sz = byte_size(Suf),
    byte_size(S) >= Sz andalso binary:part(S, byte_size(S) - Sz, Sz) =:= Suf.
%% contains?/2 — substring search by codepoint, the unit `indexOf` uses.
%% `string:find/2` matches grapheme clusters, so `"e\x{301}"` did not
%% contain `"e"` on BEAM while its `indexOf("e")` was `Just(0)`.
'contains?'(_S, <<>>) -> true;
'contains?'(S, Sub) when is_binary(S), is_binary(Sub) -> binary:match(S, Sub) =/= nomatch;
'contains?'(S, Sub) -> string:find(S, Sub) =/= nomatch.
