#include "backend.hxx"

#include "emitting.hxx"

namespace kex::backend {

auto backendFor(Kind kind) -> const Backend& {
    switch (kind) {
        case Kind::JavaScript: break;
        case Kind::Native: return nativeBackend();
    }
    return javaScriptBackend();
}

} // namespace kex::backend
