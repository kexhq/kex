#include "undefined_codes.hxx"

namespace kex::semantic {

auto undefinedCodes(UndefinedKind kind) -> UndefinedCodes {
    using C = diag::Code;
    switch (kind) {
        case UndefinedKind::Name:
            return {
                C::UndefinedName,        C::UndefinedNameHint,       C::UndefinedNameNotImported,
                C::UndefinedNamePrivate, C::UndefinedNameNotVisible, C::UndefinedNameFileLocal};
        case UndefinedKind::ConstructorOrType:
            return {
                C::UndefinedConstructorOrType,
                C::UndefinedConstructorOrTypeHint,
                C::UndefinedConstructorOrTypeNotImported,
                C::UndefinedConstructorOrTypePrivate,
                C::UndefinedConstructorOrTypeNotVisible,
                C::UndefinedConstructorOrTypeFileLocal};
        case UndefinedKind::Variable:
            return {C::UndefinedVariable,
                    C::UndefinedVariableHint,
                    C::UndefinedVariableNotImported,
                    C::UndefinedVariablePrivate,
                    C::UndefinedVariableNotVisible,
                    C::UndefinedNameFileLocal};
        case UndefinedKind::Function:
            return {C::UndefinedFunction,
                    C::UndefinedFunctionHint,
                    C::UndefinedFunctionNotImported,
                    C::UndefinedFunctionPrivate,
                    C::UndefinedFunctionNotVisible,
                    C::UndefinedFunctionFileLocal};
        case UndefinedKind::Tag:
            return {C::UndefinedTag,        C::UndefinedTagHint,       C::UndefinedTagNotImported,
                    C::UndefinedTagPrivate, C::UndefinedTagNotVisible, C::UndefinedNameFileLocal};
    }
    return undefinedCodes(UndefinedKind::Name);
}

} // namespace kex::semantic
