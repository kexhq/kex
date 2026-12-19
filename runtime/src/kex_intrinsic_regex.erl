%% Kex.Intrinsic.Regex — BEAM primitive backend for the regex intrinsics.
%% The typed Regex stdlib lives in src/stdlib/regex.kex. Receiver is the first
%% argument. Must match src/interpreter/stdlib/regex.cxx behaviour exactly —
%% the decisions both backends implement are documented inline below.
%%
%% Erlang's `re` is built on PCRE, the same engine family the interpreter uses
%% through PCRE2, so the pattern *language* agrees for free. What does NOT
%% agree for free, and is handled explicitly below:
%%
%%   1. `[unicode, ucp]` must be passed or \d/\w silently mean ASCII only.
%%   2. `{capture, all, binary}` renders a non-participating group and a group
%%      that matched "" both as <<>>. Only `index` mode distinguishes them
%%      ({-1,0} vs a real offset), and that distinction is the Match contract.
%%   3. Named captures come back from `all_names` sorted by NAME with the names
%%      stripped; they must be zipped with re:inspect/2's namelist, which is
%%      also sorted. Here they are resolved to group NUMBERS instead, so the
%%      name and the index address the same capture.
%%   4. Offsets are byte offsets into UTF-8; Kex strings are logical text, so
%%      every offset crossing into Kex is converted to a character offset.
-module(kex_intrinsic_regex).
-export([compile/1, tag/2, validate/1, quote/1, matches/2, 'matches?'/2,
         scan/2, replace/3, replace/4, split/2, split/3, split/4]).


%% Pinned on both backends. Without ucp, `\d` matches only [0-9] here while
%% PCRE2_UCP makes it match Arabic-Indic digits in the interpreter.
-define(COMPILE_OPTS, [unicode, ucp]).

%% ---------------------------------------------------------------------------
%% Compiling
%% ---------------------------------------------------------------------------

%% Regex is the record {'Regex.Regex', Source} — it carries only its pattern source;
%% the compiled form is derived on use (and cached by the VM's own re cache).
%% A compiled {re_pattern,...} must never be embedded in an artifact, since it
%% bakes in the host's PCRE version.
%%
%% compile(Source) -> {'Ok', Regex} | {'Error', RegexError}
%% RegexError is the record {'Regex.RegexError', Source, Position, Message}.
compile(Source) when is_binary(Source) ->
    case re:compile(Source, ?COMPILE_OPTS) of
        {ok, _} -> {'Ok', {'Regex.Regex', Source}};
        {error, {Reason, Position}} ->
            {'Error', {'Regex.RegexError', Source,
                       char_offset(Source, Position),
                       unicode:characters_to_binary(Reason)}}
    end;
compile(_) ->
    {'Error', {'Regex.RegexError', <<>>, 0, <<"regex expects a String">>}}.

%% tag(Parts, Values) -> Regex — the tagged-literal ABI. `` regex`\d+` ``
%% lowers to regex(Parts, Values) and returns a BARE Regex, not a Result: the
%% pattern is known at compile time, so it cannot fail. Interpolated values are
%% escaped per character, so a value contributes literal text and can never
%% inject pattern syntax.
tag(Parts, Values) ->
    Source = iolist_to_binary(splice(Parts, Values)),
    case re:compile(Source, ?COMPILE_OPTS) of
        {ok, _} -> {'Regex.Regex', Source};
        {error, {Reason, _}} ->
            %% The walker's own wording, as a binary so it prints as text
            %% rather than a raw `{invalid_regex, ...}` term.
            erlang:error(iolist_to_binary(
                           [<<"invalid regex `">>, Source, <<"`: ">>,
                            unicode:characters_to_binary(Reason)]))
    end.

splice([], _) -> [];
splice([Part | Parts], []) -> [Part | splice(Parts, [])];
splice([Part | Parts], [Value | Values]) ->
    [Part, quote(to_binary(Value)) | splice(Parts, Values)].

to_binary(V) when is_binary(V) -> V;
to_binary(V) -> unicode:characters_to_binary(io_lib:format("~ts", [V])).

%% validate(Source) -> {'Just', {Offset, Message}} | 'None' — backs
%% validateRegex. The offset is a BYTE offset (unlike RegexError.position),
%% because TaggedValidation.ByteSpan is defined in bytes.
validate(Source) when is_binary(Source) ->
    case re:compile(Source, ?COMPILE_OPTS) of
        {ok, _} -> 'None';
        {error, {Reason, Position}} ->
            {'Just', {Position, unicode:characters_to_binary(Reason)}}
    end;
validate(_) -> 'None'.

%% Escapes each metacharacter individually rather than wrapping in \Q...\E:
%% a value containing \E would close the quoted span early, turning the rest
%% into live pattern syntax. Mirrors Regex::quote in the interpreter.
quote(S) when is_binary(S) ->
    << <<(escape_char(C))/binary>> || <<C>> <= S >>;
quote(_) -> <<>>.

escape_char(C) when C >= $a, C =< $z -> <<C>>;
escape_char(C) when C >= $A, C =< $Z -> <<C>>;
escape_char(C) when C >= $0, C =< $9 -> <<C>>;
escape_char($_) -> <<"_">>;
%% Bytes >= 128 are UTF-8 continuation/lead bytes, never metacharacters —
%% escaping them would corrupt the encoding.
escape_char(C) when C >= 128 -> <<C>>;
escape_char(C) -> <<$\\, C>>.

%% ---------------------------------------------------------------------------
%% Matching
%% ---------------------------------------------------------------------------

%% matches(Subject, Regex) -> {'Just', Match} | 'None'. Unanchored.
matches(Subject, {'Regex.Regex', Source}) when is_binary(Subject) ->
    Compiled = compiled(Source),
    case run(Subject, Compiled, 0) of
        nomatch -> 'None';
        {match, [{Start, _} | _] = Captures} ->
            {_, Offset} = advance(Subject, {0, 0}, Start),
            {'Just', build_match(Subject, name_table(Compiled, Source), Captures, Offset)}
    end;
matches(_, _) -> 'None'.

'matches?'(Subject, {'Regex.Regex', Source}) when is_binary(Subject) ->
    case run(Subject, compiled(Source), 0) of
        nomatch -> false;
        {match, _} -> true
    end;
'matches?'(_, _) -> false.

%% An operation compiles its pattern once, not once per match.
compiled(Source) ->
    {ok, Compiled} = re:compile(Source, ?COMPILE_OPTS),
    Compiled.

%% index mode, not binary mode — see the header note. Returns the raw
%% [{Start, Len}] list including {-1, 0} for groups that did not participate.
run(Subject, Compiled, Offset) ->
    answered(re:run(Subject, Compiled, [{offset, Offset}, {capture, all, index}, report_errors])).

%% A match `re` gave up on (its match or recursion limit, reached by a pattern
%% that backtracks too much on this input) is no answer, and must not read as
%% `nomatch`: a check that rejects what a pattern finds would let exactly that
%% input through (kexhq/kex#1242). Without `report_errors`, re:run says
%% `nomatch` for it. A run-time error instead, worded as the walker words it.
answered({error, _}) ->
    erlang:error(<<"runtime error: regex match gave up: the pattern backtracks too much on this input">>);
answered(Answer) -> Answer.

%% Builds the Match record {'Regex.Match', Captures, Offset} where Captures is a Kex map
%% keyed by group number AND by name atom, exactly as the interpreter builds it.
%% A group that did not participate is left out entirely, which is what makes
%% get(:opt) return None while a group matching "" returns Just(<<>>).
%% Offset is the match's start in characters, not the bytes `re` reports.
build_match(Subject, Names, Captures, Offset) ->
    Numbered = numbered_entries(Subject, Captures, 0, []),
    Named = [{Name, Value}
             || {Name, Number} <- Names,
                {ok, Value} <- [nth_capture(Subject, Captures, Number)]],
    {'Regex.Match', maps:from_list(Numbered ++ Named), Offset}.

%% A cursor {Byte, Char} into the subject, moved forward to byte To by counting
%% only the characters in between. Matches come left to right, so a scan
%% counts each byte once instead of from the start of the text for every match.
advance(Subject, {Byte, Char}, To) ->
    {To, Char + count_chars(binary:part(Subject, Byte, To - Byte), 0)}.

%% Characters in valid UTF-8: the bytes that are not continuation bytes.
count_chars(<<>>, N) -> N;
count_chars(<<B, Rest/binary>>, N) when B band 16#C0 =:= 16#80 -> count_chars(Rest, N);
count_chars(<<_, Rest/binary>>, N) -> count_chars(Rest, N + 1).

numbered_entries(_Subject, [], _Index, Acc) -> lists:reverse(Acc);
numbered_entries(Subject, [{-1, _} | Rest], Index, Acc) ->
    numbered_entries(Subject, Rest, Index + 1, Acc);
numbered_entries(Subject, [{Start, Len} | Rest], Index, Acc) ->
    Value = binary:part(Subject, Start, Len),
    numbered_entries(Subject, Rest, Index + 1, [{Index, Value} | Acc]).

nth_capture(Subject, Captures, Number) ->
    case Number < length(Captures) of
        false -> skip;
        true ->
            case lists:nth(Number + 1, Captures) of
                {-1, _} -> skip;
                {Start, Len} -> {ok, binary:part(Subject, Start, Len)}
            end
    end.

%% Named groups resolved to their group NUMBER, so a name and its index address
%% the same capture. Deliberately NOT re:run's `all_names`, which returns values
%% sorted by name with the names stripped — zipping those against the namelist
%% is easy to get subtly wrong (it silently swaps values between names).
name_table(Compiled, Source) ->
    case re:inspect(Compiled, namelist) of
        {namelist, []} -> [];
        {namelist, Names} ->
            %% Group numbers come from matching each name against the pattern's
            %% own (?<name>...) declarations, in declaration order.
            Numbers = name_numbers(Source, Names),
            [{binary_to_atom(N, utf8), Num} || {N, Num} <- Numbers]
    end.

%% Determines each named group's number by counting capturing groups up to its
%% declaration. re does not expose this directly, so the pattern is scanned:
%% every "(" that is not "(?" opens a numbered group, and "(?<name>" / "(?'name'"
%% / "(?P<name>" open a numbered group that also carries a name.
name_numbers(Source, Names) ->
    Found = scan_groups(Source, 0, 0, []),
    [{N, Num} || N <- Names, {FN, Num} <- Found, FN =:= N].

scan_groups(<<>>, _Index, _Depth, Acc) -> lists:reverse(Acc);
scan_groups(<<$\\, _C, Rest/binary>>, Index, Depth, Acc) ->
    scan_groups(Rest, Index, Depth, Acc);
scan_groups(<<"(?<", Rest/binary>>, Index, Depth, Acc) ->
    named_group(Rest, Index, Depth, Acc, $>);
scan_groups(<<"(?'", Rest/binary>>, Index, Depth, Acc) ->
    named_group(Rest, Index, Depth, Acc, $');
scan_groups(<<"(?P<", Rest/binary>>, Index, Depth, Acc) ->
    named_group(Rest, Index, Depth, Acc, $>);
%% (?: (?= (?! (?# etc. — non-capturing, so the group number does not advance.
scan_groups(<<"(?", Rest/binary>>, Index, Depth, Acc) ->
    scan_groups(Rest, Index, Depth, Acc);
scan_groups(<<$(, Rest/binary>>, Index, Depth, Acc) ->
    scan_groups(Rest, Index + 1, Depth, Acc);
scan_groups(<<_C, Rest/binary>>, Index, Depth, Acc) ->
    scan_groups(Rest, Index, Depth, Acc).

named_group(Bin, Index, Depth, Acc, Terminator) ->
    case binary:split(Bin, <<Terminator>>) of
        [Name, Rest] ->
            scan_groups(Rest, Index + 1, Depth, [{Name, Index + 1} | Acc]);
        _ ->
            scan_groups(Bin, Index + 1, Depth, Acc)
    end.

%% ---------------------------------------------------------------------------
%% Global operations
%% ---------------------------------------------------------------------------

%% Every match, left to right, as raw capture lists. Zero-width matches are
%% reported (as in every engine) with the cursor advancing one CHARACTER so
%% iteration terminates and never resumes mid-UTF-8-sequence; after a match
%% that is not empty, the next search starts where it ended.
%%
%% With `unicode`, every re:run checks that the WHOLE subject is valid UTF-8,
%% and OTP's `re` takes no option to skip that, so one re:run per match costs
%% text length x matches (#1103). The matches are found by one `global` run
%% instead, which checks once. `global` differs from the walk above in one
%% place: after an empty match at P it first retries at P for a non-empty match
%% (PCRE's NOTEMPTY_ATSTART | ANCHORED), where Kex, like the interpreter, moves
%% on to the next character. Such a retried match is dropped and the search
%% resumes one character on, so the result is exactly the walk's.
%%
%% A pattern that sets PCRE options with a leading verb such as (*CRLF) can
%% change how `global` steps past a newline, so it keeps the walk.
all_matches(Subject, Compiled, Source) ->
    case binary:match(Source, <<"(*">>) of
        nomatch -> global_matches(Subject, Compiled, 0);
        _ -> walk_matches(Subject, Compiled, 0)
    end.

global_matches(Subject, Compiled, Offset) when Offset =< byte_size(Subject) ->
    case answered(re:run(Subject, Compiled,
                         [global, {offset, Offset}, {capture, all, index}, report_errors])) of
        nomatch -> [];
        {match, Found} -> kept_matches(Subject, Compiled, Found, none)
    end;
global_matches(_Subject, _Compiled, _Offset) -> [].

kept_matches(_Subject, _Compiled, [], _Empty) -> [];
kept_matches(Subject, Compiled, [[{Start, Len} | _] | _], Start) when Len > 0 ->
    %% PCRE's retry at the empty match's position: the walk never makes it.
    global_matches(Subject, Compiled, next_char_boundary(Subject, Start));
kept_matches(Subject, Compiled, [[{Start, Len} | _] = Captures | Rest], _Empty) ->
    Empty = case Len of 0 -> Start; _ -> none end,
    [Captures | kept_matches(Subject, Compiled, Rest, Empty)].

%% The walk itself, one re:run per match.
walk_matches(Subject, Compiled, Offset) when Offset =< byte_size(Subject) ->
    case run(Subject, Compiled, Offset) of
        nomatch -> [];
        {match, [{Start, Len} | _] = Captures} ->
            [Captures | walk_matches(Subject, Compiled, next_offset(Subject, Start, Len))]
    end;
walk_matches(_Subject, _Compiled, _Offset) -> [].

scan(Subject, {'Regex.Regex', Source}) when is_binary(Subject) ->
    Compiled = compiled(Source),
    Names = name_table(Compiled, Source),
    scan_matches(Subject, Names, all_matches(Subject, Compiled, Source), {0, 0});
scan(_, _) -> [].

scan_matches(_Subject, _Names, [], _Cursor) -> [];
scan_matches(Subject, Names, [[{Start, _} | _] = Captures | Rest], Cursor) ->
    {_, Char} = Moved = advance(Subject, Cursor, Start),
    [build_match(Subject, Names, Captures, Char) | scan_matches(Subject, Names, Rest, Moved)].

%% Report-then-advance: an empty match steps one character forward.
next_offset(Subject, Start, 0) -> next_char_boundary(Subject, Start);
next_offset(_Subject, Start, Len) -> Start + Len.

%% Replaces every match (gsub) by default; replace/4 limits the count. Replacement is either a literal binary,
%% inserted verbatim with no $1/\1 syntax, or a fun receiving the Match.
replace(Subject, Regex, Replacement) -> replace(Subject, Regex, Replacement, 0).

%% replace/4 caps the replacements: 1 is Ruby's `sub`, 0 every match (`gsub`).
replace(Subject, {'Regex.Regex', Source}, Replacement, Limit) when is_binary(Subject) ->
    Remaining = case Limit > 0 of true -> Limit; false -> infinity end,
    Compiled = compiled(Source),
    %% Only a function replacement receives Match values, so only it needs the
    %% group names and the character cursor.
    With = case is_function(Replacement, 1) of
               true -> {Replacement, name_table(Compiled, Source), {0, 0}};
               false -> Replacement
           end,
    replace_matches(Subject, all_matches(Subject, Compiled, Source), With, 0, [], Remaining);
replace(Subject, _, _, _) -> Subject.

replace_matches(Subject, _Matches, _With, Copied, Acc, 0) ->
    finish_replace(Subject, Copied, Acc);
replace_matches(Subject, [], _With, Copied, Acc, _Remaining) ->
    finish_replace(Subject, Copied, Acc);
replace_matches(Subject, [[{Start, Len} | _] = Captures | Rest], With, Copied, Acc, Remaining) ->
    Before = binary:part(Subject, Copied, Start - Copied),
    {Text, NextWith} = replacement_text(Subject, Captures, With),
    Next = next_offset(Subject, Start, Len),
    %% An empty match consumed nothing, so the character the cursor
    %% steps over still has to be copied through.
    {Skipped, NewCopied} =
        case Next > Start + Len andalso Start + Len < byte_size(Subject) of
            true -> {binary:part(Subject, Start + Len,
                                 Next - (Start + Len)), Next};
            false -> {<<>>, Start + Len}
        end,
    replace_matches(Subject, Rest, NextWith, NewCopied,
                    [Skipped, Text, Before | Acc], count_down(Remaining)).

finish_replace(Subject, Copied, Acc) ->
    Tail = case Copied < byte_size(Subject) of
               true -> binary:part(Subject, Copied, byte_size(Subject) - Copied);
               false -> <<>>
           end,
    iolist_to_binary(lists:reverse([Tail | Acc])).

replacement_text(_Subject, _Captures, Replacement) when is_binary(Replacement) ->
    {Replacement, Replacement};
replacement_text(Subject, [{Start, _} | _] = Captures, {Fun, Names, Cursor}) ->
    {_, Char} = Moved = advance(Subject, Cursor, Start),
    Text = case Fun(build_match(Subject, Names, Captures, Char)) of
               R when is_binary(R) -> R;
               R -> unicode:characters_to_binary(io_lib:format("~ts", [R]))
           end,
    {Text, {Fun, Names, Moved}}.

%% Elixir's split semantics: every field is kept, empty ones at the ends
%% included; a positive limit caps the field count (zero or negative: no
%% cap); Trim drops the empty fields, which then do not count toward the
%% limit; capture groups are interleaved into the result.
%% Arity-2 and -3 forms for the defaults — a Kex default argument can lower
%% to a call that omits the trailing parameters.
split(Subject, Regex) -> split(Subject, Regex, 0, false).

split(Subject, Regex, Limit) -> split(Subject, Regex, Limit, false).

%% A plain String separator splits literally. Needed because `using Regex`
%% makes BEAM route every `.split` call through this module, including
%% `"a,b".split(",")` — see src/stdlib/regex.kex.
split(Subject, Sep, Limit, Trim) when is_binary(Subject), is_binary(Sep) ->
    kex_intrinsic_string:split(Subject, Sep, Limit, Trim);

split(Subject, {'Regex.Regex', Source}, Limit, Trim) when is_binary(Subject) ->
    Compiled = compiled(Source),
    split_matches(Subject, all_matches(Subject, Compiled, Source), Limit, Trim, 0, []);
split(Subject, _, _, _) -> [Subject].

split_matches(Subject, [], _Limit, Trim, FieldStart, Acc) ->
    finish_split(Subject, FieldStart, Trim, Acc);
split_matches(Subject, [[{Start, Len} | Groups] | Rest], Limit, Trim, FieldStart, Acc) ->
    case Limit > 0 andalso length(Acc) >= Limit - 1 of
        true -> finish_split(Subject, FieldStart, Trim, Acc);
        false ->
            %% A zero-width match at the field start would emit an
            %% empty field forever, and one at the very end would add
            %% an empty last field; skipping both is what makes
            %% splitting on an empty pattern yield the characters, as
            %% `split("")` does.
            case Len =:= 0 andalso (Start =:= FieldStart orelse Start =:= byte_size(Subject)) of
                true ->
                    split_matches(Subject, Rest, Limit, Trim, FieldStart, Acc);
                false ->
                    Field = binary:part(Subject, FieldStart, Start - FieldStart),
                    Captured = [binary:part(Subject, GS, GL)
                                || {GS, GL} <- Groups, GS =/= -1],
                    Kept = [F || F <- [Field | Captured], not (Trim andalso F =:= <<>>)],
                    split_matches(Subject, Rest, Limit, Trim, Start + Len,
                                  lists:reverse(Kept) ++ Acc)
            end
    end.

finish_split(Subject, FieldStart, Trim, Acc) ->
    Tail = binary:part(Subject, FieldStart, byte_size(Subject) - FieldStart),
    case Trim andalso Tail =:= <<>> of
        true -> lists:reverse(Acc);
        false -> lists:reverse([Tail | Acc])
    end.

%% ---------------------------------------------------------------------------
%% UTF-8 helpers
%% ---------------------------------------------------------------------------

%% Byte offset -> character offset. Both engines report byte offsets into
%% UTF-8; Kex strings are logical text, so offsets are converted before they
%% cross into Kex or the two backends disagree on non-ASCII patterns.
char_offset(Bin, ByteOffset) when ByteOffset =< byte_size(Bin) ->
    Prefix = binary:part(Bin, 0, ByteOffset),
    case unicode:characters_to_list(Prefix) of
        L when is_list(L) -> length(L);
        _ -> ByteOffset
    end;
char_offset(_Bin, ByteOffset) -> ByteOffset.

%% Advances past one UTF-8 character, so an empty match never resumes in the
%% middle of a multi-byte sequence (which `re` would reject as bad UTF-8).
next_char_boundary(Bin, Offset) when Offset >= byte_size(Bin) -> Offset + 1;
next_char_boundary(Bin, Offset) ->
    skip_continuation(Bin, Offset + 1).

skip_continuation(Bin, Pos) when Pos >= byte_size(Bin) -> Pos;
skip_continuation(Bin, Pos) ->
    case binary:at(Bin, Pos) of
        B when B band 16#C0 =:= 16#80 -> skip_continuation(Bin, Pos + 1);
        _ -> Pos
    end.

count_down(infinity) -> infinity;
count_down(N) -> N - 1.
