-module(kex_intrinsic_net).
-export([port/1, support/0, unsupported/1, failure_kind/2, failure_message/1]).

port(Value) when is_integer(Value), Value >= 0, Value =< 65535 -> {'Ok', {'Net.Port', Value}};
port(_) -> net_error('Parse', 'IP', <<"port must be between 0 and 65535">>).

%% Everything is compiled into the BEAM runtime; what can be used depends on
%% the OTP installation and the operating system it runs on.
support() ->
    TLS = application_available(ssl) andalso application_available(crypto)
          andalso application_available(public_key),
    Unix = element(1, os:type()) =:= unix,
    {'Net.SupportReport', value(true), value(true), value(true), value(Unix), value(TLS),
     value(application_available(inets)), value(true), value(true), value(true)}.

value(Usable) -> {'Net.SupportValue', true, Usable}.

application_available(Application) ->
    case code:lib_dir(Application) of
        {error, _} -> false;
        _ -> true
    end.

unsupported(Operation) -> net_error('UnsupportedBackend', binary_to_atom(Operation, utf8), <<Operation/binary, " is not available on this backend">>).
net_error(Kind, Operation, Message) -> {'Error', {'Net.NetError', Kind, Operation, Message, 'None', 'None'}}.

%% The NetErrorKind for the reason an OTP socket, TLS or HTTP call failed,
%% or Default when the reason is not one of the common ones.
failure_kind(Default, {failed_connect, Details}) -> failure_kind(Default, connect_reason(Details));
failure_kind(_, nxdomain) -> 'Resolve';
failure_kind(_, econnrefused) -> 'Connect';
failure_kind(_, ehostunreach) -> 'Connect';
failure_kind(_, enetunreach) -> 'Connect';
failure_kind(_, eaddrinuse) -> 'Connect';
failure_kind(_, eaddrnotavail) -> 'Connect';
failure_kind(_, timeout) -> 'Timeout';
failure_kind(_, etimedout) -> 'Timeout';
failure_kind(_, closed) -> 'Closed';
failure_kind(_, econnreset) -> 'Closed';
failure_kind(_, enotconn) -> 'Closed';
failure_kind(_, {tls_alert, _}) -> 'Protocol';
failure_kind(Default, _) -> Default.

%% Text for a person describing the reason, never the Erlang term itself.
failure_message({failed_connect, Details}) -> failure_message(connect_reason(Details));
failure_message(nxdomain) -> <<"host name did not resolve">>;
failure_message(closed) -> <<"connection closed">>;
failure_message(timeout) -> <<"operation timed out">>;
failure_message({tls_alert, {_, Description}}) ->
    case unicode:characters_to_binary(Description) of
        Text when is_binary(Text) -> <<"TLS alert: ", Text/binary>>;
        _ -> <<"TLS alert">>
    end;
failure_message({tls_alert, _}) -> <<"TLS alert">>;
failure_message(Reason) when is_atom(Reason) ->
    case inet:format_error(Reason) of
        "unknown POSIX error" ++ _ ->
            binary:replace(atom_to_binary(Reason, utf8), <<"_">>, <<" ">>, [global]);
        Text -> unicode:characters_to_binary(Text)
    end;
failure_message(_) -> <<"network operation failed">>.

%% httpc's {failed_connect, [{to_address, _}, {inet, _, Reason}]}.
connect_reason(Details) when is_list(Details) ->
    case [Reason || {_, _, Reason} <- Details] of
        [Reason | _] -> Reason;
        [] -> failed_connect
    end;
connect_reason(_) -> failed_connect.
