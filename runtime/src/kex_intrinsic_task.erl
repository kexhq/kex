%% Kex.Intrinsic.Task — BEAM primitive backend for Task.* namespace functions.
-module(kex_intrinsic_task).
-export([start/1, awaitAll/1, sleep/1]).

start(Fun)   -> kex_task:start(Fun).
awaitAll(Tasks) -> kex_task:await_all(Tasks).
%% A Duration (Integer nanoseconds), or Integer milliseconds.
sleep(Timeout) ->
    timer:sleep(kex_intrinsic_time:timeout_ms(Timeout)),
    ok.
