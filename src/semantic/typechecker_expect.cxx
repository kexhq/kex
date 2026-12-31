#include "typechecker.hxx"
#include <utility>

namespace kex::semantic {

// The order matters. What is not known yet is not judged. A literal takes the
// type of its place before the types are compared, since `1` is an Integer that
// is a Float where a Float goes. What the value leaves open is filled last, by
// a type it was found to fit.
auto TypeChecker::expect(
    const ast::Expr* value,
    const TypePtr& type,
    const TypePtr& expected,
    SourceLocation loc,
    const MismatchReport& mismatch,
    int firstOwnVar) -> bool {
    if (!type || !expected || deferIfPending(type, expected, loc)) {
        return true;
    }
    const auto actual = resolve(type);
    if (value) {
        settleLiterals(*value, expected);
    }
    // `This` leaks out of a trait's default functions as a type name, with
    // nothing to substitute it by.
    if (isThisPlaceholder(actual)) {
        return true;
    }
    // `x * x` for an unknown `x` is some number, and still becomes whichever one
    // is wanted. A `Number` or a bounded letter as written is not: it is any of them.
    const auto* bound = std::get_if<ConstrainedType>(&actual->kind);
    const bool becomesExpected = bound && bound->varName != bound->traitName &&
                                 !m_letterPlaceholders.contains(actual.get()) &&
                                 satisfiesTrait(resolve(expected), bound->traitName);
    const bool judged = isRigidLetter(actual) || (!isNotKnownYet(actual) && !becomesExpected);
    // A distinct type held as a trait it implements itself: a later call goes by
    // the value, which is its backing (§14 item 4).
    const bool clash = judged && !distinctTraitClash(actual, expected).empty();
    if (clash || (judged && !argMatchesParam(actual, expected) &&
                  !(value && literalCoercesTo(*value, expected)))) {
        if (mismatch && !clash) {
            mismatch(actual);
        } else {
            typeMismatch(clash && value ? value->location : loc, expected, actual);
        }
        return false;
    }
    // `let xs: [Integer] = []` makes the empty list's element an Integer.
    const auto open = typeVariableId(actual);
    if (open && *open < firstOwnVar) {
        // The result of a function not checked yet, which all its callers share:
        // what this call gives is known here, what the function gives is not.
        if (value && isFullyConcrete(resolve(expected))) {
            m_typeMap[value] = resolve(expected);
        }
    } else if (open || firstOwnVar == 0) {
        unify(actual, expected, /*bindRight=*/false);
    } else {
        fillBranchHoles(actual, expected, firstOwnVar);
    }
    // `let alpha: Binary = BEAM.wxImage.getAlpha(image)`.
    adoptForeignResult(value, expected);
    return true;
}

auto TypeChecker::deferIfPending(const TypePtr& actual, const TypePtr& expected, SourceLocation loc)
    -> bool {
    const auto pending = typeVariableId(resolve(actual));
    if (!pending || !m_pendingResultVars.count(*pending)) {
        return false;
    }
    m_pendingChecks[*pending].push_back([this, expected, loc](const TypePtr& answered) {
        // The letters of the function that answers are its caller's to choose.
        const auto outsideRigid = std::exchange(m_rigidVars, {});
        expect(nullptr, answered, resolve(expected), loc);
        m_rigidVars = outsideRigid;
    });
    return true;
}

} // namespace kex::semantic
