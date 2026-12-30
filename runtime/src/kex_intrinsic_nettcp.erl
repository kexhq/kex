-module(kex_intrinsic_nettcp).
-export([connect/1, connectWith/2, listen/1, listenWith/2, accept/1, acceptWithin/2,
         sendAll/2, receiveChunk/2, receiveChunkWithin/3,
         receiveExactly/2, receiveExactlyWithin/3, receiveUntil/3,
         receiveUntilWithin/4, receiveLine/2, receiveLineWithin/3,
         shutdownWrite/1, close/1, 'closed?'/1,
         localAddress/1, peerAddress/1]).

connect(Endpoint) ->
    connectWith(Endpoint, {'Net.Socket.TCP.ConnectOptions', kex_intrinsic_time:seconds(10.0),
                           true, true, 0, 0}).
connectWith({'Net.Socket.TCP.Endpoint', Host, {'Net.Port', Port}},
            {'Net.Socket.TCP.ConnectOptions', {'Measure', Timeout, _, _}, NoDelay,
             KeepAlive, SendBuffer, ReceiveBuffer})
  when is_number(Timeout), Timeout >= 0, is_boolean(NoDelay),
       is_boolean(KeepAlive), is_integer(SendBuffer), SendBuffer >= 0,
       is_integer(ReceiveBuffer), ReceiveBuffer >= 0 ->
    SocketOptions = buffer_options(SendBuffer, ReceiveBuffer,
        [binary, {active,false}, {packet,raw}, {nodelay,NoDelay},
         {keepalive,KeepAlive}]),
    start_owner(fun() ->
        gen_tcp:connect(kex_intrinsic_net:host_address(Host), Port, SocketOptions,
                        timeout_ms(Timeout))
    end, 'Net.Socket.TCP.TCPConnection', 'Net.TCP');
connectWith(_, _) -> net_error('Net.Parse','Net.TCP',<<"invalid TCP connect options">>).

listen(Endpoint) ->
    listenWith(Endpoint, {'Net.Socket.TCP.ListenOptions',128,true,true,true,0,0}).
listenWith({'Net.Socket.TCP.Endpoint', Host, {'Net.Port', Port}},
           {'Net.Socket.TCP.ListenOptions',Backlog,ReuseAddress,NoDelay,
            KeepAlive,SendBuffer,ReceiveBuffer})
  when is_integer(Backlog), Backlog > 0, is_boolean(ReuseAddress),
       is_boolean(NoDelay), is_boolean(KeepAlive), is_integer(SendBuffer),
       SendBuffer >= 0, is_integer(ReceiveBuffer), ReceiveBuffer >= 0 ->
    start_owner(fun() ->
        case inet:parse_address(kex_intrinsic_net:host_text(Host)) of
            {ok, IP} -> gen_tcp:listen(Port, buffer_options(SendBuffer,ReceiveBuffer,
                [binary,{active,false},{packet,raw},{reuseaddr,ReuseAddress},
                 {backlog,Backlog},{nodelay,NoDelay},{keepalive,KeepAlive},{ip,IP}]));
            _ -> {error, bad_address}
        end
    end, 'Net.Socket.TCP.TCPListener', 'Net.TCP');
listenWith(_, _) -> net_error('Net.Parse','Net.TCP',<<"invalid TCP listen options">>).

accept({'Net.Socket.TCP.TCPListener', Owner}) -> call(Owner, accept).
acceptWithin({'Net.Socket.TCP.TCPListener',Owner}, {'Measure', Nanos, _, _})
  when is_integer(Nanos), Nanos >= 0 ->
    Timeout=timeout_ms(Nanos), call(Owner,{accept,Timeout},Timeout+1000);
acceptWithin(_,_) -> net_error('Net.Parse','Net.TCP',<<"invalid TCP accept timeout">>).
sendAll({'Net.Socket.TCP.TCPConnection', Owner}, {'Binary', Data}) -> call(Owner, {send, Data}).
receiveChunk({'Net.Socket.TCP.TCPConnection', Owner}, Limit) -> call(Owner, {recv_chunk, Limit}).
receiveChunkWithin({'Net.Socket.TCP.TCPConnection',Owner},Limit,{'Measure', Nanos, _, _})
  when is_integer(Nanos), Nanos >= 0 -> Timeout=timeout_ms(Nanos), call(Owner,{recv_chunk,Limit,Timeout},Timeout+1000);
receiveChunkWithin(_,_,_) -> net_error('Net.Parse','Net.TCP',<<"invalid TCP receive timeout">>).
receiveExactly({'Net.Socket.TCP.TCPConnection', Owner}, Count) -> call(Owner, {recv_exact, Count}).
receiveExactlyWithin({'Net.Socket.TCP.TCPConnection',Owner},Count,{'Measure', Nanos, _, _})
  when is_integer(Nanos), Nanos >= 0 -> Timeout=timeout_ms(Nanos), call(Owner,{recv_exact,Count,Timeout},Timeout+1000);
receiveExactlyWithin(_,_,_) -> net_error('Net.Parse','Net.TCP',<<"invalid TCP receive timeout">>).
receiveUntil({'Net.Socket.TCP.TCPConnection', Owner}, {'Binary', Delimiter}, Limit) ->
    call(Owner, {recv_until, Delimiter, Limit}).
receiveUntilWithin({'Net.Socket.TCP.TCPConnection',Owner},{'Binary',Delimiter},Limit,{'Measure', Nanos, _, _})
  when is_integer(Nanos), Nanos >= 0 -> Timeout=timeout_ms(Nanos), call(Owner,{recv_until,Delimiter,Limit,Timeout},Timeout+1000);
receiveUntilWithin(_,_,_,_) -> net_error('Net.Parse','Net.TCP',<<"invalid TCP receive timeout">>).
receiveLine({'Net.Socket.TCP.TCPConnection', Owner}, Limit) -> call(Owner, {recv_line, Limit}).
receiveLineWithin({'Net.Socket.TCP.TCPConnection',Owner},Limit,{'Measure', Nanos, _, _})
  when is_integer(Nanos), Nanos >= 0 -> Timeout=timeout_ms(Nanos), call(Owner,{recv_line,Limit,Timeout},Timeout+1000);
receiveLineWithin(_,_,_) -> net_error('Net.Parse','Net.TCP',<<"invalid TCP receive timeout">>).
shutdownWrite({'Net.Socket.TCP.TCPConnection', Owner}) -> call(Owner, shutdown_write).
close({_, Owner}) when is_pid(Owner) ->
    case is_process_alive(Owner) of true -> Owner ! close; false -> ok end,
    ok.
'closed?'({_, Owner}) when is_pid(Owner) -> not is_process_alive(Owner).
localAddress({_, Owner}) when is_pid(Owner) -> call(Owner, local_address).
peerAddress({'Net.Socket.TCP.TCPConnection', Owner}) -> call(Owner, peer_address);
peerAddress(_) -> net_error('Net.Parse', 'Net.TCP', <<"peer address requires a connection">>).

start_owner(Open, Tag, Operation) ->
    Parent = self(), Ref = make_ref(),
    Pid = kex_owned:spawn(fun() ->
        case Open() of
            {ok, Socket} -> Parent ! {Ref, ok, self()}, owner(Socket, Tag, <<>>);
            {error, Reason} -> Parent ! {Ref, error, Reason}
        end
    end),
    receive
        {Ref, ok, Pid} -> {'Ok', {Tag, Pid}};
        {Ref, error, Reason} -> net_error(classify(Reason), Operation, diagnostic(Reason))
    after 11000 -> kex_owned:kill(Pid), net_error('Net.Timeout', Operation, <<"socket initialization timed out">>) end.

owner(Socket, Tag, Buffer) ->
    receive
        {call, From, Ref, accept} when Tag == 'Net.Socket.TCP.TCPListener' ->
            Reply = case gen_tcp:accept(Socket, 30000) of
                {ok, Accepted} -> handoff(Accepted, From);
                {error, R} -> net_error(classify(R),'Net.TCP',diagnostic(R))
            end,
            From ! {Ref, Reply}, owner(Socket, Tag, Buffer);
        {call,From,Ref,{accept,Timeout}} when Tag == 'Net.Socket.TCP.TCPListener' ->
            Reply=case gen_tcp:accept(Socket,Timeout) of
                {ok,Accepted}->handoff(Accepted,From);
                {error,R}->net_error(classify(R),'Net.TCP',diagnostic(R))
            end,
            From!{Ref,Reply},owner(Socket,Tag,Buffer);
        {call, From, Ref, {send, Data}} ->
            Reply = case gen_tcp:send(Socket, Data) of
                ok -> {'Ok', byte_size(Data)};
                {error, R} -> net_error(classify(R), 'Net.TCP', diagnostic(R))
            end,
            From ! {Ref, Reply}, owner(Socket, Tag, Buffer);
        {call, From, Ref, {recv_chunk, Limit}} ->
            {Reply, Next} = recv_chunk(Socket, Limit, Buffer), From ! {Ref, Reply}, owner(Socket, Tag, Next);
        {call,From,Ref,{recv_chunk,Limit,Timeout}} ->
            {Reply,Next}=recv_chunk(Socket,Limit,Buffer,Timeout),From!{Ref,Reply},owner(Socket,Tag,Next);
        {call, From, Ref, {recv_exact, Count}} ->
            {Reply, Next} = recv_exact(Socket, Count, Buffer), From ! {Ref, Reply}, owner(Socket, Tag, Next);
        {call,From,Ref,{recv_exact,Count,Timeout}} ->
            {Reply,Next}=recv_exact(Socket,Count,Buffer,Timeout),From!{Ref,Reply},owner(Socket,Tag,Next);
        {call, From, Ref, {recv_until, Delimiter, Limit}} ->
            {Reply, Next} = recv_until(Socket, Delimiter, Limit, Buffer), From ! {Ref, Reply}, owner(Socket, Tag, Next);
        {call,From,Ref,{recv_until,Delimiter,Limit,Timeout}} ->
            {Reply,Next}=recv_until(Socket,Delimiter,Limit,Buffer,Timeout),From!{Ref,Reply},owner(Socket,Tag,Next);
        {call, From, Ref, {recv_line, Limit}} ->
            {Reply, Next} = line_at_eof(recv_line(Socket, Limit, Buffer)), From ! {Ref, Reply}, owner(Socket, Tag, Next);
        {call,From,Ref,{recv_line,Limit,Timeout}} ->
            {Reply,Next}=line_at_eof(recv_line(Socket,Limit,Buffer,Timeout)),From!{Ref,Reply},owner(Socket,Tag,Next);
        {call, From, Ref, shutdown_write} ->
            Reply = case gen_tcp:shutdown(Socket, write) of ok -> {'Ok', 'Kex.Unit'}; {error,R} -> net_error(classify(R),'Net.TCP',diagnostic(R)) end,
            From ! {Ref, Reply}, owner(Socket, Tag, Buffer);
        {call, From, Ref, local_address} ->
            From ! {Ref, endpoint_result(inet:sockname(Socket))}, owner(Socket, Tag, Buffer);
        {call, From, Ref, peer_address} ->
            From ! {Ref, endpoint_result(inet:peername(Socket))}, owner(Socket, Tag, Buffer);
        close -> gen_tcp:close(Socket), ok;
        Other ->
            case kex_owned:ended(Other) of
                true -> gen_tcp:close(Socket), ok;
                false -> owner(Socket, Tag, Buffer)
            end
    end.

%% An accepted connection belongs to the caller of `accept`, not to the
%% listener's process that accepted it.
handoff(Socket, Caller) ->
    Ref = make_ref(),
    Pid = kex_owned:spawn_for(Caller, fun() ->
        receive
            {Ref, Socket} -> owner(Socket, 'Net.Socket.TCP.TCPConnection', <<>>);
            {Ref, stop} -> ok
        end
    end),
    case gen_tcp:controlling_process(Socket, Pid) of
        ok -> Pid ! {Ref, Socket}, {'Ok', {'Net.Socket.TCP.TCPConnection', Pid}};
        {error, R} -> Pid ! {Ref, stop}, gen_tcp:close(Socket), net_error(classify(R),'Net.TCP',diagnostic(R))
    end.

recv_chunk(_, Limit, Buffer) when not is_integer(Limit); Limit =< 0 ->
    {net_error('Net.Limit', 'Net.TCP', <<"receive limit must be positive">>), Buffer};
recv_chunk(_, Limit, Buffer) when byte_size(Buffer) > 0 ->
    Count = min(Limit, byte_size(Buffer)),
    {{'Ok', {'Binary', binary:part(Buffer, 0, Count)}},
     binary:part(Buffer, Count, byte_size(Buffer) - Count)};
recv_chunk(Socket, Limit, <<>>) -> case recv(Socket, 0, 30000) of
    {ok, Data} -> recv_chunk(Socket, Limit, Data);
    {error, R} -> {net_error(classify(R), 'Net.TCP', diagnostic(R)), <<>>}
end.
recv_chunk(_,Limit,Buffer,_) when not is_integer(Limit); Limit =< 0 ->
    {net_error('Net.Limit','Net.TCP',<<"receive limit must be positive">>),Buffer};
recv_chunk(_,Limit,Buffer,_) when byte_size(Buffer) > 0 ->
    Count=min(Limit,byte_size(Buffer)),
    {{'Ok',{'Binary',binary:part(Buffer,0,Count)}},binary:part(Buffer,Count,byte_size(Buffer)-Count)};
recv_chunk(Socket,Limit,<<>>,Timeout) -> case recv(Socket,0,Timeout) of
    {ok,Data}->recv_chunk(Socket,Limit,Data,Timeout);
    {error,R}->{net_error(classify(R),'Net.TCP',diagnostic(R)),<<>>}
end.

endpoint_result({ok, {Address, Port}}) ->
    {'Ok', {'Net.Socket.TCP.Endpoint', iolist_to_binary(inet:ntoa(Address)), {'Net.Port', Port}}};
endpoint_result({error, Reason}) -> net_error(classify(Reason), 'Net.TCP', diagnostic(Reason)).

recv_exact(_, Count, Buffer) when not is_integer(Count); Count < 0 -> {net_error('Net.Limit', 'Net.TCP', <<"receive count must be non-negative">>), Buffer};
recv_exact(_, 0, Buffer) -> {{'Ok', {'Binary', <<>>}}, Buffer};
recv_exact(_, Count, Buffer) when byte_size(Buffer) >= Count ->
    {{'Ok', {'Binary', binary:part(Buffer, 0, Count)}}, binary:part(Buffer, Count, byte_size(Buffer)-Count)};
recv_exact(Socket, Count, Buffer) -> case recv(Socket, Count-byte_size(Buffer), 30000) of
    {ok, Data} -> {{'Ok', {'Binary', <<Buffer/binary,Data/binary>>}}, <<>>};
    {error, R} -> {net_error(classify(R), 'Net.TCP', diagnostic(R)), Buffer}
end.
recv_exact(_,Count,Buffer,_) when not is_integer(Count); Count < 0 -> {net_error('Net.Limit','Net.TCP',<<"receive count must be non-negative">>),Buffer};
recv_exact(_,0,Buffer,_) -> {{'Ok',{'Binary',<<>>}},Buffer};
recv_exact(_,Count,Buffer,_) when byte_size(Buffer) >= Count ->
    {{'Ok',{'Binary',binary:part(Buffer,0,Count)}},binary:part(Buffer,Count,byte_size(Buffer)-Count)};
recv_exact(Socket,Count,Buffer,Timeout) -> case recv(Socket,Count-byte_size(Buffer),Timeout) of
    {ok,Data}->{{'Ok',{'Binary',<<Buffer/binary,Data/binary>>}},<<>>};
    {error,R}->{net_error(classify(R),'Net.TCP',diagnostic(R)),Buffer}
end.

%% The end of the stream ends an unterminated last line: that line is the
%% answer, and the next read finds the end of the stream.
line_at_eof({{'Error', {'Net.NetError', 'Net.Closed', _, _, _, _}}, Rest}) when byte_size(Rest) > 0 ->
    {{'Ok', {'Binary', Rest}}, <<>>};
line_at_eof(Result) -> Result.

%% gen_tcp:recv, except that once the peer has closed, every later read is
%% the end of the stream again rather than whatever the closed port answers.
recv(Socket, Length, Timeout) ->
    case get(kex_end_of_stream) of
        true -> {error, closed};
        _ ->
            case gen_tcp:recv(Socket, Length, Timeout) of
                {error, closed} -> put(kex_end_of_stream, true), {error, closed};
                Result -> Result
            end
    end.

recv_line(_, Limit, Buffer) when not is_integer(Limit); Limit =< 0 ->
    {net_error('Net.Limit', 'Net.TCP', <<"line limit must be positive">>), Buffer};
recv_line(Socket, Limit, Buffer) ->
    case binary:match(Buffer, <<"\n">>) of
        {Position, 1} when Position + 1 =< Limit ->
            Count = Position + 1,
            {{'Ok', {'Binary', binary:part(Buffer, 0, Count)}},
             binary:part(Buffer, Count, byte_size(Buffer)-Count)};
        _ when byte_size(Buffer) >= Limit ->
            {{'Error', {'Net.NetError', 'Net.Limit', 'Net.TCP', <<"line exceeds limit">>, 'None', {'Just', Limit}}}, Buffer};
        nomatch -> case recv(Socket, 0, 30000) of
            {ok, Data} -> recv_line(Socket, Limit, <<Buffer/binary,Data/binary>>);
            {error, R} -> {net_error(classify(R), 'Net.TCP', diagnostic(R)), Buffer}
        end
    end.
recv_line(_,Limit,Buffer,_) when not is_integer(Limit); Limit =< 0 ->
    {net_error('Net.Limit','Net.TCP',<<"line limit must be positive">>),Buffer};
recv_line(Socket,Limit,Buffer,Timeout) ->
    case binary:match(Buffer,<<"\n">>) of
        {Position,1} when Position+1 =< Limit -> Count=Position+1,
            {{'Ok',{'Binary',binary:part(Buffer,0,Count)}},binary:part(Buffer,Count,byte_size(Buffer)-Count)};
        _ when byte_size(Buffer) >= Limit ->
            {{'Error',{'Net.NetError','Net.Limit','Net.TCP',<<"line exceeds limit">>,'None',{'Just',Limit}}},Buffer};
        nomatch -> case recv(Socket,0,Timeout) of
            {ok,Data}->recv_line(Socket,Limit,<<Buffer/binary,Data/binary>>,Timeout);
            {error,R}->{net_error(classify(R),'Net.TCP',diagnostic(R)),Buffer}
        end
    end.

recv_until(_, Delimiter, _, Buffer) when not is_binary(Delimiter); byte_size(Delimiter) =:= 0 ->
    {net_error('Net.Parse', 'Net.TCP', <<"receive delimiter must not be empty">>), Buffer};
recv_until(_, _, Limit, Buffer) when not is_integer(Limit); Limit =< 0 ->
    {net_error('Net.Limit', 'Net.TCP', <<"receive limit must be positive">>), Buffer};
recv_until(Socket, Delimiter, Limit, Buffer) ->
    case binary:match(Buffer, Delimiter) of
        {Position, Length} when Position + Length =< Limit ->
            Count = Position + Length,
            {{'Ok', {'Binary', binary:part(Buffer, 0, Count)}},
             binary:part(Buffer, Count, byte_size(Buffer) - Count)};
        _ when byte_size(Buffer) >= Limit ->
            {{'Error', {'Net.NetError', 'Net.Limit', 'Net.TCP', <<"delimiter not found within limit">>, 'None', {'Just', Limit}}}, Buffer};
        nomatch ->
            case recv(Socket, 0, 30000) of
                {ok, Data} -> recv_until(Socket, Delimiter, Limit, <<Buffer/binary, Data/binary>>);
                {error, R} -> {net_error(classify(R), 'Net.TCP', diagnostic(R)), Buffer}
            end
    end.
recv_until(_,Delimiter,_,Buffer,_) when not is_binary(Delimiter); byte_size(Delimiter) =:= 0 ->
    {net_error('Net.Parse','Net.TCP',<<"receive delimiter must not be empty">>),Buffer};
recv_until(_,_,Limit,Buffer,_) when not is_integer(Limit); Limit =< 0 ->
    {net_error('Net.Limit','Net.TCP',<<"receive limit must be positive">>),Buffer};
recv_until(Socket,Delimiter,Limit,Buffer,Timeout) ->
    case binary:match(Buffer,Delimiter) of
        {Position,Length} when Position+Length =< Limit -> Count=Position+Length,
            {{'Ok',{'Binary',binary:part(Buffer,0,Count)}},binary:part(Buffer,Count,byte_size(Buffer)-Count)};
        _ when byte_size(Buffer) >= Limit ->
            {{'Error',{'Net.NetError','Net.Limit','Net.TCP',<<"delimiter not found within limit">>,'None',{'Just',Limit}}},Buffer};
        nomatch -> case recv(Socket,0,Timeout) of
            {ok,Data}->recv_until(Socket,Delimiter,Limit,<<Buffer/binary,Data/binary>>,Timeout);
            {error,R}->{net_error(classify(R),'Net.TCP',diagnostic(R)),Buffer}
        end
    end.

call(Owner, Request) when is_pid(Owner) ->
    case is_process_alive(Owner) of
        false -> net_error('Net.Closed', 'Net.TCP', <<"socket is closed">>);
        true -> Ref=make_ref(), Mon=erlang:monitor(process,Owner), Owner ! {call,self(),Ref,Request},
            receive {Ref, Reply} -> erlang:demonitor(Mon,[flush]), Reply;
                    {'DOWN',Mon,process,Owner,_} -> net_error('Net.Closed','Net.TCP',<<"socket is closed">>)
            after 31000 -> erlang:demonitor(Mon,[flush]), net_error('Net.Timeout','Net.TCP',<<"socket operation timed out">>) end
    end.
call(Owner,Request,Wait) when is_pid(Owner) ->
    case is_process_alive(Owner) of
        false->net_error('Net.Closed','Net.TCP',<<"socket is closed">>);
        true->Ref=make_ref(),Mon=erlang:monitor(process,Owner),Owner!{call,self(),Ref,Request},
            receive {Ref,Reply}->erlang:demonitor(Mon,[flush]),Reply;
                    {'DOWN',Mon,process,Owner,_}->net_error('Net.Closed','Net.TCP',<<"socket is closed">>)
            after Wait->erlang:demonitor(Mon,[flush]),net_error('Net.Timeout','Net.TCP',<<"socket operation timed out">>) end
    end.

buffer_options(0,0,Options)->Options;
buffer_options(Send,0,Options)->[{sndbuf,Send}|Options];
buffer_options(0,Receive,Options)->[{recbuf,Receive}|Options];
buffer_options(Send,Receive,Options)->[{sndbuf,Send},{recbuf,Receive}|Options].
timeout_ms(Nanos)->kex_intrinsic_time:nanos_ms(Nanos).

classify(Reason) -> kex_intrinsic_net:failure_kind('Net.Backend', Reason).
diagnostic(Reason) -> kex_intrinsic_net:failure_message(Reason).
net_error(Kind, Operation, Message) -> {'Error', {'Net.NetError', Kind, Operation, Message, 'None', 'None'}}.
