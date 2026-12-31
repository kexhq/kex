#pragma once

#include "typechecker.hxx"

namespace kex::semantic {

// One call while it is checked: what was written, and what each step of checkCallCore found out for
// the steps after it.
struct TypeChecker::CallSite {
    // A call typed by a signature that is not its target (a trait's requirement on `this`, the
    // function a record field holds) keeps the decision it had: whatever the match decides is not
    // kept, and `decision`, when set, is.
    struct Undecided {
        TypeChecker& checker;
        const ast::Expr* call = nullptr;
        const ast::DotCall* dotCall = nullptr;
        std::optional<DecidedCall> decision;
        ~Undecided() {
            if (call) {
                checker.m_decidedCalls.erase(call);
                checker.m_selectedCallSignatures.erase(call);
                if (decision) {
                    checker.m_decidedCalls[call] = *decision;
                }
            }
            if (dotCall) {
                checker.m_resolvedCalls.erase(dotCall);
            }
        }
    };

    CallSite(
        TypeChecker& checker,
        const std::string& name,
        SourceLocation loc,
        bool isDotCall,
        const ast::DotCall* dotCall,
        const ast::Expr* callExpr,
        const std::vector<const ast::Expr*>* argumentExprs,
        const std::vector<TypePtr>& argTypes)
        : name(name),
          loc(loc),
          isDotCall(isDotCall),
          dotCall(dotCall),
          callExpr(callExpr),
          argumentExprs(argumentExprs),
          argTypes(argTypes),
          undecided{checker} {}
    // `sigs` and the matches point into the lists beside them.
    CallSite(const CallSite&) = delete;
    auto operator=(const CallSite&) -> CallSite& = delete;

    const std::string& name;
    const SourceLocation loc;
    const bool isDotCall;
    const ast::DotCall* const dotCall;
    const ast::Expr* const callExpr;
    const std::vector<const ast::Expr*>* const argumentExprs;
    std::vector<TypePtr> argTypes;
    // The arguments as written, beside their types, so a literal can go straight into the number
    // type it is written for (literalCoercesTo). Empty when they do not line up with argTypes one
    // for one.
    WrittenArgs argExprs;

    // This program's free functions of the name, and those of a `make`.
    std::vector<Signature> visibleUserSignatures;
    const std::vector<Signature>* userSignatures = nullptr;
    bool hasUser = false;
    std::unordered_map<std::string, std::vector<Signature>>::const_iterator functionIt;
    bool hasLocalFunctions = false;
    bool hasReceiverRefinementConflict = false;
    std::vector<const ImportedFunction*> importedFunctions;
    // Of those, how many a bare call reaches only as functions of a type, through UFCS (`even?(x)`
    // for `x.even?`).
    std::size_t throughReceiverOnly = 0;
    std::vector<Signature> importedSigs;

    // Every candidate: the first `localSigCount` are of a `make` here, then the imported ones, then
    // this program's free functions.
    std::vector<Signature> merged;
    const std::vector<Signature>* sigs = nullptr;
    std::size_t localSigCount = 0;
    bool answeredByRequirement = false;
    // The candidates are the call's own target, not guesses among same-named functions: a mismatch
    // with them is an error, never a reason to let the call through.
    bool authoritative = false;
    Undecided undecided;

    std::vector<const Signature*> arityMatches;
    std::vector<const Signature*> fullMatches;
    // The receiver's type is unknown and more than one provider could take the call, so nothing
    // here is evidence about the receiver: not the backend target, and not the receiver's type.
    bool ambiguousReceiver = false;
};

} // namespace kex::semantic
