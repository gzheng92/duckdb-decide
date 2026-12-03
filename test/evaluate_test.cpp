// Checks the evaluation math without building DuckDB.
// Usage: evaluate_test
#include "evaluate.hpp"
#include <cmath>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

using namespace decide::eval;

static int failures = 0;

static void Expect(bool ok, const std::string &what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        failures++;
    }
}

static bool Near(double a, double b, double eps = 1e-9) {
    return std::fabs(a - b) <= eps;
}

static void ExpectNear(const std::optional<double> &actual, double expected, const std::string &what) {
    Expect(actual.has_value() && Near(*actual, expected, 1e-9),
           what + ": expected " + std::to_string(expected) + ", got " + (actual ? std::to_string(*actual) : "NULL"));
}

static void ExpectNull(const std::optional<double> &actual, const std::string &what) {
    Expect(!actual.has_value(), what + ": expected NULL, got " + (actual ? std::to_string(*actual) : "NULL"));
}

static void Throws(const std::function<void()> &fn, const std::string &message) {
    try {
        fn();
        Expect(false, "no error, expected: " + message);
    } catch (const std::invalid_argument &e) {
        Expect(std::string(e.what()) == message, "error '" + std::string(e.what()) + "' != '" + message + "'");
    }
}

static void ExpectBin(const CalibrationBin &b, double lo, double hi, size_t n, double mean, double rate,
                      const std::string &what) {
    Expect(Near(b.bin_low, lo) && Near(b.bin_high, hi) && b.n == n && Near(b.mean_prediction, mean) &&
               Near(b.positive_rate, rate),
           what + ": bin " + std::to_string(lo) + " mismatch");
}

struct BinSpec {
    double lo, hi;
    size_t n;
    double mean, rate;
};

static void ExpectCalibration(const BinaryResult &r, const std::vector<BinSpec> &bins, const std::string &what) {
    Expect(r.calibration.size() == bins.size(), what + ": calibration size " + std::to_string(r.calibration.size()));
    if (r.calibration.size() != bins.size()) {
        return;
    }
    for (size_t i = 0; i < bins.size(); ++i) {
        ExpectBin(r.calibration[i], bins[i].lo, bins[i].hi, bins[i].n, bins[i].mean, bins[i].rate, what);
    }
}

int main() {
    const std::vector<BinSpec> b1_bins = {{0.1, 0.2, 1, 0.1, 0}, {0.2, 0.3, 1, 0.2, 0}, {0.3, 0.4, 1, 0.3, 1},
                                          {0.4, 0.5, 1, 0.4, 0}, {0.6, 0.7, 1, 0.6, 1}, {0.7, 0.8, 1, 0.7, 0},
                                          {0.8, 0.9, 1, 0.8, 1}, {0.9, 1.0, 1, 0.9, 1}};
    const std::vector<bool> b1_labels = {1, 1, 0, 1, 0, 1, 0, 0};
    const std::vector<double> b1_probs = {0.9, 0.8, 0.7, 0.6, 0.4, 0.3, 0.2, 0.1};

    {
        auto r = EvaluateBinary(b1_labels, b1_probs);
        Expect(r.n == 8 && r.positives == 4, "B1 counts");
        ExpectNear(r.best_threshold, 0.5, "B1 best_threshold"); // midpoint of the best interval (0.4, 0.6]
        ExpectNear(r.threshold, 0.5, "B1 threshold");
        ExpectNear(r.agreement, 0.75, "B1 agreement");
        ExpectNear(r.kappa, 0.5, "B1 kappa");
        ExpectNear(r.precision, 0.75, "B1 precision");
        ExpectNear(r.recall, 0.75, "B1 recall");
        ExpectCalibration(r, b1_bins, "B1");
    }
    {
        auto r = EvaluateBinary(b1_labels, b1_probs, 0.75);
        ExpectNear(r.best_threshold, 0.5, "B1@0.75 best_threshold");
        ExpectNear(r.threshold, 0.75, "B1@0.75 threshold");
        ExpectNear(r.agreement, 0.75, "B1@0.75 agreement");
        ExpectNear(r.kappa, 0.5, "B1@0.75 kappa");
        ExpectNear(r.precision, 1.0, "B1@0.75 precision");
        ExpectNear(r.recall, 0.5, "B1@0.75 recall");
        ExpectCalibration(r, b1_bins, "B1@0.75");
    }
    {
        // [0, 0.4] and (0.4, 0.6] both agree on 2/3; midpoint 0.5 is closer to 0.5 than 0.2, so it wins.
        auto r = EvaluateBinary({1, 0, 1}, {0.4, 0.4, 0.6});
        ExpectNear(r.best_threshold, 0.5, "tie best_threshold");
        ExpectNear(r.agreement, 2.0 / 3, "tie agreement");
        ExpectNear(r.kappa, 0.4, "tie kappa");
        ExpectNear(r.precision, 1.0, "tie precision");
        ExpectNear(r.recall, 0.5, "tie recall");
    }
    {
        auto r = EvaluateBinary({1, 1, 1}, {0.2, 0.5, 0.9});
        ExpectNear(r.best_threshold, 0.1, "Bone best_threshold"); // midpoint of [0, 0.2]
        ExpectNear(r.agreement, 1.0, "Bone agreement");
        ExpectNull(r.kappa, "Bone kappa");
        ExpectNear(r.precision, 1.0, "Bone precision");
        ExpectNear(r.recall, 1.0, "Bone recall");
    }
    {
        auto r = EvaluateBinary({1, 0, 1, 0, 1}, {0.3, 0.29999, 1.0, 0.0, 0.1});
        ExpectNear(r.best_threshold, 0.3, "edges best_threshold"); // midpoint 0.299995 of (0.29999, 0.3], rounded
        ExpectNear(r.agreement, 0.8, "edges agreement");
        ExpectNear(r.kappa, 0.6153846153846154, "edges kappa");
        ExpectNear(r.precision, 1.0, "edges precision");
        ExpectNear(r.recall, 2.0 / 3, "edges recall");
        ExpectCalibration(r,
                          {{0.0, 0.1, 1, 0.0, 0},
                           {0.1, 0.2, 1, 0.1, 1},
                           {0.2, 0.3, 1, 0.29999, 0},
                           {0.3, 0.4, 1, 0.3, 1},
                           {0.9, 1.0, 1, 1.0, 1}},
                          "edges");
    }
    {
        // Every cutoff in (0.1, 0.9] agrees fully; its midpoint 0.5 is used, not the observed 0.9,
        // so a new 0.7 counts as yes.
        auto r = EvaluateBinary({0, 1}, {0.1, 0.9});
        ExpectNear(r.best_threshold, 0.5, "interval best_threshold");
        ExpectNear(r.agreement, 1.0, "interval agreement");
    }
    {
        // The best interval (0.2, 0.4] lies below 0.5: its midpoint is used, not the end nearer 0.5.
        auto r = EvaluateBinary({0, 1, 1}, {0.2, 0.4, 0.45});
        ExpectNear(r.best_threshold, 0.3, "below-0.5 best_threshold");
    }
    {
        // The best interval (0.6, 0.8] lies above 0.5: its midpoint is used.
        auto r = EvaluateBinary({0, 1, 1}, {0.6, 0.8, 0.9});
        ExpectNear(r.best_threshold, 0.7, "above-0.5 best_threshold");
        ExpectNear(r.agreement, 1.0, "above-0.5 agreement");
    }
    {
        // Midpoints are rounded to 3 decimals: (0.2, 0.4] gives 0.3, not 0.30000000000000004.
        auto r = EvaluateBinary({0, 1}, {0.2, 0.4});
        Expect(r.best_threshold.has_value() && *r.best_threshold == 0.3, "rounded best_threshold is exactly 0.3");
    }
    {
        // Midpoint 0.11115 of (0.1111, 0.1112]; 0.111 would fall below the range and count 0.1111 as
        // yes, so a 4th decimal is used.
        auto r = EvaluateBinary({0, 1}, {0.1111, 0.1112});
        ExpectNear(r.best_threshold, 0.1112, "narrow-range best_threshold");
        ExpectNear(r.agreement, 1.0, "narrow-range agreement");
    }
    {
        // Midpoint 0.00005 of (0, 0.0001]: the 3-decimal 0.000 would count the 0 row as yes, which
        // the lowest range [0, 0] does but this one must not; more decimals keep it above 0.
        auto r = EvaluateBinary({0, 1}, {0.0, 0.0001});
        Expect(r.best_threshold.has_value() && *r.best_threshold > 0 && *r.best_threshold <= 0.0001,
               "zero-score best_threshold stays above 0");
        ExpectNear(r.agreement, 1.0, "zero-score agreement");
    }
    {
        auto r = EvaluateBinary({0, 1}, {0.1, 0.2}, 0.9);
        ExpectNull(r.precision, "no-positive-predictions precision");
        ExpectNear(r.recall, 0.0, "no-positive-predictions recall");
        ExpectNear(r.agreement, 0.5, "no-positive-predictions agreement");
    }
    {
        auto r = EvaluateBinary({0, 0}, {0.7, 0.8});
        ExpectNear(r.agreement, 1.0, "above-all agreement");
        // Predicting nothing is best: the midpoint of (0.8, 1] is used.
        ExpectNear(r.best_threshold, 0.9, "above-all best_threshold");
    }
    {
        // Ranges [0, 0.2] (agreement 1/3), (0.2, 0.9] (0), (0.9, 1.0] (1/3); max_p == 1.0 so no
        // predict-nothing range. The two 1/3 ranges tie; midpoint 0.1 is closer to 0.5 than 0.95.
        auto r = EvaluateBinary({0, 0, 1}, {1.0, 0.9, 0.2});
        ExpectNear(r.best_threshold, 0.1, "max_p=1 best_threshold");
        ExpectNear(r.agreement, 1.0 / 3, "max_p=1 agreement");
        Expect(*r.best_threshold <= 1.0, "max_p=1 best_threshold <= 1");
    }
    {
        auto r = EvaluateBinary({1, 1, 1}, {0.2, 0.6, 0.9}, 0.5);
        ExpectNull(r.kappa, "all-positive human kappa (probs)");
        ExpectNear(r.agreement, 2.0 / 3, "all-positive human agreement");
    }
    {
        auto r = EvaluateBinary({0, 0, 0}, {0.2, 0.6, 0.9}, 0.5);
        ExpectNull(r.kappa, "all-negative human kappa (probs)");
    }
    {
        auto r = EvaluateBinaryDecisions({1, 1, 1}, {1, 0, 1});
        ExpectNull(r.kappa, "all-positive human kappa (decisions)");
        auto r2 = EvaluateBinaryDecisions({0, 0, 0}, {1, 0, 1});
        ExpectNull(r2.kappa, "all-negative human kappa (decisions)");
    }
    {
        auto r = EvaluateScore({"low", "mid", "high"}, {"mid", "mid", "mid"}, {1.0, 0.0, 2.0});
        ExpectNull(r.weighted_kappa, "S single-level human weighted_kappa");
        ExpectNear(r.exact_agreement, 1.0 / 3, "S single-level exact");
    }
    {
        auto r = EvaluateScore({"low", "high"}, {"low", "high", "high"}, {0.49999999999999994, 0.5, 1.0});
        Expect(r.confusion.size() == 2 && r.confusion[0].model == "low" && r.confusion[1].model == "high",
               "0.49999999999999994 rounds to level 0");
        ExpectNear(r.exact_agreement, 1.0, "round-down exact");
    }
    {
        auto r = EvaluateBinaryDecisions({1, 0, 1, 0}, {1, 0, 0, 0});
        Expect(r.n == 4 && r.positives == 2, "decisions counts");
        ExpectNear(r.agreement, 0.75, "decisions agreement");
        ExpectNear(r.kappa, 0.5, "decisions kappa");
        ExpectNear(r.precision, 1.0, "decisions precision");
        ExpectNear(r.recall, 0.5, "decisions recall");
        ExpectNull(r.best_threshold, "decisions best_threshold");
        ExpectNull(r.threshold, "decisions threshold");
        Expect(r.calibration.empty(), "decisions calibration empty");
    }
    {
        auto r = EvaluateBinary({}, {});
        Expect(r.n == 0, "empty n");
    }
    Throws([] { EvaluateBinary({1}, {1.5}); }, "Prediction must be between 0 and 1");

    {
        const std::vector<std::string> labels = {"a", "b", "c"};
        const std::vector<std::string> human = {"a", "a", "b", "b", "c", "c"};
        const std::vector<std::string> model = {"a", "b", "b", "b", "c", "a"};
        const std::vector<double> conf = {0.9, 0.2, 0.8, 0.5, 0.95, 0.1};
        auto r = EvaluateChoice(labels, human, model, &conf);
        Expect(r.n == 6, "C1 n");
        ExpectNear(r.agreement, 2.0 / 3, "C1 agreement");
        ExpectNear(r.kappa, 0.5, "C1 kappa");
        struct LS {
            const char *l;
            size_t s, p;
            double prec, rec;
        };
        const LS ls[] = {{"a", 2, 2, 0.5, 0.5}, {"b", 2, 3, 2.0 / 3, 1.0}, {"c", 2, 1, 1.0, 0.5}};
        Expect(r.per_label.size() == 3, "C1 per_label size");
        for (size_t i = 0; i < 3 && i < r.per_label.size(); ++i) {
            const auto &x = r.per_label[i];
            Expect(x.label == ls[i].l && x.support == ls[i].s && x.predicted == ls[i].p, "C1 per_label counts");
            ExpectNear(x.precision, ls[i].prec, "C1 precision");
            ExpectNear(x.recall, ls[i].rec, "C1 recall");
        }
        const std::vector<Cell> cells = {{"a", "a", 1}, {"a", "b", 1}, {"b", "b", 2}, {"c", "a", 1}, {"c", "c", 1}};
        Expect(r.confusion.size() == cells.size(), "C1 confusion size");
        for (size_t i = 0; i < cells.size() && i < r.confusion.size(); ++i) {
            Expect(r.confusion[i].human == cells[i].human && r.confusion[i].model == cells[i].model &&
                       r.confusion[i].n == cells[i].n,
                   "C1 confusion cell " + std::to_string(i));
        }
        const double cov[] = {1, 1, 5.0 / 6, 2.0 / 3, 2.0 / 3, 2.0 / 3, 0.5, 0.5, 0.5, 1.0 / 3};
        const double agr[] = {2.0 / 3, 2.0 / 3, 0.8, 1, 1, 1, 1, 1, 1, 1};
        Expect(r.routing.has_value() && r.routing->size() == 10, "C1 routing size");
        if (r.routing && r.routing->size() == 10) {
            for (size_t k = 0; k < 10; ++k) {
                const auto &row = (*r.routing)[k];
                Expect(Near(row.min_confidence, k / 10.0, 1e-9), "C1 routing cutoff " + std::to_string(k));
                Expect(Near(row.coverage, cov[k], 1e-9), "C1 routing coverage " + std::to_string(k));
                ExpectNear(row.agreement, agr[k], "C1 routing agreement " + std::to_string(k));
            }
        }
        auto r2 = EvaluateChoice(labels, human, model);
        Expect(!r2.routing.has_value(), "C1 without confidence: routing null");
    }
    {
        auto r = EvaluateChoice({"a", "b", "z"}, {"a", "b"}, {"a", "b"});
        ExpectNear(r.agreement, 1.0, "C unused agreement");
        Expect(r.per_label.size() == 3 && r.per_label[2].label == "z" && r.per_label[2].support == 0 &&
                   r.per_label[2].predicted == 0,
               "C unused label counts");
        if (r.per_label.size() == 3) {
            ExpectNull(r.per_label[2].precision, "C unused precision");
            ExpectNull(r.per_label[2].recall, "C unused recall");
        }
    }
    {
        auto r = EvaluateChoice({"a", "b"}, {"a", "a"}, {"a", "a"});
        ExpectNull(r.kappa, "C single-class human kappa");
    }
    {
        auto r = EvaluateChoice({"a", "b"}, {"a", "a", "a"}, {"a", "b", "a"});
        ExpectNull(r.kappa, "C single-class human kappa (mixed model outputs)");
        ExpectNear(r.agreement, 2.0 / 3, "C single-class human agreement");
    }
    Throws([] { EvaluateChoice({"energy"}, {"Energy "}, {"energy"}); }, "Label 'Energy ' is not one of the labels");
    Throws([] { EvaluateChoice({"a"}, {"a"}, {"x"}); }, "Prediction 'x' is not one of the labels");
    Throws([] { EvaluateChoice({"a", "a"}, {"a"}, {"a"}); }, "Labels must be nonempty and unique");
    Throws([] {
        const std::vector<double> c = {1.2};
        EvaluateChoice({"a"}, {"a"}, {"a"}, &c);
    }, "Confidence must be between 0 and 1");
    Throws([] {
        const std::vector<double> c = {std::nan("")};
        EvaluateChoice({"a"}, {"a"}, {"a"}, &c);
    }, "Confidence must be between 0 and 1");
    {
        const std::vector<std::string> levels = {"low", "mid", "high"};
        auto r = EvaluateScore(levels, {"low", "mid", "high", "high", "mid"}, {0.2, 1.5, 2.0, 0.9, 0.5});
        Expect(r.n == 5, "S1 n");
        ExpectNear(r.exact_agreement, 0.6, "S1 exact");
        ExpectNear(r.within_one, 1.0, "S1 within_one");
        ExpectNear(r.mean_abs_error, 0.46, "S1 mae");
        ExpectNear(r.weighted_kappa, 0.6428571428571428, "S1 weighted_kappa");
        const std::vector<Cell> cells = {{"low", "low", 1}, {"mid", "mid", 1}, {"mid", "high", 1},
                                         {"high", "mid", 1}, {"high", "high", 1}};
        Expect(r.confusion.size() == cells.size(), "S1 confusion size");
        for (size_t i = 0; i < cells.size() && i < r.confusion.size(); ++i) {
            Expect(r.confusion[i].human == cells[i].human && r.confusion[i].model == cells[i].model &&
                       r.confusion[i].n == cells[i].n,
                   "S1 confusion cell " + std::to_string(i));
        }
    }
    Throws([] { EvaluateScore({"low", "mid", "high"}, {"extreme"}, {1.0}); }, "Label 'extreme' is not one of the levels");
    Throws([] { EvaluateScore({"low", "mid", "high"}, {"low"}, {2.5}); }, "Score must be between 0 and 2");
    Throws([] { EvaluateScore({"low", "mid", "high"}, {"low"}, {std::nan("")}); }, "Score must be between 0 and 2");
    Throws([] { EvaluateScore({"only"}, {"only"}, {0.0}); }, "Levels must be nonempty, unique, and at least 2");

    if (failures > 0) {
        std::cerr << failures << " check(s) failed.\n";
        return 1;
    }
    std::cout << "Evaluation checks passed.\n";
    return 0;
}
