-module(kex_intrinsic_nethttpclient).
-compile({no_auto_import, [now/0]}).
-export([open/1, request/5, request/6, get/2, post/3, request_limits/1,
         now/0, 'handOver'/2, 'closeConnection'/1]).

%% A client is a Kex `serving` server (`serving Client` in net/http.kex): it
%% holds the pool and lends connections, and a request runs in the process
%% that sends it. The functions here are that process's side: ask the client
%% for a connection (its `lend` slot), run the exchange, and give the
%% connection back (its `giveBack` slot), handing the socket's ownership over
%% each way so whoever holds it owns it. A borrower that dies takes its socket
%% down with it, and the client's watch on it returns the loan.
%%
%% A request's limits travel as a map: `connect` and `timeout` in
%% milliseconds, `body` and `header` in bytes, and `deadline`, the monotonic
%% millisecond the whole exchange must end by. Every read is given what is
%% left until then, so a server sending a byte at a time cannot hold a
%% request open past `timeout` (kexhq/kex#484).

%% Client.open: the options, checked, for the server's state.
open(Options = {'Net.HTTP.ClientOptions', {'Net.HTTP.PoolOptions', PerOrigin, Total, Queued,
                                            {'Measure', IdleNanos, _, _}}, Request})
  when is_integer(PerOrigin), PerOrigin > 0, is_integer(Total), Total > 0,
       is_integer(Queued), Queued >= 0, is_integer(IdleNanos), IdleNanos >= 0 ->
    case request_limits(Request) of
        {ok, _} -> {'Ok', Options};
        error -> error_value('Net.Parse', <<"invalid HTTP request options">>)
    end;
open(_) -> error_value('Net.Parse', <<"invalid HTTP client options">>).

%% A `Net.HTTP.RequestOptions` record as limits, or `error` for a value no
%% request could keep to.
request_limits({'Net.HTTP.RequestOptions', {'Measure', Connect, _, _}, {'Measure', Timeout, _, _},
                Body, Header})
  when is_number(Connect), Connect > 0, is_number(Timeout), Timeout > 0,
       is_integer(Body), Body >= 0, is_integer(Header), Header > 0 ->
    {ok, #{connect => milliseconds(Connect), timeout => milliseconds(Timeout),
           body => Body, header => Header}};
request_limits(_) -> error.

get(Client, URL) -> request(Client, <<"GET">>, URL, {'Net.HTTP.Headers', []}, {'Binary', <<>>}).
post(Client, URL, Body) -> request(Client, <<"POST">>, URL, {'Net.HTTP.Headers', []}, Body).

request(Client, Method, URL, Headers, Body) ->
    send_request(Client, Method, URL, Headers, Body, 'None').
request(Client, Method, URL, Headers, Body, Options) ->
    case request_limits(Options) of
        {ok, _} -> send_request(Client, Method, URL, Headers, Body, {'Just', Options});
        error -> error_value('Net.Parse', <<"invalid HTTP request options">>)
    end.

%% The deadline counts from here, so time spent waiting for a connection is
%% part of it. The client answers every borrower by its deadline, `Late` if
%% nothing was free, so the caller only has to notice it stopping.
send_request(Client = {'Server', _, _}, Method, URL, {'Net.HTTP.Headers', Headers}, {'Binary', Body}, Options)
  when is_binary(Method), is_binary(URL), is_list(Headers), is_binary(Body) ->
    Sent = now(),
    case valid_method(Method) andalso lists:all(fun valid_header/1, Headers) of
        false -> error_value('Net.Parse', <<"invalid HTTP method or headers">>);
        true ->
            case parse_url(URL) of
                {ok, Origin, Target, Host} ->
                    case lend(Client, origin_key(Origin), Sent, Options) of
                        {'Net.HTTP.Granted', {'Net.HTTP.Grant', Loan, Pooled, Granted}} ->
                            {ok, Limits} = request_limits(Granted),
                            borrow(Client, Loan, Origin, Pooled,
                                   {Method, Target, Host, Headers, Body},
                                   Limits#{deadline => Sent + maps:get(timeout, Limits)});
                        'Net.HTTP.Overloaded' ->
                            error_value('Net.Limit', <<"HTTP client has too many requests waiting">>);
                        'Net.HTTP.Late' -> error_value('Net.Timeout', <<"HTTP request timed out">>);
                        closed -> error_value('Net.Closed', <<"HTTP client is closed">>)
                    end;
                {error, Error} -> Error
            end
    end;
send_request(_, _, _, _, _, _) -> error_value('Net.Parse', <<"invalid HTTP request values">>).

%% The client's `lend` slot, called as any OTP process calls a Kex slot.
lend({'Server', Server, _}, Origin, Sent, Options) ->
    try gen_server:call(Server, {lend, Origin, Sent, Options}, infinity)
    catch exit:_ -> closed
    end.

%% Runs the exchange on the lent connection, or on a new one, and gives the
%% loan back however it ends; a crash in between still returns it.
borrow(Client, Loan, Origin, Pooled, {Method, Target, Host, Headers, Body}, Limits) ->
    Opened = case Pooled of
        {'Just', Transport} -> {ok, Transport};
        'None' -> connect(Origin, Limits)
    end,
    case Opened of
        {error, Error} ->
            give_back(Client, Loan, 'None'),
            Error;
        {ok, Open} ->
            try exchange(Open, Method, Target, Host, Headers, Body, Limits) of
                {ok, Response, reusable} -> give_back(Client, Loan, {'Just', Open}), Response;
                {ok, Response, close} -> close_given(Client, Loan, Open), Response;
                {error, Error} -> close_given(Client, Loan, Open), Error
            catch Class:Reason:Stack ->
                close_given(Client, Loan, Open),
                erlang:raise(Class, Reason, Stack)
            end
    end.

close_given(Client, Loan, Transport) ->
    transport_close(Transport),
    give_back(Client, Loan, 'None').

%% The connection goes back to the client's ownership before the client
%% hears of it; a client that has stopped gets nothing, and the connection
%% is closed here.
give_back(Client = {'Server', Server, _}, Loan, {'Just', Transport}) ->
    case owner_to(Transport, kex_intrinsic_process:'serverProcess'(Client)) of
        ok -> gen_server:cast(Server, {'giveBack', Loan, {'Just', Transport}});
        error -> transport_close(Transport)
    end;
give_back({'Server', Server, _}, Loan, 'None') ->
    gen_server:cast(Server, {'giveBack', Loan, 'None'}).

%% The `lend` slot hands an idle connection to its borrower: false when the
%% borrower has already ended.
'handOver'(Transport, {'Sender', Pid, _}) -> owner_to(Transport, Pid) =:= ok.

owner_to({tcp, Socket}, Pid) when is_pid(Pid) ->
    case gen_tcp:controlling_process(Socket, Pid) of ok -> ok; _ -> error end;
owner_to({tls, Socket}, Pid) when is_pid(Pid) ->
    case ssl:controlling_process(Socket, Pid) of ok -> ok; _ -> error end;
owner_to(_, _) -> error.

'closeConnection'(Transport) -> transport_close(Transport), 'Kex.Unit'.

now() -> erlang:monotonic_time(millisecond).

origin_key({Scheme, Host, Port}) ->
    <<Scheme/binary, "://", (authority_host(Host))/binary, ":", (integer_to_binary(Port))/binary>>.

parse_url(URL) ->
    try
        Parts = uri_string:parse(URL),
        Scheme = maps:get(scheme, Parts), Host = maps:get(host, Parts),
        Port = maps:get(port, Parts, default_port(Scheme)),
        true = (Scheme =:= <<"http">> orelse Scheme =:= <<"https">>),
        Path = case maps:get(path, Parts, <<>>) of <<>> -> <<"/">>; P -> P end,
        Target = case maps:find(query, Parts) of {ok, Q} -> <<Path/binary, "?", Q/binary>>; error -> Path end,
        AuthorityHost = authority_host(Host),
        HostHeader = case Port =:= default_port(Scheme) of
                         true -> AuthorityHost;
                         false -> <<AuthorityHost/binary, ":", (integer_to_binary(Port))/binary>>
                     end,
        {ok, {Scheme, Host, Port}, Target, HostHeader}
    catch _:_ -> {error, error_value('Net.Parse', <<"HTTP requires an absolute http or https URL">>)} end.
default_port(<<"http">>) -> 80; default_port(<<"https">>) -> 443.

connect(Origin, Limits) ->
    case min(maps:get(connect, Limits), remaining(Limits)) of
        0 -> {error, error_value('Net.Timeout', <<"HTTP request timed out">>)};
        Timeout -> connect_within(Origin, Timeout)
    end.
connect_within({<<"http">>, Host, Port}, Timeout) ->
    case gen_tcp:connect(kex_intrinsic_net:host_address(Host), Port, [binary, {active, false}, {packet, raw}, {nodelay, true}], Timeout) of
        {ok, Socket} -> {ok, {tcp, Socket}};
        {error, Reason} -> {error, native_error('Net.Connect', Reason)}
    end;
connect_within({<<"https">>, Host, Port}, Timeout) ->
    ssl:start(),
    Options = [binary, {active, false}, {server_name_indication, binary_to_list(Host)},
               {verify, verify_peer}, {cacerts, public_key:cacerts_get()},
               {customize_hostname_check,
                [{match_fun, public_key:pkix_verify_hostname_match_fun(https)}]},
               {versions, ['tlsv1.2', 'tlsv1.3']}, {alpn_advertised_protocols, [<<"http/1.1">>]}],
    case ssl:connect(kex_intrinsic_net:host_address(Host), Port, Options, Timeout) of
        {ok, Socket} -> {ok, {tls, Socket}};
        {error, Reason} -> {error, native_error('Net.Connect', Reason)}
    end.

exchange(Transport, Method, Target, Host, Headers0, Body, Limits) ->
    Headers1 = remove_managed(Headers0),
    Headers = [{<<"Host">>, Host}, {<<"Connection">>, <<"keep-alive">>} |
               case byte_size(Body) of 0 -> Headers1; N -> [{<<"Content-Length">>, integer_to_binary(N)} | Headers1] end],
    Request = [Method, <<" ">>, Target, <<" HTTP/1.1\r\n">>,
               [[Name, <<": ">>, Value, <<"\r\n">>] || {Name, Value} <- Headers], <<"\r\n">>, Body],
    case transport_send(Transport, Request) of
        ok -> read_response(Transport, Method, Limits);
        {error, Reason} -> {error, native_error('Net.Connect', Reason)}
    end.

read_response(Transport, Method, Limits) -> read_response(Transport, Method, <<>>, 0, Limits).
read_response(_, _, _, Interim, _) when Interim >= 8 ->
    {error, error_value('Net.Protocol', <<"too many informational HTTP responses">>)};
read_response(Transport, Method, Initial, Interim, Limits) ->
    case recv_until(Transport, Initial, <<"\r\n\r\n">>, Limits) of
        {ok, Block, Buffered} ->
            case parse_response_head(Block) of
                {ok, _, Code, _} when Code >= 100, Code < 200, Code =/= 101 ->
                    read_response(Transport, Method, Buffered, Interim + 1, Limits);
                {ok, _, 101, _} ->
                    {error, error_value('Net.Protocol', <<"HTTP protocol upgrades are unsupported by this client">>)};
                {ok, Version, Code, Headers} ->
                    case response_body(Transport, Method, Code, Headers, Buffered, Limits) of
                        {ok, Body, Framing, Extra} ->
                            ConnectionClose = header_has_token(<<"connection">>, Headers, <<"close">>),
                            Reuse = case Version =:= <<"HTTP/1.1">> andalso not ConnectionClose andalso
                                         Framing =/= eof andalso Extra =:= <<>> of true -> reusable; false -> close end,
                            {ok, {'Ok', {'Net.HTTP.Response', {'Net.HTTP.Status', Code},
                                        {'Net.HTTP.Headers', Headers}, {'Binary', Body}}}, Reuse};
                        {error, Error} -> {error, Error}
                    end;
                {error, Error} -> {error, Error}
            end;
        {error, header_limit} ->
            {error, error_value('Net.Limit', <<"HTTP response headers exceed limit">>)};
        {error, Reason} -> {error, native_error('Net.Protocol', Reason)}
    end.

parse_response_head(Block) ->
    case binary:split(Block, <<"\r\n">>, [global]) of
        [StatusLine | Lines] ->
            case binary:split(StatusLine, <<" ">>, [global, trim_all]) of
                [Version, CodeText | _] when Version =:= <<"HTTP/1.1">>; Version =:= <<"HTTP/1.0">> ->
                    try
                        Code = binary_to_integer(CodeText),
                        true = Code >= 100 andalso Code =< 599,
                        true = length(Lines) =< 100,
                        {ok, Version, Code, parse_headers(Lines, [])}
                    catch _:_ -> {error, error_value('Net.Protocol', <<"invalid HTTP status line or headers">>)} end;
                _ -> {error, error_value('Net.Protocol', <<"invalid HTTP status line">>)}
            end;
        _ -> {error, error_value('Net.Protocol', <<"missing HTTP status line">>)}
    end.
parse_headers([], Acc) -> lists:reverse(Acc);
parse_headers([Line | Rest], Acc) ->
    case binary:split(Line, <<":">>) of
        [Name, Value] when Name =/= <<>> ->
            Trimmed = string:trim(Value),
            case valid_header({Name, Trimmed}) of
                true -> parse_headers(Rest, [{Name, Trimmed} | Acc]);
                false -> throw(invalid_header)
            end;
        _ -> throw(invalid_header)
    end.

response_body(_, <<"HEAD">>, _, _, Buffered, _) -> {ok, <<>>, fixed, Buffered};
response_body(_, _, Code, _, Buffered, _) when Code =:= 204; Code =:= 304 -> {ok, <<>>, fixed, Buffered};
response_body(Transport, _, _, Headers, Buffered, Limits) ->
    case {values(<<"transfer-encoding">>, Headers), lists:usort(values(<<"content-length">>, Headers))} of
        {[Transfer], []} ->
            case lower(Transfer) of <<"chunked">> -> read_chunks(Transport, Buffered, <<>>, Limits); _ -> {error, error_value('Net.Protocol', <<"unsupported transfer encoding">>)} end;
        {[], [LengthText]} ->
            try
                Length = digits(LengthText, 10),
                case Length =< maps:get(body, Limits) of
                    true -> case ensure(Transport, Buffered, Length, Limits) of {ok, Data, Rest} -> {ok, Data, fixed, Rest}; {error, R} -> {error, native_error('Net.Protocol', R)} end;
                    false -> {error, body_limit()}
                end
            catch _:_ -> {error, error_value('Net.Protocol', <<"invalid Content-Length">>)} end;
        {[], []} -> read_eof(Transport, Buffered, Limits);
        _ -> {error, error_value('Net.Protocol', <<"ambiguous HTTP response framing">>)}
    end.

read_chunks(Transport, Buffer, Acc, Limits = #{body := BodyLimit}) when byte_size(Acc) =< BodyLimit ->
    case read_line(Transport, Buffer, Limits) of
        {ok, Line, Rest} ->
            SizeText = hd(binary:split(Line, <<";">>)),
            %% A `catch` does not cover the `of` branches: whatever a branch
            %% reads from the server is matched, never asserted.
            try digits(string:trim(SizeText, trailing, " \t"), 16) of
                0 -> consume_trailers(Transport, Rest, Acc, Limits);
                Size when byte_size(Acc) + Size =< BodyLimit ->
                    case ensure(Transport, Rest, Size + 2, Limits) of
                        {ok, <<Data:Size/binary, "\r\n">>, Tail} ->
                            read_chunks(Transport, Tail, <<Acc/binary, Data/binary>>, Limits);
                        {ok, _, _} -> {error, chunk_framing()};
                        {error, R} -> {error, native_error('Net.Protocol', R)}
                    end;
                _ -> {error, body_limit()}
            catch _:_ -> {error, chunk_framing()} end;
        {error, R} -> {error, native_error('Net.Protocol', R)}
    end;
read_chunks(_, _, _, _) -> {error, body_limit()}.

consume_trailers(_, <<"\r\n">>, Acc, _) -> {ok, Acc, chunked, <<>>};
consume_trailers(_, <<"\r\n", _/binary>>, _, _) ->
    {error, error_value('Net.Protocol', <<"unexpected bytes after chunked response">>)};
consume_trailers(Transport, Buffer, Acc, Limits) ->
    case recv_until(Transport, Buffer, <<"\r\n\r\n">>, Limits) of
        {ok, TrailerBlock, <<>>} ->
            try parse_headers(binary:split(TrailerBlock, <<"\r\n">>, [global]), []) of
                Trailers ->
                    case values(<<"content-length">>, Trailers) ++
                         values(<<"transfer-encoding">>, Trailers) of
                        [] -> {ok, Acc, chunked, <<>>};
                        _ -> {error, error_value('Net.Protocol', <<"framing fields are forbidden in trailers">>)}
                    end
            catch _:_ -> {error, error_value('Net.Protocol', <<"invalid HTTP trailers">>)} end;
        {ok, _, _} -> {error, error_value('Net.Protocol', <<"unexpected bytes after chunked response">>)};
        {error, Reason} -> {error, native_error('Net.Protocol', Reason)}
    end.

read_line(Transport, Buffer, Limits = #{header := HeaderLimit}) ->
    case binary:match(Buffer, <<"\r\n">>) of
        {Position, 2} when Position =< HeaderLimit -> {ok, binary:part(Buffer, 0, Position), binary:part(Buffer, Position + 2, byte_size(Buffer) - Position - 2)};
        {_, _} -> {error, header_limit};
        nomatch when byte_size(Buffer) > HeaderLimit -> {error, header_limit};
        nomatch -> case transport_recv(Transport, 0, Limits) of {ok, Data} -> read_line(Transport, <<Buffer/binary, Data/binary>>, Limits); Error -> Error end
    end.
recv_until(Transport, Acc, Marker, Limits = #{header := Limit}) ->
    case binary:match(Acc, Marker) of
        {Position, Size} when Position =< Limit -> {ok, binary:part(Acc, 0, Position), binary:part(Acc, Position + Size, byte_size(Acc) - Position - Size)};
        {_, _} -> {error, header_limit};
        nomatch when byte_size(Acc) > Limit -> {error, header_limit};
        nomatch -> case transport_recv(Transport, 0, Limits) of {ok, Data} -> recv_until(Transport, <<Acc/binary, Data/binary>>, Marker, Limits); Error -> Error end
    end.
ensure(_, Buffer, Count, _) when byte_size(Buffer) >= Count ->
    {ok, binary:part(Buffer, 0, Count), binary:part(Buffer, Count, byte_size(Buffer) - Count)};
ensure(Transport, Buffer, Count, Limits) ->
    case transport_recv(Transport, Count - byte_size(Buffer), Limits) of {ok, Data} -> ensure(Transport, <<Buffer/binary, Data/binary>>, Count, Limits); Error -> Error end.
read_eof(Transport, Acc, Limits = #{body := BodyLimit}) when byte_size(Acc) =< BodyLimit ->
    case transport_recv(Transport, 0, Limits) of {ok, Data} -> read_eof(Transport, <<Acc/binary, Data/binary>>, Limits); {error, closed} -> {ok, Acc, eof, <<>>}; {error, R} -> {error, native_error('Net.Protocol', R)} end;
read_eof(_, _, _) -> {error, body_limit()}.

chunk_framing() -> error_value('Net.Protocol', <<"invalid chunk framing">>).

%% A length as RFC 9110 and 9112 write one: digits only. binary_to_integer
%% takes a sign too, `+3`, which a proxy in front may read otherwise.
digits(Text, Base) ->
    case Text =/= <<>> andalso lists:all(fun(C) -> digit(C, Base) end, binary_to_list(Text)) of
        true -> binary_to_integer(Text, Base);
        false -> error(badarg)
    end.
digit(C, _) when C >= $0, C =< $9 -> true;
digit(C, 16) -> (C >= $a andalso C =< $f) orelse (C >= $A andalso C =< $F);
digit(_, _) -> false.

body_limit() -> error_value('Net.Limit', <<"HTTP response body exceeds limit">>).

remove_managed(Headers) -> [Pair || Pair = {Name, _} <- Headers,
                                    not lists:member(lower(Name), [<<"host">>, <<"connection">>, <<"content-length">>, <<"transfer-encoding">>])].
values(Name, Headers) -> [Value || {Key, Value} <- Headers, lower(Key) =:= Name].
lower(Value) -> string:lowercase(Value).
header_has_token(Name, Headers, Token) ->
    lists:member(Token, [string:trim(Part) || Value <- values(Name, Headers),
                                             Part <- binary:split(lower(Value), <<",">>, [global])]).
valid_method(Method) when byte_size(Method) > 0 ->
    lists:all(fun token_char/1, binary:bin_to_list(Method));
valid_method(_) -> false.
valid_header({Name, Value}) when is_binary(Name), is_binary(Value), byte_size(Name) > 0 ->
    lists:all(fun token_char/1, binary:bin_to_list(Name)) andalso
    lists:all(fun(C) -> C =:= 9 orelse C >= 32 andalso C =/= 127 end,
              binary:bin_to_list(Value));
valid_header(_) -> false.
token_char(C) -> C > 32 andalso C < 127 andalso
                 not lists:member(C, "()<>@,;:\\\"/[]?={} ").
authority_host(Host) ->
    case binary:match(Host, <<":">>) of nomatch -> Host; _ -> <<"[", Host/binary, "]">> end.
transport_send({tcp, S}, Data) -> gen_tcp:send(S, Data); transport_send({tls, S}, Data) -> ssl:send(S, Data).
%% Each read waits only for what is left of the request's deadline.
transport_recv(Transport, Count, Limits) ->
    case remaining(Limits) of
        0 -> {error, timeout};
        Left -> recv(Transport, Count, Left)
    end.
recv({tcp, S}, Count, Timeout) -> gen_tcp:recv(S, Count, Timeout);
recv({tls, S}, Count, Timeout) -> ssl:recv(S, Count, Timeout).
transport_close({tcp, S}) -> gen_tcp:close(S); transport_close({tls, S}) -> ssl:close(S).
remaining(#{deadline := Deadline}) ->
    max(0, Deadline - erlang:monotonic_time(millisecond)).
%% A Duration's Integer nanoseconds as milliseconds, at least one.
milliseconds(Nanos) -> max(1, kex_intrinsic_time:nanos_ms(Nanos)).
%% Running out of time is a Timeout whichever step it happened in.
native_error(_, timeout) -> error_value('Net.Timeout', <<"HTTP request timed out">>);
native_error(_, header_limit) -> error_value('Net.Limit', <<"HTTP response headers exceed limit">>);
native_error('Net.Connect', Reason) ->
    error_value(kex_intrinsic_net:failure_kind('Net.Connect', Reason),
                kex_intrinsic_net:failure_message(Reason));
native_error(Kind, Reason) -> error_value(Kind, kex_intrinsic_net:failure_message(Reason)).
error_value(Kind, Message) -> {'Error', {'Net.NetError', Kind, 'Net.HTTPClient', Message, 'None', 'None'}}.
