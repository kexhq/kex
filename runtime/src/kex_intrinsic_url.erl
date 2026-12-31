-module(kex_intrinsic_url).
-export([parse/1, build/4, normalize/1, resolve/2, scheme/1, host/1, query/1]).

%% Mirrors the walker's URL::parse: URI.parse's checks with its kinds, then
%% a scheme and a host are required (`file:///etc` has an empty one).
parse(Text) ->
    case kex_intrinsic_uri:parse(Text) of
        {'Ok', _} ->
            {ok, Parts} = kex_intrinsic_uri:components(Text),
            case Parts of
                #{scheme := undefined} -> error_value('URI.NotAbsolute', <<"URL requires a scheme">>);
                #{authority := undefined} ->
                    error_value('URI.MissingAuthority', <<"URL requires an authority">>);
                #{host := <<>>} -> error_value('URI.MissingAuthority', <<"URL requires a host">>);
                _ -> {'Ok', {'URI.URL', Text}}
            end;
        Error -> Error
    end.

%% As the walker builds it: scheme and host lower-cased, and both required.
%% An international host name is converted with IDNA, as URI.fromIRI
%% converts one: `münich.example` is `xn--mnich-kva.example`.
build(Scheme, Host, _Path, _Query) when Scheme =:= <<>>; Host =:= <<>> ->
    error_value('URI.MissingAuthority', <<"URL requires scheme and host">>);
build(Scheme, Host, Path, Query) ->
    case ascii_host(string:lowercase(Host)) of
        error -> error_value('URI.InvalidAuthority', <<"invalid internationalized hostname">>);
        {ok, ASCII} -> build_url(string:lowercase(Scheme), ASCII, Path, Query)
    end.

build_url(Scheme, Host, Path, Query) ->
    Segments = iolist_to_binary([[<<"/">>, uri_string:quote(S)] || S <- Path]),
    Q = kex_intrinsic_uri:queryEncode(Query),
    Tail = case Q of <<>> -> <<>>; _ -> <<"?", Q/binary>> end,
    parse(<<Scheme/binary, "://", Host/binary, Segments/binary, Tail/binary>>).

ascii_host(Host) ->
    case lists:all(fun(C) -> C < 128 end, binary_to_list(Host)) of
        true -> {ok, Host};
        false -> kex_intrinsic_uri:idnaHost(Host)
    end.

normalize({'URI.URL', Text}) -> case kex_intrinsic_uri:normalize({'URI.URI', Text}) of {'URI.URI', N} -> {'URI.URL', N} end.
%% As the walker's URL.resolve: the resolved parts, not a reparse of their
%% text, must have a host.
resolve({'URI.URL', Base}, Ref) ->
    case kex_intrinsic_uri:resolvedParts({'URI.URI', Base}, Ref) of
        {ok, #{host := Host} = Parts} when is_binary(Host), Host =/= <<>> ->
            {'Ok', {'URI.URL', kex_intrinsic_uri:composed(Parts)}};
        {ok, _} -> error_value('URI.MissingAuthority', <<"resolved URL has no authority">>);
        error -> error_value('URI.InvalidSyntax', <<"malformed URI">>)
    end.
%% The scheme is case-insensitive and reported lower-cased (RFC 3986 3.1).
scheme({'URI.URL', Text}) ->
    case kex_intrinsic_uri:components(Text) of
        {ok, #{scheme := Scheme}} when is_binary(Scheme) -> Scheme;
        _ -> <<>>
    end.
host({'URI.URL', Text}) ->
    case kex_intrinsic_uri:host({'URI.URI', Text}) of
        {'Just', Host} -> Host;
        'None' -> {'URI.Host', <<>>, <<>>}
    end.
query({'URI.URL', Text}) -> kex_intrinsic_uri:query({'URI.URI', Text}).
error_value(K, M) -> {'Error', {'URI.URIError', K, M, 'None'}}.
