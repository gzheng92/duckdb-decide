#pragma once
#include "duckdb.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "providers.hpp"
namespace duckdb {
using decide::Json;
// The question list of one decision_answers call, parsed and checked when the query is bound.
struct AnswersBindData : public FunctionData {
    AnswersBindData(string text, Json questions, bool detail) : text(std::move(text)), questions(std::move(questions)), detail(detail) {}
    string text;    // the list as written, for decision_errors()
    Json questions;
    bool detail;    // decision_answers_detail
    unique_ptr<FunctionData> Copy() const override;
    bool Equals(const FunctionData &other) const override;
};
// Folds and checks the question list, and sets the call's STRUCT result type from it.
unique_ptr<FunctionData> BindAnswers(BindScalarFunctionInput &input);
// Throws unless every question has a string name that is not reserved and is unique ignoring case,
// and every choice value and level label is a nonempty string unique within its question.
void CheckAnswerList(const Json &questions);
// Shared with the single-question detail functions (decide_extension.cpp).
vector<string> DetailKeys(bool choice, const Json &question, vector<Value> *labels = nullptr);
std::pair<Value, Value> DetailExtras(bool choice, const Json &question, const Json &answer);
// Throws when an answered question's distribution or confidence is malformed; refusals and predicates have neither.
void CheckAnswersDetail(const Json &answers, const Json &questions);
LogicalType AnswersType(const Json &questions, bool detail);
// One row's result from the answers Evaluate returned, in question order.
Value AnswersValue(const Json &questions, const Json &answers, const string &model, bool detail);
}
