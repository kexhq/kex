#pragma once
#include <gmpxx.h>
#include <utility>

namespace kex {

// The least and the greatest value an integer type of so many bits holds.
inline auto integerRange(int bits, bool isSigned) -> std::pair<mpz_class, mpz_class> {
    mpz_class span;
    mpz_ui_pow_ui(span.get_mpz_t(), 2, isSigned ? bits - 1 : bits);
    return {isSigned ? mpz_class(-span) : mpz_class(0), mpz_class(span - 1)};
}

} // namespace kex
