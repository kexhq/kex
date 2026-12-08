#pragma once

#include <string>
#include <vector>

namespace kex::module {

// The parts of a module split over a directory: net/socket.kex is `module
// Net.Socket`, and each net/socket/*.kex whose header line is `module
// Net.Socket` too holds one part of it (a capability, the mocks). `path` is
// the module's own file; the parts come sorted by path.
auto moduleParts(const std::string& moduleName, const std::string& path)
    -> std::vector<std::string>;

// The modules the parts of `path`'s module declare first (`Net.Socket.TCP`
// for net/socket/tcp.kex), by which a build that resolves modules by name
// reaches each part's file.
auto partModuleNames(const std::string& moduleName, const std::string& path)
    -> std::vector<std::string>;

// The module whose part `path` is, when `moduleName` was found in a part
// rather than a file of its own: `Time` for `Time.Clock` in time/clock.kex,
// which is headed `module Time`. Empty otherwise.
auto partOwner(const std::string& moduleName, const std::string& path) -> std::string;

} // namespace kex::module
