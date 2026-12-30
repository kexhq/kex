#pragma once
// The checked program (HIR). Built once from a parsed program and
// the type checker's analysis of it, it answers the two questions every later
// pass asks: what each call is (`targetOf`) and what type each expression has
// (`typeOf`). Lowering, `--dump-hir` and `--verify-hir` read it; the walker
// and the language server are to follow. It indexes the AST rather than
// copying it, so building it is one pass over the checker's tables.
#include "call_targets.hxx"
#include "../ast/ast.hxx"
#include "../semantic/decided_call.hxx"
#include "../semantic/imported_interfaces.hxx"
#include "../semantic/module_info.hxx"
#include "../semantic/traits.hxx"
#include "../semantic/type_test.hxx"
#include "../semantic/value_test.hxx"
#include "../semantic/types.hxx"

#include <functional>
#include <memory>

#include <string>
#include <unordered_map>
#include <vector>

namespace kex::semantic {
class Analyzer;
struct Signature;
} // namespace kex::semantic

namespace kex::hir {

// What a call is, as semantic analysis decided it.
struct Target {
    TargetKind kind = TargetKind::Undecided;
    // An imported target's backend module ("" for this unit's own) and
    // function, and the arity it is called at.
    // A FunctionReference's arity is the form the checker chose, -1 for none.
    std::string module;
    std::string function;
    int arity = 0;
    // The decided owner: the record a field read reads, the ADT a constructor
    // builds, the type whose operator applies, a builtin's subject type, ...
    std::string owner;
    // A `serving` slot called with no reply to wait for: a cast.
    bool servingCast = false;
    // A built-in operator's operands (BinaryOp only).
    semantic::BuiltinOperands operands = semantic::BuiltinOperands::Checked;
    // An Operator that negates the implementation it names (`!=` as `==`).
    bool negated = false;
    // An MakeFunction written with no receiver inside its type's `make` block:
    // `this` is the receiver.
    bool onThis = false;
    // A `serving` slot answering `T or! E`, whose answer is flattened into
    // `T or! SlotError<E>`.
    bool servingRefusable = false;
    // A `serving` slot called on its running server: a message, where a
    // function of `make Server<X>` is an ordinary call.
    bool servingSlot = false;
    // An Operator of the right operand's type, applied to the operands swapped
    // (`2 * z` as `z * 2`): the operands are still evaluated left first.
    bool swapped = false;
    // The receiver type whose own make-block function an Imported call runs:
    // proven for an imported one (`ResolvedCallTarget::staticReceiverHead`),
    // the winner's receiver for this unit's own. "" when the value decides.
    std::string receiverHead;
};

// The checker's answers a Program reads besides its call targets: borrowed
// from an analysis, or owned by a Program loaded from a cache (persist.hxx).
struct Answers {
    std::unordered_map<const ast::Expr*, semantic::TypePtr> types;
    std::unordered_map<const ast::DotCall*, semantic::StaticTypeAnswer> typeOfAnswers;
    std::unordered_map<const ast::Expr*, semantic::Signature> selected;
    semantic::ShownThrough shownThroughDistinct;
    // The trait defaults each `make` block inherits (inheritedDefaultsOf).
    std::unordered_map<const ast::MakeDef*, std::vector<semantic::InheritedDefault>>
        inheritedDefaults;
    // The overloads no value tells apart (inseparableOverloadsOf).
    semantic::InseparableOverloads inseparableOverloads;
    semantic::RivalFunctions rivalFunctions;
    // Of a loaded program, the tests of its parameters' and type patterns'
    // written types (valueTestOf).
    std::unordered_map<const ast::TypeExpr*, semantic::ValueTestPtr> valueTests;
    // The types each `make` block is for, by identity (makeTargetsOf).
    std::unordered_map<const ast::MakeDef*, std::vector<std::string>> makeTargets;
    // The list patterns that take a String apart (destructuresString).
    std::unordered_set<const ast::Pattern*> stringPatterns;
    // The type patterns tested by their form alone (testsFormOnly).
    std::unordered_set<const ast::Pattern*> formOnlyTypePatterns;
    // The patterns that name a constant (matchesConstant).
    std::unordered_set<const ast::Pattern*> constantPatterns;
    // The type whose constructor each constructor pattern matches (tagOf).
    std::unordered_map<const ast::Pattern*, std::string> patternConstructors;
    // The parameters written as a bare type name, each with the name of the
    // `Type` record it matches (typeSelectorOf).
    std::unordered_map<const ast::Pattern*, std::string> typeSelectors;
    // The type each named parameter, and each name a pattern binds, was
    // given (parameterTypeOf, boundTypeOf).
    std::unordered_map<const ast::Param*, semantic::TypePtr> parameterTypes;
    std::unordered_map<const ast::Pattern*, semantic::TypePtr> boundPatternTypes;
    // What each function clause takes and returns (clauseTypesOf).
    std::unordered_map<const ast::FunctionClause*, semantic::ClauseTypes> clauseTypes;
};

class Program {
public:
    Program(const ast::Program& ast, const semantic::Analyzer& analysis);
    // A program whose answers were loaded (persist.hxx), not analysed here:
    // `targets` keyed by expression, `answers` owned.
    Program(
        const ast::Program& ast,
        const std::unordered_map<const ast::Expr*, Target>& targets,
        std::unique_ptr<Answers> answers);

    // What `call` is; a Target of kind Undecided when nothing decided it.
    auto targetOf(const ast::Expr& call) const -> const Target&;
    auto targetOf(const ast::DotCall& call) const -> const Target&;
    auto targetOf(const ast::FunctionCall& call) const -> const Target&;
    auto targetOf(const ast::BinaryOp& op) const -> const Target&;
    auto targetOf(const ast::UnaryOp& op) const -> const Target&;
    // Whether a block has no effect a fused loop could reorder (the analysis'
    // pureBlocks); false for a program loaded rather than analysed here.
    auto pureBlock(const ast::Lambda& block) const -> bool;
    // The nominal type a dot call was decided on, without type arguments:
    // an MakeFunction's owner, else the receiver of the signature the checker
    // selected (`Process.Shared` for `site.get`) when the call's receiver is
    // of that type; "" otherwise.
    auto receiverTypeOf(const ast::Expr& call) const -> std::string;
    // The static type the checker gave `expr`, or null.
    auto typeOf(const ast::Expr& expr) const -> semantic::TypePtr;
    // A type named as a value (`String`, the checker's `Type<String>`) as the
    // `Type` record both backends build for it, or nullopt.
    auto typeValueOf(const ast::Expr& expr) const -> std::optional<semantic::StructuredType>;
    // The checker's compile-time answer to `Type.of(x)` at `call`, or null.
    auto typeOfAnswer(const ast::DotCall& call) const -> const semantic::StaticTypeAnswer*;
    // What `X.module` describes (#857), and the function `info.supports?(:f)`
    // names (#856): null for any other call, and in a program read back from
    // a cache, whose prelude writes neither.
    auto moduleInfoOf(const ast::DotCall& call) const -> const semantic::ModuleInfo*;
    auto supportsNameOf(const ast::DotCall& call) const -> const std::string*;
    // The signature the checker selected for `call`, or null.
    auto selectedSignatureOf(const ast::Expr& call) const -> const semantic::Signature*;
    // The same, for the call node inside the expression (what lowering holds).
    auto selectedSignatureOf(const ast::FunctionCall& call) const -> const semantic::Signature*;
    auto selectedSignatureOf(const ast::DotCall& call) const -> const semantic::Signature*;
    // The parameter types of the overload the checker selected for `call`,
    // spelled as a make block names its implementation of it (`String,Integer`
    // in `take/FakeTake,String,Integer`); empty when none was selected.
    auto selectedParameterSpellingOf(const ast::DotCall& call) const -> std::string;
    // The distinct type whose `showValue` shows `call`'s argument at parameter
    // `index` (TypeChecker::shownThroughDistinct), or null.
    auto shownThroughOf(const ast::Expr& call, std::size_t index) const -> const std::string*;
    // Every such argument of `call`, or null.
    auto shownThroughOf(const ast::Expr& call) const
        -> const std::vector<std::pair<std::size_t, std::string>>*;

    // The imported function the checker resolved `call` to, with its placed
    // arguments, defaults and trait dictionaries; null for any other call,
    // and for a loaded program.
    auto resolvedTargetOf(const ast::DotCall& call) const -> const semantic::ResolvedCallTarget*;
    // The call a bare function capture stands for, as the checker decided it
    // (`~digit?` is `__capture.digit?`), or null.
    auto captureCallOf(const ast::Expr& capture) const -> const ast::Expr*;
    // The call `T.combine(a, b)` through a type variable stands for, as the
    // checker decided it (`__letterSelf.combine(__letterArg1)`), or null.
    auto letterReceiverCallOf(const ast::Expr& call) const -> const ast::Expr*;
    // The call `name()` a bare name of a function whose parameters all have
    // defaults stands for, as the checker decided it (kexhq/kex#1164), or null.
    auto defaultedCallOf(const ast::Expr& name) const -> const ast::Expr*;
    // What an operator lifting a plain number into a `Numeric` type stands for
    // (`__liftRight.fromNumber(__liftLeft) - __liftRight`), or null.
    auto liftedOperatorOf(const ast::Expr& op) const -> const ast::ExprPtr*;
    // Whether the checker ran over this program and found no error, so that
    // it decided every call: lowering then reads each decision and makes none
    // of its own (kexhq/kex#667).
    auto decidesEveryCall() const -> bool;
    // The type whose implementation answers a trait dictionary for `value`
    // (TypeChecker::dictionaryTypeOf); "" for a loaded program.
    auto dictionaryTypeOf(const ast::Expr& value) const -> std::string;
    // The trait a parameter is declared as, which it takes a dictionary for;
    // "" for any other parameter, and for a loaded program.
    auto parameterTraitOf(const ast::Param& param) const -> std::string;
    // Whether the parameter's type is a trait (Analyzer::takesTrait).
    auto takesTrait(const ast::Param& param) const -> bool;
    // The trait a type spelling written in module `scope` names, as the
    // checker resolved it there; "" for any other spelling, and for a loaded
    // program.
    auto traitWrittenAs(const std::string& scope, const std::string& written) const -> std::string;
    // The declaration a `make` function is for (`Culture.Culture` for a function
    // of `make Culture`), and the record a named record pattern names, as the
    // checker resolved them; "" otherwise, and for a loaded program.
    // The function a bare call names (`Units.SI.displaySymbol`, `fetch`), as
    // the checker resolved the name in its scope, whichever clause runs; ""
    // when it resolved none, and for a loaded program.
    auto calledFunctionOf(const ast::Expr& call) const -> std::string;
    // The module constant a bare name (`LIMIT`) names, as resolved in its
    // scope; "" otherwise, and for a loaded program.
    auto referencedConstantOf(const ast::Expr& name) const -> std::string;
    // Whether an integer literal is a Float (`let x: Float = 1`, decision 2):
    // both backends emit it as a float.
    auto literalIsFloat(const ast::Expr& literal) const -> bool;
    // Whether an argument is passed as `Just(value)`: a plain `T` given for
    // a defaulted `T?` parameter (kexhq/kex#446). Both backends wrap it.
    auto passedAsJust(const ast::Expr& argument) const -> bool;
    // Whether a type's name is the receiver of a call that goes to the type
    // value X: a function `make Type<X>` declares (`Point` in `Point.origin`).
    // Both backends call it on that value, not on a namespace.
    auto calledTypeValue(const ast::Expr& receiver) const -> bool;
    // §12 step 7: the letters a function takes its types for (`A` in
    // `total(A is Monoid => …)` when its body says `A.identity`), the types a
    // call of one passes, and the letter a call goes through.
    auto typeParametersOf(const ast::FunctionDef& def) const -> std::vector<std::string>;
    auto typeArgumentsOf(const ast::Expr& call) const -> const std::vector<semantic::TypeArgument>*;
    auto typeArgumentsOf(const ast::DotCall& call) const
        -> const std::vector<semantic::TypeArgument>*;
    auto typeVariableReceiverOf(const ast::Expr& call) const -> std::string;
    // The record `expr` builds (a construction), as the checker found it —
    // the record behind a distinct type the construction is typed as —
    // else the record `expr` is typed as; "".
    auto recordOf(const ast::Expr& expr) const -> std::string;
    auto recordOfPattern(const ast::RecordPattern& pattern) const -> std::string;
    // The record a written type annotation names, as the checker resolved it
    // where it was written; "" for any other type, and for a loaded program.
    auto recordAnnotatedBy(const ast::TypeExpr& type) const -> std::string;
    // The checker's answers about written annotations, for what a backend
    // builds from them (run-time reflection and dispatch guards): a type as
    // declared with the program's aliases followed, the same for a type
    // value, an annotation as a dispatcher tests it, and what a type spelled
    // `written` in module `scope` says about a value's form. Empty for a
    // loaded program.
    auto declaredTypeOf(const ast::TypeExpr& type) const -> semantic::StructuredType;
    auto expandDeclared(semantic::StructuredType type) const -> semantic::StructuredType;
    auto annotationSpelling(const ast::TypeExpr& type) const -> std::string;
    auto typeTestOf(const std::string& scope, const std::string& written) const
        -> semantic::TypeTest;
    // The trait a function's `make` block is for (`make Shape do`), whose
    // dictionary the function takes for its receiver; "" for any other function,
    // and for a loaded program.
    auto makeTargetTraitOf(const ast::FunctionDef& function) const -> std::string;
    // For `pattern`, a parameter written as a bare type name that takes that
    // type as a value (`let to(String)`), the name of the `Type` record it
    // matches: the type's identity, `Rational.Rational` for `Rational` in
    // `module Rational`. "" for any other pattern.
    auto typeSelectorOf(const ast::Pattern& pattern) const -> std::string;
    // The static type the checker gave a named parameter (`width` in
    // `let area(width: Integer)`), or null.
    auto parameterTypeOf(const ast::Param& param) const -> semantic::TypePtr;
    // The same for the name a variable pattern binds (`x` in `(x, _)`).
    auto boundTypeOf(const ast::Pattern& pattern) const -> semantic::TypePtr;
    // What a function clause takes and returns, or null.
    auto clauseTypesOf(const ast::FunctionClause& clause) const -> const semantic::ClauseTypes*;
    // The traits a `make` block implements, each as the checker resolved its
    // `implement:` name, in written order; null when it names none.
    auto traitsOf(const ast::MakeDef& make) const -> const std::vector<std::string>*;
    // The trait defaults a `make` block inherits for its target: those of its
    // traits the type does not define itself in any of its blocks. Null for a
    // loaded program.
    auto inheritedDefaultsOf(const ast::MakeDef& make) const
        -> const std::vector<semantic::InheritedDefault>*;
    // The overloads of `function` no value tells apart, each its clauses in
    // source order; null when the values choose (semantic::InseparableOverloads).
    auto inseparableOverloadsOf(const ast::FunctionDef& function) const
        -> const semantic::InseparableOverloads::mapped_type*;
    // The functions of the same `make` block no value tells from `function`, or
    // null (semantic::RivalFunctions).
    auto rivalsOf(const ast::FunctionDef& function) const
        -> const semantic::RivalFunctions::mapped_type*;
    // What a value of the type a parameter or a type pattern writes has to be;
    // null for a type the checker did not resolve.
    auto valueTestOf(const ast::TypeExpr& type) const -> semantic::ValueTestPtr;
    // The types a `make` block is for, each by its identity as the checker
    // resolved the target (`Units.SI.SIPrefix`; one per union member); null
    // when it has none.
    auto makeTargetsOf(const ast::MakeDef& make) const -> const std::vector<std::string>*;
    // Whether `pattern`, a list pattern, takes a String apart into its
    // characters (TypeChecker::stringPatterns).
    auto destructuresString(const ast::Pattern& pattern) const -> bool;
    // Whether a type pattern is tested by its form alone: a list, map or tuple
    // taking every member of its subject's union with that form
    // (TypeChecker::formOnlyTypePatterns).
    auto testsFormOnly(const ast::Pattern& pattern) const -> bool;
    // Whether `pattern` names a constant: it matches the values equal to the
    // one its `value` reads (TypeChecker::constantPatterns).
    auto matchesConstant(const ast::Pattern& pattern) const -> bool;
    // The type whose constructor `pattern` matches, by identity; "" when it
    // matches none, or one nothing decided.
    auto patternConstructorOf(const ast::Pattern& pattern) const -> std::string;

    // Every node it has an answer for, each key of its tables once or more.
    auto forEachAnsweredNode(const std::function<void(const void*)>& visit) const -> void;

    // Every call site, in source order, with its target.
    auto callSites() const -> const std::vector<CallSite>& {
        return m_sites;
    }

private:
    auto collectSites() -> void;

    const ast::Program* m_ast;
    const semantic::Analyzer* m_analysis = nullptr;
    // Borrowed from the analysis, or `m_owned`'s.
    const decltype(Answers::types)* m_types = nullptr;
    const decltype(Answers::typeOfAnswers)* m_typeOfAnswers = nullptr;
    const decltype(Answers::selected)* m_selected = nullptr;
    const decltype(Answers::shownThroughDistinct)* m_shownThrough = nullptr;
    const decltype(Answers::inheritedDefaults)* m_inheritedDefaults = nullptr;
    const decltype(Answers::inseparableOverloads)* m_inseparableOverloads = nullptr;
    const decltype(Answers::rivalFunctions)* m_rivalFunctions = nullptr;
    const decltype(Answers::stringPatterns)* m_stringPatterns = nullptr;
    const decltype(Answers::formOnlyTypePatterns)* m_formOnlyTypePatterns = nullptr;
    const decltype(Answers::constantPatterns)* m_constantPatterns = nullptr;
    const decltype(Answers::patternConstructors)* m_patternConstructors = nullptr;
    // Only for a loaded program: an analysed one asks the checker.
    const decltype(Answers::typeSelectors)* m_typeSelectors = nullptr;
    const decltype(Answers::makeTargets)* m_makeTargets = nullptr;
    const decltype(Answers::parameterTypes)* m_parameterTypes = nullptr;
    const decltype(Answers::boundPatternTypes)* m_boundPatternTypes = nullptr;
    const decltype(Answers::clauseTypes)* m_clauseTypes = nullptr;
    std::unique_ptr<Answers> m_owned;
    std::vector<CallSite> m_sites;
    // Keyed by the call node (the Expr, and the DotCall / BinaryOp inside
    // it), so a pass holding either finds the same target.
    std::unordered_map<const void*, Target> m_targets;
    // The selected signatures by call node.
    std::unordered_map<const void*, const semantic::Signature*> m_selectedByNode;
};

// Several checked programs read as one, newest first: a REPL session's
// inputs, each checked on its own, whose definitions later inputs call.
class ProgramSet {
public:
    auto clear() -> void {
        m_programs.clear();
        m_owners.clear();
    }
    // `program` answers first from now on.
    auto push(const Program* program) -> void {
        if (!program) {
            return;
        }
        m_programs.push_back(program);
        program->forEachAnsweredNode([&](const void* node) { m_owners[node] = program; });
    }
    auto empty() const -> bool {
        return m_programs.empty();
    }
    // The pushed program that answers for `node`, or null.
    auto ownerOf(const ast::Expr& node) const -> const Program* {
        const auto owner = m_owners.find(&node);
        return owner == m_owners.end() ? nullptr : owner->second;
    }
    // Read after every pushed one: the prelude's, which outlives them all.
    auto setBase(const Program* program) -> void {
        m_base = program;
    }

    // What any expression is decided as (a bare nullary constructor's
    // module, say), where the call forms below do not cover it.
    auto targetOf(const ast::Expr& expr) const -> const Target&;
    auto targetOf(const ast::DotCall& call) const -> const Target&;
    auto targetOf(const ast::FunctionCall& call) const -> const Target&;
    auto targetOf(const ast::BinaryOp& op) const -> const Target&;
    auto targetOf(const ast::UnaryOp& op) const -> const Target&;
    auto typeOf(const ast::Expr& expr) const -> semantic::TypePtr;
    // The zero-parameter function a bare name is a call of (Program::
    // referencedConstantOf), or "" when it is none.
    auto referencedConstantOf(const ast::Expr& name) const -> std::string;
    auto typeValueOf(const ast::Expr& expr) const -> std::optional<semantic::StructuredType>;
    // The record a construction builds (Program::recordOf).
    auto recordOf(const ast::Expr& expr) const -> std::string;
    auto receiverTypeOf(const ast::Expr& call) const -> std::string;
    auto literalIsFloat(const ast::Expr& literal) const -> bool;
    auto passedAsJust(const ast::Expr& argument) const -> bool;
    auto calledTypeValue(const ast::Expr& receiver) const -> bool;
    auto typeArgumentsOf(const ast::Expr& call) const -> const std::vector<semantic::TypeArgument>*;
    auto typeVariableReceiverOf(const ast::Expr& call) const -> std::string;
    auto typeOfAnswer(const ast::DotCall& call) const -> const semantic::StaticTypeAnswer*;
    auto moduleInfoOf(const ast::DotCall& call) const -> const semantic::ModuleInfo*;
    auto supportsNameOf(const ast::DotCall& call) const -> const std::string*;
    // The call a function or requirement capture stands for, as the checker
    // decided it (Program::captureCallOf).
    auto captureCallOf(const ast::Expr& capture) const -> const ast::Expr*;
    auto letterReceiverCallOf(const ast::Expr& call) const -> const ast::Expr*;
    // The call `name()` a bare name of a function whose parameters all have
    // defaults stands for, as the checker decided it (kexhq/kex#1164), or null.
    auto defaultedCallOf(const ast::Expr& name) const -> const ast::Expr*;
    auto liftedOperatorOf(const ast::Expr& op) const -> const ast::ExprPtr*;
    auto selectedSignatureOf(const ast::Expr& call) const -> const semantic::Signature*;
    auto shownThroughOf(const ast::Expr& call, std::size_t index) const -> const std::string*;
    auto inheritedDefaultsOf(const ast::MakeDef& make) const
        -> const std::vector<semantic::InheritedDefault>*;
    auto inseparableOverloadsOf(const ast::FunctionDef& function) const
        -> const semantic::InseparableOverloads::mapped_type*;
    auto rivalsOf(const ast::FunctionDef& function) const
        -> const semantic::RivalFunctions::mapped_type*;
    auto valueTestOf(const ast::TypeExpr& type) const -> semantic::ValueTestPtr;
    auto makeTargetsOf(const ast::MakeDef& make) const -> const std::vector<std::string>*;
    auto takesTrait(const ast::Param& param) const -> bool;
    auto destructuresString(const ast::Pattern& pattern) const -> bool;
    auto matchesConstant(const ast::Pattern& pattern) const -> bool;
    auto patternConstructorOf(const ast::Pattern& pattern) const -> std::string;
    auto testsFormOnly(const ast::Pattern& pattern) const -> bool;
    auto typeSelectorOf(const ast::Pattern& pattern) const -> std::string;
    auto parameterTypeOf(const ast::Param& param) const -> semantic::TypePtr;
    auto boundTypeOf(const ast::Pattern& pattern) const -> semantic::TypePtr;
    auto clauseTypesOf(const ast::FunctionClause& clause) const -> const semantic::ClauseTypes*;

private:
    std::vector<const Program*> m_programs;
    const Program* m_base = nullptr;
    // Which pushed program answers for each node, the newest when several do:
    // a lookup asks that one, then the base, instead of every program in turn.
    std::unordered_map<const void*, const Program*> m_owners;
};

// What is not yet decided: one line per undecided call site (`--verify-hir`).
auto verify(const Program& program) -> std::vector<std::string>;

} // namespace kex::hir
