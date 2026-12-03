#pragma once
#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "client.hpp"
#include <mutex>
namespace duckdb {
// What the decide functions would have sent, summed over every chunk of a dry run.
struct DryRunTotals {
    uint64_t calls = 0, rows_failing = 0, rows_sent = 0, requests = 0, bytes = 0, largest = 0;
    vector<uint64_t> chunk_requests; // requests per chunk, in the order chunks finished
};
// Registered only on decision_dry_run's internal connection. While present, the decide functions
// plan their requests as usual, record them here instead of sending, and return NULL.
class DryRunState : public ClientContextState {
public:
    static constexpr const char *KEY = "decide_dry_run";
    void Record(uint64_t calls, uint64_t rows_failing, uint64_t rows_sent, const vector<uint64_t> &request_bytes) {
        std::lock_guard<std::mutex> guard(lock);
        totals.calls += calls;
        totals.rows_failing += rows_failing;
        totals.rows_sent += rows_sent;
        totals.requests += request_bytes.size();
        for (auto bytes : request_bytes) {
            totals.bytes += bytes;
            totals.largest = MaxValue<uint64_t>(totals.largest, bytes);
        }
        totals.chunk_requests.push_back(request_bytes.size());
    }
    DryRunTotals Totals() const {
        std::lock_guard<std::mutex> guard(lock);
        return totals;
    }
private:
    mutable std::mutex lock;
    DryRunTotals totals;
};
// The provider resolved from the session's settings. In counting mode no key, secret or
// external access is needed, because nothing is sent.
decide::Config Configuration(ClientContext &context, bool counting = false);
// The names of the scalar functions that send requests; the dry run looks for them in a query's plan.
const vector<string> &DecideFunctionNames();
void RegisterDryRun(ExtensionLoader &loader);
}
