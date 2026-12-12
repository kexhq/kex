%% Kex.Intrinsic.Time — BEAM primitive backend for the clock boundary.
%%
%% Three primitives: "what time is it", "what is this machine's UTC offset"
%% and a clock that only moves forward, for measuring intervals. Civil
%% conversion, formatting, parsing and arithmetic all live in
%% src/stdlib/time.kex as pure Kex, so the two backends cannot drift on
%% calendar behavior.
%%
%% Replacing the clock in a test is not done here: `Time.Clock` is a
%% capability, substituted with `with`, so there is no clock state to keep.
-module(kex_intrinsic_time).
-export(['nowNanos'/0, 'monotonicNanos'/0, 'localOffset'/1, seconds/1, nanos_ms/1, timeout_ms/1]).

%% The host clock. `Time.Clock`'s default body reads it, so every reading in
%% the language (Time.now, Date.today, DateTime.utcNow) comes through here
%% unless that capability is replaced.
'nowNanos'() ->
    erlang:system_time(nanosecond).

%% A clock that only moves forward, for measuring intervals:
%% `Time.monotonicNanos` reads it. Its readings are not counted from any
%% epoch, so only differences between two of them mean anything.
'monotonicNanos'() ->
    erlang:monotonic_time(nanosecond).

%% Seconds east of UTC for the system zone AT the given instant (not today's
%% offset applied to every timestamp), derived by comparing the two civil
%% renderings of the same instant.
'localOffset'(EpochSeconds) ->
    Universal = calendar:gregorian_seconds_to_datetime(
                  EpochSeconds + epoch_gregorian_seconds()),
    %% The zone database only answers for instants the host's TZ rules cover
    %% and from 1902 on (earlier years are badarg; the walker cuts off there
    %% too, kexhq/kex#848).
    %% Outside that `universal_time_to_local_time` raises badarg, which took
    %% the whole program down for anything reading `Date.today()` with the
    %% clock frozen at a historical date. UTC is the honest answer when the
    %% zone cannot be determined, and it is what the interpreter already
    %% returns when localtime_r fails — so the two backends now agree.
    try calendar:universal_time_to_local_time(Universal) of
        Local ->
            calendar:datetime_to_gregorian_seconds(Local) -
                calendar:datetime_to_gregorian_seconds(Universal)
    catch
        _:_ -> 0
    end.

epoch_gregorian_seconds() ->
    calendar:datetime_to_gregorian_seconds({{1970, 1, 1}, {0, 0, 0}}).

%% A Duration of `Seconds`: a Kex `Measure<Quantity.Time>` (duration.kex), as
%% `Seconds.second` builds it, for a default the runtime fills in itself. Its
%% canonical value is Integer nanoseconds; the unit factor is nanoseconds per
%% unit.
seconds(Seconds) when is_integer(Seconds) ->
    {'Measure', Seconds * 1000000000, Seconds * 1.0,
     {'UnitDefinition', 1.0e9, time, <<"s">>}};
seconds(Seconds) when is_float(Seconds) ->
    {'Measure', round(Seconds * 1.0e9), Seconds,
     {'UnitDefinition', 1.0e9, time, <<"s">>}}.

%% Nanoseconds as the whole milliseconds a wait takes, rounded up so a wait
%% never ends before its span; a negative span is zero.
nanos_ms(Nanos) when is_integer(Nanos), Nanos > 0 -> (Nanos + 999999) div 1000000;
nanos_ms(Nanos) when is_integer(Nanos) -> 0.

%% A timeout as the milliseconds `receive ... after` waits: a Duration, Integer
%% milliseconds (the older spelling, still accepted) or `infinity`.
timeout_ms(Milliseconds) when is_integer(Milliseconds) -> max(0, Milliseconds);
timeout_ms({'Measure', Nanos, _, {'UnitDefinition', _, time, _}}) when is_integer(Nanos) ->
    nanos_ms(Nanos);
timeout_ms(infinity) -> infinity.
