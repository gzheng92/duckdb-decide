# Typed decision_answers Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `decision_answers` returns a STRUCT with one typed field per question, and a new `decision_answers_detail` returns per-question detail STRUCTs, both typed at bind time from a constant question list.

**Architecture:** A scalar bind function folds the constant question list, validates it, and builds the result `LogicalType`; bind data carries the parsed list into `Execute<Mode::Answers>` / `Execute<Mode::AnswersDetail>`, which send requests exactly as today and convert each answers JSON array into a STRUCT `Value`. The type and value builders live in a new `src/answers.cpp` so `decide_extension.cpp` keeps the request path.

**Tech Stack:** C++17, DuckDB 2.0.0 extension API (`bind_scalar_function_t` = `unique_ptr<FunctionData> (*)(BindScalarFunctionInput &)`), nlohmann::json, Python integration tests against the built CLI.

**Spec:** `docs/superpowers/specs/2026-12-03-typed-answers-design.md`

## Global Constraints

- Release version **0.3.0** (`EXTENSION_VERSION` in `extension_config.cmake`): this breaks text use of `decision_answers`.
- The question-list JSON format is unchanged: objects with `type` (`predicate`, `choice`, `score`), `name`, `instructions`, and `choices` or `levels`.
- The question list must fold to a constant at bind. Otherwise: `<function> needs a constant question list, because each question becomes a field of the result` (`<function>` = `decision_answers` or `decision_answers_detail`).
- A NULL constant list fails at bind: `<function> needs a question list, not NULL`.
- Every question needs a name: `Every question needs a name`.
- Names unique ignoring case: `Question names must be unique ignoring case: '<first>' and '<second>'` (in list order).
- `_refused` and `_model` are reserved in both functions: `Question name '<name>' is reserved`.
- A bad list fails at bind in both `decisions_on_error` modes, before any request; no `invalid` records for `decision_answers*` lists.
- Bind-time checks: `decide::CheckQuestions`, then the active provider's `decide::CheckLimits(spec, questions)` and `wire->Encode(model, "", questions)` (name rules). Bind never requires an API key or endpoint; those stay execution-time errors, so `decision_dry_run` without a key still works.
- Plain field types: predicate DOUBLE (probability), choice VARCHAR, score DOUBLE; then `_refused VARCHAR[]` (refused names in list order, empty list when none). A refused question's field is NULL.
- Detail field types: predicate `STRUCT(probability DOUBLE, refused BOOLEAN)`; choice `STRUCT(choice VARCHAR, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN)`; score `STRUCT(score DOUBLE, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN)`; then `_model VARCHAR`. A refused question: `refused = true`, other fields NULL. `probabilities` keyed by label in the given order; `confidence`/`probabilities` NULL when the provider omits them; an invalid distribution is `bad_answer` for the request.
- Fields appear in question-list order; field names are the question names exactly as written.
- NULL input → NULL STRUCT, no request. A failed row under `decisions_on_error = 'null'` → NULL STRUCT and one `decision_errors()` record (`function` = the calling function's name, `question` = the list JSON as written).
- Requests, batching, deduplication, concurrency and limits are unchanged; answers are still checked for names, types and counts.
- Build: `export PATH=/private/tmp/claude-501/-Users-gzheng-Projects-Personal-duckdb-decide/85e7c204-0542-4f49-a968-6a76d4cd68b6/scratchpad/cmake-venv/bin:$PATH; make release` (Unix Makefiles, not ninja). Tests: `env -u AI_AGENT DUCKDB_CLI=$PWD/build/release/duckdb python3 test/integration.py`. Never use the Homebrew duckdb.

## Review Focus

1. **Prepared statements**: `PREPARE p AS SELECT decision_answers(x, ?)` must fail with the constant-list error, not crash or bind as VARCHAR. (Task 1 test.)
2. **The same list with different spellings of a name across calls** (`'Route'` in one call, `'route'` in another in one query) — each call types independently; a join between the two STRUCTs by field must still work. Bind data equality must compare the list text, so two calls with different lists are never merged by DuckDB's expression dedup. (Task 1 test: two calls with different lists in one SELECT return their own fields.)
3. **Field names needing quotes** (`'has space'`, a name that is a SQL keyword such as `select`) — accessible as `r."has space"` / `r."select"`. (Task 1 test.)
4. **Refused questions mixed with answered ones in one row**, and duplicates of that row in the chunk — every copy gets the same `_refused` list and NULL fields. (Task 1 test with `FROM range(3)`.)
5. **`decision_dry_run` over a per-row list** must fail with the bind error, and over a constant list must count exactly as today. (Task 1 test.)

---

### Task 1: Typed plain `decision_answers`

**Files:**
- Create: `src/include/answers.hpp`, `src/answers.cpp`
- Modify: `src/decide_extension.cpp` (Execute Answers branch; per-row Answers parsing and `invalid`/Encode pre-checks at ~305-365; registration at ~539), `CMakeLists.txt` (add `src/answers.cpp`), `extension_config.cmake` (0.3.0), `README.md`, `test/integration.py`

**Interfaces:**
- Produces (in `src/include/answers.hpp`, namespace `duckdb`):
  - `struct AnswersBindData : public FunctionData { string text; Json questions; bool detail; unique_ptr<FunctionData> Copy() const override; bool Equals(const FunctionData &other) const override; };` — `Equals` compares `text` and `detail`.
  - `unique_ptr<FunctionData> BindAnswers(BindScalarFunctionInput &input);` — reads `detail` from the bound function's name (`decision_answers_detail`), folds argument 1, validates, sets `bound_function.SetReturnType(...)`, returns `AnswersBindData`.
  - `void CheckAnswerNames(const Json &questions);` — name presence, reserved names, case-insensitive uniqueness, with the exact Global Constraints messages.
  - `LogicalType AnswersType(const Json &questions, bool detail);`
  - `Value AnswersValue(const Json &questions, const Json &answers, const string &model, bool detail);` — `answers` is the validated array `Evaluate` returns, same order as `questions`.
- Consumes: `decide::CheckQuestions`, `decide::CheckLimits`, `ProviderSpec`/wire `Encode`, `Configuration(context, counting)` is NOT used at bind (it validates the key); look up the provider and model from `decisions_provider`/`decisions_model` via `Providers()` instead.

- [ ] **Step 1: Write the failing tests** in `test/integration.py`. Replace every JSON read of `decision_answers` with field access, and add:

```python
    # Typed decision_answers: one field per question, then _refused
    mixed = json.dumps([{'type':'predicate','name':'damaged','instructions':'Q'},
                        {'type':'choice','name':'route','instructions':'Q2','choices':[{'value':'support'},{'value':'billing'}]},
                        {'type':'score','name':'urgency','instructions':'Q3','levels':[{'label':'low'},{'label':'mid'},{'label':'high'}]}])
    r = run(f"SELECT decision_answers('x','{mixed}') AS v")[0]['v']
    assert r == {'damaged': 0.8, 'route': 'support', 'urgency': 1.25, '_refused': []}, r
    t = run(f"SELECT typeof(decision_answers('x','{mixed}')) AS t")[0]['t']
    assert t == 'STRUCT(damaged DOUBLE, route VARCHAR, urgency DOUBLE, _refused VARCHAR[])', t
    # Join on a field
    assert run(f"SELECT count(*) AS n FROM (VALUES ('support')) t(team) JOIN (SELECT decision_answers('x','{mixed}') AS r) ON t.team = r.route")[0]['n'] == 1
    # Refusal: NULL fields, names in _refused; copies agree (Review Focus 4)
    rows = run(f"SELECT decision_answers('refuse','{mixed}') AS v FROM range(3)")
    assert all(r['v'] == {'damaged': None, 'route': None, 'urgency': None, '_refused': ['damaged', 'route', 'urgency']} for r in rows), rows
    # NULL input
    assert run(f"SELECT decision_answers(NULL,'{mixed}') IS NULL AS z")[0]['z'] is True
    # Constant-list rule, NULL list, prepared statements (Review Focus 1)
    run(f"SELECT decision_answers('x', q) FROM (VALUES ('{mixed}')) t(q)", fail='decision_answers needs a constant question list, because each question becomes a field of the result')
    run("SELECT decision_answers('x', NULL)", fail='decision_answers needs a question list, not NULL')
    run("PREPARE p AS SELECT decision_answers('x', ?); EXECUTE p('[]')", fail='needs a constant question list')
    # Names
    run("SELECT decision_answers('x','[{\"type\":\"predicate\",\"instructions\":\"Q\"}]')", fail='Every question needs a name')
    run("SELECT decision_answers('x','[{\"type\":\"predicate\",\"name\":\"Route\",\"instructions\":\"Q\"},{\"type\":\"predicate\",\"name\":\"route\",\"instructions\":\"Q\"}]')",
        fail="Question names must be unique ignoring case: 'Route' and 'route'")
    for reserved in ('_refused', '_model'):
        run(f"SELECT decision_answers('x','[{{\"type\":\"predicate\",\"name\":\"{reserved}\",\"instructions\":\"Q\"}}]')", fail=f"Question name '{reserved}' is reserved")
    # A bad list fails before sending, in 'null' mode too
    before = len(requests)
    run("SELECT decision_answers('x','[{\"type\":\"bogus\",\"name\":\"a\",\"instructions\":\"Q\"}]')", prefix=null, fail='Unknown question type')
    assert len(requests) == before
    # Quoted names (Review Focus 3)
    odd = json.dumps([{'type':'predicate','name':'has space','instructions':'Q'}, {'type':'predicate','name':'select','instructions':'Q'}])
    r = run(f"SELECT (decision_answers('x','{odd}')).\"has space\" AS a, (decision_answers('x','{odd}')).\"select\" AS b")[0]
    assert r == {'a': 0.8, 'b': 0.8}, r
    # Two calls with different lists in one SELECT keep their own types (Review Focus 2)
    r = run(f"SELECT decision_answers('x','{mixed}') AS a, decision_answers('x','{two}') AS b")[0]
    assert set(r['a']) == {'damaged', 'route', 'urgency', '_refused'} and set(r['b']) == {'one', 'two', '_refused'}, r
    # Dry run (Review Focus 5)
    dry(f"SELECT decision_answers('x', q) FROM (VALUES ('{two}')) t(q)", fail='needs a constant question list')
    assert dry(f"SELECT decision_answers('row ' || i,'{two}') FROM range(5) t(i)")['calls'] == 5
    # 'null' mode: a failed request gives a NULL STRUCT and one record
    rows = run(f"SELECT decision_answers('reject 2','{two}') IS NULL AS z", prefix=null)
    assert rows[0]['z'] is True
```

Remove the per-row-list `invalid` tests for `decision_answers` (current lines ~710-729) and replace the dry-run `rows_failing` case built on them with the bind-error case above. Move `two`/`one`/`mixed` definitions so they precede first use. The Clef and Jev name-rule tests (`may use only letters`, `'__proto__' is reserved`) stay and must still pass, now failing at bind.

- [ ] **Step 2: Run tests to verify they fail**

Run the integration command. Expected: FAIL at the first typed assertion (result is a JSON string, not an object).

- [ ] **Step 3: Implement `BindAnswers`, `CheckAnswerNames`, `AnswersType`, `AnswersValue` in `src/answers.cpp`**

Fold argument 1 with `ExpressionExecutor::EvaluateScalar` only when `arguments[1]->IsFoldable()`; a `BoundParameterExpression` or any non-foldable argument gets the constant-list error. Throw `BinderException` for bind errors so DuckDB shows them as binder errors. Register `decision_answers` with `LogicalType::ANY` return placeholder replaced by the bind, `SetBindCallback(BindAnswers)` (or the 2.0 equivalent on `ScalarFunction`).

- [ ] **Step 4: Wire `Execute<Mode::Answers>` to bind data**

Read `AnswersBindData` from `state.expr.Cast<BoundFunctionExpression>().bind_info`. Rows take `questions` from bind data (`PendingRow::question` = `text`); drop per-row parsing, `CheckQuestions` and the `Encode` pre-check for Answers. Result: `AnswersValue(questions, outcome.answers, outcome.model, false)` for each head and its copies. Keep dedup keyed by input only (the list is constant).

- [ ] **Step 5: README and version**

`extension_config.cmake` → `0.3.0`. README: functions-table row for `decision_answers` (STRUCT, one field per question), the constant-list rule, the NULL-list exception next to "Any top-level NULL argument produces SQL NULL", `_refused`, field types, the example rewritten with `.route`/`.damaged`, and an "Upgrading from 0.2" note:

```sql
-- 0.2: decision_answers(x, q)->>'$[1].choice'
-- 0.3: decision_answers(x, q).route
```

Update the "When some rows fail" section: `decision_answers` question lists are no longer an `invalid` cause.

- [ ] **Step 6: Run all tests**

Build, then the integration command and `providers_test`. Expected: `Passed SQL/HTTP integration checks...` and `Provider files valid: 3; validator checks passed.`

- [ ] **Step 7: Commit** — `Return a typed STRUCT from decision_answers`

### Task 2: `decision_answers_detail`

**Files:**
- Modify: `src/answers.cpp`, `src/decide_extension.cpp` (new `Mode::AnswersDetail`, `FunctionName`, registration), `src/dry_run.cpp` (`DecideFunctionNames`), `README.md`, `test/integration.py`

**Interfaces:**
- Consumes: Task 1's `BindAnswers` (detail from the function name), `AnswersType(questions, true)`, `AnswersValue(questions, answers, model, true)`, `AnswersBindData`.
- Produces: `Mode::AnswersDetail`; `FunctionName(Mode::AnswersDetail) == "decision_answers_detail"`.

- [ ] **Step 1: Write the failing tests**

```python
    d = run(f"SELECT decision_answers_detail('x','{mixed}') AS v")[0]['v']
    assert d['damaged'] == {'probability': 0.8, 'refused': False}, d
    assert d['route'] == {'choice': 'support', 'confidence': 0.6, 'probabilities': {'support': 0.7, 'billing': 0.3}, 'refused': False}, d
    assert d['urgency']['score'] == 1.25 and d['urgency']['refused'] is False and list(d['urgency']['probabilities']) == ['low', 'mid', 'high'], d
    assert d['_model'] == 'gpt-6-luna-2026-10-01', d   # the model the mock reports, as decision_choice_detail's test asserts
    t = run(f"SELECT typeof(decision_answers_detail('x','{mixed}')) AS t")[0]['t']
    assert t.startswith('STRUCT(damaged STRUCT(probability DOUBLE, refused BOOLEAN), route STRUCT(choice VARCHAR, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN)') and t.endswith('_model VARCHAR)'), t
    d = run(f"SELECT decision_answers_detail('refuse','{mixed}') AS v")[0]['v']
    assert d['route'] == {'choice': None, 'confidence': None, 'probabilities': None, 'refused': True}, d
    run(f"SELECT decision_answers_detail('x', q) FROM (VALUES ('{mixed}')) t(q)", fail='decision_answers_detail needs a constant question list')
    # An invalid distribution is a bad answer for the request
    e = errors(f"SELECT decision_answers_detail('bad-sum','{mixed}')")
    assert e[0]['function'] == 'decision_answers_detail' and e[0]['kind'] == 'bad_answer', e
    assert dry(f"SELECT decision_answers_detail('row ' || i,'{two}') FROM range(5) t(i)")['calls'] == 5
```

The mock already supports `bad-sum` (and sends request id `req_badsum` for it); assert the record's `request_id` is `req_badsum` too.

- [ ] **Step 2: Run tests to verify they fail** — Expected: `Scalar Function with name decision_answers_detail does not exist`.

- [ ] **Step 3: Implement** — register `decision_answers_detail` with `BindAnswers`; `Execute<Mode::AnswersDetail>` shares the Answers path with `detail = true`; validate each answered choice/score distribution and confidence with the existing `CheckDetail` logic via the `AnswerCheck` hook (keys from each question's choices/levels); add the name to `DecideFunctionNames()`.

- [ ] **Step 4: README** — functions-table row, the detail field table, `_model`, refusal shape, and a storing example (`CREATE TABLE t AS SELECT id, decision_answers_detail(body, '[...]') AS d FROM tickets`).

- [ ] **Step 5: Run all tests** — as Task 1 Step 6.

- [ ] **Step 6: Commit** — `Add decision_answers_detail`
