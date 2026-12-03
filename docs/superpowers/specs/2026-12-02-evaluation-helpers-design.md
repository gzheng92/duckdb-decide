# Evaluation helpers — design

## Intent and the why

Users run `decide` to make a model answer the same question a person would, such as "is this
firm environmentally minded?" from its description and other columns. The README tells them, three
times, to set thresholds, confidence cutoffs, and batch size "from labeled examples", but gives no
tools to do that. The motivating case comes from the maintainer's own use. A human labeled firms
using the same information the model saw. The real question was **whether that information is
enough for the model to agree with a person**. A second question was which setup (description
alone, description plus columns, question wording, model) agrees best.

These helpers take saved model outputs next to human labels and report agreement, so users can
answer those questions in SQL.

## Goals

- Measure model–human agreement for all three question types: yes/no (`decision_prob` /
  `decision`), categories (`decision_choice`), and ordered levels (`decision_score`).
- Compare setups side by side with plain `GROUP BY variant`.
- Recommend a threshold for `decision_prob`, and show confidence routing for `decision_choice_detail`.
- Results that are honest when classes are imbalanced (chance-corrected agreement).

## Non-goals

- No API calls. The helpers only read predictions already computed and stored.
- No in-extension batch-size comparison. That needs every row answered twice (a paid call), so it
  ships as a README recipe that uses these helpers.
- No confidence intervals, ROC/AUC, or significance tests in this round.
- No probability recalibration. The helpers report calibration and do not fix it.

## Anti-goals

- A number that looks fine but is undefined or misleading. Examples are kappa when only one class
  appears, or precision with no positive predictions. These must be NULL, not 0 or NaN.
- Any network access or cost from running an evaluation.

## Approaches considered

- A. SQL macros registered by the extension. They need no new C++, but kappa, weighted kappa, and the
  threshold sweep would become long SQL strings stored inside C++, which are hard to read and test.
- **B. Native C++ aggregate functions (chosen).** They read the same as macros in SQL (`GROUP BY
  variant`). The math lives in a DuckDB-free header that a standalone test checks against exact
  known answers, the same pattern as `providers_test`. The cost is more C++, and per-group memory
  that grows with the row count, which is fine at labeled-data sizes.
- C. README recipes only. Dropped as the main approach because the user friction is the point. It is
  kept only for the paid batch-size check.

## Design

Three aggregate functions. Each returns one `STRUCT` per group. Rows where any argument is NULL
are skipped. A group with no usable rows returns NULL. Any rate whose denominator is 0, and kappa
when chance agreement is 1, is NULL.

### `decision_eval_binary(label BOOLEAN, prediction DOUBLE [, threshold DOUBLE])`

`prediction` is a probability in [0, 1]. A value outside that range is an error. `threshold`, when
given, must be a non-NULL constant in [0, 1]; anything else is a bind or execution error, not a
skipped row. *(my call: a NULL threshold is a mistake, and skipping every row would hide it)*

| Field | Meaning |
| --- | --- |
| `n`, `positives` | rows used; rows the human labeled true |
| `best_threshold` | the cutoff with the most agreement, using `prob >= t` like `decision()` |
| `threshold` | the cutoff the metrics below use: the given `threshold` argument, else `best_threshold` |
| `agreement` | share of rows where `(prob >= threshold) = label` |
| `kappa` | Cohen's kappa at `threshold` |
| `precision`, `recall` | for the positive class, at `threshold` |
| `calibration` | `LIST(STRUCT(bin_low, bin_high, n, mean_prediction, positive_rate))`, 10 equal bins over [0, 1] with the last bin including 1.0, empty bins omitted. A row goes in bin k (0–9) for the largest k with `p >= k / 10.0`, compared as doubles, so 0.3 lands in [0.3, 0.4). *(my call: decimal edges, not `floor(p * 10)`, which misplaces values like 0.3)* |

Rules for picking the best threshold:
- Every cutoff between two neighbouring distinct predicted probabilities predicts the same rows, so
  the candidates are those ranges: [0, p1], (p1, p2], ..., and (pk, 1] when pk < 1. The last one
  predicts nothing positive.
- The helper picks the range with the highest agreement.
- `best_threshold` is the winning range's midpoint, which leaves the most room on both sides for
  new scores. *(maintainer's correction after review of PR #25: (0.1, no) and (0.9, yes) must give
  0.5, not the observed 0.9, and the midpoint is always used, never moved toward 0.5)*
- `best_threshold` is rounded to 3 decimals *(maintainer's call)*. When the range is narrower than
  that and the rounded value would fall outside it, more decimals are used, so rounding never
  changes which rows count as yes. *(my call)*
- If several ranges tie on agreement, the one whose midpoint is closest to 0.5 (`decision`'s
  default) wins, then the lower midpoint. Probabilities are distinct by exact double equality. *(my call)*
- `best_threshold` and `calibration` are computed even when a `threshold` is given, so a user can
  see how their own cutoff compares. *(my call)*
- Agreement is the objective because the maintainer said both errors are about equally bad.

Overload: `decision_eval_binary(label BOOLEAN, prediction BOOLEAN)` evaluates saved `decision()`
outputs. In that form `best_threshold`, `threshold`, and `calibration` are NULL. *(my call)*

### `decision_eval_choice(label VARCHAR, prediction VARCHAR, labels LIST(VARCHAR) [, confidence DOUBLE])`

- `labels` is the same option list passed to `decision_choice`. It must be a constant, non-NULL
  expression, checked at bind time. It must hold nonempty, unique labels.
- A human `label` or a model `prediction` that is not in `labels` is an error naming the value, for
  example `Label 'Energy ' is not one of the labels`. Matching is exact, so users normalize with
  `lower(trim(...))` or a correction table. *(decided by the maintainer: typos must not silently
  look like model error. This matches `decision_eval_score`.)*

| Field | Meaning |
| --- | --- |
| `n` | rows used |
| `agreement`, `kappa` | exact-match share; multi-class Cohen's kappa |
| `per_label` | `LIST(STRUCT(label, support, predicted, precision, recall))`, one entry per label in `labels`, in list order, including labels with no rows |
| `confusion` | `LIST(STRUCT(human, model, n))`, nonzero cells only, in `labels` order by human then model |
| `routing` | with `confidence` only: `LIST(STRUCT(min_confidence, coverage, agreement))` for cutoffs 0.0, 0.1, …, 0.9. `coverage` is the share of rows with confidence >= the cutoff, and `agreement` is measured on those rows. NULL when `confidence` isn't given. *(my call: fixed 0.1 steps, readable)* |

`confidence` outside [0, 1] is an error. Users pass the detail field themselves, as in
`decision_eval_choice(human_sector, r.choice, ['energy','transport','other'], r.confidence)`. It is the provider's `confidence`, the
spread of the answer: 0 means probability spread evenly and 1 means all on one option. That is the
same value the README's routing example uses. *(my call)*

Kappa, `per_label`, and `confusion` all use `labels` as the set of labels.

### `decision_eval_score(label VARCHAR, score DOUBLE, levels LIST(VARCHAR))`

- `levels` is the same ordered list passed to `decision_score`. It must be a constant expression,
  checked at bind time, and non-NULL. *(my call: simplest, and it matches how `decision_score` is called)*
- Each human label is mapped to its index in `levels`. A label not in `levels` is an error that
  names the label.
- `score` must be within [0, number of levels − 1].
- The model's level is `score` rounded to the nearest index, with halves rounding up.

| Field | Meaning |
| --- | --- |
| `n` | rows used |
| `exact_agreement` | share where the rounded model level equals the human level |
| `within_one` | share where they differ by at most one level |
| `mean_abs_error` | mean of the absolute difference between `score` and the human index, using the unrounded score |
| `weighted_kappa` | Cohen's kappa with quadratic weights over the rounded levels *(standard for ordered scales)* |
| `confusion` | `LIST(STRUCT(human, model, n))` by level label, nonzero cells, in level order |

### Example

```sql
SELECT variant, e.n, e.kappa, e.agreement, e.best_threshold, e.precision, e.recall
FROM (SELECT variant, decision_eval_binary(human_green, prob) AS e FROM firm_preds GROUP BY variant);

SELECT variant, c.* FROM (SELECT variant, unnest(decision_eval_binary(human_green, prob).calibration) AS c
                          FROM firm_preds GROUP BY variant);
```

### Code layout

- `src/include/evaluate.hpp`: pure functions with no DuckDB or curl dependency. They take vectors
  of (label, prediction[, confidence]) and return plain result structs.
- `test/evaluate_test.cpp`: a standalone test with hand-computed expected values. It covers kappa,
  weighted kappa, threshold ties, the undefined cases, and the calibration bin edges. CI builds and
  runs it next to `providers_test`.
- Aggregate registration and the conversion to DuckDB `STRUCT` live in the extension. Whether that is
  a new source file (which needs `CMakeLists.txt`) or `decide_extension.cpp` is left to the builder.
- Integration: add SQL cases in `test/integration.py` (no mock server needed), and offline cases in
  `test/sql/decide.test`. CI runs `integration.py` against the built shell. CI does not run
  `decide.test` (`BUILD_UNITTESTS=OFF`), so its cases are checked by hand in the built CLI.

### Docs

Add a README section, "Evaluating against labels", with:
- the firm example;
- a short guide to reading kappa;
- the choice routing example;
- a batch-size recipe: run once at `decisions_batch_size = 1` and once at the default, store both
  as variants, and compare with `decision_eval_*`.

Add a version note for the release that ships these helpers.

## Constraints

- DuckDB 2.0.0 extension API, C++17. Work is on branch `feat/eval-helpers`, from `v2.x`.
- Each group holds its rows in memory: O(n) for the threshold sweep and the confusion counts.
  Labeled sets are thousands of rows, not millions.
- Results must not depend on row order within a group.

## Left to the builder

- The exact value reported for the "above every prediction" cutoff.
- Internal state layout and combine strategy for the aggregates.
- Where the registration code lives.
- The wording of error messages.
