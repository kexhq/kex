%% kex_file — File / Directory / FileHandle / Mock.FS runtime.
%%
%% Mirrors src/interpreter/stdlib/file.cxx. Paths and contents are Kex
%% Strings (UTF-8 binaries). Mock.FS registers an in-memory filesystem in
%% the process dictionary (tests run single-process), consulted by the
%% read-side ops before touching the real filesystem — same layering as the
%% walker's m_mockFiles/m_mockDirs.
-module(kex_file).
-export([exists/1, lines/1, read/1, read_bytes/1, write/2, write_bytes/2, append/2, size/1, delete/1, feed/1,
         open/2,
         basename/1, dirname/1, extension/1, join/2, absolute/1,
         canonical/1, strip_newline/1, 'symlink?'/1, info/1, changeMode/2,
         'file?'/1, 'directory?'/1, copy/2, rename/2,
         handle_readLine/1, handle_readChar/1, optional_text_result/1,
         handle_printLine/2, handle_print/2,
         handle_read/1, handle_read_bytes/1, handle_put/2, handle_get_chunk/2,
         'handle_atEnd?'/1, handle_close/1, handle_seek/2, handle_reset/1,
         dir_current/0, dir_home/0, dir_temporary/0, dir_create/1, dir_create_private/1,
         dir_delete/1, dir_delete_all/1,
         dir_list/1, dir_files/1, dir_directories/1, 'dir_exists?'/1, 'dir_file?'/1,
         mock_file/2, mock_dir/1, mock_clear/0, mock_files/1, mock_on_read/1]).

%% ── Mock.FS registry ────────────────────────────────────────────────────
mock_file(Path, Content) ->
    P = pth(Path),
    put({kex_mock_file, P}, kex_io:to_string_bin(Content)),
    put({kex_mock_pos, P}, 0),
    put(kex_mock_files, lists:usort([P | plist(kex_mock_files)])),
    ok.

%% The whole fixture in one call, the same shape `Mock.Files { files: ... }`
%% takes (kexhq/kex#143).
mock_files(Entries) when is_map(Entries) ->
    maps:foreach(fun(Path, Content) -> mock_file(Path, Content) end, Entries),
    ok;
mock_files(_) -> ok.

%% Answer reads by RULE rather than from a fixture. Consulted before the map by
%% mock_content/1 below, and a `None` means "no such file", so absence is
%% expressible too.
mock_on_read(Fun) when is_function(Fun, 1) ->
    put(kex_mock_on_read, Fun),
    ok;
mock_on_read(_) ->
    erase(kex_mock_on_read),
    ok.

mock_dir(Path) ->
    put(kex_mock_dirs, lists:usort([pth(Path) | plist(kex_mock_dirs)])),
    ok.

mock_clear() ->
    [erase({kex_mock_file, P}) || P <- plist(kex_mock_files)],
    [erase({kex_mock_pos, P}) || P <- plist(kex_mock_files)],
    erase(kex_mock_files),
    erase(kex_mock_dirs),
    erase(kex_mock_on_read),
    ok.

plist(K) -> case get(K) of undefined -> []; L -> L end.
%% Every mocked read funnels through here, so the `onRead` rule only needs
%% applying once.
mock_content(P) ->
    case get(kex_mock_on_read) of
        undefined -> get({kex_mock_file, pth(P)});
        Fun ->
            case Fun(pth(P)) of
                {'Just', Content} -> kex_io:to_string_bin(Content);
                'None' -> undefined;
                undefined -> undefined;
                Other -> kex_io:to_string_bin(Other)
            end
    end.
mocked_dir(P) -> lists:member(pth(P), plist(kex_mock_dirs)).

%% Normalize any Kex String shape (binary or [Char]) to a binary path.
pth(P) -> kex_io:to_string_bin(P).

%% Why a filesystem operation failed, as an FS.FileErrorReason: the POSIX
%% error the file module reports, named as the walker names errno
%% (fileErrorReason in file.cxx), so both backends answer the same value.
reason(enoent) -> 'FS.NotFound';
reason(eacces) -> 'FS.PermissionDenied';
reason(eperm) -> 'FS.PermissionDenied';
reason(eisdir) -> 'FS.IsDirectory';
reason(eexist) -> 'FS.Exists';
reason(enotempty) -> 'FS.NotEmpty';
reason(Reason) when is_atom(Reason) -> {'FS.Other', atom_to_binary(Reason)};
reason(_) -> {'FS.Other', <<"eio">>}.

%% Ok(Value) or Error(Reason) from a file-module answer.
result(ok, Value) -> {'Ok', Value};
result({ok, _}, Value) -> {'Ok', Value};
result({error, Reason}, _) -> {'Error', reason(Reason)}.

unit_result(Answer) -> result(Answer, 'Kex.Unit').

%% ── File ────────────────────────────────────────────────────────────────
exists(Path) ->
    case mock_content(Path) of
        undefined -> filelib:is_regular(pth(Path));
        _ -> true
    end.

'file?'(Path) -> exists(Path).
'directory?'(Path) ->
    mocked_dir(Path) orelse filelib:is_dir(pth(Path)).

%% File.lines(path) → Just([String]) | None
lines(Path) ->
    case mock_content(Path) of
        undefined ->
            case file:read_file(pth(Path)) of
                {ok, Bin} -> {'Just', split_lines(Bin)};
                _ -> 'None'
            end;
        C -> {'Just', split_lines(C)}
    end.

split_lines(Bin) ->
    Lines = string:split(Bin, <<"\n">>, all),
    % Drop trailing empty line from final newline
    case lists:reverse(Lines) of
        [<<>>|Rest] -> lists:reverse(Rest);
        _           -> Lines
    end.

%% File.read(path) → Result<String, FileError>
read(Path) ->
    case mock_content(Path) of
        undefined ->
            case file:read_file(pth(Path)) of
                {ok, Bin} -> file_text_result(Path, Bin);
                {error, Reason} -> {'Error', {'FS.ReadFailed', pth(Path), reason(Reason)}}
            end;
        C -> file_text_result(Path, C)
    end.

file_text_result(Path, Bin) ->
    case unicode:characters_to_binary(Bin, utf8, utf8) of
        Valid when is_binary(Valid) -> {'Ok', Valid};
        {_, _, Rest} -> {'Error', {'FS.InvalidUtf8', pth(Path), byte_size(Bin) - byte_size(Rest)}}
    end.

read_bytes(Path) ->
    case mock_content(Path) of
        undefined -> case file:read_file(pth(Path)) of
            {ok, Bin} -> {'Ok', {'Binary', Bin}};
            {error, Reason} -> {'Error', {'FS.ReadFailed', pth(Path), reason(Reason)}}
        end;
        Bin -> {'Ok', {'Binary', Bin}}
    end.

write_bytes(Path, {'Binary', Bin}) ->
    write_bytes(Path, Bin);
%% A raw BEAM binary straight from an Erlang call (`term_to_binary`, a NIF)
%% arrives untagged — it shares String's representation — so accept it as
%% the bytes it is instead of crashing with function_clause (#327).
write_bytes(Path, Bin) when is_binary(Bin) ->
    write_result(Path, Bin).

%% File.write(path, content) → Ok(Unit) | Error(WriteFailed(path, reason))
write(Path, Content) ->
    write_result(Path, kex_io:to_string_bin(Content)).

write_result(Path, Bin) ->
    case mock_content(Path) of
        undefined ->
            case file:write_file(pth(Path), Bin) of
                ok -> {'Ok', 'Kex.Unit'};
                {error, Reason} -> {'Error', {'FS.WriteFailed', pth(Path), reason(Reason)}}
            end;
        _ ->
            put({kex_mock_file, pth(Path)}, Bin),
            {'Ok', 'Kex.Unit'}
    end.

%% File.append(path, content) → Ok(Unit) | Error(reason)
append(Path, Content) ->
    case mock_content(Path) of
        undefined ->
            unit_result(file:write_file(pth(Path), kex_io:to_string_bin(Content), [append]));
        C ->
            put({kex_mock_file, pth(Path)},
                <<C/binary, (kex_io:to_string_bin(Content))/binary>>),
            {'Ok', 'Kex.Unit'}
    end.

%% File.size(path) → Ok(Int) | Error(reason)
size(Path) ->
    case mock_content(Path) of
        undefined ->
            case file:read_file_info(pth(Path)) of
                %% #file_info.size is index 2, .type 3: a directory has no
                %% file size, as the walker reports.
                {ok, Info} when element(3, Info) =:= directory -> {'Error', 'FS.IsDirectory'};
                {ok, Info} -> {'Ok', element(2, Info)};
                Failed -> result(Failed, none)
            end;
        C -> {'Ok', byte_size(C)}
    end.

%% File.delete(path) → Ok(Unit) | Error(reason). Only a file: unlink(2) on a
%% directory is EPERM or EISDIR depending on the system, so a directory is
%% refused up front as IsDirectory, the same answer the walker gives.
delete(Path) ->
    case mock_content(Path) of
        undefined ->
            case file:read_link_info(pth(Path), [raw]) of
                {ok, Info} when element(3, Info) =:= directory -> {'Error', 'FS.IsDirectory'};
                _ -> unit_result(file:delete(pth(Path)))
            end;
        _ ->
            erase({kex_mock_file, pth(Path)}),
            put(kex_mock_files, lists:delete(pth(Path), plist(kex_mock_files))),
            {'Ok', 'Kex.Unit'}
    end.

%% File.copy / File.rename → Ok(Unit) | Error(reason)
copy(From, To) ->
    case mock_content(From) of
        undefined -> unit_result(file:copy(pth(From), pth(To)));
        Content -> mock_file(To, Content), {'Ok', 'Kex.Unit'}
    end.

rename(From, To) ->
    case mock_content(From) of
        undefined -> unit_result(file:rename(pth(From), pth(To)));
        Content ->
            mock_file(To, Content),
            delete(From)
    end.

%% File.changeMode(path, mode) → Ok(Unit) | Error(reason): chmod with a
%% numeric mode. A mode outside 0..0o7777 is EINVAL.
changeMode(Path, Mode) when is_integer(Mode), Mode >= 0, Mode =< 8#7777 ->
    case mock_content(Path) of
        undefined -> unit_result(file:change_mode(pth(Path), Mode));
        _ -> {'Ok', 'Kex.Unit'}
    end;
changeMode(_, _) -> {'Error', reason(einval)}.

%% File.feed(path) → Ok(Feed<String>) | Error(reason).
%%
%% A real one-shot feed over an open device, read a line at a time — not the
%% eager list lines/1 answers, which is what this used to be. A mocked file is
%% already resident, so it feeds its lines instead; either way what comes back
%% consumes, so a test sees the semantics the real thing has.
feed(Path) ->
    case mock_content(Path) of
        undefined ->
            case file:open(pth(Path), [read, binary]) of
                {ok, Dev} -> {'Ok', kex_intrinsic_feed:of_device(Dev)};
                Failed -> result(Failed, none)
            end;
        C -> {'Ok', kex_intrinsic_feed:elements(split_lines(C))}
    end.

%% FS.File.open(path, mode) -> Result<FileHandle<R,W>, FileError>
open(Path, Mode) ->
    case mock_content(Path) of
        undefined ->
            %% `ReadWrite` opens an existing file, as `r+` does: file:open's
            %% [read, write] would create a missing one.
            Missing = Mode =:= 'FS.ReadWrite' andalso not filelib:is_regular(pth(Path)),
            case Missing orelse file:open(pth(Path), mode_flags(Mode)) of
                true -> {'Error', {'FS.OpenFailed', pth(Path), missing_reason(Path)}};
                {ok, Dev} -> {'Ok', {'FileHandle', Dev, pth(Path)}};
                {error, Reason} -> {'Error', {'FS.OpenFailed', pth(Path), reason(Reason)}}
            end;
        _ ->
            prepare_mock_open(Path, Mode),
            {'Ok', {'FileHandle', mock, pth(Path)}}
    end.

prepare_mock_open(Path, 'FS.Write') ->
    P = pth(Path),
    put({kex_mock_file, P}, <<>>),
    put({kex_mock_pos, P}, 0);
prepare_mock_open(Path, 'FS.Append') ->
    P = pth(Path),
    put({kex_mock_pos, P}, byte_size(mock_content(P)));
prepare_mock_open(Path, _) ->
    put({kex_mock_pos, pth(Path)}, 0).

%% Why a path that is not a regular file cannot be opened ReadWrite.
missing_reason(Path) ->
    case file:read_file_info(pth(Path)) of
        {ok, Info} when element(3, Info) =:= directory -> 'FS.IsDirectory';
        {ok, _} -> {'FS.Other', <<"einval">>};
        Failed -> element(2, result(Failed, none))
    end.

mode_flags('FS.Read')      -> [read, binary];
mode_flags('FS.Write')     -> [write, binary];
mode_flags('FS.Append')    -> [append, binary];
mode_flags('FS.ReadWrite') -> [read, write, binary];
mode_flags(_)           -> [read, binary].

%% ── FileHandle functions (receiver-first UFCS) ──────────────────────────
%% Text I/O — mirrors IO.readLine / IO.readChar / IO.printLine / IO.print.

%% The three standard streams are FileHandle VALUES whose device is the
%% atom `stdout` / `stderr` / `stdin` rather than an open file (kexhq/kex#139).
%% Each such clause forwards to the matching kex_io function, so a handle
%% write IS `IO.print` — same device, same Mock.IO capture (whose buffer is
%% the group leader, issue #141), and no second code path to keep in step.
%% These clauses come first: `stdout =/= mock` would otherwise match the
%% file clauses below and hand an atom to file:write/2.

%% A line's ending off a line read in binary mode: "\n" or "\r\n", as
%% String.lines and the walker read it (file:read_line already turns CRLF
%% into LF, but a device opened without it would not).
strip_newline(Line) ->
    Bin = iolist_to_binary(Line),
    case Bin of
        <<Body:(byte_size(Bin) - 2)/binary, "\r\n">> -> Body;
        <<Body:(byte_size(Bin) - 1)/binary, "\n">> -> Body;
        _ -> Bin
    end.

%% readLine → Result<String?, ReadError> (newline stripped, Ok(None) at EOF).
handle_readLine({'FileHandle', stdin, _}) -> optional_text_result(kex_io:read_line());
handle_readLine({'FileHandle', Std, _}) when Std =:= stdout; Std =:= stderr -> {'Ok', 'None'};
handle_readLine({'FileHandle', Dev, _}) when Dev =/= mock ->
    case file:read_line(Dev) of
        {ok, Line} -> optional_text_result({'Just', strip_newline(Line)});
        eof        -> {'Ok', 'None'};
        _          -> {'Error', 'ReadFailed'}
    end;
handle_readLine({'FileHandle', mock, Path}) -> optional_text_result(mock_read_line(Path));
handle_readLine(_) -> {'Error', 'ReadFailed'}.

%% readChar → Result<String?, ReadError> (one character, Ok(None) at EOF).
handle_readChar({'FileHandle', stdin, _}) -> optional_text_result(kex_io:read_char());
handle_readChar({'FileHandle', Std, _}) when Std =:= stdout; Std =:= stderr -> {'Ok', 'None'};
handle_readChar({'FileHandle', Dev, _}) when Dev =/= mock -> read_scalar(Dev);
handle_readChar({'FileHandle', mock, Path}) -> optional_text_result(mock_read_char(Path));
handle_readChar(_) -> {'Error', 'ReadFailed'}.

optional_text_result('None') -> {'Ok', 'None'};
optional_text_result({'Just', Bin}) ->
    case text_result(Bin) of {'Ok', Text} -> {'Ok', {'Just', Text}}; Error -> Error end.
text_result(Bin) ->
    case unicode:characters_to_binary(Bin, utf8, utf8) of
        Valid when is_binary(Valid) -> {'Ok', Valid};
        {_, _, Rest} -> {'Error', {'InvalidUtf8', byte_size(Bin) - byte_size(Rest)}}
    end.
read_scalar(Dev) ->
    case file:read(Dev, 1) of
        eof -> {'Ok', 'None'};
        {error, _} -> {'Error', 'ReadFailed'};
        {ok, <<Lead>>} ->
            Width = if Lead < 16#80 -> 1; Lead >= 16#c2, Lead =< 16#df -> 2;
                       Lead >= 16#e0, Lead =< 16#ef -> 3; Lead >= 16#f0, Lead =< 16#f4 -> 4;
                       true -> 1 end,
            Tail = case Width of 1 -> <<>>; _ -> case file:read(Dev, Width - 1) of {ok, B} -> B; _ -> <<>> end end,
            optional_text_result({'Just', <<Lead, Tail/binary>>})
    end.

%% printLine(content) → Void (write + newline). The Bool these three used to
%% answer was never an error channel — nothing checked it — so kexhq/kex#139
%% dropped it: the call says `ok`, and failure belongs to the device.
handle_printLine({'FileHandle', stdout, _}, Content) -> kex_io:print_line(Content);
handle_printLine({'FileHandle', stderr, _}, Content) -> kex_io:print_error(Content);
handle_printLine({'FileHandle', stdin, _}, _) -> 'Kex.Unit';
handle_printLine({'FileHandle', Dev, _}, Content) when Dev =/= mock ->
    file:write(Dev, [kex_io:to_string_bin(Content), $\n]),
    'Kex.Unit';
handle_printLine({'FileHandle', mock, Path}, Content) ->
    mock_append(Path, <<(kex_io:to_string_bin(Content))/binary, "\n">>),
    'Kex.Unit';
handle_printLine(_, _) -> 'Kex.Unit'.

%% print(content) → Void (write, no newline).
handle_print({'FileHandle', stdout, _}, Content) -> kex_io:print(Content);
handle_print({'FileHandle', stderr, _}, Content) -> kex_io:print_error_raw(Content);
handle_print({'FileHandle', stdin, _}, _) -> 'Kex.Unit';
handle_print({'FileHandle', Dev, _}, Content) when Dev =/= mock ->
    file:write(Dev, kex_io:to_string_bin(Content)),
    'Kex.Unit';
handle_print({'FileHandle', mock, Path}, Content) ->
    mock_append(Path, kex_io:to_string_bin(Content)),
    'Kex.Unit';
handle_print(_, _) -> 'Kex.Unit'.

%% Binary/raw I/O.

%% read → String? (remaining content).
%% `read` is "the rest of it", so on stdin it drains to end of input.
handle_read({'FileHandle', stdin, _}) -> text_result(drain_stdin(<<>>));
handle_read({'FileHandle', Std, _}) when Std =:= stdout; Std =:= stderr -> {'Error', 'ReadFailed'};
handle_read({'FileHandle', Dev, _}) when Dev =/= mock -> text_result(read_rest(Dev, <<>>));
handle_read({'FileHandle', mock, Path}) -> text_result(mock_read_rest(Path));
handle_read(_) -> {'Error', 'ReadFailed'}.

handle_read_bytes({'FileHandle', stdin, _}) -> {'Ok', {'Binary', drain_stdin(<<>>)}};
handle_read_bytes({'FileHandle', Std, _}) when Std =:= stdout; Std =:= stderr -> {'Error', 'ReadFailed'};
handle_read_bytes({'FileHandle', Dev, _}) when Dev =/= mock -> {'Ok', {'Binary', read_rest(Dev, <<>>)}};
handle_read_bytes({'FileHandle', mock, Path}) -> {'Ok', {'Binary', mock_read_rest(Path)}};
handle_read_bytes(_) -> {'Error', 'ReadFailed'}.

%% Reads through kex_io:read_line/0 so a Mock.IO input queue drains too.
drain_stdin(Acc) ->
    case kex_io:read_line() of
        'None' -> Acc;
        {'Just', Line} -> drain_stdin(<<Acc/binary, Line/binary, "\n">>)
    end.

read_rest(Dev, Acc) ->
    case file:read(Dev, 65536) of
        {ok, Data} -> read_rest(Dev, <<Acc/binary, Data/binary>>);
        eof        -> Acc;
        _          -> Acc
    end.

%% write(data) → Void (raw write).
%% put(Content) → Result<Void, WriteError>: the bytes, verbatim; a String is
%% its UTF-8 bytes. The write that reports failure: a closed handle, a device
%% error, or standard input.
handle_put(H, Content) when is_binary(Content) -> handle_put(H, {'Binary', Content});
handle_put({'FileHandle', stdout, _}, {'Binary', Bin}) ->
    kex_io:print_binary(Bin), {'Ok', 'Kex.Unit'};
handle_put({'FileHandle', stderr, _}, {'Binary', Bin}) ->
    kex_io:print_error_binary(Bin), {'Ok', 'Kex.Unit'};
handle_put({'FileHandle', mock, Path}, {'Binary', Bin}) ->
    mock_append(Path, Bin), {'Ok', 'Kex.Unit'};
handle_put({'FileHandle', stdin, _}, _) -> {'Error', {'WriteFailed', <<"ebadf">>}};
handle_put({'FileHandle', Dev, _}, {'Binary', Bin}) ->
    case file:write(Dev, Bin) of
        ok -> {'Ok', 'Kex.Unit'};
        %% A closed device: its io server has gone.
        {error, terminated} -> {'Error', {'WriteFailed', <<"closed">>}};
        {error, Reason} when is_atom(Reason) ->
            {'Error', {'WriteFailed', atom_to_binary(Reason)}};
        _ -> {'Error', {'WriteFailed', <<"eio">>}}
    end;
handle_put(_, _) -> {'Error', {'WriteFailed', <<"einval">>}}.

%% getChunk(Limit) → Result<Binary?, ReadError>: up to Limit bytes, None at
%% the end. Standard input answers a line at a time, newline included, so an
%% interactive read never waits for a full buffer.
handle_get_chunk({'FileHandle', stdin, _}, _) ->
    case kex_io:read_line() of
        'None' -> {'Ok', 'None'};
        {'Just', Line} -> {'Ok', {'Just', {'Binary', <<Line/binary, "\n">>}}}
    end;
handle_get_chunk({'FileHandle', Std, _}, _) when Std =:= stdout; Std =:= stderr ->
    {'Error', 'ReadFailed'};
handle_get_chunk({'FileHandle', mock, Path}, Limit) when is_integer(Limit), Limit > 0 ->
    Content = mock_content(Path),
    Pos = mock_pos(Path),
    case byte_size(Content) - Pos of
        Left when Left =< 0 -> {'Ok', 'None'};
        Left ->
            Take = min(Left, Limit),
            set_mock_pos(Path, Pos + Take),
            {'Ok', {'Just', {'Binary', binary:part(Content, Pos, Take)}}}
    end;
handle_get_chunk({'FileHandle', Dev, _}, Limit) when is_integer(Limit), Limit > 0 ->
    case file:read(Dev, Limit) of
        {ok, Data} -> {'Ok', {'Just', {'Binary', iolist_to_binary(Data)}}};
        eof -> {'Ok', 'None'};
        _ -> {'Error', 'ReadFailed'}
    end;
handle_get_chunk(_, _) -> {'Error', 'ReadFailed'}.

mock_append(Path, Content) ->
    P = pth(Path),
    Existing = case mock_content(P) of undefined -> <<>>; Bin -> Bin end,
    put({kex_mock_file, P}, <<Existing/binary, Content/binary>>),
    true.

%% Lifecycle.

%% atEnd? → Bool.
%% No cheap end-of-input test on a standard stream that does not consume a
%% character; report "not at end" and let the read answer None.
'handle_atEnd?'({'FileHandle', Std, _}) when Std =:= stdout; Std =:= stderr; Std =:= stdin -> false;
'handle_atEnd?'({'FileHandle', Dev, _}) when Dev =/= mock ->
    %% A closed handle has nothing left to read: true, as the walker answers,
    %% rather than a badmatch on {error, terminated}.
    case file:position(Dev, cur) of
        {ok, Pos} ->
            {ok, End} = file:position(Dev, eof),
            {ok, _} = file:position(Dev, {bof, Pos}),
            Pos >= End;
        {error, _} -> true
    end;
'handle_atEnd?'({'FileHandle', mock, Path}) ->
    mock_pos(Path) >= byte_size(mock_content(Path));
'handle_atEnd?'(_) -> true.

%% close → Unit.
%% Closing a standard stream is a no-op, not a `file:close(stdout)`.
handle_close({'FileHandle', Std, _}) when Std =:= stdout; Std =:= stderr; Std =:= stdin -> ok;
handle_close({'FileHandle', Dev, _}) when Dev =/= mock ->
    file:close(Dev),
    ok;
handle_close({'FileHandle', mock, _}) -> ok;
handle_close(_) -> ok.

%% seek(offset) → Result<Void, ReadError>.
%% Read and write share one cursor on a real file, so both move together.
handle_seek({'FileHandle', Std, _}, _) when Std =:= stdout; Std =:= stderr; Std =:= stdin ->
    {'Error', 'ReadFailed'};
handle_seek({'FileHandle', Dev, _}, Offset) when Dev =/= mock, is_integer(Offset), Offset >= 0 ->
    case file:position(Dev, {bof, Offset}) of
        {ok, _} -> {'Ok', 'Kex.Unit'};
        {error, _} -> {'Error', 'ReadFailed'}
    end;
handle_seek({'FileHandle', mock, Path}, Offset) when is_integer(Offset), Offset >= 0 ->
    set_mock_pos(Path, Offset),
    {'Ok', 'Kex.Unit'};
handle_seek(_, _) -> {'Error', 'ReadFailed'}.

%% reset → Result<Void, ReadError>. The same as seek(0).
handle_reset(Handle) -> handle_seek(Handle, 0).

mock_pos(Path) ->
    case get({kex_mock_pos, pth(Path)}) of undefined -> 0; Pos -> Pos end.

set_mock_pos(Path, Pos) -> put({kex_mock_pos, pth(Path)}, Pos).

mock_read_line(Path) ->
    Content = mock_content(Path),
    Pos = mock_pos(Path),
    Size = byte_size(Content),
    case Pos >= Size of
        true -> 'None';
        false ->
            Rest = binary:part(Content, Pos, Size - Pos),
            case binary:match(Rest, <<"\n">>) of
                {At, 1} ->
                    set_mock_pos(Path, Pos + At + 1),
                    {'Just', binary:part(Rest, 0, At)};
                nomatch ->
                    set_mock_pos(Path, Size),
                    {'Just', Rest}
            end
    end.

mock_read_char(Path) ->
    Content = mock_content(Path),
    Pos = mock_pos(Path),
    case Pos >= byte_size(Content) of
        true -> 'None';
        false ->
            Lead = binary:at(Content, Pos),
            Width = if Lead < 16#80 -> 1; Lead >= 16#c2, Lead =< 16#df -> 2;
                       Lead >= 16#e0, Lead =< 16#ef -> 3; Lead >= 16#f0, Lead =< 16#f4 -> 4;
                       true -> 1 end,
            Count = min(Width, byte_size(Content) - Pos),
            set_mock_pos(Path, Pos + Count),
            {'Just', binary:part(Content, Pos, Count)}
    end.

mock_read_rest(Path) ->
    Content = mock_content(Path),
    Pos = mock_pos(Path),
    Size = byte_size(Content),
    set_mock_pos(Path, Size),
    binary:part(Content, Pos, Size - Pos).

%% ── Path utilities ──────────────────────────────────────────────────────
basename(P)  -> to_bin(filename:basename(pth(P))).
dirname(P)   -> to_bin(filename:dirname(pth(P))).
extension(P) -> to_bin(filename:extension(pth(P))).
join(A, B)   -> to_bin(filename:join(pth(A), pth(B))).
absolute(P)  -> {'Ok', to_bin(filename:absname(pth(P)))}.

%% FS.File.canonical(path) → Ok(canonical) | Error(ReadFailed(path, reason)):
%% the absolute path with every `.`, `..` and symlink resolved, like
%% realpath(3). Fails when any component does not exist or a link chain loops
%% (#334).
canonical(P) ->
    Path = pth(P),
    case real_walk(filename:split(filename:absname(Path)), [], 0) of
        {ok, Parts} -> {'Ok', to_bin(filename:join(Parts))};
        {error, Reason} -> {'Error', {'FS.ReadFailed', Path, reason(Reason)}}
    end.

%% Done holds the resolved components so far, innermost first.
real_walk(_, _, Hops) when Hops > 40 -> {error, eloop};
real_walk([], Done, _) -> {ok, lists:reverse(Done)};
real_walk([<<".">> | Rest], Done, Hops) -> real_walk(Rest, Done, Hops);
real_walk([<<"..">> | Rest], [Root], Hops) -> real_walk(Rest, [Root], Hops);
real_walk([<<"..">> | Rest], [_ | Done], Hops) -> real_walk(Rest, Done, Hops);
real_walk([Part | Rest], Done, Hops) ->
    Candidate = filename:join(lists:reverse([Part | Done])),
    case file:read_link_info(Candidate) of
        {ok, Info} when element(3, Info) =:= symlink ->
            {ok, Target} = file:read_link_all(Candidate),
            Parent = filename:join(lists:reverse(Done)),
            Resolved = filename:split(to_bin(filename:absname(Target, Parent))),
            real_walk(Resolved ++ Rest, [], Hops + 1);
        %% A component past a regular file is ENOTDIR, as realpath says.
        {ok, Info} when element(3, Info) =/= directory, Rest =/= [] -> {error, enotdir};
        {ok, _} -> real_walk(Rest, [Part | Done], Hops);
        Failed -> Failed
    end.

%% FS.File.symlink?(path): true for a symlink, dangling or not (lstat).
'symlink?'(P) ->
    case file:read_link_info(pth(P)) of
        {ok, Info} -> element(3, Info) =:= symlink;
        _ -> false
    end.

%% info(Path) -> Ok({Kind, Size, ModifiedEpochSeconds}) | Error(reason), from one
%% lstat: a symlink is reported as itself, not as what it points at. `raw`
%% skips the file server, which matters to a caller stat-ing every entry of a
%% tree (kexhq/kex#401). A mocked file is a regular file, modified at the
%% epoch.
info(Path) ->
    case mock_content(Path) of
        undefined ->
            case file:read_link_info(pth(Path), [{time, posix}, raw]) of
                {ok, Info} ->
                    %% #file_info: size is index 2, type 3, mtime 6.
                    {'Ok', {info_kind(element(3, Info)), element(2, Info), element(6, Info)}};
                Failed -> result(Failed, none)
            end;
        C -> {'Ok', {file, byte_size(C), 0}}
    end.

info_kind(regular) -> file;
info_kind(directory) -> directory;
info_kind(symlink) -> symlink;
info_kind(_) -> other.

to_bin(X) when is_binary(X) -> X;
to_bin(X) -> unicode:characters_to_binary(X).

%% ── Directory ───────────────────────────────────────────────────────────
dir_current() ->
    case file:get_cwd() of
        {ok, Cwd} -> to_bin(Cwd);
        _         -> <<>>
    end.

dir_home() ->
    case os:getenv("HOME") of
        false -> 'None';
        Home  -> {'Just', to_bin(Home)}
    end.

%% Total, so no 'None' branch: the environment's temporary directory when it
%% names one, and /tmp when it does not. The interpreter side
%% (Directory::temporary in file.cxx) reads the same variables in the same
%% order, because the two backends have to agree on the answer.
dir_temporary() ->
    to_bin(strip_sep(first_env(["TMPDIR", "TEMP", "TMP"]))).

first_env([]) -> "/tmp";
first_env([Var | Rest]) ->
    case os:getenv(Var) of
        false -> first_env(Rest);
        ""    -> first_env(Rest);
        Value -> Value
    end.

%% Trailing separators are common in TMPDIR (macOS sets one) and would double
%% up under FS.Path.join. "/" itself keeps its slash.
strip_sep([C]) when C =:= $/; C =:= $\\ -> [C];
strip_sep(Path) ->
    case lists:last(Path) of
        C when C =:= $/; C =:= $\\ -> strip_sep(lists:droplast(Path));
        _ -> Path
    end.

'dir_exists?'(P) -> mocked_dir(P) orelse filelib:is_dir(pth(P)).
'dir_file?'(P)   -> exists(P).

%% Creates missing parents, and succeeds for a directory that is already
%% there — the same contract as the tree walker's create_directories. A plain
%% make_dir/1 instead failed on an existing path, so on BEAM the second
%% `tey install` into a populated cache reported a cache it could not create.
dir_create(P) ->
    Path = pth(P),
    case mocked_dir(Path) of
        true -> {'Ok', 'Kex.Unit'};
        false -> unit_result(filelib:ensure_path(Path))
    end.

%% One directory only its owner may use, and `Exists` when anything is at the
%% path, a symbolic link included (kexhq/kex#1245). make_dir takes no mode, so
%% the mode is set just after: until then the new directory, still empty, has
%% the umask's mode. The walker makes it 0700 at once (mkdir(2)).
dir_create_private(P) ->
    Path = pth(P),
    case file:make_dir(Path) of
        ok -> unit_result(file:change_mode(Path, 8#700));
        Error -> unit_result(Error)
    end.

%% An empty directory only. OTP reports a directory with entries as EEXIST,
%% which rmdir(2) may also use for it, so that is NotEmpty here.
dir_delete(P) ->
    Path = pth(P),
    case mocked_dir(Path) of
        true ->
            put(kex_mock_dirs, lists:delete(Path, plist(kex_mock_dirs))),
            {'Ok', 'Kex.Unit'};
        false ->
            case file:del_dir(Path) of
                {error, eexist} -> {'Error', 'FS.NotEmpty'};
                Answer -> unit_result(Answer)
            end
    end.

%% Only a directory tree: file:del_dir_r would delete a plain file too, so a
%% file or a symlink answers ENOTDIR without touching it.
dir_delete_all(P) ->
    Path = pth(P),
    case file:read_link_info(Path, [raw]) of
        {ok, Info} when element(3, Info) =:= directory ->  %% #file_info.type
            unit_result(file:del_dir_r(Path));
        {ok, _} -> {'Error', reason(enotdir)};
        Failed -> result(Failed, none)
    end.

%% list/files/directories → Ok([String]) | Error(reason). Mocked directories
%% list their registered direct children.
dir_list(P) ->
    case mocked_dir(P) of
        true ->
            {'Ok', mock_children(P, plist(kex_mock_files)) ++
                   mock_children(P, plist(kex_mock_dirs))};
        false -> dir_entries(pth(P), fun(_) -> true end)
    end.

dir_files(P) ->
    case mocked_dir(P) of
        true -> {'Ok', mock_children(P, plist(kex_mock_files))};
        false -> dir_entries(pth(P), fun filelib:is_regular/1)
    end.

dir_directories(P) ->
    case mocked_dir(P) of
        true -> {'Ok', mock_children(P, plist(kex_mock_dirs))};
        false -> dir_entries(pth(P), fun filelib:is_dir/1)
    end.

%% The sorted names in Dir whose full path passes Keep.
dir_entries(Dir, Keep) ->
    case file:list_dir(Dir) of
        {ok, Names} ->
            {'Ok', lists:sort([to_bin(N) || N <- Names, Keep(filename:join(Dir, N))])};
        Failed -> result(Failed, none)
    end.

%% Direct children of a mocked dir among the registered paths, as basenames.
mock_children(Dir, Paths) ->
    D = pth(Dir),
    Prefix = <<D/binary, "/">>,
    Sz = byte_size(Prefix),
    lists:sort([basename(Pth) || Pth <- Paths,
        Pth =/= D,
        byte_size(Pth) > Sz,
        binary:part(Pth, 0, Sz) =:= Prefix,
        binary:match(Pth, <<"/">>, [{scope, {Sz, byte_size(Pth) - Sz}}]) =:= nomatch]).
