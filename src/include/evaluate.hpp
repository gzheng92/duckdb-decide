#pragma once
// Model-vs-human agreement math. Standard library only: no DuckDB, curl, or JSON.
// Undefined measures are std::nullopt (NULL in SQL), never 0 or NaN.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace decide {
namespace eval {

struct CalibrationBin {
    double bin_low, bin_high;
    size_t n;
    double mean_prediction, positive_rate;
};

struct BinaryResult {
    size_t n = 0, positives = 0;
    std::optional<double> best_threshold, threshold; // nullopt for the BOOLEAN-prediction form
    std::optional<double> agreement, kappa, precision, recall;
    std::vector<CalibrationBin> calibration; // empty for the BOOLEAN-prediction form
};

namespace detail {

// Fills agreement, kappa, precision and recall from a 2x2 confusion matrix.
inline void FillMeasures(BinaryResult &r, size_t tp, size_t fp, size_t fn, size_t tn) {
    const double n = static_cast<double>(tp + fp + fn + tn);
    if (n == 0) {
        return;
    }
    const double po = static_cast<double>(tp + tn) / n;
    const double pp = static_cast<double>(tp + fp) / n;
    const double pl = static_cast<double>(tp + fn) / n;
    const double pe = pp * pl + (1 - pp) * (1 - pl);
    r.agreement = po;
    if (pe != 1.0) {
        r.kappa = (po - pe) / (1 - pe);
    }
    if (tp + fp > 0) {
        r.precision = static_cast<double>(tp) / static_cast<double>(tp + fp);
    }
    if (tp + fn > 0) {
        r.recall = static_cast<double>(tp) / static_cast<double>(tp + fn);
    }
}

inline size_t CalibrationBinIndex(double p) {
    for (int k = 9; k > 0; --k) {
        if (p >= k / 10.0) {
            return static_cast<size_t>(k);
        }
    }
    return 0;
}

} // namespace detail

inline BinaryResult EvaluateBinary(const std::vector<bool> &labels, const std::vector<double> &probs,
                                   std::optional<double> threshold = std::nullopt) {
    if (labels.size() != probs.size()) {
        throw std::invalid_argument("Labels and predictions must have the same length");
    }
    for (double p : probs) {
        if (!(p >= 0.0 && p <= 1.0)) {
            throw std::invalid_argument("Prediction must be between 0 and 1");
        }
    }
    BinaryResult r;
    r.n = labels.size();
    for (bool l : labels) {
        r.positives += l ? 1 : 0;
    }
    if (r.n == 0) {
        return r;
    }

    // Best threshold: sweep distinct probabilities in ascending order.
    std::vector<size_t> order(r.n);
    for (size_t i = 0; i < r.n; ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return probs[a] < probs[b]; });

    size_t pos_below = 0, neg_below = 0; // rows with p < t
    double best_t = 0, best_agree = -1, best_dist = 0;
    bool have_best = false;
    auto consider = [&](double t) {
        const size_t tp = r.positives - pos_below;
        const size_t tn = neg_below;
        const double agree = static_cast<double>(tp + tn) / static_cast<double>(r.n);
        const double dist = std::fabs(t - 0.5);
        bool better = !have_best || agree > best_agree || (agree == best_agree && dist < best_dist) ||
                      (agree == best_agree && dist == best_dist && t < best_t);
        if (better) {
            have_best = true;
            best_t = t;
            best_agree = agree;
            best_dist = dist;
        }
    };
    size_t i = 0;
    while (i < r.n) {
        const double v = probs[order[i]];
        consider(v);
        while (i < r.n && probs[order[i]] == v) {
            (labels[order[i]] ? pos_below : neg_below)++;
            ++i;
        }
    }
    consider(std::nextafter(probs[order[r.n - 1]], std::numeric_limits<double>::infinity()));
    r.best_threshold = best_t;

    const double t = threshold ? *threshold : best_t;
    r.threshold = t;
    size_t tp = 0, fp = 0, fn = 0, tn = 0;
    for (size_t k = 0; k < r.n; ++k) {
        const bool pred = probs[k] >= t;
        if (pred) {
            (labels[k] ? tp : fp)++;
        } else {
            (labels[k] ? fn : tn)++;
        }
    }
    detail::FillMeasures(r, tp, fp, fn, tn);

    // Calibration: ten bins, empty ones omitted.
    size_t cnt[10] = {0};
    size_t pos[10] = {0};
    double sum[10] = {0};
    for (size_t k = 0; k < r.n; ++k) {
        const size_t b = detail::CalibrationBinIndex(probs[k]);
        cnt[b]++;
        sum[b] += probs[k];
        pos[b] += labels[k] ? 1 : 0;
    }
    for (size_t b = 0; b < 10; ++b) {
        if (cnt[b] == 0) {
            continue;
        }
        r.calibration.push_back({b / 10.0, (b + 1) / 10.0, cnt[b], sum[b] / static_cast<double>(cnt[b]),
                                 static_cast<double>(pos[b]) / static_cast<double>(cnt[b])});
    }
    return r;
}

inline BinaryResult EvaluateBinaryDecisions(const std::vector<bool> &labels, const std::vector<bool> &predictions) {
    if (labels.size() != predictions.size()) {
        throw std::invalid_argument("Labels and predictions must have the same length");
    }
    BinaryResult r;
    r.n = labels.size();
    size_t tp = 0, fp = 0, fn = 0, tn = 0;
    for (size_t k = 0; k < r.n; ++k) {
        r.positives += labels[k] ? 1 : 0;
        if (predictions[k]) {
            (labels[k] ? tp : fp)++;
        } else {
            (labels[k] ? fn : tn)++;
        }
    }
    detail::FillMeasures(r, tp, fp, fn, tn);
    return r;
}

} // namespace eval
} // namespace decide
