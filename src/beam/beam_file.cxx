#include "beam_file.hxx"
#include <algorithm>
#include <cstring>
#include <fstream>

namespace kex::beam {

namespace {

auto readU32(const uint8_t* p) -> uint32_t {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

void writeU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t(v >> 24));
    out.push_back(uint8_t(v >> 16));
    out.push_back(uint8_t(v >> 8));
    out.push_back(uint8_t(v));
}

auto alignUp(size_t n) -> size_t {
    return (n + 3) & ~size_t(3);
}

} // namespace

auto BeamFile::findChunk(const std::string& id) const -> const Chunk* {
    for (const auto& c : chunks) {
        if (c.id == id) {
            return &c;
        }
    }
    return nullptr;
}

auto BeamFile::findChunk(const std::string& id) -> Chunk* {
    for (auto& c : chunks) {
        if (c.id == id) {
            return &c;
        }
    }
    return nullptr;
}

void BeamFile::setChunk(const std::string& id, std::vector<uint8_t> data) {
    if (auto* c = findChunk(id)) {
        c->data = std::move(data);
    } else {
        chunks.push_back({id, std::move(data)});
    }
}

void BeamFile::removeChunk(const std::string& id) {
    chunks.erase(
        std::remove_if(chunks.begin(), chunks.end(), [&](const Chunk& c) { return c.id == id; }),
        chunks.end());
}

auto readBeamFile(const std::vector<uint8_t>& bytes) -> BeamFile {
    if (bytes.size() < 12) {
        throw BeamError("file too small to be a BEAM file");
    }
    if (std::memcmp(bytes.data(), "FOR1", 4) != 0) {
        throw BeamError("not an IFF file (missing FOR1 header)");
    }
    uint32_t formSize = readU32(bytes.data() + 4);
    if (formSize + 8 > bytes.size()) {
        throw BeamError("IFF form size exceeds file size");
    }
    if (std::memcmp(bytes.data() + 8, "BEAM", 4) != 0) {
        throw BeamError("not a BEAM file (missing BEAM form type)");
    }

    BeamFile bf;
    size_t pos = 12;
    size_t end = 8 + formSize;
    while (pos + 8 <= end) {
        std::string id(reinterpret_cast<const char*>(bytes.data() + pos), 4);
        uint32_t chunkSize = readU32(bytes.data() + pos + 4);
        pos += 8;
        if (pos + chunkSize > end) {
            throw BeamError("chunk '" + id + "' extends past end of file");
        }
        std::vector<uint8_t> data(bytes.data() + pos, bytes.data() + pos + chunkSize);
        bf.chunks.push_back({std::move(id), std::move(data)});
        pos += alignUp(chunkSize);
    }
    return bf;
}

auto readBeamFile(const std::string& path) -> BeamFile {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        throw BeamError("cannot open: " + path);
    }
    // One read of the whole file: a byte-at-a-time stream iterator took 8 ms
    // for kex_prelude.beam.
    f.seekg(0, std::ios::end);
    const auto size = f.tellg();
    if (size < 0) {
        throw BeamError("cannot read: " + path);
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    f.seekg(0, std::ios::beg);
    if (!f.read(
            reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        throw BeamError("cannot read: " + path);
    }
    return readBeamFile(bytes);
}

auto writeBeamFile(const BeamFile& bf) -> std::vector<uint8_t> {
    // Compute total size of all chunks (each: 4 id + 4 size + aligned data).
    size_t bodySize = 4; // "BEAM"
    for (const auto& c : bf.chunks) {
        bodySize += 8 + alignUp(c.data.size());
    }

    std::vector<uint8_t> out;
    out.reserve(8 + bodySize);

    // FOR1 header
    out.insert(out.end(), {'F', 'O', 'R', '1'});
    writeU32(out, static_cast<uint32_t>(bodySize));
    out.insert(out.end(), {'B', 'E', 'A', 'M'});

    for (const auto& c : bf.chunks) {
        out.insert(out.end(), c.id.begin(), c.id.end());
        writeU32(out, static_cast<uint32_t>(c.data.size()));
        out.insert(out.end(), c.data.begin(), c.data.end());
        size_t padding = alignUp(c.data.size()) - c.data.size();
        for (size_t i = 0; i < padding; i++) {
            out.push_back(0);
        }
    }
    return out;
}

void writeBeamFile(const BeamFile& bf, const std::string& path) {
    auto bytes = writeBeamFile(bf);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        throw BeamError("cannot write: " + path);
    }
    f.write(
        reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

} // namespace kex::beam

namespace kex::beam {

namespace {

// A length in the compact encoding OTP 28+ writes atom lengths in (the atom
// table's count is then negative): a small value in one byte, a larger one
// in two or more.
auto readCompactLength(const std::vector<uint8_t>& data, size_t& pos) -> size_t {
    if (pos >= data.size()) {
        throw BeamError("truncated atom table");
    }
    const uint8_t first = data[pos++];
    if ((first & 0x08) == 0) {
        return first >> 4;
    }
    if ((first & 0x10) == 0) {
        if (pos >= data.size()) {
            throw BeamError("truncated atom table");
        }
        return (size_t(first & 0xE0) << 3) | data[pos++];
    }
    const size_t bytes = size_t(first >> 5) + 2;
    size_t value = 0;
    for (size_t i = 0; i < bytes; ++i) {
        if (pos >= data.size()) {
            throw BeamError("truncated atom table");
        }
        value = (value << 8) | data[pos++];
    }
    return value;
}

} // namespace

auto readAtoms(const BeamFile& bf) -> std::vector<std::string> {
    const auto* chunk = bf.findChunk(ATOM_CHUNK_ID);
    if (!chunk) {
        chunk = bf.findChunk("Atom");
    }
    if (!chunk || chunk->data.size() < 4) {
        return {};
    }
    const auto& data = chunk->data;
    const auto raw = static_cast<int32_t>(readU32(data.data()));
    const bool compact = raw < 0;
    const auto count = static_cast<size_t>(compact ? -int64_t(raw) : raw);
    std::vector<std::string> atoms;
    atoms.reserve(count);
    size_t pos = 4;
    for (size_t i = 0; i < count; ++i) {
        size_t length = 0;
        if (compact) {
            length = readCompactLength(data, pos);
        } else if (pos < data.size()) {
            length = data[pos++];
        }
        if (pos + length > data.size()) {
            throw BeamError("truncated atom table");
        }
        atoms.emplace_back(reinterpret_cast<const char*>(data.data() + pos), length);
        pos += length;
    }
    return atoms;
}

auto readExports(const BeamFile& bf) -> std::vector<std::pair<std::string, int>> {
    const auto atoms = readAtoms(bf);
    const auto* chunk = bf.findChunk(EXPORT_CHUNK_ID);
    if (!chunk || chunk->data.size() < 4) {
        return {};
    }
    const auto& data = chunk->data;
    const auto count = readU32(data.data());
    std::vector<std::pair<std::string, int>> exports;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t at = 4 + size_t(i) * 12;
        if (at + 12 > data.size()) {
            throw BeamError("truncated export table");
        }
        const auto atom = readU32(data.data() + at);
        const auto arity = readU32(data.data() + at + 4);
        if (atom == 0 || atom > atoms.size()) {
            throw BeamError("export names no atom");
        }
        exports.emplace_back(atoms[atom - 1], static_cast<int>(arity));
    }
    return exports;
}

} // namespace kex::beam
