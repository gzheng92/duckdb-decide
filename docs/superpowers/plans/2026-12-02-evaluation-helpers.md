# Evaluation Helpers Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add the aggregates `decision_eval_binary`, `decision_eval_choice`, and `decision_eval_score`, which measure model–human agreement on saved predictions.

**Architecture:**
- The math lives in a DuckDB-free header, `src/include/evaluate.hpp` (namespace `decide::eval`). A standalone C++ test checks it against hand-computed values, the same pattern as `providers_test`.
- A new source file `src/evaluate_functions.cpp` registers DuckDB aggregates. Each one collects the group's rows into a vector state, calls the header on finalize, and converts the result to a `STRUCT`.
- No network access anywhere.

**Tech Stack:** C++17, DuckDB 2.0.0 aggregate API, Python integration tests, GitHub Actions.

**Spec:** `docs/superpowers/specs/2026-12-02-evaluation-helpers-design.md`

## Global Constraints

- Branch `feat/eval-helpers` (from `v2.x`). Commit messages end with the session's Co-Authored-By / Claude-Session lines.
- `evaluate.hpp` includes only the standard library: no DuckDB, curl, or JSON.
- Undefined measures are `std::nullopt` in C++ and NULL in SQL, never 0 or NaN. That covers a zero denominator, and kappa when chance agreement is 1.
- Rows with any NULL argument are skipped. A group with no usable rows returns a NULL struct.
- Errors from the header are `std::invalid_argument`, with these exact messages:
  - `Prediction must be between 0 and 1`
  - `Confidence must be between 0 and 1`
  - `Score must be between 0 and <K-1>`
  - `Label '<x>' is not one of the labels`
  - `Prediction '<x>' is not one of the labels`
  - `Label '<x>' is not one of the levels`
  - `Labels must be nonempty and unique`
  - `Levels must be nonempty, unique, and at least 2`
- Best threshold:
  - candidates are the distinct probabilities, by exact `double` equality, plus a cutoff above every probability;
  - a row is positive when `p >= t`;
  - the winner has the highest agreement, then the smallest `|t - 0.5|`, then the lowest `t`;
  - the above-all cutoff is reported as `std::nextafter(max_p, INFINITY)`.
- Calibration: bin k (0–9) is the largest k with `p >= k / 10.0`. `bin_low = k / 10.0` and `bin_high = (k + 1) / 10.0`. Empty bins are omitted.
- Routing cutoffs are `k / 10.0` for k = 0..9. `coverage` is the share of rows with confidence >= the cutoff. `agreement` is measured on those rows, and is NULL when there are none.
- Score rounding is `floor(score + 0.5)`. Weighted kappa uses quadratic weights `(i-j)^2/(K-1)^2`.
- Builds put cmake on PATH from the session's scratch venv. Integration tests run with `env -u AI_AGENT DUCKDB_CLI=$PWD/build/release/duckdb python3 test/integration.py`. `decide.test` is checked by hand in the built CLI, not with `make test_release`.

## Review Focus

1. **Imbalanced labels.** When every human label is the same class, kappa must be NULL, not 0 or NaN. Precision must be NULL when nothing is predicted positive. (Task 1, `Bone` and `no positive predictions` cases.)
2. **Ties for best threshold, including equal distance from 0.5.** Expect the lower cutoff. (Task 1, `tie` case.)
3. **Probabilities on bin edges and float neighbours.** 0.3 goes to [0.3, 0.4), 0.29999 to [0.2, 0.3), and 1.0 to [0.9, 1.0). (Task 1, `edges` case.)
4. **Results must not depend on row order or on parallel combine.** The same rows split across threads must give identical results. (Task 3, a `range(5000)` order-shuffled SQL case.)
5. **A human label outside the list for choices and scores.** Expect an error naming the value, not silent disagreement. (Task 2 and Task 3.)

---

### Task 1: Binary evaluation math + standalone test + CI

**Files:**
- Create: `src/include/evaluate.hpp`
- Create: `test/evaluate_test.cpp`
- Modify: `.github/workflows/test.yml` (after the "Check provider files" step)

**Interfaces:**
- Produces (namespace `decide::eval`):
  ```cpp
  struct CalibrationBin { double bin_low, bin_high; size_t n; double mean_prediction, positive_rate; };
  struct BinaryResult {
      size_t n = 0, positives = 0;
      std::optional<double> best_threshold, threshold;   // nullopt for the BOOLEAN-prediction form
      std::optional<double> agreement, kappa, precision, recall;
      std::vector<CalibrationBin> calibration;           // empty for the BOOLEAN-prediction form
  };
  BinaryResult EvaluateBinary(const std::vector<bool> &labels, const std::vector<double> &probs,
                              std::optional<double> threshold = std::nullopt);
  BinaryResult EvaluateBinaryDecisions(const std::vector<bool> &labels, const std::vector<bool> &predictions);
  ```
  Callers pass only non-NULL rows. `n == 0` returns a result with `n = 0`, and the SQL layer maps that to NULL.

- [ ] **Step 1: Write `test/evaluate_test.cpp`.** It has an `Expect` and `Near(a, b, 1e-9)` helper, an `ExpectNull(optional)` helper, and a `Throws(fn, message)` helper. It prints `Evaluation checks passed.` and exits 0, or exits 1 on any failure. Cases:
  - `B1`: labels `[1,1,0,1,0,1,0,0]`, probs `[0.9,0.8,0.7,0.6,0.4,0.3,0.2,0.1]`.
    - Expect n=8, positives=4, best_threshold=0.6 (beats the 0.3 tie at 0.75 agreement by distance), threshold=0.6, agreement=0.75, kappa=0.5, precision=0.75, recall=0.75.
    - calibration = 8 bins: (0.1,0.2,1,0.1,0), (0.2,0.3,1,0.2,0), (0.3,0.4,1,0.3,1), (0.4,0.5,1,0.4,0), (0.6,0.7,1,0.6,1), (0.7,0.8,1,0.7,0), (0.8,0.9,1,0.8,1), (0.9,1.0,1,0.9,1).
  - `B1 threshold 0.75`: the same rows with threshold 0.75. Expect best_threshold=0.6, threshold=0.75, agreement=0.75, kappa=0.5, precision=1.0, recall=0.5, and the same calibration.
  - `tie`: labels `[1,0,1]`, probs `[0.4,0.4,0.6]`. 0.4 and 0.6 both give 2/3 and are equally far from 0.5, so expect best_threshold=0.4, agreement=2/3, kappa=0, precision=2/3, recall=1.
  - `Bone`: labels `[1,1,1]`, probs `[0.2,0.5,0.9]`. Expect best_threshold=0.2, agreement=1, kappa=NULL, precision=1, recall=1.
  - `edges`: labels `[1,0,1,0,1]`, probs `[0.3,0.29999,1.0,0.0,0.1]`. Expect best_threshold=0.3, agreement=0.8, kappa≈0.6153846153846154, precision=1, recall=2/3.
    - calibration: (0.0,0.1,1,0.0,0), (0.1,0.2,1,0.1,1), (0.2,0.3,1,0.29999,0), (0.3,0.4,1,0.3,1), (0.9,1.0,1,1.0,1).
  - `no positive predictions`: labels `[0,1]`, probs `[0.1,0.2]`, threshold 0.9. Expect precision NULL, recall=0, agreement=0.5.
  - `above-all wins`: labels `[0,0]`, probs `[0.7,0.8]`. Expect agreement=1 and best_threshold equal to `std::nextafter(0.8, INFINITY)`.
  - `decisions`: `EvaluateBinaryDecisions([1,0,1,0],[1,0,0,0])`. Expect agreement=0.75, kappa=0.5, precision=1, recall=0.5, best_threshold/threshold NULL, calibration empty.
  - `range`: probs `[1.5]` throws `Prediction must be between 0 and 1`.

- [ ] **Step 2: Run it and confirm it fails to compile**

  Run: `c++ -std=c++17 -Wall -Isrc/include test/evaluate_test.cpp -o /tmp/evaluate_test`
  Expected: error `evaluate.hpp: No such file or directory`.

- [ ] **Step 3: Implement `EvaluateBinary` and `EvaluateBinaryDecisions` in `src/include/evaluate.hpp`**, following the Global Constraints. Kappa is `(po - pe) / (1 - pe)` with `pe = pp*pl + (1-pp)*(1-pl)`. It is nullopt when `pe == 1`.

- [ ] **Step 4: Run it and confirm it passes**

  Run: the same compile command, then `/tmp/evaluate_test`
  Expected: `Evaluation checks passed.` with no `-Wall` warnings.

- [ ] **Step 5: Add a CI step** to `.github/workflows/test.yml`, right after "Check provider files":
  ```yaml
      - name: Check evaluation math
        run: |
          c++ -std=c++17 -Wall -Isrc/include test/evaluate_test.cpp -o "$RUNNER_TEMP/evaluate_test"
          "$RUNNER_TEMP/evaluate_test"
  ```

- [ ] **Step 6: Commit** `src/include/evaluate.hpp`, `test/evaluate_test.cpp` and `.github/workflows/test.yml` with the message "Add binary evaluation math with standalone test".

### Task 2: Choice and score evaluation math

**Files:**
- Modify: `src/include/evaluate.hpp`
- Modify: `test/evaluate_test.cpp`

**Interfaces:**
- Consumes: `decide::eval` from Task 1, and its test helpers.
- Produces:
  ```cpp
  struct LabelStats { std::string label; size_t support, predicted; std::optional<double> precision, recall; };
  struct Cell { std::string human, model; size_t n; };
  struct RoutingRow { double min_confidence, coverage; std::optional<double> agreement; };
  struct ChoiceResult {
      size_t n = 0; std::optional<double> agreement, kappa;
      std::vector<LabelStats> per_label;                 // one per entry of `labels`, list order
      std::vector<Cell> confusion;                       // nonzero cells, labels order (human, then model)
      std::optional<std::vector<RoutingRow>> routing;    // nullopt when confidence is null
  };
  ChoiceResult EvaluateChoice(const std::vector<std::string> &labels, const std::vector<std::string> &human,
                              const std::vector<std::string> &model, const std::vector<double> *confidence = nullptr);
  struct ScoreResult {
      size_t n = 0; std::optional<double> exact_agreement, within_one, mean_abs_error, weighted_kappa;
      std::vector<Cell> confusion;                       // by level label, nonzero, level order
  };
  ScoreResult EvaluateScore(const std::vector<std::string> &levels, const std::vector<std::string> &human,
                            const std::vector<double> &scores);
  ```

- [ ] **Step 1: Add the failing cases to `test/evaluate_test.cpp`.**
  - `C1`: labels `[a,b,c]`, human `[a,a,b,b,c,c]`, model `[a,b,b,b,c,a]`, confidence `[0.9,0.2,0.8,0.5,0.95,0.1]`.
    - Expect n=6, agreement=2/3, kappa=0.5.
    - per_label: (a,2,2,0.5,0.5), (b,2,3,2/3,1.0), (c,2,1,1.0,0.5).
    - confusion: (a,a,1), (a,b,1), (b,b,2), (c,a,1), (c,c,1).
    - routing coverage per cutoff 0.0..0.9: `[1,1,5/6,2/3,2/3,2/3,0.5,0.5,0.5,1/3]`.
    - routing agreement: `[2/3,2/3,0.8,1,1,1,1,1,1,1]`.
  - `C1 without confidence`: routing is nullopt.
  - `C unused label`: labels `[a,b,z]`, human `[a,b]`, model `[a,b]`. Expect agreement=1, and per_label[2] = (z,0,0,NULL,NULL).
  - Errors:
    - human `Energy ` with labels `[energy]` throws `Label 'Energy ' is not one of the labels`;
    - model `x` throws `Prediction 'x' is not one of the labels`;
    - labels `[a,a]` throws `Labels must be nonempty and unique`;
    - confidence 1.2 throws `Confidence must be between 0 and 1`.
  - `S1`: levels `[low,mid,high]`, human `[low,mid,high,high,mid]`, scores `[0.2,1.5,2.0,0.9,0.5]`.
    - Expect n=5, exact_agreement=0.6, within_one=1.0, mean_abs_error=0.46, weighted_kappa=0.6428571428571428.
    - confusion: (low,low,1), (mid,mid,1), (mid,high,1), (high,mid,1), (high,high,1).
  - Score errors:
    - human `extreme` throws `Label 'extreme' is not one of the levels`;
    - score 2.5 with 3 levels throws `Score must be between 0 and 2`;
    - levels `[only]` throws `Levels must be nonempty, unique, and at least 2`.

- [ ] **Step 2: Compile and confirm the new cases fail.** They should fail to compile because `EvaluateChoice` is undefined.

- [ ] **Step 3: Implement `EvaluateChoice` and `EvaluateScore`.**
  - Multi-class kappa uses `pe = Σ_x (human_x/n)(model_x/n)`.
  - Weighted kappa is `1 - O/E`, with the observed and expected disagreement weighted quadratically. It is nullopt when `E == 0`.

- [ ] **Step 4: Compile and run.** Expected: `Evaluation checks passed.` with no warnings.

- [ ] **Step 5: Commit** with the message "Add choice and score evaluation math".

### Task 3: DuckDB aggregates

**Files:**
- Create: `src/evaluate_functions.cpp`, which exposes `void RegisterEvaluateFunctions(ExtensionLoader &loader);`
- Modify: `src/include/decide_extension.hpp`. Declare `RegisterEvaluateFunctions` there, in namespace `duckdb`.
- Modify: `src/decide_extension.cpp`. Call it at the end of `LoadInternal`.
- Modify: `CMakeLists.txt` lines 9–10. Add `src/evaluate_functions.cpp` to both `build_static_extension` and `build_loadable_extension`.
- Test: `test/integration.py` and `test/sql/decide.test`

**Interfaces:**
- Consumes: `decide::eval::EvaluateBinary`, `EvaluateBinaryDecisions`, `EvaluateChoice` and `EvaluateScore` (Tasks 1–2).
- Produces the SQL functions below. Field order is exactly as listed.
  - `decision_eval_binary(label BOOLEAN, prediction DOUBLE [, threshold DOUBLE])` and `decision_eval_binary(label BOOLEAN, prediction BOOLEAN)` both return `STRUCT(n UBIGINT, positives UBIGINT, best_threshold DOUBLE, threshold DOUBLE, agreement DOUBLE, kappa DOUBLE, precision DOUBLE, recall DOUBLE, calibration STRUCT(bin_low DOUBLE, bin_high DOUBLE, n UBIGINT, mean_prediction DOUBLE, positive_rate DOUBLE)[])`.
  - `decision_eval_choice(label VARCHAR, prediction VARCHAR, labels VARCHAR[] [, confidence DOUBLE])` returns `STRUCT(n UBIGINT, agreement DOUBLE, kappa DOUBLE, per_label STRUCT(label VARCHAR, support UBIGINT, predicted UBIGINT, precision DOUBLE, recall DOUBLE)[], confusion STRUCT(human VARCHAR, model VARCHAR, n UBIGINT)[], routing STRUCT(min_confidence DOUBLE, coverage DOUBLE, agreement DOUBLE)[])`.
  - `decision_eval_score(label VARCHAR, score DOUBLE, levels VARCHAR[])` returns `STRUCT(n UBIGINT, exact_agreement DOUBLE, within_one DOUBLE, mean_abs_error DOUBLE, weighted_kappa DOUBLE, confusion STRUCT(human VARCHAR, model VARCHAR, n UBIGINT)[])`.
  - `threshold`, `labels` and `levels` must be foldable (constant) and non-NULL. Otherwise binding fails with `<name> must be a constant` or `<name> must not be NULL`. Evaluate them at bind time into the bind data and erase them from the arguments. `BindQuantile` in `duckdb/extension/core_functions/aggregate/holistic/quantile.cpp` shows the pattern for a constant argument (`Function::EraseArgument`), and `histogram.cpp` shows a vector-holding state with destroy and combine.
  - Header `std::invalid_argument` errors are rethrown as `InvalidInputException("Decisions: %s", e.what())`, matching the existing functions.

- [ ] **Step 1: Write the failing integration tests** in `test/integration.py`, in a new block before the provider-specific sections. No HTTP happens, but use the existing `run()` helper.
  ```python
  b1 = "SELECT * FROM (VALUES (true,0.9),(true,0.8),(false,0.7),(true,0.6),(false,0.4),(true,0.3),(false,0.2),(false,0.1)) t(l,p)"
  e = run(f"SELECT e.n, e.positives, e.best_threshold, e.threshold, e.agreement, e.kappa, e.precision, e.recall, len(e.calibration) AS bins FROM (SELECT decision_eval_binary(l,p) AS e FROM ({b1}))")[0]
  assert e == {'n': 8, 'positives': 4, 'best_threshold': 0.6, 'threshold': 0.6, 'agreement': 0.75, 'kappa': 0.5, 'precision': 0.75, 'recall': 0.75, 'bins': 8}, e
  e = run(f"SELECT (decision_eval_binary(l,p,0.75)).recall AS r FROM ({b1})")[0]
  assert e['r'] == 0.5
  rows = run(f"SELECT v, (decision_eval_binary(l,p)).agreement AS a FROM (SELECT *, 'x' AS v FROM ({b1}) UNION ALL SELECT true, 0.9, 'y') GROUP BY v ORDER BY v")
  assert rows == [{'v': 'x', 'a': 0.75}, {'v': 'y', 'a': 1.0}]
  assert run("SELECT decision_eval_binary(l,p) IS NULL AS z FROM (VALUES (NULL::BOOLEAN, 0.5)) t(l,p)")[0]['z'] is True
  e = run("SELECT (decision_eval_binary(l,d)).kappa AS k FROM (VALUES (true,true),(false,false),(true,false),(false,false)) t(l,d)")[0]
  assert e['k'] == 0.5
  # Review Focus 4: order and parallel combine must not matter
  a = run("SELECT decision_eval_binary(i % 3 = 0, (i % 97) / 96.0) AS e FROM range(5000) t(i)")[0]
  b = run("SET threads=1; SELECT decision_eval_binary(i % 3 = 0, (i % 97) / 96.0) AS e FROM (SELECT * FROM range(5000) t(i) ORDER BY hash(i))")[0]
  assert a == b
  c = run("SELECT (decision_eval_choice(h,m,['a','b','c'],c)).kappa AS k FROM (VALUES ('a','a',0.9),('a','b',0.2),('b','b',0.8),('b','b',0.5),('c','c',0.95),('c','a',0.1)) t(h,m,c)")[0]
  assert abs(c['k'] - 0.5) < 1e-9
  run("SELECT decision_eval_choice(h,m,['energy']) FROM (VALUES ('Energy ','energy')) t(h,m)", fail="Label 'Energy ' is not one of the labels")
  run("SELECT decision_eval_choice(h,m,l) FROM (VALUES ('a','a',['a'])) t(h,m,l)", fail='labels must be a constant')
  s = run("SELECT (decision_eval_score(h,s,['low','mid','high'])).weighted_kappa AS w FROM (VALUES ('low',0.2),('mid',1.5),('high',2.0),('high',0.9),('mid',0.5)) t(h,s)")[0]
  assert abs(s['w'] - 0.6428571428571428) < 1e-9
  run("SELECT decision_eval_score(h,s,['low','mid','high']) FROM (VALUES ('extreme',1.0)) t(h,s)", fail="Label 'extreme' is not one of the levels")
  run("SELECT decision_eval_binary(l,p,NULL) FROM (VALUES (true,0.5)) t(l,p)", fail='threshold must not be NULL')
  ```

- [ ] **Step 2: Add offline cases to `test/sql/decide.test`.** Add a `typeof` check for each of the three return types (the exact strings from Interfaces), plus `SELECT decision_eval_binary(l, p) IS NULL FROM (SELECT NULL::BOOLEAN l, 0.5 p)` expecting `true`.

- [ ] **Step 3: Build and run, and confirm the new tests fail**

  Run: `BUILD_JOBS=8 ./scripts/build.sh && env -u AI_AGENT DUCKDB_CLI=$PWD/build/release/duckdb python3 test/integration.py`
  Expected: FAIL at the first `decision_eval_binary` with a Catalog error ("Function ... does not exist").

- [ ] **Step 4: Implement `src/evaluate_functions.cpp`** to the Interfaces above.
  - The state holds vectors of the non-NULL rows.
  - Combine appends the vectors.
  - Finalize calls the header and builds the `Value::STRUCT`. `std::nullopt` becomes a typed NULL.
  - `n == 0` returns NULL.
  - Register each name as an `AggregateFunctionSet` with its overloads.
  - Rebuild with `./scripts/build.sh`. The CMake reconfigure picks up the new file.

- [ ] **Step 5: Run all tests and confirm they pass**

  Run: the Step 3 command, plus the `evaluate_test` and `providers_test` compile-and-run commands. Then run each new `decide.test` query by hand in `build/release/duckdb -unsigned` with `SET enable_external_access=false`.
  Expected: everything passes, and the `decide.test` output matches.

- [ ] **Step 6: Commit** with the message "Register decision_eval_binary, decision_eval_choice, decision_eval_score aggregates".

### Task 4: README

**Files:**
- Modify: `README.md`. Add a new section "## Evaluating against labels" after "## Execution and limits", a row for each function in the Functions table, and a version note.

- [ ] **Step 1: Write the section.** It needs:
  - **One paragraph on purpose:** checking whether the inputs are enough for the model to agree with a person, and comparing setups.
  - **The firm example:**
    ```sql
    -- One row per firm and setup, with the human's judgment alongside the model's.
    SELECT variant, e.n, e.kappa, e.agreement, e.best_threshold, e.precision, e.recall
    FROM (SELECT variant, decision_eval_binary(human_green, prob) AS e FROM firm_preds GROUP BY variant);
    ```
  - **A calibration `unnest` example.**
  - **A choice example** with `r.confidence` and its routing table.
  - **A score example.**
  - **A short guide to reading kappa:** chance-corrected agreement; 0 is chance and 1 is perfect; it is NULL when only one class appears. Cite the conventional Landis–Koch bands only as a rough guide.
  - **The rule that labels must exactly match the option list,** with the tip `lower(trim(label))`.
  - **The batch-size recipe:** materialize answers at `decisions_batch_size = 1` and at the default as two variants, then compare. Note that this costs two full runs.
  - **The version note:** "The evaluation functions need 0.2.3 or later."

- [ ] **Step 2: Check every SQL snippet** by running it in `build/release/duckdb -unsigned` against a small `VALUES` table with `SET enable_external_access=false`.

- [ ] **Step 3: Commit** with the message "Document evaluation helpers".
