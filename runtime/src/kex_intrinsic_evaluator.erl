%% Kex.Evaluator — run Kex source at run time, in a sandbox. BEAM has no
%% evaluator of its own, so a call goes to the compiler's tree-walk one, as
%% kex_intrinsic_ast goes to its parser: the request is sent as ETF on the
%% standard input of `kex --eval-etf`, which evaluates it under the same limits
%% the walker's Evaluator.run applies and answers the `Ok(value)` or
%% `Error(failure)` in the value representation BEAM programs use.
%%
%% What the evaluated code prints reaches this program's standard output, as
%% it would under the walker. EvaluatorOptions.modules cannot come along: its
%% functions are closures of this VM, and the evaluator runs in another
%% process, so a call that lends any answers an Error instead.
-module(kex_intrinsic_evaluator).
-export([run/1, run/2, runExpression/1, runExpression/2]).
-export([answer_atoms/0]).

-define(OPTIONS, 'Evaluator.EvaluatorOptions').

run(Source) -> evaluate(Source, false, defaults()).
run(Source, Options) -> evaluate(Source, false, Options).

runExpression(Source) -> evaluate(Source, true, defaults()).
runExpression(Source, Options) -> evaluate(Source, true, Options).

%% EvaluatorOptions' defaults (src/stdlib/evaluator.kex).
defaults() ->
    {?OPTIONS, ['Math', 'List', 'String', 'Integer', 'Map', 'Stream'], #{}, 1000000, 256}.

evaluate(Source, Expression, {?OPTIONS, Allow, Modules, MaxSteps, MaxDepth})
  when is_binary(Source) ->
    {?OPTIONS, DefaultAllow, _, DefaultSteps, DefaultDepth} = defaults(),
    case lends(Modules) of
        true ->
            failed(<<"EvaluatorOptions.modules cannot be lent to the evaluator on BEAM: "
                     "its functions cannot leave this program">>);
        false ->
            Request = #{source => Source,
                        expression => Expression,
                        allow => given(Allow, DefaultAllow),
                        maxSteps => given(MaxSteps, DefaultSteps),
                        maxDepth => given(MaxDepth, DefaultDepth)},
            request(Request)
    end;
evaluate(Source, _, _) when is_binary(Source) ->
    failed(<<"Evaluator.run requires EvaluatorOptions">>);
evaluate(_, _, _) ->
    failed(<<"Evaluator.run requires a source string">>).

%% A failure as the walker answers it (eval.cxx's evaluationError): the kind,
%% a message, a line and a column, and the checker's errors, which
%% evaluator.kex makes an EvaluationError (kexhq/kex#1600).
failed(Message) -> {'Error', {failed, Message, 0, 0, []}}.

lends(Modules) when is_map(Modules) -> map_size(Modules) > 0;
lends(_) -> false.

%% A field the record left unset keeps its default.
given('None', Default) -> Default;
given(Value, _) -> Value.

%% The request goes to `kex --eval-etf` as one frame on its standard input,
%% and the answer comes back on its standard output after what the evaluated
%% code printed, behind a marker only this request knows. Nothing passes
%% through a temporary file: a request in a shared directory, under a name
%% another user could predict, could be replaced before kex read it, with a
%% wider allowlist, an output path of the other user's choosing, or both
%% (kexhq/kex#1247).
request(Request) ->
    case executable() of
        {error, Message} -> failed(Message);
        {ok, Executable} ->
            Marker = <<"\n\0kex-evaluator-answer:",
                       (binary:encode_hex(crypto:strong_rand_bytes(16)))/binary, "\0">>,
            Bytes = term_to_binary(Request#{marker => Marker}),
            Port = open_port({spawn_executable, Executable},
                             [binary, exit_status, use_stdio, stderr_to_stdout, hide,
                              {args, ["--eval-etf"]}]),
            port_command(Port, [<<(byte_size(Bytes)):32>>, Bytes]),
            {Status, Output} = collect(Port, []),
            case {Status, answer(Output, Marker)} of
                {0, {ok, Printed, Answer}} ->
                    %% What the evaluated code printed, where the walker prints it.
                    Printed =/= <<>> andalso io:put_chars(Printed),
                    decoded(Answer);
                _ ->
                    Output =/= <<>> andalso io:put_chars(Output),
                    failed(iolist_to_binary(
                        io_lib:format("evaluator command failed (~B, ~ts)", [Status, Executable])))
            end
    end.

%% The answer as a term, never making an atom this program does not have: atoms
%% are not freed, so evaluated code could fill the table and stop the node
%% (kexhq/kex#1388). A module's atoms exist only once it is loaded, which BEAM
%% does at its first call, so a refused answer is tried again with every Kex
%% module of the program loaded: `Kex.VERSION` may come back before anything
%% here has read it.
decoded(Answer) ->
    try binary_to_term(Answer, [safe])
    catch error:badarg ->
        load_kex_modules(),
        try binary_to_term(Answer, [safe])
        catch error:badarg ->
            failed(<<"the evaluator's answer holds an atom, a type or a "
                     "constructor this program does not have">>)
        end
    end.

load_kex_modules() ->
    Missing = [list_to_atom(Name) || {Name, _, false} <- code:all_available(),
                                     lists:prefix("Kex.", Name)],
    _ = code:ensure_modules_loaded(Missing),
    ok.

%% The atoms Kex's own values are made of (valueToTerm, eval.cxx). Named here,
%% they exist once this module is loaded, so `[safe]` never refuses one: a
%% program that never writes `()` has no 'Kex.Unit' of its own.
answer_atoms() ->
    ['Kex.Unit', 'None', 'Just', 'Ok', 'Error', 'Char', 'Binary', 'Range', true, false,
     %% The kinds of failure (failed/1, eval.cxx's failureKind).
     parse, check, steps, depth, notAllowed, failed].

%% Splits kex's output into what the evaluated code printed and the answer:
%% the last marker that exactly one whole frame follows.
answer(Output, Marker) ->
    answer(Output, Marker, lists:reverse(binary:matches(Output, Marker))).

answer(_, _, []) -> error;
answer(Output, Marker, [{Position, Length} | Earlier]) ->
    case Output of
        <<Printed:Position/binary, _:Length/binary, Size:32, Answer:Size/binary>> ->
            {ok, Printed, Answer};
        _ -> answer(Output, Marker, Earlier)
    end.

executable() ->
    case os:getenv("KEX") of
        Path when is_list(Path), Path =/= "" -> {ok, Path};
        _ ->
            case os:find_executable("kex") of
                false -> {error, <<"kex executable not found; set $KEX or add kex to PATH">>};
                Path -> {ok, Path}
            end
    end.

collect(Port, Chunks) ->
    receive
        {Port, {data, Data}} -> collect(Port, [Data | Chunks]);
        {Port, {exit_status, Status}} ->
            {Status, iolist_to_binary(lists:reverse(Chunks))}
    end.
