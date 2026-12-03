#include "answers.hpp"
#include "client.hpp"
#include "dry_run.hpp"
namespace duckdb {
unique_ptr<FunctionData> AnswersBindData::Copy() const { return make_uniq<AnswersBindData>(text, questions, detail); }
bool AnswersBindData::Equals(const FunctionData &other) const {
    const auto &o = other.Cast<AnswersBindData>();
    return text == o.text && detail == o.detail;
}
// Choice values and level labels become VARCHAR answers and MAP keys, so each must be a nonempty, unique string.
static void CheckOptions(const string &name, const Json &options, const char *noun, const char *key) {
    vector<string> seen;
    for (const auto &o : options) {
        if (!o.is_object() || !o.contains(key) || !o[key].is_string() || o[key].get<string>().empty())
            throw std::runtime_error("Question '" + name + "': each " + noun + " needs a nonempty string \"" + key + "\"");
        if (o.contains("description") && !o["description"].is_string() && !o["description"].is_null())
            throw std::runtime_error("Question '" + name + "': a description must be a string");
        auto value = o[key].get<string>();
        for (const auto &earlier : seen)
            if (earlier == value) throw std::runtime_error("Question '" + name + "': " + noun + " " + (string(key) == "value" ? "values" : "labels") + " must be unique: '" + value + "'");
        seen.push_back(value);
    }
}
void CheckAnswerList(const Json &questions) {
    vector<string> seen;
    for (const auto &q : questions) {
        if (!q.contains("name")) throw std::runtime_error("Every question needs a name");
        if (!q["name"].is_string() || q["name"].get<string>().empty()) throw std::runtime_error("Every question needs a string name");
        auto name = q["name"].get<string>();
        if (StringUtil::CIEquals(name, "_refused") || StringUtil::CIEquals(name, "_model")) throw std::runtime_error("Question name '" + name + "' is reserved");
        for (const auto &earlier : seen)
            if (StringUtil::CIEquals(earlier, name)) throw std::runtime_error("Question names must be unique ignoring case: '" + earlier + "' and '" + name + "'");
        seen.push_back(name);
        if (q["type"] == "choice") CheckOptions(name, q["choices"], "choice", "value");
        if (q["type"] == "score") CheckOptions(name, q["levels"], "level", "label");
    }
}
static LogicalType PlainType(const Json &question) {
    return question["type"] == "choice" ? LogicalType::VARCHAR : LogicalType::DOUBLE;
}
static LogicalType MapType() { return LogicalType::MAP(LogicalType::VARCHAR, LogicalType::DOUBLE); }
// A question's field in decision_answers_detail: the answer, its confidence and probabilities, and whether it was refused.
static LogicalType DetailFieldType(const Json &question) {
    child_list_t<LogicalType> fields;
    if (question["type"] == "predicate") fields.emplace_back(Identifier("probability"), LogicalType::DOUBLE);
    else {
        bool choice = question["type"] == "choice";
        fields.emplace_back(Identifier(choice ? "choice" : "score"), PlainType(question));
        fields.emplace_back(Identifier("confidence"), LogicalType::DOUBLE);
        fields.emplace_back(Identifier("probabilities"), MapType());
    }
    fields.emplace_back(Identifier("refused"), LogicalType::BOOLEAN);
    return LogicalType::STRUCT(std::move(fields));
}
void CheckAnswersDetail(const Json &answers, const Json &questions) {
    for (size_t i = 0; i < answers.size(); ++i) {
        if (answers[i]["type"] == "refusal" || questions[i]["type"] == "predicate") continue;
        DetailExtras(questions[i]["type"] == "choice", questions[i], answers[i]);
    }
}
LogicalType AnswersType(const Json &questions, bool detail) {
    child_list_t<LogicalType> fields;
    if (detail) {
        for (const auto &q : questions) fields.emplace_back(Identifier(q["name"].get<string>()), DetailFieldType(q));
        fields.emplace_back(Identifier("_model"), LogicalType::VARCHAR);
        return LogicalType::STRUCT(std::move(fields));
    }
    for (const auto &q : questions) fields.emplace_back(Identifier(q["name"].get<string>()), PlainType(q));
    fields.emplace_back(Identifier("_refused"), LogicalType::LIST(LogicalType::VARCHAR));
    return LogicalType::STRUCT(std::move(fields));
}
// A refused question's field: refused = true and every other field NULL.
static Value DetailFieldValue(const Json &q, const Json &a) {
    bool refusal = a["type"] == "refusal";
    child_list_t<Value> fields;
    if (q["type"] == "predicate") {
        fields.emplace_back(Identifier("probability"), refusal ? Value(LogicalType::DOUBLE) : Value::DOUBLE(a["probability"].get<double>()));
    } else {
        bool choice = q["type"] == "choice";
        Value answer(PlainType(q)), confidence(LogicalType::DOUBLE), probabilities(MapType());
        if (!refusal) {
            answer = choice ? Value(a["choice"].get<string>()) : Value::DOUBLE(a["score"].get<double>());
            auto extras = DetailExtras(choice, q, a);
            confidence = std::move(extras.first);
            probabilities = std::move(extras.second);
        }
        fields.emplace_back(Identifier(choice ? "choice" : "score"), std::move(answer));
        fields.emplace_back(Identifier("confidence"), std::move(confidence));
        fields.emplace_back(Identifier("probabilities"), std::move(probabilities));
    }
    fields.emplace_back(Identifier("refused"), Value::BOOLEAN(refusal));
    return Value::STRUCT(std::move(fields));
}
Value AnswersValue(const Json &questions, const Json &answers, const string &model, bool detail) {
    if (detail) {
        child_list_t<Value> fields;
        for (size_t i = 0; i < questions.size(); ++i) fields.emplace_back(Identifier(questions[i]["name"].get<string>()), DetailFieldValue(questions[i], answers[i]));
        fields.emplace_back(Identifier("_model"), Value(model));
        return Value::STRUCT(std::move(fields));
    }
    child_list_t<Value> fields;
    vector<Value> refused;
    for (size_t i = 0; i < questions.size(); ++i) {
        const auto &q = questions[i];
        const auto &a = answers[i];
        auto name = q["name"].get<string>();
        Value value(PlainType(q));
        if (a["type"] == "refusal") refused.emplace_back(name);
        else if (q["type"] == "predicate") value = Value::DOUBLE(a["probability"].get<double>());
        else if (q["type"] == "choice") value = Value(a["choice"].get<string>());
        else value = Value::DOUBLE(a["score"].get<double>());
        fields.emplace_back(Identifier(name), std::move(value));
    }
    fields.emplace_back(Identifier("_refused"), Value::LIST(LogicalType::VARCHAR, std::move(refused)));
    return Value::STRUCT(std::move(fields));
}
unique_ptr<FunctionData> BindAnswers(BindScalarFunctionInput &input) {
    auto &function = input.GetBoundFunction();
    const auto &name = function.GetName().GetIdentifierName();
    bool detail = name == "decision_answers_detail";
    // A parameter or a per-row value has no value yet, so it cannot give the result its fields.
    auto list = input.TryGetConstant(1);
    if (!list) throw BinderException("%s needs a constant question list, because each question becomes a field of the result", name);
    if (list->IsNull()) throw BinderException("%s needs a question list, not NULL", name);
    auto text = list->ToString();
    Json questions;
    try {
        questions = Json::parse(text);
        decide::CheckQuestions(questions);
        CheckAnswerList(questions);
        // Only the provider and model: bind needs no key or endpoint. These check the provider active
        // at bind; Evaluate re-checks at send time if the provider changed before EXECUTE.
        auto config = Configuration(input.GetClientContext(), true);
        decide::CheckLimits(config.Spec(), questions);
        config.provider->wire->Encode(config.Model(), string(), questions); // the provider's name rules
    } catch (const Exception &) { throw;
    } catch (const std::bad_alloc &) { throw;
    } catch (const std::exception &e) { throw BinderException("Decisions: %s", e.what()); }
    function.SetReturnType(AnswersType(questions, detail));
    return make_uniq<AnswersBindData>(std::move(text), std::move(questions), detail);
}
}
