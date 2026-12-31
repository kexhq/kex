-module(kex_intrinsic_netudp).
-export([bind/1, bindWith/2, sendTo/3, receiveFrom/2, close/1, 'closed?'/1,
         localAddress/1, joinMulticast/3, leaveMulticast/3]).

bind({'Net.Socket.UDP.Endpoint', Host, {'Net.Port', Port}}) ->
    bindWith({'Net.Socket.UDP.Endpoint', Host, {'Net.Port', Port}},
             {'Net.Socket.UDP.BindOptions', false, 1, true, kex_intrinsic_time:seconds(30.0)}).
bindWith({'Net.Socket.UDP.Endpoint', Host, {'Net.Port', Port}},
         {'Net.Socket.UDP.BindOptions', Broadcast, Ttl, Loopback,
          {'Measure', Timeout, _, _}})
  when is_boolean(Broadcast), is_integer(Ttl), Ttl >= 0, Ttl =< 255,
       is_boolean(Loopback), is_number(Timeout), Timeout >= 0 ->
    case inet:parse_address(kex_intrinsic_net:host_text(Host)) of
        {ok, IP} ->
            Options = [binary, {active,false}, {reuseaddr,true}, {ip,IP},
                       {broadcast,Broadcast}, {multicast_ttl,Ttl},
                       {multicast_loop,Loopback}],
            start(fun() -> gen_udp:open(Port, Options) end, timeout_ms(Timeout));
        _ -> net_error('Net.Parse', <<"invalid UDP bind address">>)
    end;
bindWith(_, _) -> net_error('Net.Parse', <<"invalid UDP bind options">>).
sendTo({'Net.Socket.UDP.Socket', Owner}, {'Net.Socket.UDP.Endpoint', Host, {'Net.Port', Port}}, {'Binary', Data}) ->
    call(Owner, {send, Host, Port, Data}).
receiveFrom({'Net.Socket.UDP.Socket', Owner}, Limit) -> call(Owner, {'receive', Limit}).
close({'Net.Socket.UDP.Socket', Owner}) -> case is_process_alive(Owner) of true -> Owner ! close; false -> ok end, ok.
'closed?'({'Net.Socket.UDP.Socket', Owner}) -> not is_process_alive(Owner).
localAddress({'Net.Socket.UDP.Socket', Owner}) -> call(Owner, local_address).
joinMulticast({'Net.Socket.UDP.Socket', Owner}, Group, Interface) ->
    membership(Owner, add_membership, Group, Interface).
leaveMulticast({'Net.Socket.UDP.Socket', Owner}, Group, Interface) ->
    membership(Owner, drop_membership, Group, Interface).

start(Open, Timeout) -> Parent=self(), Ref=make_ref(), Pid=kex_owned:spawn(fun()->case Open() of {ok,S}->Parent!{Ref,ok,self()},loop(S,Timeout);{error,R}->Parent!{Ref,error,R} end end),
    receive {Ref,ok,Pid}->{'Ok',{'Net.Socket.UDP.Socket',Pid}}; {Ref,error,R}->net_error(kex_intrinsic_net:failure_kind('Net.Backend',R),diag(R)) after 10000->kex_owned:kill(Pid),net_error('Net.Timeout',<<"UDP bind timed out">>) end.
loop(Socket, Timeout) -> receive
    {call,From,Ref,{send,Host,Port,Data}} ->
        Reply=case gen_udp:send(Socket,kex_intrinsic_net:host_address(Host),Port,Data) of ok->{'Ok',byte_size(Data)};{error,R}->net_error(kex_intrinsic_net:failure_kind('Net.Backend',R),diag(R)) end,
        From!{Ref,Reply},loop(Socket,Timeout);
    {call,From,Ref,{'receive',Limit}} ->
        Reply=case is_integer(Limit) andalso Limit>0 andalso Limit=<65535 of
            false->net_error('Net.Limit',<<"invalid UDP receive limit">>);
            true->case gen_udp:recv(Socket,65535,Timeout) of
                {ok,{_,_,Data}} when byte_size(Data)>Limit->{'Error',{'Net.NetError','Net.Limit','Net.UDP',<<"datagram exceeds receive limit">>,'None',{'Just',byte_size(Data)}}};
                {ok,{IP,Port,Data}}->{'Ok',{'Net.Socket.UDP.Datagram',{'Net.Socket.UDP.Endpoint',iolist_to_binary(inet:ntoa(IP)),{'Net.Port',Port}},{'Binary',Data}}};
                {error,R}->net_error(kex_intrinsic_net:failure_kind('Net.Backend',R),diag(R)) end end,
        From!{Ref,Reply},loop(Socket,Timeout);
    {call,From,Ref,{membership,Action,Group,Interface}} ->
        Reply=case inet:setopts(Socket,[{Action,{Group,Interface}}]) of
            ok->{'Ok','Kex.Unit'};
            {error,R}->net_error('Net.UnsupportedOption',diag(R))
        end,
        From!{Ref,Reply},loop(Socket,Timeout);
    {call,From,Ref,local_address} ->
        Reply=case inet:sockname(Socket) of
            {ok,{IP,Port}}->{'Ok',{'Net.Socket.UDP.Endpoint',iolist_to_binary(inet:ntoa(IP)),{'Net.Port',Port}}};
            {error,R}->net_error('Net.Backend',diag(R))
        end,
        From!{Ref,Reply},loop(Socket,Timeout);
    close -> gen_udp:close(Socket),ok;
    Other -> case kex_owned:ended(Other) of true -> gen_udp:close(Socket),ok; false -> loop(Socket,Timeout) end
end.
membership(Owner, Action, {'Net.IP.Address', GroupText},
           {'Net.IP.Address', InterfaceText}) ->
    case {inet:parse_ipv4_address(binary_to_list(GroupText)),
          inet:parse_ipv4_address(binary_to_list(InterfaceText))} of
        {{ok,Group={First,_,_,_}},{ok,Interface}} when First >= 224, First =< 239 ->
            call(Owner,{membership,Action,Group,Interface});
        {{ok,_},{ok,_}} -> net_error('Net.UnsupportedOption', <<"address is not an IPv4 multicast group">>);
        _ -> net_error('Net.UnsupportedOption', <<"IPv4 multicast requires an IPv4 interface">>)
    end;
membership(_, _, _, _) -> net_error('Net.Parse', <<"invalid multicast membership">>).
%% A Duration's Integer nanoseconds as milliseconds.
timeout_ms(Nanos) -> kex_intrinsic_time:nanos_ms(Nanos).
call(Owner,Req)->case is_process_alive(Owner) of false->net_error('Net.Closed',<<"UDP socket is closed">>);true->Ref=make_ref(),Owner!{call,self(),Ref,Req},receive{Ref,R}->R after 31000->net_error('Net.Timeout',<<"UDP operation timed out">>)end end.
diag(R)->kex_intrinsic_net:failure_message(R).
net_error(K,M)->{'Error',{'Net.NetError',K,'Net.UDP',M,'None','None'}}.
