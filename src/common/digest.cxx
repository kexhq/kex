#include "digest.hxx"

#include <algorithm>
#include <bit>

#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#elif !defined(__EMSCRIPTEN__)
#include <openssl/sha.h>
#endif

namespace kex {

namespace {

// FIPS 180-4, 4.2.2.
constexpr std::array<uint32_t, 64> roundConstants = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

using HashState = std::array<uint32_t, 8>;

// One 64-byte block into `state` (FIPS 180-4, 6.2.2).
auto compress(HashState& state, const uint8_t* block) -> void {
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16; ++i) {
        w[i] = uint32_t{block[i * 4]} << 24 | uint32_t{block[i * 4 + 1]} << 16 |
               uint32_t{block[i * 4 + 2]} << 8 | uint32_t{block[i * 4 + 3]};
    }
    for (size_t i = 16; i < 64; ++i) {
        const auto s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const auto s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    auto [a, b, c, d, e, f, g, h] = state;
    for (size_t i = 0; i < 64; ++i) {
        const auto s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const auto choice = (e & f) ^ (~e & g);
        const auto t1 = h + s1 + choice + roundConstants[i] + w[i];
        const auto s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const auto majority = (a & b) ^ (a & c) ^ (b & c);
        const auto t2 = s0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    const HashState mixed = {a, b, c, d, e, f, g, h};
    for (size_t i = 0; i < state.size(); ++i) {
        state[i] += mixed[i];
    }
}

} // namespace

auto portableSha256(std::span<const uint8_t> bytes) -> Sha256 {
    HashState state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

    const auto wholeBlocks = bytes.size() / 64 * 64;
    for (size_t at = 0; at < wholeBlocks; at += 64) {
        compress(state, bytes.data() + at);
    }

    // What is left, a 1 bit, zeroes, and the length in bits as 64 big-endian
    // bits: one block, or two when the length no longer fits in the first.
    std::array<uint8_t, 128> tail{};
    const auto rest = bytes.subspan(wholeBlocks);
    std::copy(rest.begin(), rest.end(), tail.begin());
    tail[rest.size()] = 0x80;
    const size_t tailSize = rest.size() < 56 ? 64 : 128;
    const auto bitLength = uint64_t{bytes.size()} * 8;
    for (size_t i = 0; i < 8; ++i) {
        tail[tailSize - 1 - i] = static_cast<uint8_t>(bitLength >> (8 * i));
    }
    for (size_t at = 0; at < tailSize; at += 64) {
        compress(state, tail.data() + at);
    }

    Sha256 out{};
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<uint8_t>(state[i / 4] >> (24 - 8 * (i % 4)));
    }
    return out;
}

auto sha256(std::span<const uint8_t> bytes) -> Sha256 {
#ifdef __APPLE__
    Sha256 out{};
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), out.data());
    return out;
#elif defined(__EMSCRIPTEN__)
    // Not the host's: Node hashes synchronously, but a browser only offers
    // SubtleCrypto, which is asynchronous. Using our own under Node too means
    // the tests there run what a browser runs.
    return portableSha256(bytes);
#else
    Sha256 out{};
    SHA256(bytes.data(), bytes.size(), out.data());
    return out;
#endif
}

auto sha256(std::string_view text) -> Sha256 {
    return sha256(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

auto hexEncode(std::span<const uint8_t> bytes) -> std::string {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        out += digits[byte >> 4];
        out += digits[byte & 0xf];
    }
    return out;
}

auto sha256Hex(std::string_view text) -> std::string {
    return hexEncode(sha256(text));
}

auto sha256Hex(std::span<const uint8_t> bytes) -> std::string {
    return hexEncode(sha256(bytes));
}

} // namespace kex
