#!/usr/bin/env escript
%% Run by the build on the runtime beams it just compiled with +debug_info.
%%
%% The intrinsic modules keep their abstract code, uncompressed, for kex's
%% simplify pass to inline their small functions (src/ir/erlang_import.hxx):
%% erlc compresses the Dbgi chunk, and kex reads no zlib. Every other module
%% drops it. Only the files named are rewritten.
main(Beams) ->
    lists:foreach(fun rewrite/1, Beams).

rewrite(Beam) ->
    case lists:prefix("kex_intrinsic_", filename:basename(Beam)) of
        true ->
            {ok, _, Chunks} = beam_lib:all_chunks(Beam),
            {ok, Binary} = beam_lib:build_module([uncompressed(C) || C <- Chunks]),
            ok = file:write_file(Beam, Binary);
        false ->
            {ok, _} = beam_lib:strip(Beam)
    end.

uncompressed({"Dbgi", Data}) -> {"Dbgi", term_to_binary(binary_to_term(Data))};
uncompressed(Chunk) -> Chunk.
