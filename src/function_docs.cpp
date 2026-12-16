#include "function_docs.hpp"
#include "duckdb/common/exception.hpp"

namespace duckdb {

static const std::vector<FunctionDoc> &Docs() {
    static const std::vector<FunctionDoc> docs = {
        {"decision", {"input", "question", "threshold"},
         "Asks a decision model whether input meets the condition in question; true when the probability is at least threshold (default 0.5).",
         {"decision('The parcel arrived crushed.', 'Does this report physical damage?')",
          "decision('The parcel arrived crushed.', 'Does this report physical damage?', 0.8)"}},
        {"decision_prob", {"input", "question"},
         "Probability, from a decision model, that input meets the condition in question.",
         {"decision_prob('The parcel arrived crushed.', 'Does this report physical damage?')"}},
        {"decision_choice", {"input", "question", "labels"},
         "Picks one of labels for input with a decision model; labels is a list, or a MAP from label to description.",
         {"decision_choice('I was charged twice.', 'Which team should handle this?', ['support', 'billing', 'shipping'])"}},
        {"decision_score", {"input", "question", "ordered_labels"},
         "Rates input on ordered_labels with a decision model; returns a weighted level index starting at 0.",
         {"decision_score('Arrived a day late but intact.', 'How severe is this complaint?', ['low', 'medium', 'high'])"}},
        {"decision_choice_detail", {"input", "question", "labels"},
         "Like decision_choice, but returns a STRUCT with the choice, confidence, a probability for each label, and the model.",
         {"decision_choice_detail('I was charged twice.', 'Which team should handle this?', ['support', 'billing', 'shipping'])"}},
        {"decision_score_detail", {"input", "question", "ordered_labels"},
         "Like decision_score, but returns a STRUCT with the score, confidence, a probability for each level, and the model.",
         {"decision_score_detail('Arrived a day late but intact.', 'How severe is this complaint?', ['low', 'medium', 'high'])"}},
        {"decision_answers", {"input", "questions_json"},
         "Asks several questions about input in one request; returns a STRUCT with one field per question in the constant JSON list questions_json.",
         {"decision_answers('I was charged twice.', '[{\"type\":\"predicate\",\"name\":\"angry\",\"instructions\":\"Is the customer angry?\"}]').angry"}},
        {"decision_answers_detail", {"input", "questions_json"},
         "Like decision_answers, but each field is a STRUCT with the answer, confidence, probabilities, and whether it was refused.",
         {"decision_answers_detail('I was charged twice.', '[{\"type\":\"predicate\",\"name\":\"angry\",\"instructions\":\"Is the customer angry?\"}]')"}},
        {"decision_providers", {},
         "Lists the decision providers, their models, and the credentials each one needs.",
         {"SELECT * FROM decision_providers()"}},
        {"decision_errors", {},
         "The rows that failed in the last statement run with decisions_on_error = 'null', and why each failed.",
         {"SELECT kind, count(*) FROM decision_errors() GROUP BY kind"}},
        {"decision_dry_run", {"query"},
         "Reports what the decide functions in query would send (rows, requests, bytes, and optionally cost and time) without sending anything.",
         {"FROM decision_dry_run('SELECT decision(body, ''Is this spam?'') FROM emails', price_per_million_tokens := 1.25)"}},
        {"decision_eval_binary", {"label", "prob", "threshold"},
         "Compares probabilities or decisions with true/false labels: agreement, kappa, precision, recall, calibration, and the best threshold.",
         {"SELECT decision_eval_binary(is_spam, decision_prob(body, 'Is this spam?')) FROM labelled_emails"}},
        {"decision_eval_choice", {"label", "choice", "labels", "confidence"},
         "Compares choices with labels: agreement, kappa, results for each label, a confusion matrix, and routing by confidence.",
         {"SELECT decision_eval_choice(team, decision_choice(body, 'Which team?', ['support', 'billing']), ['support', 'billing']) FROM labelled_tickets"}},
        {"decision_eval_score", {"label", "score", "levels"},
         "Compares scores with labelled levels: exact agreement, agreement within one level, mean absolute error, weighted kappa, and a confusion matrix.",
         {"SELECT decision_eval_score(severity, decision_score(body, 'How severe?', ['low', 'medium', 'high']), ['low', 'medium', 'high']) FROM labelled_tickets"}},
    };
    return docs;
}

const FunctionDoc &DocFor(const std::string &name) {
    for (const auto &doc : Docs())
        if (name == doc.name) return doc;
    throw InternalException("decide: no documentation for function %s", name);
}

FunctionDescription Describe(const FunctionDoc &doc) {
    FunctionDescription description;
    for (const auto *parameter : doc.parameters) description.parameter_names.emplace_back(parameter);
    description.description = doc.description;
    for (const auto *example : doc.examples) description.examples.emplace_back(example);
    return description;
}

} // namespace duckdb
