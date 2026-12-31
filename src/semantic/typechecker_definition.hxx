#pragma once

#include "typechecker.hxx"
#include <deque>

namespace kex::semantic {

// One function definition while it is checked: what each step of checkFunctionDef found out for the
// steps after it.
struct TypeChecker::DefinitionCheck {
    explicit DefinitionCheck(const ast::FunctionDef& def) : def(def) {}
    // `declared` and `requirement` point into the fields beside them.
    DefinitionCheck(const DefinitionCheck&) = delete;
    auto operator=(const DefinitionCheck&) -> DefinitionCheck& = delete;

    const ast::FunctionDef& def;
    std::string declarationKey;
    bool receiverIsFirstParam = false;
    decltype(m_scopedDeclaredSignatures)::iterator scopedDeclared;
    // The signature written apart from the definition, which it must meet.
    const Signature* declared = nullptr;
    std::optional<Signature> valueContract;
    std::optional<Signature> makeDeclared;
    bool hasDeclaredContracts = false;
    TypePtr inlineReturnType;
    // What a trait the `make` implements requires of this function.
    const Signature* requirement = nullptr;
    std::deque<Signature> ownedRequirements;
    // A clause written with its receiver as a pattern (`let kind(@Kilo(unit))`) answers a
    // requirement with the parameters after it.
    std::size_t requirementOffset = 0;
    TypePtr requiredResult;
    TypePtr returnType;
    std::vector<TypePtr> siblingParamContracts;
    std::vector<const Signature*> clauseContracts;
    std::vector<std::vector<TypePtr>> written;
    // Of the clauses checked so far, in order.
    std::vector<Signature> signatures;
};

// One clause of it.
struct TypeChecker::ClauseCheck {
    ClauseCheck(const ast::FunctionClause& clause, std::size_t index)
        : clause(clause), index(index) {}
    // The checker holds pointers to its lists while the body is checked.
    ClauseCheck(const ClauseCheck&) = delete;
    auto operator=(const ClauseCheck&) -> ClauseCheck& = delete;

    const ast::FunctionClause& clause;
    const std::size_t index;
    const Signature* contract = nullptr;
    int typeVarMark = 0;
    bool servingHandler = false;
    bool previousCastSlot = false;
    std::string previousSlot;
    bool previousSlotReplies = false;
    std::unordered_map<std::string, TypePtr> genericVars;
    std::vector<TypePtr> paramTypes;
    // The `.try`s of this clause's own body (not a block's, not a `trying`'s), for the check
    // against its declared result.
    std::vector<std::pair<SourceLocation, TypePtr>> clauseTries;
    std::vector<std::pair<const ast::Expr*, TypePtr>> clauseReturns;
    TypePtr effectiveReturnType;
    TypePtr bodyType;
    decltype(m_rigidVars) clauseRigid;
    // Exits a removed form was reported at: the generic mismatch would only repeat it.
    std::unordered_set<const ast::Expr*> explainedExits;
};

} // namespace kex::semantic
