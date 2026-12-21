%% Kex.Intrinsic.String — BEAM primitive backend for the string intrinsics.
%% A Kex String is a UTF-8 binary; a Char is a bare codepoint integer. Thin
%% wrappers over the `string`/`unicode` BIFs (which preserve the binary
%% representation); the typed string stdlib lives in the Kex prelude
%% (src/stdlib/string.kex). Receiver is the first argument.
-module(kex_intrinsic_string).
-export([upperCase/1, lowerCase/1, trim/1, trimStart/1, trimEnd/1, find/2, split/1, split/2, split/3, split/4, lines/1, graphemes/1, replace/3, chars/1, fromChars/1, count/1, take/2, drop/2, at/2, charAtByte/2, byteSlice/3,
          'startsWith?'/2, 'endsWith?'/2, 'contains?'/2, fromCodepoint/1,
          bytes/1, fromBytes/1, graphemeCount/1,
          byteSize/1]).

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
%% Each steps over the spaces at its end and keeps the rest as it is, without
%% decoding the whole String to a codepoint list and encoding it again.
trim(S) -> trimEnd(trimStart(S)).

trimStart(<<C/utf8, Rest/binary>> = S) ->
    case kex_unicode_category:is_space(C) of
        true -> trimStart(Rest);
        false -> S
    end;
trimStart(S) -> S.

trimEnd(S) -> trim_end(S, byte_size(S)).

%% `End` is the byte offset the kept text ends at; the codepoint before it
%% starts at the last byte that does not continue one (10xxxxxx).
trim_end(_S, 0) -> <<>>;
trim_end(S, End) ->
    Start = codepoint_start(S, End - 1),
    <<_:Start/binary, C/utf8, _/binary>> = S,
    case kex_unicode_category:is_space(C) of
        true -> trim_end(S, Start);
        false -> binary:part(S, 0, End)
    end.

codepoint_start(S, At) when At > 0 ->
    case binary:at(S, At) band 16#C0 of
        16#80 -> codepoint_start(S, At - 1);
        _ -> At
    end;
codepoint_start(_S, At) -> At.

%% The compiled search for `Text`, kept in the process dictionary under
%% `Kind` from the last search of that kind for the same text. A program
%% splits or searches many strings for one separator: binary:split and
%% binary:match given the text compile it again on every call, which cost
%% more than the search itself on a short line (a split per line took half
%% again Erlang's time, a `contains?` six times its cached one). One entry
%% per kind, so the dictionary never grows with the texts searched for. It
%% keeps a copy of the text: a separator sliced out of a large binary would
%% otherwise keep all of that binary alive for as long as the entry stays.
compiled(Kind, Text) ->
    case get(Kind) of
        {Text, Compiled} -> Compiled;
        _ ->
            Compiled = binary:compile_pattern(Text),
            put(Kind, {binary:copy(Text), Compiled}),
            Compiled
    end.

%% find/2 — the codepoint index of the first occurrence of Sub, as Just, or
%% None. binary:match answers a BYTE offset, so count the codepoints before it.
find(S, <<>>) when is_binary(S) -> {'Just', 0};
find(S, Sub) ->
    case binary:match(S, compiled(kex_search_pattern, Sub)) of
        nomatch -> 'None';
        {Pos, _} -> {'Just', count_codepoints(binary:part(S, 0, Pos), 0)}
    end.

%% chars/1 — the string's characters as a real [Char] (tagged tuples).
chars(S) -> [{'Char', C} || C <- unicode:characters_to_list(S)].

%% fromChars/1 — the String of a [Char], the way back from chars/1 for the
%% String functions that work on the characters (src/stdlib/string.kex).
fromChars(Chars) -> unicode:characters_to_binary([C || {'Char', C} <- Chars]).

%% The String operations that need no [Char]: what a scanner calls in a
%% loop. By codepoint, as `chars` counts (string:length/1 counts grapheme
%% clusters, a `\r\n` as one).
count(S) -> count_codepoints(S, 0).

%% A String is valid UTF-8, so its codepoints are its bytes that do not
%% continue one (10xxxxxx). Counted in place: building the codepoint list to
%% measure it allocated a cell per character.
%%
%% Seven ASCII bytes are seven codepoints, so a run of ASCII is taken seven
%% bytes a step: about six times faster on ASCII text, and as fast as before
%% on any other. Seven, not eight: 56 bits stay a small integer, while a
%% 64-bit word is a bignum, allocated every step (five times slower on
%% non-ASCII text).
count_codepoints(<<Word:56, Rest/binary>>, N) when Word band 16#80808080808080 =:= 0 ->
    count_codepoints(Rest, N + 7);
count_codepoints(<<Byte, Rest/binary>>, N) when Byte band 16#C0 =:= 16#80 ->
    count_codepoints(Rest, N);
count_codepoints(<<_, Rest/binary>>, N) -> count_codepoints(Rest, N + 1);
count_codepoints(<<>>, N) -> N.
%% take/2, drop/2 and at/2 step over the first N codepoints and no further:
%% decoding the whole String made `s.take(1)` as slow as the String is long.
take(_S, N) when N =< 0 -> <<>>;
take(S, N) -> binary:part(S, 0, byte_size(S) - byte_size(after_codepoints(S, N))).
drop(S, N) when N =< 0 -> S;
drop(S, N) -> after_codepoints(S, N).
%% The character at a 0-based index, in Just, or None past either end.
at(S, I) when is_integer(I), I >= 0 ->
    case after_codepoints(S, I) of
        <<C/utf8, _/binary>> -> {'Just', {'Char', C}};
        _ -> 'None'
    end;
at(_S, _I) -> 'None'.

%% What follows the first N codepoints of S: empty when S has fewer.
after_codepoints(S, 0) -> S;
after_codepoints(<<_/utf8, Rest/binary>>, N) -> after_codepoints(Rest, N - 1);
after_codepoints(S, _N) -> S.

%% A cursor's view of a String by byte offset, for `Parsing.Input`.
%% charAtByte/2 is the Char whose encoding starts at byte Offset, or None at
%% or past the end; matching a sub-binary there is O(1). `at/2` counts
%% characters from the start, which means walking the binary, so a parser
%% calling it once per character was quadratic (kexhq/kex#852).
charAtByte(S, Off) when is_binary(S), is_integer(Off), Off >= 0, Off < byte_size(S) ->
    case S of
        <<_:Off/binary, C/utf8, _/binary>> -> {'Just', {'Char', C}};
        _ -> 'None'
    end;
charAtByte(_, _) -> 'None'.

%% byteSlice/3 — the text of the Count bytes from byte offset From, clamped to
%% S, sharing S's storage. A cursor only ever passes offsets on character
%% boundaries, which it got from charAtByte/2, so the slice is whole text.
byteSlice(S, From, Count) when is_binary(S), is_integer(From), is_integer(Count) ->
    Start = min(max(From, 0), byte_size(S)),
    binary:part(S, Start, min(max(Count, 0), byte_size(S) - Start));
byteSlice(_, _, _) -> <<>>.

%% bytes/1 — the string's UTF-8 encoding, one integer per byte. `chars` is the
%% TEXT view and this is the STORAGE view: "é" is one Char and two bytes.
bytes(S) when is_binary(S) -> binary_to_list(S);
bytes(_) -> [].

%% The STORAGE view without materialising it. `bytes` builds a list, so
%% `s.bytes.count` on a megabyte costs a million cons cells just to answer a
%% number; this answers from the binary itself. Indexing and slicing bytes
%% is Binary's (`s.to(Binary)`): a cut through a character would make a
%% String that is not UTF-8, which BEAM's own string functions reject.
byteSize(S) when is_binary(S) -> byte_size(S);
byteSize(_) -> 0.

%% graphemeCount/1 — the string's length in extended grapheme clusters
%% (Unicode UAX #29): `"e\x{301}"` (e + combining acute) and `"\r\n"` each
%% count as one, where `count` (codepoints, via
%% kex_intrinsic_list:length/1) counts two. `string:length/1` IS the
%% grapheme-cluster count on BEAM — it is the wrong primitive for `count`
%% (see kex_intrinsic_list:length/1's comment) but the right one here.
graphemeCount(S) -> string:length(S).

%% fromBytes/1 — the inverse, as Ok(String), or Error(InvalidUtf8(Offset))
%% (FileHandle's ReadError, as a text read reports it) at the first byte that
%% is not part of valid UTF-8. A String is TEXT, so the bytes are never turned
%% into replacement characters. A value outside 0..255 is no byte at all, and
%% is reported at its own offset.
fromBytes(Values) when is_list(Values) ->
    case first_non_byte(Values, 0) of
        {bad, At} -> {'Error', {'InvalidUtf8', At}};
        ok ->
            Bin = list_to_binary(Values),
            case unicode:characters_to_binary(Bin, utf8, utf8) of
                Valid when is_binary(Valid) -> {'Ok', Valid};
                {_, _, Rest} -> {'Error', {'InvalidUtf8', byte_size(Bin) - byte_size(Rest)}}
            end
    end;
fromBytes(_) -> {'Error', {'InvalidUtf8', 0}}.

first_non_byte([], _) -> ok;
first_non_byte([B | Rest], At) when is_integer(B), B >= 0, B =< 255 -> first_non_byte(Rest, At + 1);
first_non_byte(_, At) -> {bad, At}.

fromCodepoint(Value)
  when is_integer(Value), Value >= 0, Value =< 16#10ffff,
       not (Value >= 16#d800 andalso Value =< 16#dfff) ->
    {'Just', unicode:characters_to_binary([Value])};
fromCodepoint(_) -> 'None'.

%% split/1 — a bare `split` answers the words: the runs of non-whitespace,
%% where whitespace is what `Char.space?` and `trim` call it. No empty fields
%% (Ruby's and Elixir's bare split agree on this).
split(S) -> [unicode:characters_to_binary(W) || W <- words(unicode:characters_to_list(S))].

words(Cps) ->
    case lists:dropwhile(fun kex_unicode_category:is_space/1, Cps) of
        [] -> [];
        Rest ->
            {Word, Tail} = lists:splitwith(fun(C) -> not kex_unicode_category:is_space(C) end, Rest),
            [Word | words(Tail)]
    end.

%% lines/1 — the fields between `\n`s, each without a trailing `\r`, and
%% without the empty field after a final newline: one binary:split, where
%% `lines` written in Kex took a removeSuffix per line and three more walks.
%% Text with no `\r` has no line to strip one from: only its last, empty
%% line is dropped, without a look at every line's end.
lines(S) ->
    Parts = binary:split(S, <<"\n">>, [global]),
    case binary:match(S, <<"\r">>) of
        nomatch -> drop_last_empty(Parts);
        _ -> lines_of(Parts)
    end.

drop_last_empty([<<>>]) -> [];
drop_last_empty([Line]) -> [Line];
drop_last_empty([Line | Rest]) -> [Line | drop_last_empty(Rest)];
drop_last_empty([]) -> [].

lines_of([Last]) ->
    case strip_cr(Last) of
        <<>> -> [];
        Line -> [Line]
    end;
lines_of([Line | Rest]) -> [strip_cr(Line) | lines_of(Rest)];
lines_of([]) -> [].

strip_cr(Line) ->
    Size = byte_size(Line) - 1,
    case Line of
        <<Body:Size/binary, $\r>> -> Body;
        _ -> Line
    end.

%% split/2..4 keep every field, as Elixir's String.split does, for a String
%% separator as for a Regex: "" is one empty field and "a,b,," ends in two.
%% A positive Limit caps the field count, leaving the rest of the string
%% unsplit in the last field; zero or negative means no cap. Trim drops every
%% empty field, and a dropped field does not count toward Limit.
%% A Regex separator dispatches to the regex engine, so `str.split(re)` and
%% `str.split(",")` share one UFCS name — mirroring the same branch in
%% src/interpreter/stdlib/string.cxx. Constructing a Regex needs `using Regex`,
%% so that clause is unreachable without it.
split(S, Sep) -> split(S, Sep, 0, false).

split(S, Sep, Limit) -> split(S, Sep, Limit, false).

split(S, {'Regex.Regex', _} = Regex, Limit, Trim) -> kex_intrinsic_regex:split(S, Regex, Limit, Trim);
%% An empty separator is the string form of `.chars`: one field per character.
split(S, <<>>, Limit, _Trim) ->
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
split(S, Sep, Limit, Trim) when Limit > 0 -> split_capped(S, Sep, Limit, Trim, []);
split(S, Sep, _NoLimit, false) -> binary:split(S, compiled(kex_split_pattern, Sep), [global]);
split(S, Sep, _NoLimit, true) ->
    [F || F <- binary:split(S, compiled(kex_split_pattern, Sep), [global]), F =/= <<>>].

split_capped(S, _Sep, Limit, Trim, Acc) when length(Acc) >= Limit - 1 ->
    lists:reverse(keep_field(S, Trim, Acc));
split_capped(S, Sep, Limit, Trim, Acc) ->
    case binary:split(S, compiled(kex_split_pattern, Sep)) of
        [Field, Rest] -> split_capped(Rest, Sep, Limit, Trim, keep_field(Field, Trim, Acc));
        [Whole] -> lists:reverse(keep_field(Whole, Trim, Acc))
    end.

keep_field(<<>>, true, Acc) -> Acc;
keep_field(Field, _Trim, Acc) -> [Field | Acc].

%% graphemes/1 — the extended grapheme clusters (Unicode UAX #29), each as a
%% String: `"e\x{301}"` and `"\r\n"` are one cluster each. The one String
%% function that does not work on codepoints; `graphemeCount` is its count.
graphemes(S) -> [unicode:characters_to_binary([G]) || G <- string:to_graphemes(S)].

%% Global literal replacement. Empty pattern follows Ruby's boundary
%% semantics: "abc".replace("", "-") => "-a-b-c-".
replace(S, <<>>, Replacement) ->
    Chars = unicode:characters_to_list(S),
    iolist_to_binary(
      [Replacement,
       [[unicode:characters_to_binary([C]), Replacement] || C <- Chars]]);
replace(S, Pattern, Replacement) ->
    binary:replace(S, compiled(kex_replace_pattern, Pattern), Replacement, [global]).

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
'contains?'(S, Sub) when is_binary(S), is_binary(Sub) ->
    binary:match(S, compiled(kex_search_pattern, Sub)) =/= nomatch;
'contains?'(S, Sub) -> string:find(S, Sub) =/= nomatch.
