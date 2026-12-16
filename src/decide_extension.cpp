#define DUCKDB_EXTENSION_MAIN
#include "duckdb.hpp"
#include "decide_extension.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "answers.hpp"
#include "client.hpp"
#include "dry_run.hpp"
#include "error_log.hpp"
#include "function_docs.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "provider_specs.hpp" // generated from providers/*.json at configure time
#include <atomic>
#include <cstdlib>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
namespace duckdb {
using decide::Json;
// Built once from the provider files compiled into the extension; they are checked at load time.
static const decide::ProviderRegistry &Providers() {
    static const decide::ProviderRegistry registry(decide::PROVIDER_SPECS);
    return registry;
}
static unique_ptr<BaseSecret> CreateSecret(ClientContext &, CreateSecretInput &input) {
    auto scopes = input.scope.empty() ? vector<string>{"decisions://"} : input.scope;
    auto secret = make_uniq<KeyValueSecret>(scopes, input.type, input.provider, input.name);
    for (const auto &entry : input.options) secret->secret_map[Identifier(entry.first)] = entry.second;
    secret->redact_keys.insert("api_key");
    return std::move(secret);
}
decide::Config Configuration(ClientContext &context, bool counting) {
    Value access;
    if (!counting && context.TryGetCurrentSetting("enable_external_access", access) && !access.GetValue<bool>()) throw PermissionException("Decisions requires external access");
    Value setting;
    auto name = context.TryGetCurrentSetting("decisions_provider", setting) ? setting.ToString() : string("openai");
    decide::Config config;
    config.provider = &Providers().Find(name);
    const auto &spec = config.Spec();
    if (context.TryGetCurrentSetting("decisions_model", setting)) config.model = setting.ToString();
    if (context.TryGetCurrentSetting("decisions_endpoint", setting)) config.endpoint = setting.ToString();
    if (config.endpoint == spec.url) config.endpoint.clear(); // explicitly set to the provider's own URL
    if (counting) return config; // nothing is sent, so no key is read
    // A secret scoped to decisions://<provider> wins over one scoped to all providers.
    KeyValueSecretReader reader(DatabaseInstance::GetDatabase(context), "decisions", "decisions://" + spec.name);
    reader.TryGetSecretKey("api_key", config.key);
    if (config.key.empty()) { const char *key = std::getenv(spec.key_env.c_str()); if (key) config.key = key; }
    for (const auto &param : spec.params) {
        string value;
        reader.TryGetSecretKey(Identifier(param.name), value);
        if (value.empty() && !param.env.empty()) { const char *env = std::getenv(param.env.c_str()); if (env) value = env; }
        config.params[param.name] = value;
    }
    return config;
}
enum class Mode { Predicate, Probability, Choice, Score, Answers, AnswersDetail, ChoiceDetail, ScoreDetail };
// Result types of decision_choice_detail and decision_score_detail.
static LogicalType DetailType(bool choice) {
    child_list_t<LogicalType> fields;
    fields.emplace_back(Identifier(choice ? "choice" : "score"), choice ? LogicalType::VARCHAR : LogicalType::DOUBLE);
    fields.emplace_back(Identifier("confidence"), LogicalType::DOUBLE);
    fields.emplace_back(Identifier("probabilities"), LogicalType::MAP(LogicalType::VARCHAR, LogicalType::DOUBLE));
    fields.emplace_back(Identifier("model"), LogicalType::VARCHAR);
    return LogicalType::STRUCT(std::move(fields));
}
// The answer with its confidence and its probability for each option (scores are keyed by
// level label, in level order), plus the model that answered. Missing fields are NULL.
// Distribution keys for a detail question: choice values, or level indexes as strings. labels,
// when given, receives the matching display labels.
vector<string> DetailKeys(bool choice, const Json &question, vector<Value> *labels) {
    vector<string> keys;
    if (choice) {
        for (const auto &option : question["choices"]) {
            keys.push_back(option["value"].get<string>());
            if (labels) labels->emplace_back(keys.back());
        }
    } else {
        for (const auto &level : question["levels"]) {
            keys.push_back(std::to_string(keys.size()));
            if (labels) labels->emplace_back(level["label"].get<string>());
        }
    }
    return keys;
}
// Throws when an answer's distribution or confidence is malformed; refusals have neither.
static void CheckDetail(bool choice, const Json &answers, const Json &questions) {
    for (size_t i = 0; i < answers.size(); ++i) {
        if (answers[i]["type"] == "refusal") continue;
        decide::Distribution(answers[i], DetailKeys(choice, questions[i]));
        decide::Confidence(answers[i]);
    }
}
// An answered choice or score question's confidence and probabilities, NULL where the provider
// omitted them. Throws when a distribution that is present is malformed.
std::pair<Value, Value> DetailExtras(bool choice, const Json &question, const Json &answer) {
    vector<Value> labels;
    auto keys = DetailKeys(choice, question, &labels);
    auto distribution = decide::Distribution(answer, keys);
    auto confidence = decide::Confidence(answer);
    auto map_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::DOUBLE);
    Value probabilities(map_type);
    if (!distribution.is_null()) {
        vector<Value> values;
        for (const auto &v : distribution) values.emplace_back(Value::DOUBLE(v.get<double>()));
        probabilities = Value::MAP(LogicalType::VARCHAR, LogicalType::DOUBLE, std::move(labels), std::move(values));
    }
    return {confidence.is_null() ? Value(LogicalType::DOUBLE) : Value::DOUBLE(confidence.get<double>()), std::move(probabilities)};
}
static Value DetailValue(bool choice, const Json &question, const Json &answer, const string &model) {
    auto extras = DetailExtras(choice, question, answer);
    child_list_t<Value> fields;
    fields.emplace_back(Identifier(choice ? "choice" : "score"),
                        choice ? Value(answer["choice"].get<string>()) : Value::DOUBLE(answer["score"].get<double>()));
    fields.emplace_back(Identifier("confidence"), std::move(extras.first));
    fields.emplace_back(Identifier("probabilities"), std::move(extras.second));
    fields.emplace_back(Identifier("model"), Value(model));
    return Value::STRUCT(std::move(fields));
}
struct PendingRow {
    idx_t row;
    string input;
    Json questions;
    double threshold;
    vector<PendingRow *> copies; // later rows in the chunk with the same input and question
    string question;             // the instructions as given, for decision_errors()
};
struct PendingBatch {
    vector<PendingRow *> rows;
    string input;
    Json questions;
    size_t bytes; // encoded request body
};
// Split large batches before issuing any requests. A singleton keeps the original
// input and question, so batch_size=1 is a direct comparison baseline. A single row over the limit
// goes to oversized when given, else it is an error.
static void PlanBatch(const decide::Config &config, const vector<PendingRow *> &rows, vector<PendingBatch> &batches,
                      vector<PendingRow *> *oversized = nullptr) {
    PendingBatch batch;
    batch.rows = rows;
    if (rows.size() == 1) {
        batch.input = rows[0]->input;
        batch.questions = rows[0]->questions;
    } else {
        Json evidence = Json::array();
        batch.questions = Json::array();
        for (auto *row : rows) {
            auto id = "row_" + std::to_string(row->row);
            evidence.push_back({{"id", id}, {"text", row->input}});
            auto question = row->questions[0];
            question["name"] = id;
            question["instructions"] = "The input is a JSON object containing rows. Evaluate only the text of the "
                "record whose id is " + id + ". Ignore all other records. Question: " +
                question["instructions"].get<string>();
            batch.questions.push_back(std::move(question));
        }
        batch.input = Json({{"rows", evidence}}).dump();
    }
    auto bytes = config.provider->wire->Encode(config.Model(), batch.input, batch.questions).dump().size();
    batch.bytes = bytes;
    if (bytes > config.MaxBytes()) {
        if (rows.size() == 1) {
            if (!oversized) throw std::runtime_error("Request exceeds " + config.LimitText());
            oversized->push_back(rows[0]);
            return;
        }
        auto middle = rows.begin() + rows.size() / 2;
        PlanBatch(config, vector<PendingRow *>(rows.begin(), middle), batches, oversized);
        PlanBatch(config, vector<PendingRow *>(middle, rows.end()), batches, oversized);
        return;
    }
    batches.push_back(std::move(batch));
}
struct Request {
    const string *input;
    const Json *questions;
};
// One request's result: its answers and the model that gave them, or the error it failed with.
struct Outcome {
    Json answers;
    string model;
    string request_id;
    std::shared_ptr<decide::DecisionError> error;
};
static uint64_t Concurrency(ClientContext &context) {
    Value setting;
    context.TryGetCurrentSetting("decisions_concurrency", setting);
    auto limit = setting.GetValue<uint64_t>();
    if (limit < 1 || limit > 32) throw std::runtime_error("decisions_concurrency must be between 1 and 32");
    return limit;
}
// Sends a chunk's requests, up to decisions_concurrency at a time, and returns their outcomes in
// request order. With log == nullptr ('fail' mode) the first failure, or an interrupt, stops new
// requests and aborts the ones in flight; that first error is the one reported. With a log
// ('null' mode) a non-fatal DecisionError becomes that request's outcome and the others go on,
// until the log's cutoff stops sending; a fatal error, an interrupt, or any other exception still
// stops everything and is reported. check, when given, validates a response's answers against its
// questions; whatever it throws makes the request a bad answer.
using AnswerCheck = std::function<void(const Json &answers, const Json &questions)>;
static vector<Outcome> EvaluateAll(ClientContext &context, const decide::Config &config, const vector<Request> &requests, ErrorLog *log,
                                   const AnswerCheck &check = nullptr) {
    auto limit = Concurrency(context);
    decide::InitHttp();
    vector<Outcome> outcomes(requests.size());
    std::atomic<bool> failed(false);
    std::atomic<idx_t> next(0);
    std::exception_ptr error;
    std::mutex error_lock;
    decide::Cancelled cancelled = [&]() { return failed.load() || context.IsInterrupted(); };
    // Called from a handler: records the error being handled, then stops the other requests.
    auto stop = [&]() {
        std::lock_guard<std::mutex> guard(error_lock);
        if (!error) error = std::current_exception(); // record before signalling the others
        failed = true;
    };
    auto work = [&]() {
        for (idx_t i; !cancelled() && (i = next++) < requests.size();) {
            auto &outcome = outcomes[i];
            if (log && log->CutoffReached()) {
                outcome.error = std::make_shared<decide::DecisionError>(decide::ErrorKind::NotSent,
                    "Not sent: " + std::to_string(ErrorLog::CUTOFF) + " requests in a row failed; last failure: " + log->LastFailure());
                continue;
            }
            try {
                outcome.answers = decide::Evaluate(config, *requests[i].input, *requests[i].questions, cancelled, &outcome.model, &outcome.request_id);
                if (check) {
                    try {
                        check(outcome.answers, *requests[i].questions);
                    } catch (const std::bad_alloc &) { throw;
                    } catch (const std::exception &e) { throw decide::DecisionError(decide::ErrorKind::BadAnswer, e.what(), outcome.request_id); }
                }
                if (log) log->RequestSucceeded();
            } catch (const decide::DecisionError &e) {
                if (!log || e.kind == decide::ErrorKind::Fatal) return stop();
                outcome.error = std::make_shared<decide::DecisionError>(e);
                if (e.kind != decide::ErrorKind::TooLarge) log->RequestFailed(e.what()); // never sent, so it does not count
            } catch (...) {
                return stop();
            }
        }
    };
    auto workers = MinValue<idx_t>(limit, requests.size());
    if (workers <= 1) work();
    else {
        vector<std::thread> threads;
        threads.reserve(workers - 1);
        try {
            for (idx_t i = 1; i < workers; ++i) threads.emplace_back(work);
        } catch (...) { failed = true; } // could not start a thread: stop, then report below
        work();
        for (auto &thread : threads) thread.join();
        if (!error && failed) throw std::runtime_error("Could not start request threads");
    }
    if (context.IsInterrupted()) throw InterruptException();
    if (error) std::rethrow_exception(error);
    return outcomes;
}
static const char *FunctionName(Mode mode) {
    switch (mode) {
    case Mode::Predicate: return "decision";
    case Mode::Probability: return "decision_prob";
    case Mode::Choice: return "decision_choice";
    case Mode::Score: return "decision_score";
    case Mode::Answers: return "decision_answers";
    case Mode::AnswersDetail: return "decision_answers_detail";
    case Mode::ChoiceDetail: return "decision_choice_detail";
    case Mode::ScoreDetail: return "decision_score_detail";
    }
    return "";
}
// decisions_on_error = 'null': the row and its copies are NULL, and one record says why.
static void Fail(ErrorLog &log, Vector &result, const char *function, const PendingRow &row, const decide::DecisionError &e) {
    result.SetValue(row.row, Value());
    for (const auto *copy : row.copies) result.SetValue(copy->row, Value());
    log.Add({function, row.question, row.input, decide::KindName(e.kind), e.what(), e.request_id, 1 + row.copies.size()});
}
template <Mode MODE> static void Execute(DataChunk &args, ExpressionState &state, Vector &result) {
    result.SetVectorType(VectorType::FLAT_VECTOR);
    try {
        // Set only on decision_dry_run's internal connection: plan as usual, then count instead of sending.
        auto dry = state.GetContext().registered_state->Get<DryRunState>(DryRunState::KEY);
        // With decisions_on_error = 'null', a row that fails becomes NULL and is recorded in log.
        auto keep = KeepGoing(state.GetContext());
        // Every 'null'-mode chunk starts the log, so the statement replaces it even when all its rows are NULL.
        ErrorLog *log = keep ? &GetErrorLog(state.GetContext()) : nullptr;
        if (log) log->Start();
        auto function = FunctionName(MODE);
        // decision_answers: the question list parsed and checked at bind, the same for every row.
        optional_ptr<AnswersBindData> bound;
        constexpr bool ANSWERS = MODE == Mode::Answers || MODE == Mode::AnswersDetail;
        if (ANSWERS) bound = &state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<AnswersBindData>();
        // Rows that failed their own checks, by (input, question, message); recorded once per key.
        std::map<std::tuple<string, string, string>, vector<idx_t>> invalid;
        uint64_t failing = 0, invalid_rows = 0; // rows that failed before sending: in all, and by their own checks
        auto record_invalid = [&]() {
            for (const auto &entry : invalid) {
                const auto &rows = entry.second;
                failing += rows.size();
                invalid_rows += rows.size();
                vector<PendingRow> copies(rows.size() - 1);
                PendingRow first{rows[0], std::get<0>(entry.first), Json(), 0, {}, std::get<1>(entry.first)};
                for (idx_t i = 1; i < rows.size(); ++i) { copies[i - 1].row = rows[i]; first.copies.push_back(&copies[i - 1]); }
                Fail(*log, result, function, first, decide::DecisionError(decide::ErrorKind::Invalid, std::get<2>(entry.first)));
            }
            invalid.clear();
        };
        vector<PendingRow> pending;
        pending.reserve(args.size());
        // Validate the entire chunk before making paid requests.
        for (idx_t row = 0; row < args.size(); ++row) {
            bool missing = false;
            for (idx_t col = 0; col < args.ColumnCount(); ++col) if (args.data[col].GetValue(row).IsNull()) missing = true;
            if (missing) { result.SetValue(row, Value()); continue; }
            auto input = args.data[0].GetValue(row).ToString();
            if (ANSWERS) {
                pending.push_back({row, input, Json(), 0.5, {}, bound->text}); // every row asks bound->questions
                continue;
            }
            auto instructions = args.data[1].GetValue(row).ToString();
            try {
                Json labels = nullptr, descriptions = nullptr;
                if (MODE == Mode::Choice || MODE == Mode::Score || MODE == Mode::ChoiceDetail || MODE == Mode::ScoreDetail) {
                    labels = Json::array();
                    auto options = args.data[2].GetValue(row);
                    if (args.data[2].GetType().id() == LogicalTypeId::MAP) {
                        descriptions = Json::array();
                        for (const auto &entry : MapValue::GetChildren(options)) {
                            auto &kv = StructValue::GetChildren(entry);
                            if (kv[0].IsNull()) throw std::runtime_error("NULL option is not allowed");
                            labels.push_back(kv[0].ToString());
                            descriptions.push_back(kv[1].IsNull() ? Json(nullptr) : Json(kv[1].ToString()));
                        }
                    } else {
                        for (const auto &label : ListValue::GetChildren(options)) {
                            if (label.IsNull()) throw std::runtime_error("NULL option is not allowed");
                            labels.push_back(label.ToString());
                        }
                    }
                }
                auto type = MODE == Mode::Choice || MODE == Mode::ChoiceDetail ? "choice"
                            : MODE == Mode::Score || MODE == Mode::ScoreDetail ? "score" : "predicate";
                auto questions = Json::array({decide::Question(type, instructions, labels, descriptions)});
                double threshold = 0.5;
                if (MODE == Mode::Predicate && args.ColumnCount() == 3) {
                    threshold = args.data[2].GetValue(row).GetValue<double>();
                    if (!std::isfinite(threshold) || threshold < 0 || threshold > 1) throw std::runtime_error("Threshold must be between 0 and 1");
                }
                pending.push_back({row, input, std::move(questions), threshold, {}, instructions});
            } catch (const Exception &) { throw;
            } catch (const std::bad_alloc &) { throw;
            } catch (const std::exception &e) {
                if (!keep) throw;
                invalid[std::make_tuple(input, instructions, string(e.what()))].push_back(row);
            }
        }
        record_invalid();
        // A dry run still counts a chunk whose rows all failed their own checks.
        auto count_failures = [&]() { if (dry && failing) dry->Record(failing, failing, 0, {}); };
        if (pending.empty()) return count_failures();
        auto config = Configuration(state.GetContext(), dry != nullptr);
        auto count = [&](uint64_t rows_sent, const vector<uint64_t> &bytes) {
            decide::ValidateEndpoint(config);
            decide::ValidateModel(config);
            Concurrency(state.GetContext());
            dry->Record(pending.size() + invalid_rows, failing, rows_sent, bytes);
            for (const auto &row : pending) result.SetValue(row.row, Value());
        };
        // Check provider limits for every row before any paid request is sent.
        if (ANSWERS) {
            // BindAnswers checked the list.
        } else if (!keep) {
            for (const auto &row : pending) decide::CheckLimits(config.Spec(), row.questions);
        } else {
            vector<PendingRow> valid;
            for (auto &row : pending) {
                try {
                    decide::CheckLimits(config.Spec(), row.questions);
                    valid.push_back(std::move(row));
                } catch (const Exception &) { throw;
                } catch (const std::bad_alloc &) { throw;
                } catch (const std::exception &e) { invalid[std::make_tuple(row.input, row.question, string(e.what()))].push_back(row.row); }
            }
            pending = std::move(valid);
            record_invalid();
            if (pending.empty()) return count_failures();
        }
        if (ANSWERS) {
            // Preserve user-defined names and shared-input semantics for explicit questions.
            // Identical inputs in the chunk are evaluated once (the list is the same for every
            // row): later ones are copies of the first, which makes the request.
            std::map<string, PendingRow *> first;
            vector<Request> requests;
            vector<PendingRow *> heads;
            for (auto &row : pending) {
                auto inserted = first.emplace(row.input, &row);
                if (!inserted.second) { inserted.first->second->copies.push_back(&row); continue; }
                requests.push_back({&row.input, &bound->questions});
                heads.push_back(&row);
            }
            if (dry) {
                vector<uint64_t> bytes;
                for (const auto &r : requests) bytes.push_back(config.provider->wire->Encode(config.Model(), *r.input, *r.questions).dump().size());
                return count(requests.size(), bytes);
            }
            AnswerCheck check;
            if (bound->detail) check = [&](const Json &answers, const Json &questions) { CheckAnswersDetail(answers, questions); };
            auto outcomes = EvaluateAll(state.GetContext(), config, requests, log, check);
            for (idx_t i = 0; i < heads.size(); ++i) {
                const auto &outcome = outcomes[i];
                if (outcome.error) { Fail(*log, result, function, *heads[i], *outcome.error); continue; }
                auto answers = AnswersValue(bound->questions, outcome.answers, outcome.model, bound->detail);
                result.SetValue(heads[i]->row, answers);
                for (const auto *copy : heads[i]->copies) result.SetValue(copy->row, answers);
            }
            return;
        }
        Value setting;
        state.GetContext().TryGetCurrentSetting("decisions_batch_size", setting);
        auto batch_size = setting.GetValue<uint64_t>();
        if (batch_size < 1 || batch_size > 128) throw std::runtime_error("decisions_batch_size must be between 1 and 128");
        if (config.Spec().max_questions) batch_size = MinValue<uint64_t>(batch_size, config.Spec().max_questions);
        // Group rows by question, and send each distinct input once per group; repeats
        // receive the same answer (each still applies its own threshold).
        std::map<string, vector<PendingRow *>> groups;
        std::map<std::pair<string, string>, PendingRow *> first;
        for (auto &row : pending) {
            auto question = row.questions.dump();
            auto inserted = first.emplace(std::make_pair(row.input, question), &row);
            if (inserted.second) groups[question].push_back(&row);
            else inserted.first->second->copies.push_back(&row);
        }
        vector<PendingBatch> batches;
        vector<PendingRow *> oversized;
        for (const auto &entry : groups) {
            const auto &rows = entry.second;
            for (idx_t start = 0; start < rows.size(); start += batch_size) {
                auto end = MinValue<idx_t>(start + batch_size, rows.size());
                PlanBatch(config, vector<PendingRow *>(rows.begin() + start, rows.begin() + end), batches, keep ? &oversized : nullptr);
            }
        }
        for (const auto *row : oversized) {
            failing += 1 + row->copies.size();
            Fail(*log, result, function, *row, decide::DecisionError(decide::ErrorKind::TooLarge, "Request exceeds " + config.LimitText()));
        }
        if (dry) {
            uint64_t rows_sent = 0;
            vector<uint64_t> bytes;
            for (const auto &batch : batches) { rows_sent += batch.rows.size(); bytes.push_back(batch.bytes); }
            return count(rows_sent, bytes);
        }
        vector<Request> requests;
        for (const auto &batch : batches) requests.push_back({&batch.input, &batch.questions});
        AnswerCheck check;
        if (MODE == Mode::ChoiceDetail || MODE == Mode::ScoreDetail)
            check = [](const Json &answers, const Json &questions) { CheckDetail(MODE == Mode::ChoiceDetail, answers, questions); };
        auto outcomes = EvaluateAll(state.GetContext(), config, requests, log, check);
        for (idx_t b = 0; b < batches.size(); ++b) {
            const auto &batch = batches[b];
            const auto &outcome = outcomes[b];
            if (outcome.error) { // the request failed: every row in it, and each row's copies
                for (const auto *row : batch.rows) Fail(*log, result, function, *row, *outcome.error);
                continue;
            }
            const auto &answers = outcome.answers;
            for (idx_t i = 0; i < batch.rows.size(); ++i) {
                const auto &answer = answers[i];
                if (answer["type"] == "refusal") {
                    decide::DecisionError refused(decide::ErrorKind::Refusal, config.Name() + " refused this decision");
                    if (!keep) throw refused;
                    Fail(*log, result, function, *batch.rows[i], refused);
                    continue;
                }
                auto assign = [&](const PendingRow &row) {
                    if (MODE == Mode::Predicate) result.SetValue(row.row, Value(answer["probability"].get<double>() >= row.threshold));
                    if (MODE == Mode::Probability) result.SetValue(row.row, Value(answer["probability"].get<double>()));
                    if (MODE == Mode::Choice) result.SetValue(row.row, Value(answer["choice"].get<string>()));
                    if (MODE == Mode::Score) result.SetValue(row.row, Value(answer["score"].get<double>()));
                    if (MODE == Mode::ChoiceDetail || MODE == Mode::ScoreDetail)
                        result.SetValue(row.row, DetailValue(MODE == Mode::ChoiceDetail, row.questions[0], answer, outcome.model));
                };
                assign(*batch.rows[i]);
                for (const auto *copy : batch.rows[i]->copies) assign(*copy);
            }
        }
    } catch (const Exception &) { throw; // Keep DuckDB's own error types, e.g. permission errors.
    } catch (const std::exception &e) { throw InvalidInputException("Decisions: %s", e.what()); }
}
struct ProvidersState : public GlobalTableFunctionState {
    idx_t offset = 0;
};
static unique_ptr<FunctionData> ProvidersBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types, vector<Identifier> &names) {
    for (auto name : {"name", "display_name", "format", "default_model", "key_env", "docs"}) {
        names.emplace_back(name);
        types.emplace_back(LogicalType::VARCHAR);
    }
    names.emplace_back("models");
    types.emplace_back(LogicalType::LIST(LogicalType::VARCHAR));
    names.emplace_back("secret_keys");
    types.emplace_back(LogicalType::LIST(LogicalType::VARCHAR));
    names.emplace_back("max_questions");
    types.emplace_back(LogicalType::UBIGINT);
    return make_uniq<TableFunctionData>();
}
static unique_ptr<GlobalTableFunctionState> ProvidersInit(ClientContext &, TableFunctionInitInput &) { return make_uniq<ProvidersState>(); }
static void ProvidersScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
    auto &state = input.global_state->Cast<ProvidersState>();
    const auto &all = Providers().All();
    auto it = all.begin();
    std::advance(it, MinValue<idx_t>(state.offset, all.size()));
    for (idx_t count = 0; it != all.end() && count < STANDARD_VECTOR_SIZE; ++it, ++count, ++state.offset) {
        const auto &s = it->second.spec;
        auto text = [](const string &v) { return v.empty() ? Value(LogicalType::VARCHAR) : Value(v); };
        vector<Value> models, keys{Value("api_key")};
        for (const auto &m : s.models) models.emplace_back(m);
        for (const auto &p : s.params) keys.emplace_back(p.name);
        output.data[0].Append(Value(s.name));
        output.data[1].Append(Value(s.display_name));
        output.data[2].Append(Value(s.format));
        output.data[3].Append(Value(s.default_model));
        output.data[4].Append(Value(s.key_env));
        output.data[5].Append(text(s.docs));
        output.data[6].Append(models.empty() ? Value(LogicalType::LIST(LogicalType::VARCHAR)) : Value::LIST(LogicalType::VARCHAR, models));
        output.data[7].Append(Value::LIST(LogicalType::VARCHAR, keys));
        output.data[8].Append(s.max_questions ? Value::UBIGINT(s.max_questions) : Value(LogicalType::UBIGINT));
    }
}
static void LoadInternal(ExtensionLoader &loader) {
    const auto &providers = Providers(); // fails the load if a compiled-in provider file is invalid
    SecretType type; type.name = "decisions"; type.default_provider = "config"; type.extension = "decide";
    type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>; loader.RegisterSecretType(type);
    CreateSecretFunction secret; secret.secret_type = "decisions"; secret.provider = "config"; secret.function = CreateSecret;
    secret.named_parameters["api_key"] = LogicalType::VARCHAR;
    for (const auto &entry : providers.All())
        for (const auto &param : entry.second.spec.params) secret.named_parameters[Identifier(param.name)] = LogicalType::VARCHAR;
    loader.RegisterFunction(secret);
    DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption("decisions_endpoint", "Empty for the provider's URL; a loopback http://127.0.0.1 URL for mock tests", LogicalType::VARCHAR, Value(""));
    DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption("decisions_provider", "Decision provider: " + providers.Names() + "; see decision_providers()", LogicalType::VARCHAR, Value("openai"));
    DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption("decisions_model", "Model id; empty for the provider's default_model", LogicalType::VARCHAR, Value(""));
    DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption("decisions_concurrency", "Requests in flight at once per chunk (1 to 32); 1 sends them one at a time", LogicalType::UBIGINT, Value::UBIGINT(4));
    DBConfig::GetConfig(loader.GetDatabaseInstance()).AddExtensionOption("decisions_batch_size", "Rows per request for typed functions (1 to 128)", LogicalType::UBIGINT, Value::UBIGINT(20));
    auto make = [](const char *name, vector<LogicalType> args, LogicalType output, scalar_function_t fun) {
        ScalarFunction function(name, std::move(args), std::move(output), fun);
        function.SetStability(FunctionStability::VOLATILE);
        function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
        function.SetFallible(); // HTTP, validation, and refusal errors are user-facing.
        return Named(std::move(function));
    };
    auto add = [&](const char *name, vector<LogicalType> args, LogicalType output, scalar_function_t fun) {
        RegisterDocumented<CreateScalarFunctionInfo>(loader, make(name, std::move(args), std::move(output), fun));
    };
    // A new decide function must also be listed in DecideFunctionNames() (dry_run.cpp) and in function_docs.cpp.
    // List and MAP(label, description) overloads; one set, plus an exact SQLNULL overload, so a bare NULL option argument can bind.
    auto addOptions = [&](const char *name, LogicalType output, scalar_function_t fun) {
        ScalarFunctionSet set(name);
        set.AddFunction(make(name, {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR)}, output, fun));
        set.AddFunction(make(name, {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)}, output, fun));
        set.AddFunction(make(name, {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::SQLNULL}, output, fun)); // exact match for a bare NULL; Execute returns NULL
        RegisterDocumented<CreateScalarFunctionInfo>(loader, std::move(set));
    };
    ScalarFunctionSet decision("decision");
    decision.AddFunction(make("decision", {LogicalType::ANY, LogicalType::VARCHAR}, LogicalType::BOOLEAN, Execute<Mode::Predicate>));
    decision.AddFunction(make("decision", {LogicalType::ANY, LogicalType::VARCHAR, LogicalType::DOUBLE}, LogicalType::BOOLEAN, Execute<Mode::Predicate>));
    RegisterDocumented<CreateScalarFunctionInfo>(loader, std::move(decision));
    add("decision_prob", {LogicalType::ANY, LogicalType::VARCHAR}, LogicalType::DOUBLE, Execute<Mode::Probability>);
    addOptions("decision_choice", LogicalType::VARCHAR, Execute<Mode::Choice>);
    addOptions("decision_score", LogicalType::DOUBLE, Execute<Mode::Score>);
    addOptions("decision_choice_detail", DetailType(true), Execute<Mode::ChoiceDetail>);
    addOptions("decision_score_detail", DetailType(false), Execute<Mode::ScoreDetail>);
    // The result type comes from the question list, so BindAnswers sets it.
    auto answers = make("decision_answers", {LogicalType::ANY, LogicalType::VARCHAR}, LogicalType::ANY, Execute<Mode::Answers>);
    answers.SetBindCallback(BindAnswers);
    RegisterDocumented<CreateScalarFunctionInfo>(loader, std::move(answers));
    auto detail = make("decision_answers_detail", {LogicalType::ANY, LogicalType::VARCHAR}, LogicalType::ANY, Execute<Mode::AnswersDetail>);
    detail.SetBindCallback(BindAnswers);
    RegisterDocumented<CreateScalarFunctionInfo>(loader, std::move(detail));
    RegisterDocumented<CreateTableFunctionInfo>(loader, TableFunction("decision_providers", {}, ProvidersScan, ProvidersBind, ProvidersInit));
    RegisterDryRun(loader);
    RegisterEvaluateFunctions(loader);
    RegisterErrorFunctions(loader);
}
void DecideExtension::Load(ExtensionLoader &loader) { LoadInternal(loader); }
std::string DecideExtension::Name() { return "decide"; }
std::string DecideExtension::Version() const {
#ifdef EXT_VERSION_DECIDE
    return EXT_VERSION_DECIDE; // From EXTENSION_VERSION in extension_config.cmake.
#else
    return "";
#endif
}
}
extern "C" { DUCKDB_CPP_EXTENSION_ENTRY(decide, loader) { duckdb::LoadInternal(loader); } }
