// Checks the evaluation math without building DuckDB.
// Usage: evaluate_test
#include "evaluate.hpp"
#include <cmath>
#include <functional>
#include <iostream>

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
        ExpectNear(r.best_threshold, 0.6, "B1 best_threshold");
        ExpectNear(r.threshold, 0.6, "B1 threshold");
        ExpectNear(r.agreement, 0.75, "B1 agreement");
        ExpectNear(r.kappa, 0.5, "B1 kappa");
        ExpectNear(r.precision, 0.75, "B1 precision");
        ExpectNear(r.recall, 0.75, "B1 recall");
        ExpectCalibration(r, b1_bins, "B1");
    }
    {
        auto r = EvaluateBinary(b1_labels, b1_probs, 0.75);
        ExpectNear(r.best_threshold, 0.6, "B1@0.75 best_threshold");
        ExpectNear(r.threshold, 0.75, "B1@0.75 threshold");
        ExpectNear(r.agreement, 0.75, "B1@0.75 agreement");
        ExpectNear(r.kappa, 0.5, "B1@0.75 kappa");
        ExpectNear(r.precision, 1.0, "B1@0.75 precision");
        ExpectNear(r.recall, 0.5, "B1@0.75 recall");
        ExpectCalibration(r, b1_bins, "B1@0.75");
    }
    {
        auto r = EvaluateBinary({1, 0, 1}, {0.4, 0.4, 0.6});
        ExpectNear(r.best_threshold, 0.4, "tie best_threshold");
        ExpectNear(r.agreement, 2.0 / 3, "tie agreement");
        ExpectNear(r.kappa, 0.0, "tie kappa");
        ExpectNear(r.precision, 2.0 / 3, "tie precision");
        ExpectNear(r.recall, 1.0, "tie recall");
    }
    {
        auto r = EvaluateBinary({1, 1, 1}, {0.2, 0.5, 0.9});
        ExpectNear(r.best_threshold, 0.2, "Bone best_threshold");
        ExpectNear(r.agreement, 1.0, "Bone agreement");
        ExpectNull(r.kappa, "Bone kappa");
        ExpectNear(r.precision, 1.0, "Bone precision");
        ExpectNear(r.recall, 1.0, "Bone recall");
    }
    {
        auto r = EvaluateBinary({1, 0, 1, 0, 1}, {0.3, 0.29999, 1.0, 0.0, 0.1});
        ExpectNear(r.best_threshold, 0.3, "edges best_threshold");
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
        auto r = EvaluateBinary({0, 1}, {0.1, 0.2}, 0.9);
        ExpectNull(r.precision, "no-positive-predictions precision");
        ExpectNear(r.recall, 0.0, "no-positive-predictions recall");
        ExpectNear(r.agreement, 0.5, "no-positive-predictions agreement");
    }
    {
        auto r = EvaluateBinary({0, 0}, {0.7, 0.8});
        ExpectNear(r.agreement, 1.0, "above-all agreement");
        Expect(r.best_threshold.has_value() && *r.best_threshold == std::nextafter(0.8, INFINITY),
               "above-all best_threshold is nextafter(0.8)");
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

    if (failures > 0) {
        std::cerr << failures << " check(s) failed.\n";
        return 1;
    }
    std::cout << "Evaluation checks passed.\n";
    return 0;
}
