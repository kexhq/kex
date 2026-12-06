%% Kex.Intrinsic.Supervisor — the prelude's `Supervisor.start(restart:)`,
%% `Supervisor.supervisor(restart:)`, `Supervisor.worker { ... }` and
%% `Supervisor.register(X)`.
-module(kex_intrinsic_supervisor).
-export([start/2, nested/2, worker/1, register/3, serve/2]).

start(Strategy, Children) ->
    kex_supervisor:start_link(spec(Strategy, Children)).

nested(Strategy, Children) ->
    kex_supervisor:supervisor(spec(Strategy, Children)).

worker(Start) ->
    kex_supervisor:worker(Start).

%% Supervisor.register(X), lowered at its call site, which alone knows where
%% X's slots live: Spawn starts a server of X from a state. Each start, the
%% first and every restart, builds the state from X's field defaults and
%% registers the new server under {Name, Variant}, where Server.of looks
%% (kex_intrinsic_process:'serverOf'/2).
register({'Type', Name, _Args, _Pure}, Variant, Spawn) ->
    kex_supervisor:worker(fun() ->
        {'Server', Pid, _Timeout} = Spawn(default_state(Name)),
        yes = kex_registry:register_name({Name, Variant}, Pid),
        Pid
    end).

%% The stdlib's own Supervisor.register, reached only where the call site
%% could not name X (inside a function generic in it).
serve(Name, _Variant) ->
    erlang:error({cannot_register_server, Name,
                  <<"Supervisor.register needs the server's type where it is called">>}).

default_state(Name) ->
    case kex_intrinsic_type:'construct'(Name, #{}) of
        {'Ok', State} -> State;
        {'Error', Why} -> erlang:error({cannot_start_server, Name, Why})
    end.

%% The children block arrives as a 0-arity fun returning the collected list.
spec(Strategy, Children) when is_function(Children, 0) ->
    spec(Strategy, Children());
spec(Strategy, Children) ->
    #{strategy => Strategy, children => Children}.
