%% The node's registry of named servers: where Supervisor.register puts them
%% and Server.of finds them, by {TypeName, Variant} (Variant `default`,
%% {as, Name} or {key, Key}). gen_server reaches a name through it as
%% {via, kex_registry, Name}.
%%
%% A process started on first use owns the table and monitors each
%% registered server, so a name is gone when its server ends; a restarted
%% server registers again. Lookups read the table directly.
-module(kex_registry).
-behaviour(gen_server).
-export([register_name/2, unregister_name/1, whereis_name/1, send/2]).
-export([init/1, handle_call/3, handle_cast/2, handle_info/2]).

register_name(Name, Pid) when is_pid(Pid) ->
    gen_server:call(owner(), {register, Name, Pid}).

unregister_name(Name) ->
    gen_server:call(owner(), {unregister, Name}).

whereis_name(Name) ->
    case ets:whereis(?MODULE) of
        undefined -> undefined;
        _ ->
            case ets:lookup(?MODULE, Name) of
                [{_, Pid}] ->
                    case is_process_alive(Pid) of
                        true -> Pid;
                        false -> undefined
                    end;
                [] -> undefined
            end
    end.

send(Name, Message) ->
    case whereis_name(Name) of
        undefined -> exit({badarg, {Name, Message}});
        Pid -> Pid ! Message, Pid
    end.

%% The owning process, started unlinked the first time a name is
%% registered: it outlives whoever registered first.
owner() ->
    case whereis(?MODULE) of
        undefined ->
            case gen_server:start({local, ?MODULE}, ?MODULE, [], []) of
                {ok, Pid} -> Pid;
                {error, {already_started, Pid}} -> Pid
            end;
        Pid -> Pid
    end.

init([]) ->
    ?MODULE = ets:new(?MODULE, [named_table, protected, set, {read_concurrency, true}]),
    {ok, #{}}.

%% A name whose server has ended is free: a restarted server takes it over
%% even when the DOWN of the old one is still on its way here.
handle_call({register, Name, Pid}, _From, Monitors) ->
    case ets:lookup(?MODULE, Name) of
        [{_, Other}] when Other =/= Pid ->
            case is_process_alive(Other) of
                true -> {reply, no, Monitors};
                false -> {reply, yes, enter(Name, Pid, Monitors)}
            end;
        _ -> {reply, yes, enter(Name, Pid, Monitors)}
    end;
handle_call({unregister, Name}, _From, Monitors) ->
    ets:delete(?MODULE, Name),
    {reply, ok, Monitors}.

handle_cast(_Message, Monitors) -> {noreply, Monitors}.

handle_info({'DOWN', _Ref, process, Pid, _Reason}, Monitors) ->
    ets:match_delete(?MODULE, {'_', Pid}),
    {noreply, maps:remove(Pid, Monitors)};
handle_info(_Message, Monitors) -> {noreply, Monitors}.

enter(Name, Pid, Monitors) ->
    ets:insert(?MODULE, {Name, Pid}),
    case maps:is_key(Pid, Monitors) of
        true -> Monitors;
        false -> Monitors#{Pid => erlang:monitor(process, Pid)}
    end.
