%% Kex.Intrinsic.Number — BEAM primitive backend for numeric intrinsics shared
%% by Integer and Float. Receiver is the first argument.
-module(kex_intrinsic_number).
-export([sub/3, mul/3, arith_failed/4, divide/3, pow/3, lt/3, gt/3, lte/3, gte/3, abs/1, sqrt/1, add/2, add/3, divide/2, pow/2, eq/2, neq/2,
          floor/1, ceil/1, round/1, toInteger/1,
          to_integer/1, to_float/1]).

abs(N)  -> erlang:abs(N).
%% x.sqrt: as Math.sqrt, a negative number raises rather than giving NaN.
sqrt(N) ->
    try math:sqrt(N)
    catch error:badarith ->
        X = kex_intrinsic_math:float_of(N, <<"sqrt">>),
        try math:sqrt(X)
        catch error:badarith -> kex_intrinsic_math:raise_nan(<<"sqrt">>)
        end
    end.

%% add/2, add/3 — polymorphic + : string concat, Char+String splicing, list append,
%% numeric add. A Kex String is a UTF-8 binary; a Char is a tagged tuple
%% {'Char', Codepoint}. A [Char] is a list, not a String: the checker refuses
%% joining one to a String.
add(A, B) -> add(A, B, <<>>).

%% `Loc` says where a failing `+` stands ("file:line:col: ", empty when
%% unknown), as for sub/3 and mul/3: the fallback of a `+` on two Floats
%% (Intrinsic::floats) passes it.
add(A, B, _Loc) when is_integer(A), is_integer(B) -> A + B;
add(A, B, Loc) when is_number(A), is_number(B) -> checked(fun() -> A + B end, add, A, B, Loc);
add(A, B, Loc) -> concat(A, B, Loc).

concat({'Char', A}, {'Char', B}, _Loc) -> <<A/utf8, B/utf8>>;
concat(A, {'Char', B}, _Loc) when is_binary(A) -> <<A/binary, B/utf8>>;
concat({'Char', A}, B, _Loc) when is_binary(B) -> <<A/utf8, B/binary>>;
concat(A, B = {'Char', _}, _Loc) when is_list(A) -> A ++ [B];
concat(A = {'Char', _}, B, _Loc) when is_list(B) -> [A | B];
concat(A, B, _Loc) when is_binary(A), is_binary(B) -> <<A/binary, B/binary>>;
concat(A, B, _Loc) when is_list(A), is_integer(B) -> A ++ [B];
concat(A, B, _Loc) when is_integer(A), is_list(B) -> [A | B];
concat(A, B, _Loc) when is_list(A) -> A ++ B;
concat(A, B, Loc) -> checked(fun() -> A + B end, add, A, B, Loc).

%% `-` and `*` reach here whenever lowering cannot prove both operands are
%% Integers. Integer arithmetic answers immediately (bignums cannot overflow);
%% only float/unknown operands take the checked path, so the hot integer loops
%% pay two guard tests and nothing else.
%% `Loc` is the call site ("file:line:col: ", empty when unknown), passed in by
%% lowering so the message matches the walker's down to the location.
sub(A, B, _Loc) when is_integer(A), is_integer(B) -> A - B;
sub(A, B, Loc) -> checked(fun() -> A - B end, sub, A, B, Loc).

mul(A, B, _Loc) when is_integer(A), is_integer(B) -> A * B;
mul(A, B, Loc) -> checked(fun() -> A * B end, mul, A, B, Loc).

divide(A, B, Loc) -> divide_at(A, B, Loc).
pow(A, B, Loc) -> pow_at(A, B, Loc).

%% A float result that overflows raises `badarith` here and a typed message in
%% the walker ("Float multiplication: result overflowed (Infinity)"); a
%% non-number operand raises `badarith` too, where the walker says "Cannot
%% multiply X and Y". Report what the walker reports, including the sign the
%% result would have had — `badarith` itself carries neither.
checked(Fun, Op, A, B, Loc) ->
    try Fun()
    catch error:badarith -> arith_failed(Op, A, B, Loc)
    end.

%% arith_failed/4 — why `A Op B` raised `badarith`, failing as the walker
%% does: a non-number operand, or a Float result that overflowed. Lowering
%% calls it straight from the handler around a native `+`, `-` or `*` on
%% operands the checker proved numbers, and `/` on two Floats
%% (Intrinsic::overflowSite), so the hot path is the BIF alone. A Float
%% divided by zero is that, as divide_at/3 says, not an overflow.
arith_failed(divide, _A, B, Loc) when B == 0 ->
    division_by_zero(Loc);
arith_failed(Op, A, B, Loc) ->
    {FloatWhat, Verb} = arith_words(Op),
    case is_number(A) andalso is_number(B) of
        false ->
            erlang:error(iolist_to_binary([Loc, "runtime error: cannot ", Verb,
                                           " ", kex_io:value_type_name(A),
                                           " and ", kex_io:value_type_name(B)]));
        true ->
            erlang:error(iolist_to_binary(
                [Loc, "runtime error: ", FloatWhat, ": result overflowed (",
                 overflow_sign(Op, A, B), "Infinity)"]))
    end.

arith_words(add) -> {<<"Float addition">>, <<"add">>};
arith_words(sub) -> {<<"Float subtraction">>, <<"subtract">>};
arith_words(mul) -> {<<"Float multiplication">>, <<"multiply">>};
arith_words(divide) -> {<<"Float division">>, <<"divide">>};
arith_words(pow) -> {<<"exponentiation">>, <<"raise">>}.

%% `math:pow` overflows to +Infinity except for a negative base with an odd
%% integral exponent.
overflow_sign(pow, A, B) ->
    Odd = is_integer(B) andalso (B rem 2) =/= 0,
    case A < 0 andalso Odd of true -> "-"; false -> "" end;
overflow_sign(divide, A, B) ->
    case (A < 0) =/= (B < 0) of true -> "-"; false -> "" end;
overflow_sign(mul, A, B) ->
    case (A < 0) =/= (B < 0) of true -> "-"; false -> "" end;
overflow_sign(sub, A, B) ->
    case erlang:abs(A) >= erlang:abs(B) of
        true -> sign_text(A);
        false -> case sign_text(B) of "-" -> ""; _ -> "-" end
    end;
overflow_sign(_Add, A, B) ->
    case erlang:abs(A) >= erlang:abs(B) of true -> sign_text(A); false -> sign_text(B) end.

sign_text(X) when X < 0 -> "-";
sign_text(_) -> "".

%% lt/gt/lte/gte — Kex's TYPED ordering, used wherever lowering cannot prove
%% both operands are the same comparable kind. Erlang's `<` orders any two
%% terms; Kex compares numbers with numbers (promoting Integer/Float), strings
%% with strings and chars with chars, and raises otherwise — the walker's rule
%% (src/interpreter/evaluator.cxx), reproduced here down to the message.
%% `Loc` is the call site ("file:line:col: ", empty when unknown), passed in
%% by lowering so the raised message matches the walker's exactly.
lt(A, B, Loc) -> ordering(A, B, Loc, fun(X, Y) -> X < Y end).
gt(A, B, Loc) -> ordering(A, B, Loc, fun(X, Y) -> X > Y end).
lte(A, B, Loc) -> ordering(A, B, Loc, fun(X, Y) -> X =< Y end).
gte(A, B, Loc) -> ordering(A, B, Loc, fun(X, Y) -> X >= Y end).

ordering(A, B, _Loc, Op) when is_number(A), is_number(B) -> Op(A, B);
ordering(A, B, _Loc, Op) when is_binary(A), is_binary(B) -> Op(A, B);
ordering({'Char', A}, {'Char', B}, _Loc, Op) -> Op(A, B);
%% Binaries order byte by byte, a prefix first, as Erlang orders binaries and
%% as Binary's `compare` (src/stdlib/comparable.kex) does, which is what the
%% walker's `<` calls.
ordering({'Binary', A}, {'Binary', B}, _Loc, Op) when is_binary(A), is_binary(B) -> Op(A, B);
ordering(A, B, Loc, _Op) ->
    erlang:error(iolist_to_binary([Loc, "runtime error: cannot compare ",
                                   kex_io:value_type_name(A), " and ",
                                   kex_io:value_type_name(B)])).

%% eq/neq — Kex ==. Strict: a String is its own type, NOT a [Char], so a
%% binary and a list of tagged Chars holding the same text are NOT equal.
%% `chars` converts one to the other and `join("")` converts back.
%%
%% Numbers are the one deliberate exception: an Integer and a Float compare
%% numerically (`0 == 0.0`), matching the promotion `+`, `<` and friends
%% already do, so `1 =< 1.0` and `1 >= 1.0` cannot both hold while `1 == 1.0`
%% is false. Erlang's `==` is exactly that coercing comparison.
%%
%% Measures are the other: a measure is its quantity (units.kex), so two
%% compare by dimension and canonical value whatever unit each displays in
%% (`100.millisecond == 0.1.second`). Both rules hold wherever the values are,
%% in a list, a tuple or a map, as the walker's valuesEqual applies them:
%% equal terms answer at once, and only unequal ones are walked.
%%
%% A plain number beside a value of a `Numeric` type compares as one of that
%% type (`Rational.of(2, 2) == 1`), as `<` and `sort` do (kexhq/kex#1490).
%%
%% Two unequal terms of one type that has its own `compare` are equal when it
%% answers Equal, as Comparable's `==` is where the checker sees the type;
%% this is the same rule for the values inside a list, an optional or a
%% tuple. Equal terms never get that far.
eq(A, B) when A =:= B -> true;
eq(A, B) when is_number(A), is_number(B) -> A == B;
eq(A, B) when is_number(A), is_tuple(B) -> lifted_eq(A, B);
eq(A, B) when is_tuple(A), is_number(B) -> lifted_eq(B, A);
eq({'Measure', CanonicalA, _, {'Unit', _, DimensionA, _}},
   {'Measure', CanonicalB, _, {'Unit', _, DimensionB, _}}) ->
    DimensionA =:= DimensionB andalso CanonicalA == CanonicalB;
eq([HeadA | TailA], [HeadB | TailB]) -> eq(HeadA, HeadB) andalso eq(TailA, TailB);
eq(A, B) when is_tuple(A), is_tuple(B), tuple_size(A) =:= tuple_size(B) ->
    case kex_compare:equal(A, B) of
        undefined -> eq_elements(A, B, tuple_size(A));
        Equal -> Equal
    end;
eq(A, B) when is_atom(A) orelse is_tuple(A), is_atom(B) orelse is_tuple(B) ->
    kex_compare:equal(A, B) =:= true;
eq(A, B) when is_map(A), is_map(B), map_size(A) =:= map_size(B) ->
    maps:fold(fun(Key, Value, Equal) ->
                      Equal andalso maps:is_key(Key, B) andalso
                          eq(kex_intrinsic_map:value(Value),
                             kex_intrinsic_map:value(maps:get(Key, B)))
              end, true, A);
eq(_, _) -> false.

lifted_eq(Number, Like) ->
    case kex_compare:lifted(Number, Like) of
        Number -> false;
        Lifted -> eq(Lifted, Like)
    end.

eq_elements(_, _, 0) -> true;
eq_elements(A, B, Index) ->
    eq(element(Index, A), element(Index, B)) andalso eq_elements(A, B, Index - 1).

neq(A, B) -> not eq(A, B).

%% divide/2 — polymorphic / : integer division when both integers, float
%% otherwise. Division-by-zero is a runtime error (caught in the emitter).
divide(A, B) -> divide_at(A, B, <<>>).

divide_at(A, B, Loc) when is_integer(A), is_integer(B), B =:= 0 ->
    division_by_zero(Loc);
divide_at(A, B, _Loc) when is_integer(A), is_integer(B) -> A div B;
%% A float zero divisor is the same error as an integer one — `badarith` said
%% nothing about which, while the walker names it.
divide_at(_A, B, Loc) when B == 0 ->
    division_by_zero(Loc);
divide_at(A, B, Loc) -> checked(fun() -> A / B end, divide, A, B, Loc).

division_by_zero(Loc) ->
    erlang:error(iolist_to_binary([Loc, "runtime error: division by zero"])).

%% pow/2 keeps integral bases raised to non-negative integral exponents exact,
%% matching the interpreter's arbitrary-precision Integer result. Other powers
%% use Erlang's floating-point math semantics.
pow(A, B) -> pow_at(A, B, <<>>).

pow_at(A, B, _Loc) when is_integer(A), is_integer(B), B >= 0 -> int_pow(A, B, 1);
pow_at(A, B, Loc) -> checked(fun() -> math:pow(A, B) end, pow, A, B, Loc).

int_pow(_, 0, Acc) -> Acc;
int_pow(Base, Exponent, Acc) when Exponent rem 2 =:= 1 ->
    int_pow(Base * Base, Exponent div 2, Acc * Base);
int_pow(Base, Exponent, Acc) -> int_pow(Base * Base, Exponent div 2, Acc).

%% floor/ceil/round — rounding operations on numbers. erlang:floor/1 and
%% erlang:ceil/1 are OTP 27+; on integer input they return the integer itself.
floor(N)      -> erlang:floor(N).
ceil(N)       -> erlang:ceil(N).
round(N)      -> erlang:round(N).       %% works on both int and float

%% toInteger/1 — truncate toward zero (no-op on integers).
toInteger(N)  -> erlang:trunc(N).

%% x.to(Integer) / x.to(Float) — universal numeric conversion, mirroring the
%% walker's `to` builtin (src/interpreter/evaluator.cxx) exactly: passthrough
%% for an already-matching type, TRUNCATE (not round) a Float down to
%% Integer, and return {'Just', Value} or 'None'. A String reads as
%% Integer.parse / Float.parse read it in the default culture: an optional
%% sign, digits, and for a Float an optional ".digits" and exponent — no
%% spaces, no ".5" or "5.", and an Integer of any size.

to_integer({'Char', C}) -> {'Just', C};
to_integer(X) when is_integer(X) -> {'Just', X};
to_integer(X) when is_float(X) -> {'Just', erlang:trunc(X)};
to_integer(X) when is_binary(X) ->
    try {'Just', binary_to_integer(X)}
    catch error:badarg -> 'None'
    end;
to_integer(X) when is_list(X) ->
    case kex_intrinsic_integer:parse_in_base(X, 10) of
        {ok, Int} -> {'Just', Int};
        error -> 'None'
    end;
to_integer(_) -> 'None'.

%% An Integer past the Float range has no Float, as 1e999 has none.
to_float(X) when is_float(X) -> {'Just', X};
to_float(X) when is_integer(X) ->
    try {'Just', float(X)}
    catch error:badarg -> 'None'
    end;
to_float(X) when is_list(X) ->
    case unicode:characters_to_binary(X) of
        Text when is_binary(Text) -> to_float(Text);
        _ -> 'None'
    end;
%% Float.parse reads a leading "+" too; Float.fromDigits reads only "-".
to_float(<<$+, Sign, _/binary>>) when Sign =:= $+; Sign =:= $- -> 'None';
to_float(<<$+, Text/binary>>) -> kex_intrinsic_float:fromDigits(Text);
to_float(X) when is_binary(X) -> kex_intrinsic_float:fromDigits(X);
to_float(_) -> 'None'.
