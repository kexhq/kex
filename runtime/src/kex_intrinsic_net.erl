-module(kex_intrinsic_net).
-export([port/1, unsupported/1, failure_kind/2, failure_message/1, host_text/1,
         host_address/1]).

%% An endpoint's host as the text OTP takes, without the brackets an IPv6
%% literal may carry ("[::1]" is "::1").
host_text(Host) ->
    Size = byte_size(Host),
    case Host of
        <<"[", _/binary>> when Size > 2, binary_part(Host, Size - 1, 1) =:= <<"]">> ->
            binary_to_list(binary:part(Host, 1, Size - 2));
        _ -> binary_to_list(Host)
    end.

%% The host to connect to: an IP literal as an address tuple, since
%% gen_tcp:connect/4 and gen_udp:send/4 resolve a string such as "::1" as an
%% IPv4 name and fail with nxdomain, and any other host as its name.
host_address(Host) ->
    Text = host_text(Host),
    case inet:parse_strict_address(Text) of
        {ok, Address} -> Address;
        _ -> Text
    end.

port(Value) when is_integer(Value), Value >= 0, Value =< 65535 -> {'Ok', {'Net.Port', Value}};
port(_) -> net_error('Net.Parse', 'Net.IP', <<"port must be between 0 and 65535">>).

unsupported(Operation) -> net_error('Net.UnsupportedBackend', binary_to_atom(Operation, utf8), <<Operation/binary, " is not available on this backend">>).
net_error(Kind, Operation, Message) -> {'Error', {'Net.NetError', Kind, Operation, Message, 'None', 'None'}}.

%% The NetErrorKind for the reason an OTP socket, TLS or HTTP call failed,
%% or Default when the reason is not one of the common ones.
failure_kind(Default, {failed_connect, Details}) -> failure_kind(Default, connect_reason(Details));
failure_kind(_, nxdomain) -> 'Net.Resolve';
failure_kind(_, econnrefused) -> 'Net.Connect';
failure_kind(_, ehostunreach) -> 'Net.Connect';
failure_kind(_, enetunreach) -> 'Net.Connect';
failure_kind(_, eaddrinuse) -> 'Net.Connect';
failure_kind(_, eaddrnotavail) -> 'Net.Connect';
failure_kind(_, timeout) -> 'Net.Timeout';
failure_kind(_, etimedout) -> 'Net.Timeout';
failure_kind(_, closed) -> 'Net.Closed';
failure_kind(_, econnreset) -> 'Net.Closed';
failure_kind(_, enotconn) -> 'Net.Closed';
failure_kind(_, {tls_alert, _}) -> 'Net.Protocol';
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
