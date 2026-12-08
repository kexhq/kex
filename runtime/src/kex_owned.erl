%% The process behind a stdlib handle (a socket, a listener, a running HTTP
%% server, a feed) is owned by the process that opened it, as an Erlang port
%% is owned by its controlling process (kexhq/kex#1055):
%%
%% - it is linked to its owner, so a crash on either side takes the other
%%   down, and a process the user links to it by `link` is linked as to any
%%   process;
%% - it monitors its owner, and ends when the owner ends for any reason, a
%%   normal exit included, which a link alone does not deliver. So a handle is
%%   never left running with nobody to close it.
%%
%% A handle's loop asks `ended/1` about every message it does not know; on
%% `true` it releases what it holds and returns, as for `close`.
-module(kex_owned).
-export([spawn/1, spawn_for/2, ended/1, kill/1]).

%% Starts Fun in a new process owned by the caller.
spawn(Fun) -> spawn_for(self(), Fun).

%% Starts Fun in a new process owned by Owner: the caller of `accept`, for a
%% connection the listener's process accepted. An owner that has already
%% ended ends the new process at once (the link fails with `noproc`).
spawn_for(Owner, Fun) when Owner =:= self() ->
    spawn_link(fun() -> own(Owner), Fun() end);
spawn_for(Owner, Fun) ->
    erlang:spawn(fun() -> link(Owner), own(Owner), Fun() end).

own(Owner) -> put(kex_owner_monitor, erlang:monitor(process, Owner)).

%% Whether Message says the owner has ended.
ended({'DOWN', Ref, process, _, _}) -> Ref =:= get(kex_owner_monitor);
ended(_) -> false.

%% Stops a handle that never finished opening, without taking the caller
%% down through the link.
kill(Pid) ->
    unlink(Pid),
    exit(Pid, kill),
    ok.
