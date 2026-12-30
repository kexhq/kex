%% Kex.AST — parse through the compiler so BEAM programs consume the same AST
%% as the tree-walk interpreter. The compiler emits Kex's native BEAM value
%% representation as ETF; no second schema decoder lives here.
-module(kex_intrinsic_ast).
-export([parse/1, parse/2, 'parseLocated'/1, 'parseLocated'/2, 'parseFile'/1, 'parseType'/1,
         'parseExpression'/1, 'parseSyntax'/1]).

%% parseType/parseExpression reach INTO the tree these functions return, so
%% they are coupled to the record layouts in src/stdlib/kex/ast.kex. They read
%% fields by position after checking the tag rather than matching a whole
%% tuple: pinning the arity meant that adding `implicitThis` to AnnotationInfo
%% and `rescueInfo` to MainInfo silently turned every call into
%% "failed to parse type expression" on BEAM, with the walker still correct.

parse(Source) -> parse(Source, <<"<string>">>).

parse(Source, Filename) when is_binary(Source), is_binary(Filename) ->
    run_kex({source, Source}, Filename);
parse(_, _) -> parse_error(<<"parse requires a source string">>).

%% parseLocated: parse's tree with every expression in its location, as
%% `--ast-locations` emits it (kexhq/kex#1592).
'parseLocated'(Source) -> 'parseLocated'(Source, <<"<string>">>).

'parseLocated'(Source, Filename) when is_binary(Source), is_binary(Filename) ->
    run_kex({source, Source}, Filename, ["--emit-ast", "--ast-locations"]);
'parseLocated'(_, _) -> parse_error(<<"parseLocated requires a source string">>).

'parseFile'(Path) when is_binary(Path) -> 'parseFile'(binary_to_list(Path));
'parseFile'(Path) when is_list(Path) ->
    %% Checked here so a missing file reports what the walker reports. Left to
    %% run_kex it surfaced as "AST parser command failed (1, …)" with the
    %% compiler's own wording inside — a different message on each backend for
    %% the same mistake.
    case filelib:is_regular(Path) of
        true -> run_kex({path, Path}, none);
        false -> parse_error(iolist_to_binary(
            [<<"file not found: ">>, unicode:characters_to_binary(Path)]))
    end;
'parseFile'(_) -> parse_error(<<"parseFile requires a file path">>).

'parseType'(Source) when is_binary(Source) ->
    Wrapped = <<"module T do\nvalue : ", Source/binary, "\nend">>,
    case parse(Wrapped, <<"<type>">>) of
        {'Ok', {'Kex.AST.Program', _, [
            {'Kex.AST.ModuleDef', ModuleInfo}
        ]}} when element(1, ModuleInfo) =:= 'Kex.AST.ModuleInfo' ->
            case element(4, ModuleInfo) of
                [{'Kex.AST.TypeAnnotation', Annotation}]
                  when element(1, Annotation) =:= 'Kex.AST.AnnotationInfo' ->
                    {'Ok', element(3, Annotation)};
                _ -> parse_error(<<"failed to parse type expression">>)
            end;
        {'Error', _} = Error -> Error;
        _ -> parse_error(<<"failed to parse type expression">>)
    end;
'parseType'(_) -> parse_error(<<"parseType requires a type string">>).

'parseExpression'(Source) when is_binary(Source) ->
    %% Wrapped in an explicit `main`, the way parseType wraps in a module. A
    %% bare expression is not always a legal top level: `~handler` and `:atom`
    %% were rejected as "Unexpected token at top level", where the walker
    %% parses an expression directly with parseExpr.
    Wrapped = <<"main do\n", Source/binary, "\nend">>,
    case parse(Wrapped, <<"<expression>">>) of
        {'Ok', {'Kex.AST.Program', _, [{'Kex.AST.MainDef', MainInfo}]}}
          when element(1, MainInfo) =:= 'Kex.AST.MainInfo' ->
            case element(4, MainInfo) of
                [Expression | _] -> {'Ok', Expression};
                _ -> parse_error(<<"failed to parse expression">>)
            end;
        {'Error', _} = Error -> Error;
        _ -> parse_error(<<"failed to parse expression">>)
    end;
'parseExpression'(_) ->
    parse_error(<<"parseExpression requires a source string">>).

%% parseSyntax(Source): the lossless syntax tree, produced by the compiler
%% through `--emit-syntax` exactly as parse/1 goes through `--emit-ast`
%% (kexhq/kex#136).
'parseSyntax'(Source) when is_binary(Source) ->
    run_kex({source, Source}, <<"<string>">>, ["--emit-syntax"]);
'parseSyntax'(_) -> parse_error(<<"parseSyntax requires a source string">>).

run_kex(Input, Filename) -> run_kex(Input, Filename, ["--emit-ast"]).

%% Source text goes to kex as one frame on its standard input
%% (`--source-stdin`), never through a temporary file another user could
%% replace before kex read it (kexhq/kex#1247); `source.kex` then only gives
%% the input a name kex accepts. A file to parse is passed as itself.
run_kex(Input, Filename, Modes) ->
    case executable() of
        {error, Message} -> parse_error(Message);
        {ok, Executable} ->
            {Reading, Target} = case Input of
                                   {source, _} -> {["--source-stdin"], "source.kex"};
                                   {path, Path} -> {[], Path}
                               end,
            Named = case Filename of
                        none -> [];
                        _ -> ["--ast-filename", binary_to_list(Filename)]
                    end,
            Args = Modes ++ ["--no-colors"] ++ Reading ++ Named ++ [Target],
            Port = open_port({spawn_executable, Executable},
                             [binary, exit_status, use_stdio, stderr_to_stdout,
                              hide,
                              {args, Args}]),
            case Input of
                {source, Text} -> port_command(Port, [<<(byte_size(Text)):32>>, Text]);
                {path, _} -> ok
            end,
            case collect(Port, []) of
                {0, Bytes} ->
                    try case binary_to_term(Bytes) of
                            {'Error', _} = Error -> Error;
                            Term -> {'Ok', declared(Term)}
                        end
                    catch _:_ -> parse_error(<<"kex returned invalid AST data">>)
                    end;
                {Status, <<>>} ->
                    parse_error(iolist_to_binary(
                        io_lib:format("kex exited with status ~B", [Status])));
                {Status, Bytes} -> compiler_error(Status, Bytes, Executable)
            end
    end.

%% The tree as a program sees it. The compiler writes a constructor by its own
%% name (`Call`), at run time it carries its module's (`Kex.AST.Call`). What the
%% compiler writes stays as it is: Tey reads package.kex through whichever Kex is
%% selected, older or newer than the one Tey was built with.
declared(Items) when is_list(Items) -> [declared(Item) || Item <- Items];
declared(Node) when is_tuple(Node) ->
    list_to_tuple([declared(Part) || Part <- tuple_to_list(Node)]);
declared(Name) when Name =:= 'Just'; Name =:= 'None' -> Name;
declared(Name) when is_atom(Name) ->
    case atom_to_binary(Name) of
        <<First, _/binary>> = Text when First >= $A, First =< $Z ->
            case binary:match(Text, <<".">>) of
                nomatch -> binary_to_atom(<<"Kex.AST.", Text/binary>>);
                _ -> Name
            end;
        _ -> Name
    end;
declared(Value) -> Value.

executable() ->
    case os:getenv("KEX") of
        false ->
            case os:find_executable("kex") of
                false -> {error, <<"kex executable not found; set $KEX or add kex to PATH">>};
                Path -> {ok, Path}
            end;
        "" ->
            case os:find_executable("kex") of
                false -> {error, <<"kex executable not found; set $KEX or add kex to PATH">>};
                Path -> {ok, Path}
            end;
        Path -> {ok, Path}
    end.

collect(Port, Chunks) ->
    receive
        {Port, {data, Data}} -> collect(Port, [Data | Chunks]);
        {Port, {exit_status, Status}} ->
            {Status, iolist_to_binary(lists:reverse(Chunks))}
    end.

compiler_error(Status, Bytes, Executable) ->
    FirstLine = hd(binary:split(Bytes, <<"\n">>, [global])),
    Message = iolist_to_binary(io_lib:format(
        "AST parser command failed (~B, ~ts): ~ts",
        [Status, Executable, FirstLine])),
    parse_error(Message).

parse_error(Message) ->
    {'Error', {'Kex.AST.ParseError', Message, 'None'}}.
