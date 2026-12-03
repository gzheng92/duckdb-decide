#pragma once
// Model-vs-human agreement math. Standard library only: no DuckDB, curl, or JSON.
// Undefined measures are std::nullopt (NULL in SQL), never 0 or NaN.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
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
    // Kappa is undefined when the human labels use only one class.
    if (pe != 1.0 && tp + fn > 0 && fp + tn > 0) {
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

    // Best threshold. Every cutoff t between two adjacent distinct probabilities predicts the same
    // rows (prob >= t), so the candidates are those intervals: [0, p1], (p1, p2], ..., and (pk, 1]
    // when pk < 1. Each interval scores its agreement and offers its midpoint, which leaves the most
    // room on both sides for new scores.
    std::vector<size_t> order(r.n);
    for (size_t i = 0; i < r.n; ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return probs[a] < probs[b]; });

    size_t pos_below = 0, neg_below = 0; // rows with p < t
    double best_t = 0, best_agree = -1, best_dist = 0, best_lo = 0, best_hi = 0;
    bool have_best = false, best_is_lowest = false, lowest = true;
    auto consider = [&](double lo, double hi) {
        const double t = (lo + hi) / 2;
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
            best_lo = lo;
            best_hi = hi;
            best_is_lowest = lowest;
        }
        lowest = false;
    };
    size_t i = 0;
    double prev = 0;
    while (i < r.n) {
        const double v = probs[order[i]];
        consider(prev, v);
        while (i < r.n && probs[order[i]] == v) {
            (labels[order[i]] ? pos_below : neg_below)++;
            ++i;
        }
        prev = v;
    }
    // "Predict nothing positive": cutoffs above every probability; unavailable when max_p == 1.0.
    if (prev < 1.0) {
        consider(prev, 1.0);
    }
    // Report the midpoint rounded to 3 decimals. If the range is so narrow that the rounded value
    // falls outside it, which would change the answers, use more decimals until it fits.
    // Only the lowest range, [0, p1], includes its lower end.
    for (int digits = 3; digits <= 15; ++digits) {
        const double scale = std::pow(10.0, digits);
        const double rounded = std::round(best_t * scale) / scale;
        const bool above_lo = best_is_lowest ? rounded >= best_lo : rounded > best_lo;
        if (above_lo && rounded <= best_hi) {
            best_t = rounded;
            break;
        }
    }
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

struct LabelStats {
    std::string label;
    size_t support, predicted;
    std::optional<double> precision, recall;
};

struct Cell {
    std::string human, model;
    size_t n;
};

struct RoutingRow {
    double min_confidence, coverage;
    std::optional<double> agreement;
};

struct ChoiceResult {
    size_t n = 0;
    std::optional<double> agreement, kappa;
    std::vector<LabelStats> per_label;              // one per entry of `labels`, list order
    std::vector<Cell> confusion;                    // nonzero cells, labels order (human, then model)
    std::optional<std::vector<RoutingRow>> routing; // nullopt when confidence is null
};

struct ScoreResult {
    size_t n = 0;
    std::optional<double> exact_agreement, within_one, mean_abs_error, weighted_kappa;
    std::vector<Cell> confusion; // by level label, nonzero, level order
};

namespace detail {

// Maps each name to its position. Throws `error` when the list is too short or has duplicates.
inline std::unordered_map<std::string, size_t> IndexNames(const std::vector<std::string> &names, size_t min_size,
                                                          const char *error) {
    std::unordered_map<std::string, size_t> index;
    if (names.size() < min_size) {
        throw std::invalid_argument(error);
    }
    for (size_t i = 0; i < names.size(); ++i) {
        if (!index.emplace(names[i], i).second) {
            throw std::invalid_argument(error);
        }
    }
    return index;
}

inline size_t Lookup(const std::unordered_map<std::string, size_t> &index, const std::string &name,
                     const char *prefix, const char *suffix) {
    auto it = index.find(name);
    if (it == index.end()) {
        throw std::invalid_argument(std::string(prefix) + " '" + name + "' is not one of the " + suffix);
    }
    return it->second;
}

} // namespace detail

inline ChoiceResult EvaluateChoice(const std::vector<std::string> &labels, const std::vector<std::string> &human,
                                   const std::vector<std::string> &model, const std::vector<double> *confidence = nullptr) {
    const auto index = detail::IndexNames(labels, 1, "Labels must be nonempty and unique");
    if (human.size() != model.size() || (confidence && confidence->size() != human.size())) {
        throw std::invalid_argument("Labels and predictions must have the same length");
    }
    const size_t n = human.size();
    const size_t K = labels.size();
    std::vector<size_t> h(n), m(n);
    for (size_t i = 0; i < n; ++i) {
        h[i] = detail::Lookup(index, human[i], "Label", "labels");
        m[i] = detail::Lookup(index, model[i], "Prediction", "labels");
        if (confidence && !((*confidence)[i] >= 0.0 && (*confidence)[i] <= 1.0)) {
            throw std::invalid_argument("Confidence must be between 0 and 1");
        }
    }

    ChoiceResult r;
    r.n = n;
    for (size_t k = 0; k < K; ++k) {
        r.per_label.push_back({labels[k], 0, 0, std::nullopt, std::nullopt});
    }
    if (n == 0) {
        return r;
    }
    std::vector<size_t> matrix(K * K, 0);
    size_t correct = 0;
    for (size_t i = 0; i < n; ++i) {
        matrix[h[i] * K + m[i]]++;
        r.per_label[h[i]].support++;
        r.per_label[m[i]].predicted++;
        correct += h[i] == m[i] ? 1 : 0;
    }
    const double dn = static_cast<double>(n);
    const double po = static_cast<double>(correct) / dn;
    double pe = 0;
    for (size_t k = 0; k < K; ++k) {
        auto &ls = r.per_label[k];
        const size_t tp = matrix[k * K + k];
        if (ls.predicted > 0) {
            ls.precision = static_cast<double>(tp) / static_cast<double>(ls.predicted);
        }
        if (ls.support > 0) {
            ls.recall = static_cast<double>(tp) / static_cast<double>(ls.support);
        }
        pe += (static_cast<double>(ls.support) / dn) * (static_cast<double>(ls.predicted) / dn);
    }
    r.agreement = po;
    size_t used = 0;
    for (const auto &ls : r.per_label) {
        used += ls.support > 0 ? 1 : 0;
    }
    if (pe != 1.0 && used > 1) {
        r.kappa = (po - pe) / (1 - pe);
    }
    for (size_t a = 0; a < K; ++a) {
        for (size_t b = 0; b < K; ++b) {
            if (matrix[a * K + b] > 0) {
                r.confusion.push_back({labels[a], labels[b], matrix[a * K + b]});
            }
        }
    }
    if (confidence) {
        std::vector<RoutingRow> rows;
        for (int c = 0; c < 10; ++c) {
            const double cutoff = c / 10.0;
            size_t kept = 0, kept_correct = 0;
            for (size_t i = 0; i < n; ++i) {
                if ((*confidence)[i] >= cutoff) {
                    kept++;
                    kept_correct += h[i] == m[i] ? 1 : 0;
                }
            }
            RoutingRow row{cutoff, static_cast<double>(kept) / dn, std::nullopt};
            if (kept > 0) {
                row.agreement = static_cast<double>(kept_correct) / static_cast<double>(kept);
            }
            rows.push_back(row);
        }
        r.routing = std::move(rows);
    }
    return r;
}

inline ScoreResult EvaluateScore(const std::vector<std::string> &levels, const std::vector<std::string> &human,
                                 const std::vector<double> &scores) {
    const auto index = detail::IndexNames(levels, 2, "Levels must be nonempty, unique, and at least 2");
    if (human.size() != scores.size()) {
        throw std::invalid_argument("Labels and predictions must have the same length");
    }
    const size_t n = human.size();
    const size_t K = levels.size();
    const double top = static_cast<double>(K - 1);
    std::vector<size_t> h(n), m(n);
    for (size_t i = 0; i < n; ++i) {
        h[i] = detail::Lookup(index, human[i], "Label", "levels");
        if (!(scores[i] >= 0.0 && scores[i] <= top)) {
            throw std::invalid_argument("Score must be between 0 and " + std::to_string(K - 1));
        }
        m[i] = static_cast<size_t>(std::round(scores[i]));
        if (m[i] > K - 1) {
            m[i] = K - 1;
        }
    }

    ScoreResult r;
    r.n = n;
    if (n == 0) {
        return r;
    }
    std::vector<size_t> matrix(K * K, 0);
    std::vector<size_t> hc(K, 0), mc(K, 0);
    size_t exact = 0, near = 0;
    double abs_err = 0;
    for (size_t i = 0; i < n; ++i) {
        matrix[h[i] * K + m[i]]++;
        hc[h[i]]++;
        mc[m[i]]++;
        const size_t d = h[i] > m[i] ? h[i] - m[i] : m[i] - h[i];
        exact += d == 0 ? 1 : 0;
        near += d <= 1 ? 1 : 0;
        abs_err += std::fabs(scores[i] - static_cast<double>(h[i]));
    }
    const double dn = static_cast<double>(n);
    r.exact_agreement = static_cast<double>(exact) / dn;
    r.within_one = static_cast<double>(near) / dn;
    r.mean_abs_error = abs_err / dn;

    // Quadratic weights (i-j)^2/(K-1)^2.
    double observed = 0, expected = 0;
    for (size_t a = 0; a < K; ++a) {
        for (size_t b = 0; b < K; ++b) {
            const double d = static_cast<double>(a > b ? a - b : b - a);
            const double w = d * d / (top * top);
            observed += w * static_cast<double>(matrix[a * K + b]) / dn;
            expected += w * (static_cast<double>(hc[a]) / dn) * (static_cast<double>(mc[b]) / dn);
            if (matrix[a * K + b] > 0) {
                r.confusion.push_back({levels[a], levels[b], matrix[a * K + b]});
            }
        }
    }
    size_t used = 0;
    for (size_t c : hc) {
        used += c > 0 ? 1 : 0;
    }
    if (expected != 0 && used > 1) {
        r.weighted_kappa = 1 - observed / expected;
    }
    return r;
}

} // namespace eval
} // namespace decide
