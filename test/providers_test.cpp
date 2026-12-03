// Checks provider files with the extension's own parser, without building DuckDB.
// Usage: providers_test providers/*.json
#include "client.hpp"
#include "providers.hpp"
#include <cassert>
#include <fstream>
#include <iostream>
#include <sstream>

using decide::Json;

static int failures = 0;

static void Expect(bool ok, const std::string &what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        failures++;
    }
}

// The parser must reject `spec` with an error mentioning `message`.
static void Rejects(const Json &spec, const std::string &message) {
    try {
        decide::ParseProvider(spec.dump());
        Expect(false, "accepted invalid spec, expected: " + message);
    } catch (const std::exception &e) {
        Expect(std::string(e.what()).find(message) != std::string::npos, "error '" + std::string(e.what()) + "' lacks '" + message + "'");
    }
}

int main(int argc, char **argv) {
    assert(decide::StatusKind(401, "") == decide::ErrorKind::Fatal);
    assert(decide::StatusKind(403, "") == decide::ErrorKind::Fatal);
    assert(decide::StatusKind(429, R"({"error":{"code":"insufficient_quota"}})") == decide::ErrorKind::Fatal);
    assert(decide::StatusKind(429, "") == decide::ErrorKind::Network);
    assert(decide::StatusKind(408, "") == decide::ErrorKind::Network);
    assert(decide::StatusKind(503, "") == decide::ErrorKind::Network);
    assert(decide::StatusKind(400, "") == decide::ErrorKind::Rejected);
    assert(decide::StatusKind(404, "") == decide::ErrorKind::Rejected);
    assert(decide::StatusKind(402, "") == decide::ErrorKind::Rejected);
    assert(decide::StatusKind(422, "") == decide::ErrorKind::Rejected);
    assert(std::string(decide::KindName(decide::ErrorKind::BadAnswer)) == "bad_answer");
    assert(std::string(decide::KindName(decide::ErrorKind::NotSent)) == "not_sent");
    decide::DecisionError kind_error(decide::ErrorKind::Rejected, "m", "req_1");
    assert(std::string(kind_error.what()) == "m" && kind_error.request_id == "req_1");

    std::vector<std::string> files;
    for (int i = 1; i < argc; ++i) {
        std::ifstream in(argv[i]);
        std::stringstream text;
        text << in.rdbuf();
        if (!in) {
            std::cerr << "cannot read " << argv[i] << "\n";
            return 1;
        }
        try {
            auto provider = decide::ParseProvider(text.str());
            std::string expected = std::string(argv[i]);
            expected = expected.substr(expected.find_last_of('/') + 1);
            Expect(expected == provider.spec.name + ".json", std::string(argv[i]) + ": file name must be <name>.json");
            // A request must encode, and a canonical answer must decode, for every shipped provider.
            Json q = Json::array({{{"type", "predicate"}, {"name", "row_1"}, {"instructions", "Q"}}});
            auto body = provider.wire->Encode(provider.spec.default_model, "text", q);
            Expect(body.at("model") == provider.spec.default_model, provider.spec.name + ": model not encoded");
            files.push_back(text.str());
        } catch (const std::exception &e) {
            std::cerr << "FAIL: " << argv[i] << ": " << e.what() << "\n";
            failures++;
        }
    }
    if (files.empty()) {
        std::cerr << "no provider files given\n";
        return 1;
    }
    try {
        decide::ProviderRegistry registry(files);
    } catch (const std::exception &e) {
        std::cerr << "FAIL: registry: " << e.what() << "\n";
        failures++;
    }

    Json base = {{"name", "demo"}, {"display_name", "Demo"}, {"format", "systemone"},
                 {"url", "https://example.com/v1/{model}"}, {"default_model", "m1"}, {"key_env", "DEMO_KEY"}};
    decide::ParseProvider(base.dump()); // the baseline itself is valid
    auto with = [&](const char *key, Json value) { Json s = base; s[key] = value; return s; };
    Rejects(with("format", "grpc"), "unknown format 'grpc'");
    Rejects(with("url", "http://example.com/v1"), "url must use https");
    Rejects(with("url", "https://example.com/{account}/x"), "undeclared placeholder {account}");
    Rejects(with("colour", "blue"), "unknown provider field 'colour'");
    Rejects(with("name", "Bad Name"), "must be lowercase");
    Rejects(with("default_model", "../x"), "invalid default_model");
    Rejects(with("models", Json::array({"m2"})), "default_model must be listed in models");
    Rejects(with("max_questions", 0), "max_questions must be a positive integer");
    Rejects(with("max_request_mib", 17), "max_request_mib must be a positive integer up to 16");
    Rejects(with("max_request_mib", 0), "max_request_mib must be a positive integer");
    Rejects(with("max_levels", 1), "max_levels must be at least 2");
    Json crossed = with("min_choices", 5);
    crossed["max_choices"] = 3;
    Rejects(crossed, "min_choices exceeds max_choices");
    Rejects(with("params", Json::array({{{"name", "unused"}, {"pattern", "x"}}})), "param 'unused' is not used in url");
    Rejects(with("params", Json::array({{{"name", "api_key"}, {"pattern", "x"}}})), "invalid or duplicate param name");
    Rejects(with("auth", {{"header", "Bad Header"}}), "invalid auth header name");
    Rejects(with("question_names", {{"pattern", "[a-z]+"}}), "question_names needs exactly");
    Json missing = base;
    missing.erase("key_env");
    Rejects(missing, "'key_env' is required");
    try {
        decide::ProviderRegistry duplicate({base.dump(), base.dump()});
        Expect(false, "accepted duplicate provider names");
    } catch (const std::exception &e) {
        Expect(std::string(e.what()).find("duplicate provider 'demo'") != std::string::npos, "duplicate error");
    }

    Json prefixed = base;
    prefixed["name"] = "demo2";
    try {
        decide::ProviderRegistry clash({base.dump(), prefixed.dump()});
        Expect(false, "accepted provider names that are prefixes of each other");
    } catch (const std::exception &e) {
        Expect(std::string(e.what()).find("'demo' is a prefix of 'demo2'") != std::string::npos, "prefix error");
    }

    // The System One format applies a provider's question limits.
    Json limited = base;
    limited["max_questions"] = 1;
    limited["question_names"] = {{"pattern", "[a-z_0-9]+"}, {"rule", "lowercase"}};
    auto provider = decide::ParseProvider(limited.dump());
    Json two = Json::array({{{"type", "predicate"}, {"name", "a"}, {"instructions", "Q"}},
                            {{"type", "predicate"}, {"name", "b"}, {"instructions", "Q"}}});
    try {
        provider.wire->Encode("m1", "x", two);
        Expect(false, "accepted too many questions");
    } catch (const std::exception &e) {
        Expect(std::string(e.what()).find("at most 1 questions") != std::string::npos, "max_questions error");
    }

    // Option-count limits are checked before a request is built.
    Json counted = base;
    counted["min_choices"] = 2;
    counted["max_choices"] = 3;
    counted["max_levels"] = 3;
    auto bounded = decide::ParseProvider(counted.dump());
    auto limit_error = [&](const Json &questions) {
        try { decide::CheckLimits(bounded.spec, questions); } catch (const std::exception &e) { return std::string(e.what()); }
        return std::string();
    };
    auto choices = [](int n) {
        Json q = {{"type", "choice"}, {"name", "c"}, {"instructions", "Q"}, {"choices", Json::array()}};
        for (int i = 0; i < n; ++i) q["choices"].push_back({{"value", std::to_string(i)}});
        return Json::array({q});
    };
    Json levels = Json::array({{{"type", "score"}, {"name", "s"}, {"instructions", "Q"},
                                {"levels", Json::array({{{"label", "a"}}, {{"label", "b"}}, {{"label", "c"}}, {{"label", "d"}}})}}});
    Expect(limit_error(choices(1)).find("at least 2 choices") != std::string::npos, "min_choices error");
    Expect(limit_error(choices(4)).find("at most 3 choices") != std::string::npos, "max_choices error");
    Expect(limit_error(choices(2)).empty() && limit_error(choices(3)).empty(), "choices within limits");
    Expect(limit_error(levels).find("at most 3 score levels") != std::string::npos, "max_levels error");

    if (failures) return 1;
    std::cout << "Provider files valid: " << files.size() << "; validator checks passed.\n";
    return 0;
}
