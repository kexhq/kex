%% Kex.Intrinsic.Math — BEAM primitive backend for Math.* functions
%% that can't be plain 1:1 BIF forwards (Erlang's math has no log/2, hypot/2,
%% or cbrt/1). Public PI/E constants are Kex literals and do not cross this
%% private ABI. Moved from kex_io where math functions didn't belong.
%% Matching src/interpreter/stdlib/math.cxx exactly.
%%
%% A Float is always finite, so a domain error or an overflow raises. Erlang
%% raises a bare `badarith` for both; every function here reports what the
%% walker's `finite` check reports instead ("Math.sqrt: undefined result
%% (NaN)", "Math.exp: result overflowed (Infinity)"), working out which one
%% the IEEE result would have been. An Integer too large for a Float raises
%% "too large for a Float", except in the logarithms, which take it exactly.
-module(kex_intrinsic_math).
-export([sqrt/1, cbrt/1, sin/1, cos/1, tan/1,
         asin/1, acos/1, atan/1, atan2/2, sinh/1, cosh/1, tanh/1,
         log/1, log/2, log2/1, log10/1, exp/1, pow/2,
         abs/1, floor/1, ceil/1, hypot/2]).
-export([float_of/2, raise_nan/1, raise_overflow/2]).

%% Each function first makes the plain `math` call, which is all a call that
%% succeeds pays. Only when Erlang raises `badarith` does the `_checked`
%% version below run, to compute what a big Integer has (a logarithm) or to
%% name the failure.
log(X) -> try math:log(X) catch error:badarith -> log_checked(X) end.
log(X, Base) -> try math:log(X) / math:log(Base) catch error:badarith -> log_checked(X, Base) end.
log2(X) -> try math:log2(X) catch error:badarith -> log2_checked(X) end.
log10(X) -> try math:log10(X) catch error:badarith -> log10_checked(X) end.
sinh(X) -> try math:sinh(X) catch error:badarith -> sinh_checked(X) end.
cosh(X) -> try math:cosh(X) catch error:badarith -> cosh_checked(X) end.
exp(X) -> try math:exp(X) catch error:badarith -> exp_checked(X) end.
pow(X, Y) -> try math:pow(X, Y) catch error:badarith -> pow_checked(X, Y) end.
cbrt(X) when is_float(X), X < 0 -> -cbrt_positive(-X);
cbrt(X) when is_float(X) -> cbrt_positive(X);
cbrt(X) -> cbrt_checked(X).

%% The plain formula where hypot_checked would use it too.
hypot(A, B) when is_float(A), is_float(B), erlang:abs(A) < 1.0e150, erlang:abs(B) < 1.0e150,
                 erlang:abs(A) > 1.0e-150, erlang:abs(B) > 1.0e-150 ->
    math:sqrt(A * A + B * B);
hypot(A, B) -> hypot_checked(A, B).

%% Math.log(x) — natural logarithm.
log_checked(X) -> finite_log(ln(X, <<"Math.log">>), <<"Math.log">>).

%% Math.log(x, base) — ln x / ln base, with the IEEE quotient the walker
%% computes: log(8, 1) overflows, log(1, 1) is undefined.
log_checked(X, Base) ->
    What = <<"Math.log">>,
    case {ln(X, What), ln(Base, What)} of
        {nan, _} -> raise_nan(What);
        {_, nan} -> raise_nan(What);
        {neg_inf, neg_inf} -> raise_nan(What);
        {neg_inf, B} when B >= 0 -> raise_overflow(What, <<"-">>);
        {neg_inf, _} -> raise_overflow(What, <<>>);
        {A, neg_inf} when A >= 0 -> -0.0;
        {_, neg_inf} -> 0.0;
        {A, B} when B == 0, A == 0 -> raise_nan(What);
        {A, B} when B == 0, A > 0 -> raise_overflow(What, <<>>);
        {_, B} when B == 0 -> raise_overflow(What, <<"-">>);
        {A, B} -> A / B
    end.

log2_checked(X) -> finite_log(log_in(X, fun math:log2/1, math:log(2.0), <<"Math.log2">>), <<"Math.log2">>).

log10_checked(X) -> finite_log(log_in(X, fun math:log10/1, math:log(10.0), <<"Math.log10">>), <<"Math.log10">>).

%% The natural logarithm as the IEEE value: a float, nan or neg_inf.
ln(X, What) -> log_in(X, fun math:log/1, 1.0, What).

%% The logarithm Log (natural, base 2 or base 10; LnBase is ln of its base)
%% as the IEEE value: a float, nan or neg_inf. A positive Integer of any size
%% has one, shifted into the Float range: ln(X) = ln(X >> S) + S * ln(2).
log_in(X, Log, LnBase, _What) when is_integer(X), X > 0 ->
    try float(X) of
        F -> Log(F)
    catch error:badarg ->
        %% The top 53 bits, which a Float holds exactly, as the walker does.
        Shift = length(integer_to_list(X, 2)) - 53,
        (math:log(float(X bsr Shift)) + Shift * math:log(2.0)) / LnBase
    end;
log_in(X, Log, _LnBase, What) ->
    F = float_of(X, What),
    if F > 0 -> Log(F);
       F == 0 -> neg_inf;
       true -> nan
    end.

finite_log(nan, What) -> raise_nan(What);
finite_log(neg_inf, What) -> raise_overflow(What, <<"-">>);
finite_log(L, _) -> L.

%% Math.hypot(a, b) — sqrt(a² + b²). The plain formula where the squares stay
%% in range, so ordinary answers are what they always were (hypot(3, 4) is
%% 5.0); otherwise scaled by the larger part, so the squares cannot overflow
%% or underflow when the result itself fits (hypot(1.0e200, 1.0e200)).
hypot_checked(A0, B0) ->
    What = <<"Math.hypot">>,
    A = erlang:abs(float_of(A0, What)),
    B = erlang:abs(float_of(B0, What)),
    Big = max(A, B),
    Small = min(A, B),
    if Big == 0 -> 0.0;
       Big < 1.0e150, Small > 1.0e-150 -> math:sqrt(A * A + B * B);
       true ->
           R = Small / Big,
           try Big * math:sqrt(1.0 + R * R)
           catch error:badarith -> raise_overflow(What, <<>>)
           end
    end.

%% Math.cbrt(x) — cube root.
cbrt_checked(X0) ->
    X = float_of(X0, <<"Math.cbrt">>),
    if X < 0 -> -cbrt_positive(-X);
       true -> cbrt_positive(X)
    end.

%% Snap a perfect cube to its exact root: `math:pow(27.0, 1/3)` is not required
%% to land on 3.0, and the walker (std::cbrt) does the same so both answer the
%% same thing on every platform.
cbrt_positive(X) ->
    Root = math:pow(X, 1.0 / 3.0),
    Rounded = float(round(Root)),
    case Rounded * Rounded * Rounded == X of
        true -> Rounded;
        false -> Root
    end.

%% A negative argument is the only failure: undefined.
sqrt(X) -> try math:sqrt(X) catch error:badarith -> nan_on_error(fun math:sqrt/1, X, <<"Math.sqrt">>) end.
asin(X) -> try math:asin(X) catch error:badarith -> nan_on_error(fun math:asin/1, X, <<"Math.asin">>) end.
acos(X) -> try math:acos(X) catch error:badarith -> nan_on_error(fun math:acos/1, X, <<"Math.acos">>) end.

%% Finite for every finite argument: only an Integer too large for a Float fails.
sin(X) -> try math:sin(X) catch error:badarith -> math:sin(float_of(X, <<"Math.sin">>)) end.
cos(X) -> try math:cos(X) catch error:badarith -> math:cos(float_of(X, <<"Math.cos">>)) end.
tan(X) -> try math:tan(X) catch error:badarith -> math:tan(float_of(X, <<"Math.tan">>)) end.
atan(X) -> try math:atan(X) catch error:badarith -> math:atan(float_of(X, <<"Math.atan">>)) end.
tanh(X) -> try math:tanh(X) catch error:badarith -> math:tanh(float_of(X, <<"Math.tanh">>)) end.
atan2(Y, X) ->
    try math:atan2(Y, X)
    catch error:badarith -> math:atan2(float_of(Y, <<"Math.atan2">>), float_of(X, <<"Math.atan2">>))
    end.

%% Overflow is the only failure, with the sign of the result.
sinh_checked(X0) ->
    What = <<"Math.sinh">>,
    X = float_of(X0, What),
    try math:sinh(X)
    catch error:badarith -> raise_overflow(What, sign(X < 0))
    end.
cosh_checked(X0) ->
    What = <<"Math.cosh">>,
    X = float_of(X0, What),
    try math:cosh(X)
    catch error:badarith -> raise_overflow(What, <<>>)
    end.
exp_checked(X0) ->
    What = <<"Math.exp">>,
    X = float_of(X0, What),
    try math:exp(X)
    catch error:badarith -> raise_overflow(What, <<>>)
    end.

%% Math.pow(x, y): a negative base with a fractional exponent is undefined; a
%% zero base with a negative exponent, or too large a result, overflows,
%% negatively for a negative base and an odd exponent.
pow_checked(X0, Y0) ->
    What = <<"Math.pow">>,
    X = float_of(X0, What),
    Y = float_of(Y0, What),
    try math:pow(X, Y)
    catch error:badarith ->
        Integral = Y == float(trunc(Y)),
        if X < 0, not Integral -> raise_nan(What);
           true ->
               Odd = Integral andalso trunc(Y) rem 2 =/= 0,
               raise_overflow(What, sign(X < 0 andalso Odd))
        end
    end.

abs(X) -> erlang:abs(X).
floor(X) -> erlang:floor(X).
ceil(X) -> erlang:ceil(X).

nan_on_error(Fun, X0, What) ->
    X = float_of(X0, What),
    try Fun(X)
    catch error:badarith -> raise_nan(What)
    end.

%% A number as a Float, raising for an Integer no Float holds (the walker's
%% GMP conversion gives Infinity there).
float_of(X, _) when is_float(X) -> X;
float_of(X, What) when is_integer(X) ->
    try float(X)
    catch error:badarg ->
        erlang:error(iolist_to_binary([What, ": the Integer is too large for a Float"]))
    end.

sign(true) -> <<"-">>;
sign(false) -> <<>>.

raise_nan(What) ->
    erlang:error(iolist_to_binary([What, ": undefined result (NaN)"])).

raise_overflow(What, Sign) ->
    erlang:error(iolist_to_binary([What, ": result overflowed (", Sign, "Infinity)"])).
