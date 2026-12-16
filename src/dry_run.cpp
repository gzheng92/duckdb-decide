#include "dry_run.hpp"
#include "function_docs.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <thread>
namespace duckdb {
// The result columns, in order; Row fills them in the same order.
static const vector<std::pair<const char *, LogicalType>> &Columns() {
    static const vector<std::pair<const char *, LogicalType>> columns{
        {"exact", LogicalType::BOOLEAN}, {"provider", LogicalType::VARCHAR}, {"model", LogicalType::VARCHAR},
        {"calls", LogicalType::UBIGINT}, {"rows_sent", LogicalType::UBIGINT}, {"duplicates_merged", LogicalType::UBIGINT}, {"rows_failing", LogicalType::UBIGINT},
        {"requests", LogicalType::UBIGINT}, {"mb_sent", LogicalType::DOUBLE}, {"largest_request_mb", LogicalType::DOUBLE},
        {"est_input_tokens", LogicalType::UBIGINT},
        {"est_cost", LogicalType::DOUBLE}, {"rounds_best", LogicalType::UBIGINT}, {"rounds_worst", LogicalType::UBIGINT},
        {"est_minutes_low", LogicalType::DOUBLE}, {"est_minutes_high", LogicalType::DOUBLE}};
    return columns;
}
static uint64_t CeilDiv(uint64_t a, uint64_t b) { return b == 0 ? 0 : (a + b - 1) / b; }
// concurrency and threads come from the caller's session; price and seconds are NULL when not given.
static vector<Value> Row(bool exact, const decide::Config &config, const DryRunTotals &t, uint64_t concurrency, uint64_t threads, const Value &price, const Value &seconds) {
    constexpr double MIB = 1024.0 * 1024.0;
    uint64_t worst = 0, longest = 0;
    for (auto n : t.chunk_requests) {
        worst += CeilDiv(n, concurrency);
        longest = MaxValue<uint64_t>(longest, CeilDiv(n, concurrency));
    }
    uint64_t best = MaxValue<uint64_t>(CeilDiv(t.requests, concurrency * threads), longest);
    uint64_t tokens = std::llround(t.bytes / 4.0);
    Value cost = price.IsNull() ? Value(LogicalType::DOUBLE) : Value::DOUBLE(tokens / 1e6 * price.GetValue<double>());
    Value low = seconds.IsNull() ? Value(LogicalType::DOUBLE) : Value::DOUBLE(best * seconds.GetValue<double>() / 60);
    Value high = seconds.IsNull() ? Value(LogicalType::DOUBLE) : Value::DOUBLE(worst * seconds.GetValue<double>() / 60);
    return {Value::BOOLEAN(exact), Value(config.Spec().name), Value(config.Model()),
            Value::UBIGINT(t.calls), Value::UBIGINT(t.rows_sent), Value::UBIGINT(t.calls - t.rows_failing - t.rows_sent), Value::UBIGINT(t.rows_failing),
            Value::UBIGINT(t.requests), Value::DOUBLE(t.bytes / MIB), Value::DOUBLE(t.largest / MIB),
            Value::UBIGINT(tokens), cost, Value::UBIGINT(best), Value::UBIGINT(worst), low, high};
}
// The scalar functions that would send requests.
const vector<string> &DecideFunctionNames() {
    static const vector<string> names{"decision", "decision_prob", "decision_choice", "decision_score",
                                      "decision_choice_detail", "decision_score_detail", "decision_answers", "decision_answers_detail"};
    return names;
}
static bool IsDecide(const Expression &expr) {
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) return false;
    const auto &name = expr.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName();
    const auto &names = DecideFunctionNames();
    return std::find(names.begin(), names.end(), name) != names.end();
}
// Which output columns of a projection's child carry a decide result.
struct Tainted {
    const LogicalProjection *child = nullptr; // the projection below, or nullptr when the child holds no decide call
    vector<bool> columns;
    bool Has(const Expression &expr) const {
        if (!child) return false;
        idx_t index;
        if (expr.GetExpressionClass() == ExpressionClass::BOUND_REF) {
            index = expr.Cast<BoundReferenceExpression>().Index();
        } else if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
            const auto &binding = expr.Cast<BoundColumnRefExpression>().Binding();
            if (binding.table_index != child->table_index) return false;
            index = binding.column_index.GetIndex();
        } else {
            return false;
        }
        return index >= columns.size() || columns[index]; // an index out of range errs toward inexact
    }
};
// Calls fn on each child of expr, with the Tainted that applies to it. ExpressionIterator skips a
// lambda's body and captures; the body's references index the lambda's own input, so none is tainted.
static void ForEachChild(const Expression &expr, const Tainted &tainted, const std::function<void(const Expression &, const Tainted &)> &fn) {
    ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { fn(child, tainted); });
    if (expr.GetExpressionClass() != ExpressionClass::BOUND_LAMBDA) return;
    const auto &lambda = expr.Cast<BoundLambdaExpression>();
    for (const auto &capture : lambda.Captures()) fn(*capture, tainted);
    if (lambda.LambdaExpr()) fn(*lambda.LambdaExpr(), Tainted());
}
static bool HasDecide(const Expression &expr) {
    bool found = IsDecide(expr);
    ForEachChild(expr, Tainted(), [&](const Expression &child, const Tainted &) { found = found || HasDecide(child); });
    return found;
}
static bool OperatorHasDecide(LogicalOperator &op) {
    bool found = false;
    LogicalOperatorVisitor::EnumerateExpressions(op, [&](unique_ptr<Expression> *expr) { found = found || HasDecide(**expr); });
    for (auto &child : op.children) found = found || OperatorHasDecide(*child);
    return found;
}
// Decide calls in expr, plus references to columns that carry a decide result.
static idx_t Occurrences(const Expression &expr, const Tainted &tainted) {
    idx_t count = IsDecide(expr) || tainted.Has(expr) ? 1 : 0;
    ForEachChild(expr, tainted, [&](const Expression &child, const Tainted &t) { count += Occurrences(child, t); });
    return count;
}
// Expressions that may skip some of their children, so one decide result can decide whether another runs.
// A function taking a lambda, such as list_filter or list_transform, runs the lambda per list element.
static bool ShortCircuits(const Expression &expr) {
    auto kind = expr.GetExpressionClass();
    if (kind == ExpressionClass::BOUND_FUNCTION) {
        for (const auto &child : expr.Cast<BoundFunctionExpression>().GetChildren())
            if (child->GetExpressionClass() == ExpressionClass::BOUND_LAMBDA) return true;
    }
    return kind == ExpressionClass::BOUND_CASE || kind == ExpressionClass::BOUND_CONJUNCTION ||
           (kind == ExpressionClass::BOUND_OPERATOR && expr.GetExpressionType() == ExpressionType::OPERATOR_COALESCE);
}
// Whether a projection expression makes the counts inexact: a decide result in a decide call's
// arguments, or two decide results under CASE, COALESCE (IFNULL), AND or OR.
static bool InexactInProjection(const Expression &expr, const Tainted &tainted) {
    if (ShortCircuits(expr) && Occurrences(expr, tainted) >= 2) return true;
    bool found = false;
    ForEachChild(expr, tainted, [&](const Expression &child, const Tainted &t) {
        found = found || (IsDecide(expr) ? Occurrences(child, t) > 0 : InexactInProjection(child, t));
    });
    return found;
}
// Counting mode turns every decide result into NULL, so the counts are exact only when no later
// operator sees one. Decide results may appear only in the chain of projections at the root, and
// within it never in a decide call's arguments, nor two under CASE, COALESCE, AND or OR. A column
// that carries a decide result up the chain counts as a decide result. Any other operator holding
// a decide call, including an operator this walk does not know, makes the counts a lower bound.
static bool ExactCounts(LogicalOperator &plan) {
    vector<LogicalProjection *> chain;
    auto *op = &plan;
    for (; op->type == LogicalOperatorType::LOGICAL_PROJECTION && op->children.size() == 1; op = op->children[0].get())
        chain.push_back(&op->Cast<LogicalProjection>());
    if (OperatorHasDecide(*op)) return false;
    Tainted tainted;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        Tainted above;
        above.child = *it;
        for (auto &expr : (*it)->expressions) {
            if (InexactInProjection(*expr, tainted)) return false;
            above.columns.push_back(Occurrences(*expr, tainted) > 0);
        }
        tainted = std::move(above);
    }
    return true;
}
struct DryRunData : public TableFunctionData {
    string query;
    Value price = Value(LogicalType::DOUBLE), seconds = Value(LogicalType::DOUBLE);
};
struct DryRunResult : public GlobalTableFunctionState {
    vector<Value> row;
    bool done = false;
};
static unique_ptr<FunctionData> Bind(ClientContext &context, TableFunctionBindInput &input, vector<LogicalType> &types, vector<Identifier> &names) {
    // Only a single SELECT runs, so a dry run cannot write data. Nothing runs here.
    if (input.inputs[0].IsNull()) throw InvalidInputException("decision_dry_run accepts a single SELECT statement");
    auto data = make_uniq<DryRunData>();
    data->query = input.inputs[0].ToString();
    Parser parser(context);
    parser.ParseQuery(data->query);
    if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::SELECT_STATEMENT)
        throw InvalidInputException("decision_dry_run accepts a single SELECT statement");
    for (auto name : {"price_per_million_tokens", "seconds_per_request"}) {
        auto found = input.named_parameters.find(name);
        if (found == input.named_parameters.end() || found->second.IsNull()) continue;
        double v = found->second.GetValue<double>();
        if (!std::isfinite(v) || v < 0) throw InvalidInputException("%s must be a finite number of zero or more", name);
        (string(name) == "seconds_per_request" ? data->seconds : data->price) = Value::DOUBLE(v);
    }
    for (const auto &column : Columns()) {
        names.emplace_back(column.first);
        types.push_back(column.second);
    }
    return std::move(data);
}
// Whether the caller's query was interrupted or ran past max_execution_time.
static bool Stopped(const ClientContext &context) {
    try {
        context.BlockingInterruptCheck();
        return false;
    } catch (const InterruptException &) {
        return true;
    }
}
// While alive, passes an interrupt of the caller's query on to the internal connection: the caller's
// Ctrl-C reaches only the caller's own context. It interrupts again on every poll, because each new
// query on the connection clears its interrupt flag.
class InterruptWatcher {
public:
    InterruptWatcher(const ClientContext &caller, Connection &con) : caller(caller), thread([this, &con] { Watch(con); }) {}
    ~InterruptWatcher() {
        {
            std::lock_guard<std::mutex> guard(lock);
            done = true;
        }
        wake.notify_one();
        thread.join();
    }
    // Throws the caller's InterruptException once the caller was interrupted.
    void Check() const {
        if (!Stopped(caller)) return;
        caller.BlockingInterruptCheck();
        throw InterruptException();
    }
private:
    void Watch(Connection &con) {
        std::unique_lock<std::mutex> guard(lock);
        while (!done) {
            if (Stopped(caller)) con.Interrupt();
            wake.wait_for(guard, std::chrono::milliseconds(50));
        }
    }
    const ClientContext &caller;
    std::mutex lock;
    std::condition_variable wake;
    bool done = false;
    std::thread thread; // last, so it starts after the members it reads
};
// Rethrows an error from the internal connection. Its location is an offset into the inner query,
// so it is dropped rather than shown under the caller's SQL.
[[noreturn]] static void ThrowInner(const ErrorData &error) {
    if (error.Type() == ExceptionType::INTERNAL || !error.ExtraInfo().count("position")) error.Throw();
    ErrorData(error.Type(), error.RawMessage()).Throw();
}
// Runs the query once on an internal connection whose decide functions count instead of sending.
static unique_ptr<GlobalTableFunctionState> Init(ClientContext &context, TableFunctionInitInput &input) {
    const auto &bound = input.bind_data->Cast<DryRunData>();
    const auto &query = bound.query;
    Connection con(*context.db);
    InterruptWatcher watcher(context, con);
    // An interrupt of the caller's query takes precedence over the error it caused inside.
    auto fail = [&](const ErrorData &error) {
        watcher.Check();
        ThrowInner(error);
    };
    auto run = [&](const string &sql) {
        auto result = con.Query(sql);
        if (result->HasError()) fail(result->GetErrorObject());
    };
    // Resolve the provider and tables the way the caller's session would. USE comes first, because
    // it resets search_path. An empty catalog means the default database, the same for every connection.
    const auto &current = ClientData::Get(context).catalog_search_path->GetDefault();
    auto catalog = current.GetCatalog().empty() ? string() : SQLIdentifier::ToString(current.GetCatalog()) + ".";
    run("USE " + catalog + SQLIdentifier::ToString(current.GetSchema()));
    for (auto name : {"decisions_provider", "decisions_model", "decisions_batch_size", "decisions_concurrency", "decisions_endpoint", "decisions_on_error", "search_path"}) {
        Value value;
        if (context.TryGetCurrentSetting(name, value)) run(string("SET SESSION ") + name + " = " + value.ToSQLString());
    }
    // Planning binds and optimizes the query but runs nothing.
    bool exact = false;
    try {
        exact = ExactCounts(*con.ExtractPlan(query));
    } catch (const std::exception &e) { fail(ErrorData(e)); }
    auto state = make_shared_ptr<DryRunState>();
    con.context->registered_state->Insert(DryRunState::KEY, state);
    // Drain the result without keeping it: its rows hold NULL in place of every decision.
    watcher.Check();
    auto submitted = con.Submit(query);
    if (submitted->HasError()) fail(submitted->GetErrorObject());
    QueryResultStream<> stream(std::move(submitted));
    while (stream.Fetch()) {}
    if (stream.HasError()) fail(stream.GetErrorObject());
    watcher.Check();
    auto result = make_uniq<DryRunResult>();
    try {
        Value concurrency, threads;
        if (!context.TryGetCurrentSetting("decisions_concurrency", concurrency) || !context.TryGetCurrentSetting("threads", threads))
            throw InvalidInputException("Cannot read decisions_concurrency or threads");
        result->row = Row(exact, Configuration(context, true), state->Totals(), concurrency.GetValue<uint64_t>(), threads.GetValue<uint64_t>(), bound.price, bound.seconds);
    } catch (const Exception &) { throw;
    } catch (const std::exception &e) { throw InvalidInputException("Decisions: %s", e.what()); }
    return std::move(result);
}
static void Scan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
    auto &result = input.global_state->Cast<DryRunResult>();
    if (result.done) return;
    for (idx_t i = 0; i < result.row.size(); ++i) output.data[i].Append(result.row[i]);
    result.done = true;
}
void RegisterDryRun(ExtensionLoader &loader) {
    TableFunction function("decision_dry_run", {LogicalType::VARCHAR}, Scan, Bind, Init);
    function.GetSignature().AddKeywordOnly("price_per_million_tokens", LogicalType::DOUBLE, Value(LogicalType::DOUBLE));
    function.GetSignature().AddKeywordOnly("seconds_per_request", LogicalType::DOUBLE, Value(LogicalType::DOUBLE));
    RegisterDocumented<CreateTableFunctionInfo>(loader, Named(std::move(function)));
}
}
