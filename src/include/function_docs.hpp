#pragma once
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_function_info.hpp"
#include <string>
#include <utility>
#include <vector>

namespace duckdb {

// What duckdb_functions() and the community extension page show for one decide function.
struct FunctionDoc {
    const char *name;
    std::vector<const char *> parameters; // positional parameters, in order; shorter overloads use a prefix
    const char *description;              // one line
    std::vector<const char *> examples;
};

// The entry for a decide function; throws InternalException when there is none, so a new function
// cannot be registered without documentation.
const FunctionDoc &DocFor(const std::string &name);
FunctionDescription Describe(const FunctionDoc &doc);

// Renames a function's positional parameters (col0, col1, ...) after its documentation. Call it on
// each overload before it is added to a set: overloads in a set cannot be changed.
template <class FUNCTION> FUNCTION Named(FUNCTION function) {
    const auto &doc = DocFor(function.name.GetIdentifierName());
    auto &signature = function.GetSignature();
    for (idx_t i = 0; i < signature.GetParameterCount() && i < doc.parameters.size(); i++) {
        auto &parameter = signature.GetParameter(i);
        if (parameter.GetKind() == FunctionParameterKind::POSITIONAL_ONLY) parameter.SetName(doc.parameters[i]);
    }
    return function;
}

// Registers a function or function set (whose overloads are already Named) with its description.
template <class INFO, class FUNCTION> void RegisterDocumented(ExtensionLoader &loader, FUNCTION function) {
    const auto &doc = DocFor(function.name.GetIdentifierName());
    INFO info(std::move(function));
    info.descriptions.push_back(Describe(doc));
    loader.RegisterFunction(std::move(info));
}

} // namespace duckdb
