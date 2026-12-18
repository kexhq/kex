#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace kex {

// Read a whole file as bytes with one block read; nullopt on failure.
// Byte-by-byte `istreambuf_iterator` reads cost ~90 ms on the 904 KB
// stdlib rescan that keys the prelude interface cache (3c), so nothing on a
// warm path may use them. A directory opens as an ifstream on Linux and only
// fails at the first read: refuse it up front, as BEAM's file:read_file does.
inline auto readFileBytes(const std::filesystem::path& path)
    -> std::optional<std::vector<uint8_t>> {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return std::nullopt;
    }
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        return std::nullopt;
    }
    const auto size = input.tellg();
    if (size < 0) {
        return std::nullopt;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    input.seekg(0);
    if (!input.read(
            reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return std::nullopt;
    }
    return bytes;
}

// The same, as text; nullopt on failure.
inline auto readFileText(const std::filesystem::path& path) -> std::optional<std::string> {
    auto bytes = readFileBytes(path);
    if (!bytes) {
        return std::nullopt;
    }
    return std::string(bytes->begin(), bytes->end());
}

// One length-prefixed frame from standard input: four bytes of big-endian
// size, then that many bytes; nullopt when the input ends early. This is how a
// BEAM program hands the compiler its input (`--eval-etf`, `--source-stdin`):
// an Erlang port cannot close the child's stdin without closing the port, so
// the parent marks where its data ends instead of ending the stream. Nothing
// goes through a file another user could replace.
inline auto readStdinFrame() -> std::optional<std::string> {
    unsigned char header[4];
    if (!std::cin.read(reinterpret_cast<char*>(header), sizeof header)) {
        return std::nullopt;
    }
    const auto size = (static_cast<uint32_t>(header[0]) << 24) |
                      (static_cast<uint32_t>(header[1]) << 16) |
                      (static_cast<uint32_t>(header[2]) << 8) | static_cast<uint32_t>(header[3]);
    std::string data(size, '\0');
    if (size > 0 && !std::cin.read(data.data(), static_cast<std::streamsize>(size))) {
        return std::nullopt;
    }
    return data;
}

// Read a whole file into a string; "" and an error line on failure.
inline auto readFile(const std::string& path) -> std::string {
    if (auto text = readFileText(path)) {
        return std::move(*text);
    }
    std::cerr << "Error: could not open file: " << path << "\n";
    return "";
}

} // namespace kex
