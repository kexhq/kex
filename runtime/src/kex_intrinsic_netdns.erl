-module(kex_intrinsic_netdns).
-compile({no_auto_import, [now/0]}).
-export([name/1, addresses/1, check/2, query/3, 'addressesOf'/2, closed/0, now/0]).

%% A resolver is a Kex `serving` server (`serving Resolver` in net/dns.kex)
%% holding the cache. A lookup runs in the process that asks: it consults the
%% cache, and on a miss queries DNS here, with `query/3`, and hands the answer
%% back to the cache (kexhq/kex#1055).

name(Text) when is_binary(Text), byte_size(Text) > 0, byte_size(Text) =< 253 ->
    Display = strip_dot(Text),
    case kex_intrinsic_uri:idnaHost(Display) of
        {ok, ASCII} -> case valid_name(ASCII) of
            true -> {'Ok', {'Net.DNS.Name', Display, ASCII}};
            false -> error_value('Net.Parse', <<"invalid DNS name">>)
        end;
        error -> error_value('Net.Parse', <<"invalid DNS name">>)
    end;
name(_) -> error_value('Net.Parse', <<"invalid DNS name">>).

%% DNS.addresses: one lookup with the system's configuration, and no cache.
addresses(Name = {'Net.DNS.Name', _, _}) ->
    'addressesOf'(query('Net.DNS.AAAA', Name, 'None'), query('Net.DNS.A', Name, 'None')).

%% A resolver's addresses: the AAAA answer's, then the A answer's.
'addressesOf'(V6, V4) ->
    case [Failure || {'Error', Failure = {'Net.NetError', 'Net.Closed', _, _, _, _}} <- [V6, V4]] of
        [Closed | _] -> {'Error', Closed};
        [] ->
            case address_values(V6) ++ address_values(V4) of
                [] -> error_value('Net.Resolve', <<"DNS name did not resolve">>);
                Addresses -> {'Ok', Addresses}
            end
    end.

closed() -> error_value('Net.Closed', <<"DNS resolver is closed">>).

now() -> erlang:monotonic_time(millisecond).

%% Resolver.system and Resolver.custom: whether a resolver can be started
%% with these cache limits and, for a custom one, these servers.
check({'Net.DNS.CacheOptions', Entries, {'Measure', MaximumTtl, _, _},
       {'Measure', NegativeTtl, _, _}}, Servers)
  when is_integer(Entries), Entries > 0, is_number(MaximumTtl), MaximumTtl >= 0,
       is_number(NegativeTtl), NegativeTtl >= 0 ->
    case Servers of
        'None' -> {'Ok', 'Kex.Unit'};
        {'Just', Options} ->
            case query_of(Options) of
                {ok, _} -> {'Ok', 'Kex.Unit'};
                error -> error_value('Net.Parse', <<"invalid DNS resolver options">>)
            end
    end;
check(_, _) -> error_value('Net.Parse', <<"invalid DNS cache options">>).

%% One query, in the calling process: the system's configuration for `None`,
%% or the nameservers and search domains of a custom resolver.
query(Kind, Name, 'None') ->
    resolve(Kind, Name, #{nameservers => [], search => [], retries => 2, timeout => 5000});
query(Kind, Name, {'Just', Options}) ->
    case query_of(Options) of
        {ok, Query} -> resolve(Kind, Name, Query);
        error -> error_value('Net.Parse', <<"invalid DNS resolver options">>)
    end.

query_of({'Net.DNS.ResolverOptions', _Cache, Nameservers, Search, Retries,
          {'Measure', Timeout, _, _}})
  when is_list(Nameservers), Nameservers =/= [], is_list(Search), is_integer(Retries),
       Retries > 0, is_number(Timeout), Timeout > 0 ->
    case {nameserver_values(Nameservers), search_values(Search)} of
        {{ok, Servers}, {ok, Domains}} ->
            {ok, #{nameservers => Servers, search => Domains, retries => Retries,
                   timeout => seconds_ms(Timeout)}};
        _ -> error
    end;
query_of(_) -> error.

resolve(Kind, {'Net.DNS.Name', _, ASCII}, Query) ->
    case kind_atom(Kind) of
        invalid -> error_value('Net.Parse', <<"invalid DNS record type">>);
        a -> resolve_values(Kind, ASCII, a, Query);
        aaaa -> resolve_values(Kind, ASCII, aaaa, Query);
        Type ->
            resolve_values(Kind, ASCII, Type, Query)
    end.

resolve_values(Kind, ASCII, Type, Query) ->
    try lookup_values(ASCII, Type, Query) of
        {ok, Values} when Values =/= [] ->
            {'Ok', {'Net.DNS.LookupResponse',
                    [record_value(Kind, Value) || Value <- Values],
                    'Net.DNS.Indeterminate'}};
        timeout -> error_value('Net.Timeout', <<"DNS lookup timed out">>);
        _ -> error_value('Net.Resolve', <<"DNS record did not resolve">>)
    catch _:_ -> error_value('Net.Resolve', <<"DNS lookup failed">>) end.

%% Preserve the operating system resolver's hosts-file/NSS behavior for the
%% ordinary A and AAAA path. Custom resolvers deliberately bypass it.
lookup_values(ASCII, Type, #{nameservers := [], search := []})
  when Type =:= a; Type =:= aaaa ->
    Family = case Type of a -> inet; aaaa -> inet6 end,
    case inet:getaddrs(binary_to_list(ASCII), Family) of
        {ok, Values} when Values =/= [] -> {ok, Values};
        _ -> not_found
    end;
lookup_values(ASCII, Type, Query) ->
    lookup_candidates(query_names(ASCII, maps:get(search, Query)), Type, Query).

lookup_candidates([], _, _) -> not_found;
lookup_candidates([Name | Rest], Type, Query) ->
    Opts = query_options(Query), Timeout = maps:get(timeout, Query),
    case inet_res:resolve(binary_to_list(Name), in, Type, Opts, Timeout) of
        {ok, Message} ->
            case inet_dns:msg(Message, anlist) of
                [] -> lookup_candidates(Rest, Type, Query);
                Answers -> {ok, [inet_dns:rr(RR, data) || RR <- Answers,
                                  inet_dns:rr(RR, type) =:= Type]}
            end;
        {error, timeout} -> timeout;
        _ -> lookup_candidates(Rest, Type, Query)
    end.

query_options(Query) ->
    Base = [{retry, maps:get(retries, Query)}, {timeout, maps:get(timeout, Query)}],
    case maps:get(nameservers, Query) of [] -> Base; Servers -> [{nameservers, Servers} | Base] end.
query_names(ASCII, Search) ->
    case {binary:match(ASCII, <<".">>), Search} of
        {nomatch, [_ | _]} -> [<<ASCII/binary, ".", Domain/binary>> || Domain <- Search] ++ [ASCII];
        _ -> [ASCII]
    end.

nameserver_values(Values) -> nameserver_values(Values, []).
nameserver_values([], Acc) -> {ok, lists:reverse(Acc)};
nameserver_values([{'Net.DNS.Nameserver', {'Net.IP.Address', Address}, {'Net.Port', Port}} | Rest], Acc)
  when is_binary(Address), is_integer(Port), Port > 0, Port =< 65535 ->
    case inet:parse_address(binary_to_list(Address)) of
        {ok, IP} -> nameserver_values(Rest, [{IP, Port} | Acc]);
        _ -> error
    end;
nameserver_values(_, _) -> error.
search_values(Values) -> search_values(Values, []).
search_values([], Acc) -> {ok, lists:reverse(Acc)};
search_values([{'Net.DNS.Name', _, ASCII} | Rest], Acc) -> search_values(Rest, [ASCII | Acc]);
search_values(_, _) -> error.

kind_atom('Net.DNS.A') -> a; kind_atom('Net.DNS.AAAA') -> aaaa; kind_atom('Net.DNS.CNAME') -> cname;
kind_atom('Net.DNS.MX') -> mx; kind_atom('Net.DNS.TXT') -> txt; kind_atom('Net.DNS.SRV') -> srv;
kind_atom('Net.DNS.PTR') -> ptr; kind_atom(_) -> invalid.
record_value('Net.DNS.A', IP) -> {'Net.DNS.AddressRecord', ip_value(IP)};
record_value('Net.DNS.AAAA', IP) -> {'Net.DNS.AddressRecord', ip_value(IP)};
record_value('Net.DNS.CNAME', Domain) -> {'Net.DNS.CanonicalName', name_value(Domain)};
record_value('Net.DNS.MX', {Preference, Exchange}) -> {'Net.DNS.MailExchange', Preference, name_value(Exchange)};
record_value('Net.DNS.TXT', Chunks) -> {'Net.DNS.TextRecord', [unicode:characters_to_binary(Chunk) || Chunk <- Chunks]};
record_value('Net.DNS.SRV', {Priority, Weight, Port, Target}) -> {'Net.DNS.ServiceRecord', Priority, Weight, {'Net.Port', Port}, name_value(Target)};
record_value('Net.DNS.PTR', Domain) -> {'Net.DNS.PointerRecord', name_value(Domain)}.

ip_value(IP) -> {'Net.IP.Address', iolist_to_binary(inet:ntoa(IP))}.
name_value(Domain) -> Value = strip_dot(unicode:characters_to_binary(Domain)), {'Net.DNS.Name', Value, string:lowercase(Value)}.
address_values({'Ok', {'Net.DNS.LookupResponse', Records, _}}) -> [Address || {'Net.DNS.AddressRecord', Address} <- Records];
address_values(_) -> [].

valid_name(Name) -> Labels = binary:split(Name, <<".">>, [global]), Labels =/= [] andalso lists:all(fun valid_label/1, Labels).
valid_label(Label) when byte_size(Label) > 0, byte_size(Label) =< 63 ->
    First = binary:first(Label), Last = binary:last(Label),
    First =/= $- andalso Last =/= $- andalso
    lists:all(fun(C) -> (C >= $a andalso C =< $z) orelse (C >= $0 andalso C =< $9) orelse C =:= $- end, binary:bin_to_list(Label));
valid_label(_) -> false.
strip_dot(<<>>) -> <<>>;
strip_dot(Text) -> case binary:last(Text) of $. -> binary:part(Text, 0, byte_size(Text)-1); _ -> Text end.
%% A Duration's Integer nanoseconds as milliseconds.
seconds_ms(Nanos) -> kex_intrinsic_time:nanos_ms(Nanos).
error_value(Kind, Message) -> {'Error', {'Net.NetError', Kind, 'Net.DNS', Message, 'None', 'None'}}.
