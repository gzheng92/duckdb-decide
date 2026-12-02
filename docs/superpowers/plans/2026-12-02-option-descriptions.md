# Option Descriptions Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Let `decision_choice`, `decision_score`, `decision_choice_detail`, and `decision_score_detail` take a `MAP(VARCHAR, VARCHAR)` from label to description as an alternative to `LIST(VARCHAR)`.

**Architecture:** Register one more overload per function, with a `MAP(VARCHAR, VARCHAR)` third argument and the same `Execute<Mode>` callback. `Execute` reads labels, plus optional descriptions, from either type. `decide::Question()` gains an optional parallel descriptions array. Wire formats are unchanged, because both already send `description`.

**Tech Stack:** C++17 DuckDB 2.0 extension, nlohmann JSON, Python mock-server integration tests, sqllogictest.

**Spec:** `docs/superpowers/specs/2026-12-02-option-descriptions-design.md`

## Global Constraints

- Existing `LIST(VARCHAR)` calls must send byte-identical requests, so the description still equals the label.
- Map keys are labels; levels and choices keep map order.
- NULL description → label. Empty-string description → error. NULL map → NULL result with no request.
- Result types unchanged; `probabilities` in detail functions stays keyed by label.
- README version note: "need 0.2.3 or later". Do not bump `EXTENSION_VERSION` in this plan (release work).
- Build: `./scripts/build.sh`. Tests: `DUCKDB_CLI=/opt/homebrew/bin/duckdb python3 test/integration.py`, and `make test_release` for `test/sql/decide.test`. Use `/bin/ls`, not `ls`.

## Review Focus

1. A literal `NULL` third argument (`decision_choice('x','Q',NULL)`) can now match both overloads. Expect SQL NULL, not an "ambiguous function" bind error.
2. The same labels with different descriptions in one chunk must not be deduplicated together. Each row gets a request carrying its own descriptions.
3. Batched requests (batch size > 1) must keep each option's description after `PlanBatch` rewrites names and instructions.
4. A map mixing NULL and non-NULL descriptions: the NULL entries fall back to the label, and the others are sent as given.
5. A map that breaks provider option limits (for example one choice on Clef) must fail before any request is sent, as lists do today.

---

### Task 1: MAP overloads with descriptions

**Files:**
- Modify: `src/include/client.hpp:71-85` (`Question`)
- Modify: `src/decide_extension.cpp` (label parsing in `Execute` around lines 192-200; registration around lines 359-362)
- Test: `test/integration.py` (OpenAI section after line ~232; Clef section after line ~386)
- Test: `test/sql/decide.test`

**Interfaces:**
- Produces: `inline Json Question(const std::string &type, const std::string &instructions, const Json &labels = nullptr, const Json &descriptions = nullptr)`. `descriptions` is null, or an array the same length as `labels` whose entries are strings or null. A null entry, or a null array, uses the label. An empty string throws `std::runtime_error("Descriptions must be nonempty strings")`.

- [ ] **Step 1: Write failing integration tests (OpenAI mock)** — add after the existing choice/score assertions:

```python
assert run("SELECT decision_choice('yes','Route?', MAP {'billing':'Payments and refunds','other':NULL}) AS v")[0]['v'] == 'billing'
assert requests[-1]['questions'][0]['choices'] == [{'value':'billing','description':'Payments and refunds'},{'value':'other','description':'other'}]
assert run("SELECT decision_score('yes','Severity?', MAP {'low':'Cosmetic','mid':NULL,'high':'Blocks work'}) AS v")[0]['v'] == 1.25
assert requests[-1]['questions'][0]['levels'] == [{'label':'low','description':'Cosmetic'},{'label':'mid','description':'mid'},{'label':'high','description':'Blocks work'}]
d = run("SELECT r.choice, r.probabilities['a'] AS pa FROM (SELECT decision_choice_detail('yes','Q', MAP {'a':'A','b':'B'}) AS r)")[0]
assert d == {'choice': 'a', 'pa': .7}  # probabilities stay keyed by label
assert run("SELECT (decision_score_detail('yes','Q', MAP {'a':'A','b':'B','c':'C'})).score AS v")[0]['v'] == 1.25
# list form unchanged
run("SELECT decision_choice('yes','Route?', ['billing','other'])")
assert requests[-1]['questions'][0]['choices'] == [{'value':'billing','description':'billing'},{'value':'other','description':'other'}]
# Review Focus 2: same labels, different descriptions -> not merged
before = len(requests)
run("SET decisions_batch_size=1; SELECT decision_choice('yes','Q', CASE WHEN i=0 THEN MAP {'a':'X','b':'Y'} ELSE MAP {'a':'Z','b':'Y'} END) FROM range(2) t(i)")
assert len(requests) == before + 2
assert {r['questions'][0]['choices'][0]['description'] for r in requests[before:]} == {'X', 'Z'}
# Review Focus 3: batching keeps descriptions
before = len(requests)
run("SELECT decision_choice('row ' || i,'Q', MAP {'a':'Alpha','b':'Beta'}) FROM range(4) t(i)")
assert len(requests) == before + 1
assert all(q['choices'][0]['description'] == 'Alpha' for q in requests[-1]['questions'])
run("SELECT decision_choice('x','Q', MAP {'a':'','b':'B'})", fail='Descriptions must be nonempty strings')
run("SELECT decision_choice('x','Q', MAP {'only':'One'})", fail='OpenAI Decisions needs at least 2 choices')
```

- [ ] **Step 2: Add Clef tests (System One criteria)** — in the Clef section:

```python
cf("SELECT decision_choice('yes','Q', MAP {'a':'Alpha','b':NULL})")
assert clef_requests[-1]['questions']['decision']['criteria'] == {'a': 'Alpha', 'b': 'b'}
cf("SELECT decision_score('yes','Q', MAP {'low':'Cosmetic','mid':'Workaround','high':'Blocked'})")
assert clef_requests[-1]['questions']['decision']['criteria'] == ['Cosmetic', 'Workaround', 'Blocked']
before = len(clef_requests)
cf("SELECT decision_choice('x','Q', MAP {'a':'A'})", fail='Cloudflare Clef needs at least 2 choices')
assert len(clef_requests) == before
```

- [ ] **Step 3: Add offline SQL tests to `test/sql/decide.test`**

```
query III
SELECT decision_choice(NULL, 'Q', MAP {'a':'A','b':'B'}) IS NULL,
       decision_score('x', 'Q', NULL::MAP(VARCHAR, VARCHAR)) IS NULL,
       decision_choice('x', 'Q', NULL) IS NULL;
----
true	true	true

query I
SELECT typeof(decision_choice_detail(NULL, 'Q', MAP {'a':'A'}));
----
STRUCT(choice VARCHAR, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), model VARCHAR)
```

- [ ] **Step 4: Build and run tests, confirm the new ones fail**

Run: `./scripts/build.sh && DUCKDB_CLI=/opt/homebrew/bin/duckdb python3 test/integration.py`
Expected: FAIL at the first `MAP` call with a "No function matches" binder error.

- [ ] **Step 5: Extend `Question()`** with the `descriptions` parameter from Interfaces. When `descriptions` is null, keep emitting `{"description", label}` exactly as today.

- [ ] **Step 6: Read labels from a list or a map in `Execute`.** Branch on `args.data[2].GetType().id()`. For `LIST`, keep the current loop. For `MAP`, iterate over `MapValue::GetChildren(value)`. Each entry is a struct whose `StructValue::GetChildren(entry)` gives `[key, value]`: push the key onto `labels`, and push the value onto `descriptions` (`nullptr` when NULL). Pass both to `Question`. A NULL whole map is already handled by the top-level NULL check.

- [ ] **Step 7: Register the overloads.** For each of the four functions, call `loader.AddFunctionOverload(make(name, {ANY, VARCHAR, LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR)}, <same return type>, Execute<same Mode>))`. If Review Focus 1 (`decision_choice('x','Q',NULL)`) fails to bind as ambiguous, register the overloads together as a single `ScalarFunctionSet` per name, with the LIST overload first. If DuckDB still reports ambiguity, add a bind callback on the MAP overload that is never chosen for `SQLNULL`. Record which fix was needed in the commit message.

- [ ] **Step 8: Build and run all tests**

Run: `./scripts/build.sh && DUCKDB_CLI=/opt/homebrew/bin/duckdb python3 test/integration.py && make test_release`
Expected: all pass. `providers_test` is unaffected.

- [ ] **Step 9: Commit**

```bash
git add src/include/client.hpp src/decide_extension.cpp test/integration.py test/sql/decide.test
git commit -m "Accept MAP(label, description) options in typed choice and score functions"
```

### Task 2: Documentation

**Files:**
- Modify: `README.md` (version note near line 22; Functions table and the paragraph introducing `decision_answers`)

- [ ] **Step 1: Update the README.**
  - Functions table: in the `decision_choice`, `decision_score`, and both `_detail` rows, change the third argument (`labels` or `ordered_labels`) to `labels | MAP(label, description)` (or `ordered_labels | MAP(...)`).
  - Below the table, add this example:
    ```sql
    SELECT decision_choice(body, 'Which team?',
      MAP {'support': 'Faulty products', 'billing': 'Payments and refunds'});
    ```
    Follow it with one sentence: "Map keys are the labels, in the order written; a NULL description uses the label."
  - Change "For option descriptions and multiple independent questions" to "For multiple independent questions".
  - Version note: add "Option descriptions as a `MAP` need 0.2.3 or later."

- [ ] **Step 2: Commit**

```bash
git add README.md
git commit -m "Document MAP option descriptions"
```
