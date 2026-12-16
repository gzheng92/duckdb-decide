#include "decide_extension.hpp"
#include "duckdb.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "evaluate.hpp"
#include "function_docs.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <set>
#include <tuple>

// SQL aggregates over the math in evaluate.hpp. Each state keeps the non-NULL rows; finalize sorts them (so that
// results do not depend on row order or on how parallel states were combined) and calls the header.
namespace duckdb {
namespace {
using namespace decide::eval;

// Bind data -------------------------------------------------------------------------------------------------------

struct EvalBindData : public FunctionData {
    std::optional<double> threshold;   // decision_eval_binary
    std::vector<std::string> names;    // labels or levels
    bool has_confidence = false;       // decision_eval_choice
    unique_ptr<FunctionData> Copy() const override {
        auto copy = make_uniq<EvalBindData>();
        copy->threshold = threshold;
        copy->names = names;
        copy->has_confidence = has_confidence;
        return std::move(copy);
    }
    bool Equals(const FunctionData &other_p) const override {
        auto &other = other_p.Cast<EvalBindData>();
        return threshold == other.threshold && names == other.names && has_confidence == other.has_confidence;
    }
};

static Value ConstantArgument(BindAggregateFunctionInput &input, idx_t index, const char *name) {
    auto value = input.TryGetConstant(index);
    if (!value) throw BinderException("%s must be a constant", name);
    if (value->IsNull()) throw BinderException("%s must not be NULL", name);
    return *value;
}

static std::vector<std::string> NameList(BindAggregateFunctionInput &input, idx_t index, const char *name) {
    auto value = ConstantArgument(input, index, name);
    std::vector<std::string> names;
    for (const auto &child : ListValue::GetChildren(value)) {
        if (child.IsNull()) throw BinderException("%s must not contain NULL", name);
        names.push_back(child.ToString());
    }
    return names;
}

static void CheckNames(const std::vector<std::string> &names, size_t min_size, const char *message) {
    std::set<std::string> seen(names.begin(), names.end());
    if (names.size() < min_size || seen.size() != names.size()) throw InvalidInputException("Decisions: %s", message);
}

static unique_ptr<FunctionData> BindBinary(BindAggregateFunctionInput &input) {
    auto data = make_uniq<EvalBindData>();
    if (input.GetArguments().size() == 3) {
        const double threshold = ConstantArgument(input, 2, "threshold").GetValue<double>();
        if (!std::isfinite(threshold) || threshold < 0 || threshold > 1) throw InvalidInputException("Decisions: Threshold must be between 0 and 1");
        data->threshold = threshold;
    }
    return std::move(data);
}

static unique_ptr<FunctionData> BindChoice(BindAggregateFunctionInput &input) {
    auto data = make_uniq<EvalBindData>();
    data->names = NameList(input, 2, "labels");
    CheckNames(data->names, 1, "Labels must be nonempty and unique");
    data->has_confidence = input.GetArguments().size() == 4;
    return std::move(data);
}

static unique_ptr<FunctionData> BindScore(BindAggregateFunctionInput &input) {
    auto data = make_uniq<EvalBindData>();
    data->names = NameList(input, 2, "levels");
    CheckNames(data->names, 2, "Levels must be nonempty, unique, and at least 2");
    return std::move(data);
}

// States ----------------------------------------------------------------------------------------------------------
// The state is a pointer to a heap object so that it stays trivially movable, as histogram does.

struct BinaryRows {
    std::vector<bool> labels, decisions;
    std::vector<double> probs;
};
struct ChoiceRows {
    std::vector<std::string> human, model;
    std::vector<double> confidence;
};
struct ScoreRows {
    std::vector<std::string> human;
    std::vector<double> scores;
};

template <class ROWS>
struct State {
    ROWS *rows;
};

template <class ROWS>
static void StateDestroy(Vector &states, AggregateInputData &, idx_t count) {
    auto values = states.Values<State<ROWS> *>();
    for (idx_t i = 0; i < count; i++) {
        auto &state = *values[i].GetValue();
        delete state.rows;
        state.rows = nullptr;
    }
}

template <class ROWS>
static idx_t StateSize(AggregateStateInput &) {
    return sizeof(State<ROWS>);
}

template <class ROWS>
static void StateInitialize(AggregateStateInput &, data_ptr_t *states, idx_t count) {
    for (idx_t i = 0; i < count; i++) reinterpret_cast<State<ROWS> *>(states[i])->rows = nullptr;
}

static void Append(BinaryRows &a, const BinaryRows &b) {
    a.labels.insert(a.labels.end(), b.labels.begin(), b.labels.end());
    a.decisions.insert(a.decisions.end(), b.decisions.begin(), b.decisions.end());
    a.probs.insert(a.probs.end(), b.probs.begin(), b.probs.end());
}
static void Append(ChoiceRows &a, const ChoiceRows &b) {
    a.human.insert(a.human.end(), b.human.begin(), b.human.end());
    a.model.insert(a.model.end(), b.model.begin(), b.model.end());
    a.confidence.insert(a.confidence.end(), b.confidence.begin(), b.confidence.end());
}
static void Append(ScoreRows &a, const ScoreRows &b) {
    a.human.insert(a.human.end(), b.human.begin(), b.human.end());
    a.scores.insert(a.scores.end(), b.scores.begin(), b.scores.end());
}

template <class ROWS>
static void StateCombine(Vector &source, Vector &target, AggregateInputData &, idx_t count) {
    auto sources = source.Values<State<ROWS> *>();
    auto targets = target.Values<State<ROWS> *>();
    for (idx_t i = 0; i < count; i++) {
        auto &from = *sources[i].GetValue();
        auto &to = *targets[i].GetValue();
        if (!from.rows) continue;
        if (!to.rows) to.rows = new ROWS();
        Append(*to.rows, *from.rows);
    }
}

// Update ----------------------------------------------------------------------------------------------------------
// Only the data columns are read. The constant arguments (threshold, labels, levels) were read at bind time.

struct Column {
    UnifiedVectorFormat format;
    explicit Column(Vector &vector, idx_t) { vector.ToUnifiedFormat(format); }
    bool Valid(idx_t i) const { return format.validity.RowIsValid(format.sel->get_index(i)); }
    template <class T>
    T Get(idx_t i) const { return UnifiedVectorFormat::GetData<T>(format)[format.sel->get_index(i)]; }
};

template <class ROWS, class F>
static void Update(Vector inputs[], idx_t data_columns, Vector &state_vector, idx_t count, F add) {
    std::vector<Column> columns;
    for (idx_t c = 0; c < data_columns; c++) columns.emplace_back(inputs[c], count);
    auto states = state_vector.Values<State<ROWS> *>();
    for (idx_t i = 0; i < count; i++) {
        bool valid = true;
        for (auto &column : columns) valid = valid && column.Valid(i);
        if (!valid) continue;
        auto &state = *states[i].GetValue();
        if (!state.rows) state.rows = new ROWS();
        add(*state.rows, columns, i);
    }
}

static void UpdateBinaryProb(Vector inputs[], AggregateInputData &, idx_t, Vector &states, idx_t count) {
    Update<BinaryRows>(inputs, 2, states, count, [](BinaryRows &rows, std::vector<Column> &c, idx_t i) {
        rows.labels.push_back(c[0].Get<bool>(i));
        rows.probs.push_back(c[1].Get<double>(i));
    });
}
static void UpdateBinaryDecision(Vector inputs[], AggregateInputData &, idx_t, Vector &states, idx_t count) {
    Update<BinaryRows>(inputs, 2, states, count, [](BinaryRows &rows, std::vector<Column> &c, idx_t i) {
        rows.labels.push_back(c[0].Get<bool>(i));
        rows.decisions.push_back(c[1].Get<bool>(i));
    });
}
static void UpdateChoice(Vector inputs[], AggregateInputData &, idx_t input_count, Vector &states, idx_t count) {
    const bool confidence = input_count == 4;
    Update<ChoiceRows>(inputs, confidence ? 4 : 2, states, count, [&](ChoiceRows &rows, std::vector<Column> &c, idx_t i) {
        rows.human.push_back(c[0].Get<string_t>(i).GetString());
        rows.model.push_back(c[1].Get<string_t>(i).GetString());
        if (confidence) rows.confidence.push_back(c[3].Get<double>(i));
    });
}
static void UpdateScore(Vector inputs[], AggregateInputData &, idx_t, Vector &states, idx_t count) {
    Update<ScoreRows>(inputs, 2, states, count, [](ScoreRows &rows, std::vector<Column> &c, idx_t i) {
        rows.human.push_back(c[0].Get<string_t>(i).GetString());
        rows.scores.push_back(c[1].Get<double>(i));
    });
}

// Result types and values -----------------------------------------------------------------------------------------

using Fields = child_list_t<LogicalType>;
static LogicalType CalibrationType() {
    return LogicalType::STRUCT({{"bin_low", LogicalType::DOUBLE}, {"bin_high", LogicalType::DOUBLE}, {"n", LogicalType::UBIGINT},
                                {"mean_prediction", LogicalType::DOUBLE}, {"positive_rate", LogicalType::DOUBLE}});
}
static LogicalType CellType() {
    return LogicalType::STRUCT({{"human", LogicalType::VARCHAR}, {"model", LogicalType::VARCHAR}, {"n", LogicalType::UBIGINT}});
}
static LogicalType LabelStatsType() {
    return LogicalType::STRUCT({{"label", LogicalType::VARCHAR}, {"support", LogicalType::UBIGINT}, {"predicted", LogicalType::UBIGINT},
                                {"precision", LogicalType::DOUBLE}, {"recall", LogicalType::DOUBLE}});
}
static LogicalType RoutingType() {
    return LogicalType::STRUCT({{"min_confidence", LogicalType::DOUBLE}, {"coverage", LogicalType::DOUBLE}, {"agreement", LogicalType::DOUBLE}});
}
static LogicalType BinaryType() {
    return LogicalType::STRUCT({{"n", LogicalType::UBIGINT}, {"positives", LogicalType::UBIGINT}, {"best_threshold", LogicalType::DOUBLE},
                                {"threshold", LogicalType::DOUBLE}, {"agreement", LogicalType::DOUBLE}, {"kappa", LogicalType::DOUBLE},
                                {"precision", LogicalType::DOUBLE}, {"recall", LogicalType::DOUBLE},
                                {"calibration", LogicalType::LIST(CalibrationType())}});
}
static LogicalType ChoiceType() {
    return LogicalType::STRUCT({{"n", LogicalType::UBIGINT}, {"agreement", LogicalType::DOUBLE}, {"kappa", LogicalType::DOUBLE},
                                {"per_label", LogicalType::LIST(LabelStatsType())}, {"confusion", LogicalType::LIST(CellType())},
                                {"routing", LogicalType::LIST(RoutingType())}});
}
static LogicalType ScoreType() {
    return LogicalType::STRUCT({{"n", LogicalType::UBIGINT}, {"exact_agreement", LogicalType::DOUBLE}, {"within_one", LogicalType::DOUBLE},
                                {"mean_abs_error", LogicalType::DOUBLE}, {"weighted_kappa", LogicalType::DOUBLE},
                                {"confusion", LogicalType::LIST(CellType())}});
}

static Value Opt(const std::optional<double> &v) { return v ? Value::DOUBLE(*v) : Value(LogicalType::DOUBLE); }
static Value Count(size_t n) { return Value::UBIGINT(n); }

static Value Struct(const LogicalType &type, vector<Value> values) { return Value::STRUCT(type, std::move(values)); }

static Value CellList(const std::vector<Cell> &cells) {
    vector<Value> values;
    for (const auto &c : cells) values.push_back(Struct(CellType(), {Value(c.human), Value(c.model), Count(c.n)}));
    return Value::LIST(CellType(), std::move(values));
}

static Value ToValue(const BinaryResult &r) {
    vector<Value> bins;
    for (const auto &b : r.calibration)
        bins.push_back(Struct(CalibrationType(), {Value::DOUBLE(b.bin_low), Value::DOUBLE(b.bin_high), Count(b.n),
                                                  Value::DOUBLE(b.mean_prediction), Value::DOUBLE(b.positive_rate)}));
    return Struct(BinaryType(), {Count(r.n), Count(r.positives), Opt(r.best_threshold), Opt(r.threshold), Opt(r.agreement), Opt(r.kappa),
                                 Opt(r.precision), Opt(r.recall), Value::LIST(CalibrationType(), std::move(bins))});
}

static Value ToValue(const ChoiceResult &r) {
    vector<Value> per_label;
    for (const auto &l : r.per_label)
        per_label.push_back(Struct(LabelStatsType(), {Value(l.label), Count(l.support), Count(l.predicted), Opt(l.precision), Opt(l.recall)}));
    Value routing(LogicalType::LIST(RoutingType()));
    if (r.routing) {
        vector<Value> rows;
        for (const auto &row : *r.routing)
            rows.push_back(Struct(RoutingType(), {Value::DOUBLE(row.min_confidence), Value::DOUBLE(row.coverage), Opt(row.agreement)}));
        routing = Value::LIST(RoutingType(), std::move(rows));
    }
    return Struct(ChoiceType(), {Count(r.n), Opt(r.agreement), Opt(r.kappa), Value::LIST(LabelStatsType(), std::move(per_label)),
                                 CellList(r.confusion), std::move(routing)});
}

static Value ToValue(const ScoreResult &r) {
    return Struct(ScoreType(), {Count(r.n), Opt(r.exact_agreement), Opt(r.within_one), Opt(r.mean_abs_error), Opt(r.weighted_kappa),
                                CellList(r.confusion)});
}

// Finalize --------------------------------------------------------------------------------------------------------
// Rows are put in a canonical order first: floating-point sums in the header would otherwise depend on row order.

template <class T>
static std::vector<T> Permute(const std::vector<T> &v, const std::vector<size_t> &order) {
    std::vector<T> out;
    out.reserve(order.size());
    for (auto i : order) out.push_back(v[i]);
    return out;
}
static std::vector<bool> Permute(const std::vector<bool> &v, const std::vector<size_t> &order) {
    std::vector<bool> out;
    out.reserve(order.size());
    for (auto i : order) out.push_back(v[i]);
    return out;
}
template <class LESS>
static std::vector<size_t> Order(size_t n, LESS less) {
    std::vector<size_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), less);
    return order;
}

// NaN breaks the strict weak ordering std::sort needs, so non-finite values are rejected before sorting,
// with the header's messages.
static void RequireFinite(const std::vector<double> &values, const std::string &message) {
    for (double v : values)
        if (!std::isfinite(v)) throw std::invalid_argument(message);
}

static Value Compute(const BinaryRows &rows, bool decisions, const EvalBindData &data) {
    BinaryResult r;
    if (!decisions) RequireFinite(rows.probs, "Prediction must be between 0 and 1");
    if (decisions) {
        auto order = Order(rows.labels.size(), [&](size_t a, size_t b) {
            return std::make_pair(bool(rows.labels[a]), bool(rows.decisions[a])) < std::make_pair(bool(rows.labels[b]), bool(rows.decisions[b]));
        });
        r = EvaluateBinaryDecisions(Permute(rows.labels, order), Permute(rows.decisions, order));
    } else {
        auto order = Order(rows.labels.size(), [&](size_t a, size_t b) {
            return std::make_pair(rows.probs[a], bool(rows.labels[a])) < std::make_pair(rows.probs[b], bool(rows.labels[b]));
        });
        r = EvaluateBinary(Permute(rows.labels, order), Permute(rows.probs, order), data.threshold);
    }
    return ToValue(r);
}

static Value Compute(const ChoiceRows &rows, bool confidence, const EvalBindData &data) {
    RequireFinite(rows.confidence, "Confidence must be between 0 and 1");
    auto order = Order(rows.human.size(), [&](size_t a, size_t b) {
        if (rows.human[a] != rows.human[b]) return rows.human[a] < rows.human[b];
        if (rows.model[a] != rows.model[b]) return rows.model[a] < rows.model[b];
        return confidence && rows.confidence[a] < rows.confidence[b];
    });
    auto human = Permute(rows.human, order);
    auto model = Permute(rows.model, order);
    if (!confidence) return ToValue(EvaluateChoice(data.names, human, model));
    auto conf = Permute(rows.confidence, order);
    return ToValue(EvaluateChoice(data.names, human, model, &conf));
}

static Value Compute(const ScoreRows &rows, bool, const EvalBindData &data) {
    RequireFinite(rows.scores, "Score must be between 0 and " + std::to_string(data.names.size() - 1));
    auto order = Order(rows.human.size(), [&](size_t a, size_t b) {
        return std::tie(rows.human[a], rows.scores[a]) < std::tie(rows.human[b], rows.scores[b]);
    });
    return ToValue(EvaluateScore(data.names, Permute(rows.human, order), Permute(rows.scores, order)));
}

template <class ROWS, bool FLAG>
static void Finalize(Vector &state_vector, AggregateFinalizeInputData &input, Vector &result, idx_t count, idx_t offset) {
    auto states = state_vector.Values<State<ROWS> *>();
    auto &data = input.bind_data->template Cast<EvalBindData>();
    for (idx_t i = 0; i < count; i++) {
        auto &state = *states[i].GetValue();
        if (!state.rows) {
            FlatVector::SetNull(result, offset + i, true);
            continue;
        }
        try {
            const bool flag = FLAG || data.has_confidence;
            result.SetValue(offset + i, Compute(*state.rows, flag, data));
        } catch (const std::invalid_argument &e) {
            throw InvalidInputException("Decisions: %s", e.what());
        }
    }
}

// Registration ----------------------------------------------------------------------------------------------------

template <class ROWS>
static AggregateFunction Make(const char *name, vector<LogicalType> args, LogicalType result, aggregate_update_t update,
                              aggregate_finalize_t finalize, bind_aggregate_function_t bind) {
    AggregateFunction function(name, args, result, StateSize<ROWS>, StateInitialize<ROWS>, update, StateCombine<ROWS>, finalize,
                               FunctionNullHandling::DEFAULT_NULL_HANDLING, nullptr, bind, StateDestroy<ROWS>);
    function.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
    function.SetFallible();
    return Named(std::move(function));
}
} // namespace

void RegisterEvaluateFunctions(ExtensionLoader &loader) {
    const LogicalType B = LogicalType::BOOLEAN, D = LogicalType::DOUBLE, V = LogicalType::VARCHAR, L = LogicalType::LIST(LogicalType::VARCHAR);
    AggregateFunctionSet binary("decision_eval_binary");
    binary.AddFunction(Make<BinaryRows>("decision_eval_binary", {B, D}, BinaryType(), UpdateBinaryProb, Finalize<BinaryRows, false>, BindBinary));
    binary.AddFunction(Make<BinaryRows>("decision_eval_binary", {B, D, D}, BinaryType(), UpdateBinaryProb, Finalize<BinaryRows, false>, BindBinary));
    binary.AddFunction(Make<BinaryRows>("decision_eval_binary", {B, B}, BinaryType(), UpdateBinaryDecision, Finalize<BinaryRows, true>, BindBinary));
    RegisterDocumented<CreateAggregateFunctionInfo>(loader, std::move(binary));
    AggregateFunctionSet choice("decision_eval_choice");
    choice.AddFunction(Make<ChoiceRows>("decision_eval_choice", {V, V, L}, ChoiceType(), UpdateChoice, Finalize<ChoiceRows, false>, BindChoice));
    choice.AddFunction(Make<ChoiceRows>("decision_eval_choice", {V, V, L, D}, ChoiceType(), UpdateChoice, Finalize<ChoiceRows, false>, BindChoice));
    RegisterDocumented<CreateAggregateFunctionInfo>(loader, std::move(choice));
    AggregateFunctionSet score("decision_eval_score");
    score.AddFunction(Make<ScoreRows>("decision_eval_score", {V, D, L}, ScoreType(), UpdateScore, Finalize<ScoreRows, false>, BindScore));
    RegisterDocumented<CreateAggregateFunctionInfo>(loader, std::move(score));
}
} // namespace duckdb
