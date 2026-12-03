#pragma once
#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include <mutex>
namespace duckdb {
// One failed distinct (function, question, input) in a chunk; rows counts it and its duplicates.
struct ErrorRecord {
    string function, question, input, kind, message, request_id;
    uint64_t rows;
};
// The session's decision_errors(): the failures of the most recent statement that ran a decide
// function with decisions_on_error = 'null', and that statement's count of consecutive failed requests.
class ErrorLog : public ClientContextState {
public:
    static constexpr const char *KEY = "decide_error_log";
    void QueryBegin(ClientContext &) override {
        std::lock_guard<std::mutex> guard(lock);
        fresh = true;
    }
    // Called by every chunk that has a row to decide; the first call in a statement replaces the log.
    void Start() {
        std::lock_guard<std::mutex> guard(lock);
        if (!fresh) return;
        fresh = false;
        records.clear();
        failures = 0;
        last.clear();
    }
    void Add(ErrorRecord r) {
        std::lock_guard<std::mutex> guard(lock);
        records.push_back(std::move(r));
    }
    vector<ErrorRecord> Records() const {
        std::lock_guard<std::mutex> guard(lock);
        return records;
    }
    // After CUTOFF failed requests in a row, in the order they finish, no more are sent this statement.
    bool CutoffReached() const {
        std::lock_guard<std::mutex> guard(lock);
        return failures >= CUTOFF;
    }
    void RequestSucceeded() {
        std::lock_guard<std::mutex> guard(lock);
        failures = 0;
    }
    void RequestFailed(const string &message) {
        std::lock_guard<std::mutex> guard(lock);
        ++failures;
        last = message;
    }
    string LastFailure() const {
        std::lock_guard<std::mutex> guard(lock);
        return last;
    }
    static constexpr uint64_t CUTOFF = 10;
private:
    mutable std::mutex lock;
    bool fresh = true; // a state created mid-statement starts that statement's log
    vector<ErrorRecord> records;
    uint64_t failures = 0;
    string last;
};
ErrorLog &GetErrorLog(ClientContext &context);
// True when decisions_on_error is 'null'; throws for a value other than 'fail' or 'null'.
bool KeepGoing(ClientContext &context);
// The decisions_on_error setting and the decision_errors() table function.
void RegisterErrorFunctions(ExtensionLoader &loader);
}
