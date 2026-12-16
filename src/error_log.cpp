#include "error_log.hpp"
#include "function_docs.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/config.hpp"
namespace duckdb {
ErrorLog &GetErrorLog(ClientContext &context) {
    return *context.registered_state->GetOrCreate<ErrorLog>(ErrorLog::KEY); // the registry keeps it alive
}
static void CheckOnError(ClientContext &, SetScope, Value &parameter) {
    auto mode = parameter.ToString();
    if (mode != "fail" && mode != "null") throw InvalidInputException("decisions_on_error must be 'fail' or 'null'");
}
bool KeepGoing(ClientContext &context) {
    Value setting;
    auto mode = context.TryGetCurrentSetting("decisions_on_error", setting) ? setting.ToString() : string("fail");
    if (mode != "fail" && mode != "null") throw std::runtime_error("decisions_on_error must be 'fail' or 'null'");
    return mode == "null";
}
struct ErrorsState : public GlobalTableFunctionState {
    vector<ErrorRecord> records; // a copy, so a scan never sees a half-replaced log
    idx_t offset = 0;
};
static unique_ptr<FunctionData> ErrorsBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types, vector<Identifier> &names) {
    for (auto name : {"function", "question", "input", "kind", "message", "request_id"}) {
        names.emplace_back(name);
        types.emplace_back(LogicalType::VARCHAR);
    }
    names.emplace_back("rows");
    types.emplace_back(LogicalType::UBIGINT);
    return make_uniq<TableFunctionData>();
}
static unique_ptr<GlobalTableFunctionState> ErrorsInit(ClientContext &context, TableFunctionInitInput &) {
    auto state = make_uniq<ErrorsState>();
    state->records = GetErrorLog(context).Records();
    return std::move(state);
}
static void ErrorsScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
    auto &state = input.global_state->Cast<ErrorsState>();
    for (idx_t count = 0; state.offset < state.records.size() && count < STANDARD_VECTOR_SIZE; ++count, ++state.offset) {
        const auto &r = state.records[state.offset];
        output.data[0].Append(Value(r.function));
        output.data[1].Append(Value(r.question));
        output.data[2].Append(Value(r.input));
        output.data[3].Append(Value(r.kind));
        output.data[4].Append(Value(r.message));
        output.data[5].Append(r.request_id.empty() ? Value(LogicalType::VARCHAR) : Value(r.request_id));
        output.data[6].Append(Value::UBIGINT(r.rows));
    }
}
void RegisterErrorFunctions(ExtensionLoader &loader) {
    DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption("decisions_on_error",
        "'fail' stops the query at the first failed row; 'null' returns NULL for failed rows and records why in decision_errors()",
        LogicalType::VARCHAR, Value("fail"), CheckOnError);
    RegisterDocumented<CreateTableFunctionInfo>(loader, TableFunction("decision_errors", {}, ErrorsScan, ErrorsBind, ErrorsInit));
}
}
