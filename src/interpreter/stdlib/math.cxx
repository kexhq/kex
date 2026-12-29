#include "../evaluator.hxx"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace kex::interpreter {

namespace {

// Thrown by toDouble for an Integer no Float holds; `reg` turns it into the
// error naming the function, as kex_intrinsic_math:float_of/2 does.
struct TooLargeForFloat {};

// A big Integer converts through GMP, not to 0.0.
auto toDouble(const ValuePtr& val) -> double {
    if (auto* f = std::get_if<FloatValue>(&val->data)) {
        return f->value;
    }
    if (auto i = asInteger(val)) {
        const double v = nearestDouble(*i);
        if (!std::isfinite(v)) {
            throw TooLargeForFloat{};
        }
        return v;
    }
    return 0.0;
}

// A logarithm (`log` natural, base 2 or base 10; `lnBase` is ln of its base)
// of a number. A positive Integer of any size has one, shifted into the Float
// range: ln(x) = ln(x >> s) + s * ln(2), keeping its top 53 bits (which a
// double holds exactly), as kex_intrinsic_math:log_in/4 computes it, so both
// backends answer the same digits.
auto logarithm(const ValuePtr& val, double (*log)(double), double lnBase) -> double {
    if (auto i = asInteger(val); i && sgn(*i) > 0 && !std::isfinite(nearestDouble(*i))) {
        const auto shift = static_cast<mp_bitcnt_t>(mpz_sizeinbase(i->get_mpz_t(), 2) - 53);
        mpz_class top;
        mpz_fdiv_q_2exp(top.get_mpz_t(), i->get_mpz_t(), shift);
        return (std::log(nearestDouble(top)) + static_cast<double>(shift) * std::log(2.0)) / lnBase;
    }
    return log(toDouble(val));
}

auto naturalLog(double x) -> double {
    return std::log(x);
}
auto binaryLog(double x) -> double {
    return std::log2(x);
}
auto decimalLog(double x) -> double {
    return std::log10(x);
}

// Domain errors (Math.sqrt(-1.0)) and overflow (Math.exp(1000.0)) raise
// rather than yielding NaN/Infinity — see nonFiniteFloatError. Checking the
// *result* rather than each function's domain is exactly what BEAM does, and
// it covers every function here with one rule. std::runtime_error, not
// RuntimeError, because an intrinsic has no source location to attach.
auto finite(double v, const char* what) -> ValuePtr {
    if (auto error = nonFiniteFloatError(v, what)) {
        throw ProgramError(*error);
    }
    return Value::floating(v);
}

} // namespace

// Math's trig/log/power primitives. Public PI and E constants are literals in
// math.kex and require no runtime ABI entry.
auto Evaluator::registerMathBuiltins() -> void {
    auto reg = [this](const std::string& name, NativeFunc fn) {
        defineIntrinsic(name, [name, fn = std::move(fn)](std::vector<ValuePtr> args) -> ValuePtr {
            try {
                return fn(std::move(args));
            } catch (const TooLargeForFloat&) {
                throw ProgramError(name + ": the Integer is too large for a Float");
            }
        });
    };

    reg("Float.scaleUnit", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto low = toDouble(args.at(0));
        const auto high = toDouble(args.at(1));
        const auto unit = toDouble(args.at(2));
        if (!std::isfinite(low) || !std::isfinite(high) || !(low <= high)) {
            throw ProgramError("Random.float: bounds must be finite and ascending");
        }
        // The unit is in [0, 1] and both ends are included: clamp rounding there.
        const auto value = low * (1.0 - unit) + high * unit;
        return Value::floating(std::clamp(value, low, high));
    });

    reg("Math.sqrt", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::sqrt(args.empty() ? 0.0 : toDouble(args[0])), "Math.sqrt");
    });
    reg("Math.cbrt", [](std::vector<ValuePtr> args) -> ValuePtr {
        const double x = args.empty() ? 0.0 : toDouble(args[0]);
        double root = std::cbrt(x);
        // Snap a perfect cube to its exact root. libm implementations differ
        // by an ulp here, so `Math.cbrt(27.0) == 3.0` held on macOS and failed
        // on Linux — a platform-dependent answer to an exact question. The
        // BEAM runtime does the same (kex_intrinsic_math:cbrt/1), where the
        // pow-based computation is even likelier to land just off.
        const double rounded = std::round(root);
        if (rounded * rounded * rounded == x) {
            root = rounded;
        }
        return finite(root, "Math.cbrt");
    });
    reg("Math.sin", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::sin(args.empty() ? 0.0 : toDouble(args[0])), "Math.sin");
    });
    reg("Math.cos", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::cos(args.empty() ? 0.0 : toDouble(args[0])), "Math.cos");
    });
    reg("Math.tan", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::tan(args.empty() ? 0.0 : toDouble(args[0])), "Math.tan");
    });
    reg("Math.asin", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::asin(args.empty() ? 0.0 : toDouble(args[0])), "Math.asin");
    });
    reg("Math.acos", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::acos(args.empty() ? 0.0 : toDouble(args[0])), "Math.acos");
    });
    reg("Math.atan", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::atan(args.empty() ? 0.0 : toDouble(args[0])), "Math.atan");
    });
    reg("Math.atan2", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::floating(0.0);
        }
        return finite(std::atan2(toDouble(args[0]), toDouble(args[1])), "Math.atan2");
    });
    reg("Math.sinh", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::sinh(args.empty() ? 0.0 : toDouble(args[0])), "Math.sinh");
    });
    reg("Math.cosh", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::cosh(args.empty() ? 0.0 : toDouble(args[0])), "Math.cosh");
    });
    reg("Math.tanh", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::tanh(args.empty() ? 0.0 : toDouble(args[0])), "Math.tanh");
    });
    reg("Math.exp", [](std::vector<ValuePtr> args) -> ValuePtr {
        return finite(std::exp(args.empty() ? 0.0 : toDouble(args[0])), "Math.exp");
    });
    // Math.log(x) is natural log; Math.log(x, base) is log base `base` —
    // same two-arity shape as Ruby's Math.log.
    reg("Math.log", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::floating(0.0);
        }
        auto x = logarithm(args[0], naturalLog, 1.0);
        if (args.size() < 2) {
            return finite(x, "Math.log");
        }
        return finite(x / logarithm(args[1], naturalLog, 1.0), "Math.log");
    });
    reg("Math.log2", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return finite(std::log2(0.0), "Math.log2");
        }
        return finite(logarithm(args[0], binaryLog, std::log(2.0)), "Math.log2");
    });
    reg("Math.log10", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return finite(std::log10(0.0), "Math.log10");
        }
        return finite(logarithm(args[0], decimalLog, std::log(10.0)), "Math.log10");
    });
    reg("Math.hypot", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::floating(0.0);
        }
        return finite(std::hypot(toDouble(args[0]), toDouble(args[1])), "Math.hypot");
    });
    reg("Math.pow", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::floating(0.0);
        }
        return finite(std::pow(toDouble(args[0]), toDouble(args[1])), "Math.pow");
    });

    // Math shares these implementations with Number receiver functions, but
    // publishes its own private intrinsic identities. Do not reintroduce the
    // old bare-name bridge: Kex.Intrinsic.Math dispatch is category-qualified.
    for (const char* name : {"abs", "ceil", "floor"}) {
        if (auto value = m_intrinsicEnv->get("Number." + std::string(name))) {
            defineIntrinsic("Math." + std::string(name), value);
        }
    }
}

} // namespace kex::interpreter
