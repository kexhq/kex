-module(kex_intrinsic_kex).
-export([backend/0, inspect/1, inspect/2, show/1, kind/1,
         version/0, versionPreRelease/0, buildArgs/0, hash/1]).

%% Defined by erlc from CMake (see CMakeLists.txt) so this reports the same
%% version the native binary does. The fallbacks keep a bare
%% `erlc runtime/src/*.erl` working outside the build system.
-ifndef(KEX_VERSION_MAJOR).
-define(KEX_VERSION_MAJOR, 0).
-endif.
-ifndef(KEX_VERSION_MINOR).
-define(KEX_VERSION_MINOR, 0).
-endif.
-ifndef(KEX_VERSION_PATCH).
-define(KEX_VERSION_PATCH, 0).
-endif.
-ifndef(KEX_VERSION_PRERELEASE).
-define(KEX_VERSION_PRERELEASE, "").
-endif.
-ifndef(KEX_GIT_REVISION).
-define(KEX_GIT_REVISION, "").
-endif.

%% {Major, Minor, Patch, Revision} where Revision is a Kex Optional: a build
%% from a source archive has no commit to name.
version() ->
    Revision = case ?KEX_GIT_REVISION of
                   "" -> 'None';
                   Hash -> {'Just', list_to_binary(Hash)}
               end,
    {?KEX_VERSION_MAJOR, ?KEX_VERSION_MINOR, ?KEX_VERSION_PATCH, Revision}.

%% The release channel: <<>> for a stable build, otherwise "rc.1", "beta.2",
%% and so on. Kept out of version/0 so its published tuple shape holds.
versionPreRelease() -> list_to_binary(?KEX_VERSION_PRERELEASE).

%% The build's settings (`kex --define KEY=VALUE`), which compile-time code
%% reads as Kex.BUILD_ARGS. Compile-time code runs on the walker while
%% building; a running program has none, and the checker refuses a read of
%% them outside compile-time code (kexhq/kex#1059).
buildArgs() -> #{}.

backend() -> 'Kex.Beam'.

%% inspect(Value) -> String — pretty-printed representation.
%%
%% Delegates to kex_io's formatter so there is exactly one notion of how a Kex
%% value renders on BEAM (including its variant-vs-tuple metadata lookup), then
%% strips the ANSI it embeds: `.inspect` returns a String the program may store
%% or compare, and the interpreter's equivalent is colourless under
%% --no-colors, which is the mode golden specs run in.
inspect(Value) ->
    unicode:characters_to_binary(kex_io:inspect_plain(Value)).

inspect(Value, true) -> kex_io:inspect_value(Value);
inspect(Value, false) -> inspect(Value).

%% The common cases first (kexhq/kex#671): an integer is written straight to
%% a binary, and a string is its own text once it is known to be valid UTF-8.
%% Everything else goes through kex_io:to_string/1, whose clauses test ranges,
%% characters, lists and atoms before numbers.
show(Value) when is_integer(Value) -> integer_to_binary(Value);
show(Value) when is_binary(Value) ->
    case unicode:characters_to_binary(Value) of
        Text when is_binary(Text) -> Text;
        _ -> unicode:characters_to_binary(kex_io:to_string(Value))
    end;
show(Value) -> unicode:characters_to_binary(kex_io:to_string(Value)).

%% Kex.hash (kexhq/kex#403): non-negative and below 2^32, like the
%% tree-walker's.
hash(Value) -> erlang:phash2(Value, 1 bsl 32).

%% Broad language-level categories for source-owned libraries handling Any.
kind('None') -> none;
kind(true) -> bool;
kind(false) -> bool;
kind(Value) when is_integer(Value) -> integer;
kind(Value) when is_float(Value) -> float;
kind(Value) when is_binary(Value) -> string;
kind(Value) when is_list(Value) -> list;
kind(Value) when is_map(Value) -> map;
kind({'Char', _}) -> char;
%% `()` is an atom here, but no Kex atom: the walker calls it `other`.
kind('Kex.Unit') -> other;
kind(Value) when is_atom(Value) -> atom;
%% A Binary and a Range are tagged tuples here, but no Kex tuple: the walker
%% calls them `other` too. As `tuple`, JSON.stringify wrote a Binary's
%% bytes as `["Binary","\u0001"]` and a Range as `"1..3"` (kexhq/kex#852).
kind({'Binary', Bin}) when is_binary(Bin) -> other;
kind({'Range', _, _}) -> other;
kind({'Range', _, _, _}) -> other;
kind(Value) when is_tuple(Value) -> tuple;
kind(_) -> other.
