#pragma once
#include "duckdb.hpp"

namespace duckdb {
void RegisterEvaluateFunctions(ExtensionLoader &loader);
class DecideExtension : public Extension {
public:
    void Load(ExtensionLoader &loader) override;
    std::string Name() override;
    std::string Version() const override;
};
}
