# Continue on Error Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** With `SET decisions_on_error = 'null'`, a failed row or request yields NULL, every successful answer is kept, and `FROM decision_errors()` says why each row failed, with a kind that separates data problems from network problems. A cutoff stops sending after 10 failures in a row.

**Architecture:** The client throws a `decide::DecisionError` that carries a kind and a request id. `Execute<Mode>` catches per-row errors before sending, and per-request errors from a reworked `EvaluateAll`, when the mode is `'null'`. It writes records to a per-session `ErrorLog` (a `ClientContextState`), which also holds the per-statement cutoff counter. A new table function reads the log. The dry run copies the setting and reports `rows_failing`.

**Tech Stack:** C++17, DuckDB 2.0.0 extension API, the Python integration test with its mock HTTP server, and the standalone `test/providers_test.cpp`.

**Spec:** `docs/superpowers/specs/2026-12-03-continue-on-error-design.md`

## Global Constraints

- Branch `feat/continue-on-error`, from `origin/v2.x`. The PR goes to `v2.x`.
- With `decisions_on_error = 'fail'` (the default), behaviour, requests and messages are unchanged. Every existing integration test passes unmodified.
- Setting values are `'fail'` and `'null'`. Anything else fails with: `decisions_on_error must be 'fail' or 'null'`.
- Kind strings, verbatim: `invalid`, `too_large`, `refusal`, `bad_answer`, `rejected`, `network`, `not_sent`.
- Fatal in both modes: setup and setting errors, HTTP 401, HTTP 403, a quota-exhausted 429, and interrupts.
- Kinds come from where the error is raised, never from parsing message text.
- A record's `message` is the text the error shows in `'fail'` mode, without the `Decisions: ` prefix.
- Cutoff: 10 consecutive failed requests (`bad_answer`, `rejected`, `network`) per statement, counted across threads. A successful request resets the count. Rows left unsent get kind `not_sent` with the message `Not sent: 10 requests in a row failed; last failure: <message>`.
- Build: put the scratchpad venv `/private/tmp/claude-501/-Users-gzheng-Projects-Personal-duckdb-decide/85e7c204-0542-4f49-a968-6a76d4cd68b6/scratchpad/cmake-venv/bin` first on `PATH`, then run `make release`. The build dir uses Unix Makefiles, so don't set `GEN=ninja`. If `extension-ci-tools` is missing, run `git submodule update --init extension-ci-tools`.
- Tests:
  - Integration: `env -u AI_AGENT DUCKDB_CLI=$PWD/build/release/duckdb python3 test/integration.py`. Never use the Homebrew `duckdb`.
  - Unit: `c++ -std=c++17 -Wall -Isrc/include -Ithird_party test/providers_test.cpp -o <scratchpad>/providers_test && <scratchpad>/providers_test providers/*.json`.
- Shell rules: use `/bin/ls`, not `ls`. Wait on a PID, never with `pgrep -f`.
- Commit trailers: `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>` and `Claude-Session: https://claude.ai/code/session_018cm8GD3vH7asQQt6PLzBEG`.

## Review Focus

1. Two decide functions in one statement both fail. Both sets of records survive, and neither function clears the other's. Tested in Task 2.
2. A row with a NULL argument stays NULL, as today, and gets **no** record. Tested in Task 2.
3. Detail functions in `'null'` mode: a refused row gives a NULL struct plus a record. Tested in Task 2.
4. `decision_answers` in `'null'` mode: a failed request gives NULL plus a record whose `question` is the question list JSON. Tested in Task 3.
5. With all requests failing at the default concurrency of 4, the cutoff bounds the requests sent to at most 13 (10 + 4 − 1), not every row. Tested in Task 3.

---

### Task 1: Error kinds in the client

**Files:**
- Modify: `src/include/client.hpp`. This covers `Evaluate`'s throw sites (about lines 240–315) and the answer checks (`Number`, `Distribution`, `Answers`).
- Test: `test/providers_test.cpp`

**Interfaces:**
- Produces, in namespace `decide` (client.hpp):
  - `enum class ErrorKind { Fatal, Invalid, TooLarge, Refusal, BadAnswer, Rejected, Network, NotSent };`
  - `inline const char *KindName(ErrorKind k);` returns the kind strings from Global Constraints. `Fatal` returns `"fatal"`, which is never shown to users.
  - `struct DecisionError : std::runtime_error { ErrorKind kind; std::string request_id; DecisionError(ErrorKind, const std::string &message, std::string request_id = ""); };`
  - `inline ErrorKind StatusKind(long status, const std::string &body);` maps the status as follows:
    - Fatal: 401, 403, and a 429 where `QuotaExhausted(body)` is true.
    - Network: 408, any other 429, and 500–599.
    - Rejected: any other 4xx.
- In `Evaluate`, after `Validate`, throw `DecisionError` instead of `std::runtime_error`. Messages stay byte-identical. The kinds are:
  - **TooLarge:** `Request exceeds …`.
  - **Network:**
    - `transport failed`;
    - `server asked to retry after`;
    - `retries exhausted`.
  - **From `StatusKind`, carrying the request id:** the non-2xx block.
  - **BadAnswer:** `Invalid … JSON`, and any `std::runtime_error` from `Decode`/`Answers`. Catch it around those two calls, rethrow as BadAnswer with the same `what()` and the response's request id.
  - **Unchanged:** `Validate` and the question-shape checks before the HTTP call stay plain `std::runtime_error`. The caller treats them as fatal or invalid by where they are raised.
- `CancelledError` is unchanged.

- [ ] **Step 1: Write the failing test** in `test/providers_test.cpp`:

```cpp
assert(decide::StatusKind(401, "") == decide::ErrorKind::Fatal);
assert(decide::StatusKind(403, "") == decide::ErrorKind::Fatal);
assert(decide::StatusKind(429, R"({"error":{"code":"insufficient_quota"}})") == decide::ErrorKind::Fatal);
assert(decide::StatusKind(429, "") == decide::ErrorKind::Network);
assert(decide::StatusKind(408, "") == decide::ErrorKind::Network);
assert(decide::StatusKind(503, "") == decide::ErrorKind::Network);
assert(decide::StatusKind(400, "") == decide::ErrorKind::Rejected);
assert(decide::StatusKind(404, "") == decide::ErrorKind::Rejected);
assert(decide::StatusKind(422, "") == decide::ErrorKind::Rejected);
assert(std::string(decide::KindName(decide::ErrorKind::BadAnswer)) == "bad_answer");
assert(std::string(decide::KindName(decide::ErrorKind::NotSent)) == "not_sent");
decide::DecisionError e(decide::ErrorKind::Rejected, "m", "req_1");
assert(std::string(e.what()) == "m" && e.request_id == "req_1");
```

Use whatever `QuotaExhausted` already recognises as the quota body, and copy it from the existing mock's `no-quota` body if that differs from the one above.

- [ ] **Step 2: Run the unit test command and see it fail to compile** with `StatusKind` undeclared.
- [ ] **Step 3: Implement** the interfaces above in `client.hpp`.
- [ ] **Step 4: Run the unit test, then build and run the integration suite. Both must pass unchanged,** which proves `'fail'` mode is byte-identical.
- [ ] **Step 5: Commit** with `git commit -m "Classify decision errors by kind"`.

---

### Task 2: The setting, the error log, `decision_errors()`, and per-row failures

**Files:**
- Create: `src/include/error_log.hpp`, `src/error_log.cpp`
- Modify:
  - `src/decide_extension.cpp`: register the setting; `Execute`; `PlanBatch`; `LoadInternal`.
  - `CMakeLists.txt`: add `src/error_log.cpp` to both build macros.
- Test: `test/integration.py`

**Interfaces:**
- Consumes: `decide::DecisionError`, `ErrorKind` and `KindName` from Task 1.
- Produces, in `error_log.hpp` (namespace `duckdb`):
  - `struct ErrorRecord { string function, question, input, kind, message, request_id; uint64_t rows; };`
  - `class ErrorLog : public ClientContextState`:
    - `static constexpr const char *KEY = "decide_error_log";`
    - `QueryBegin(ClientContext &)` marks the next `Start()` as the first of a new statement.
    - `void Start();` clears the records and the cutoff count the first time it is called in a statement.
    - `void Add(ErrorRecord r);`
    - `vector<ErrorRecord> Records() const;`
    - Cutoff members for Task 3: `bool CutoffReached() const;`, `void RequestSucceeded();`, `void RequestFailed(const string &message);`, `string LastFailure() const;`
    - Every member holds one mutex.
  - `ErrorLog &GetErrorLog(ClientContext &)` returns `registered_state->GetOrCreate<ErrorLog>(ErrorLog::KEY)`.
  - `void RegisterErrorFunctions(ExtensionLoader &loader);` registers the setting `decisions_on_error` (VARCHAR, default `'fail'`, description `"'fail' stops the query at the first failed row; 'null' returns NULL for failed rows and records why in decision_errors()"`) and the table function `decision_errors()`.
  - `decision_errors()` columns, in order: `function` VARCHAR, `question` VARCHAR, `input` VARCHAR, `kind` VARCHAR, `message` VARCHAR, `request_id` VARCHAR (NULL when empty), `rows` UBIGINT.
  - `bool KeepGoing(ClientContext &)` reads the setting and throws `decisions_on_error must be 'fail' or 'null'` for any other value.
- In `Execute`, when `KeepGoing`:
  - call `GetErrorLog(context).Start()` once per chunk that has any non-NULL row;
  - turn each per-row failure into a NULL result plus a record. `rows` counts the row and its duplicates in the chunk.
- The function name in a record is the SQL name: `decision`, `decision_prob`, `decision_choice`, `decision_score`, `decision_choice_detail`, `decision_score_detail` or `decision_answers`. For `decision_answers`, `question` is the question-list text.
- **Per-row kinds in this task:**
  - **`invalid`:** any exception from one row's argument checks. That covers question building, labels, the threshold, a NULL option, and `Json::parse` of a `decision_answers` list. It also covers `CheckLimits` for that row.
  - **`too_large`:** `PlanBatch` on a single row over the limit. Give `PlanBatch` an extra `vector<PendingRow *> *oversized` parameter; when it is non-null, the row is appended there instead of throwing.
  - **`refusal`:** a typed function's answer of type `refusal`. The message is `<Provider> refused this decision`.
- **Still fatal:**
  - `Configuration`;
  - `decisions_batch_size` and `decisions_concurrency`;
  - `KeepGoing` itself;
  - everything in Task 3's request path (which stays fatal until Task 3).

- [ ] **Step 1: Write the failing tests** in `test/integration.py`, before the final `print`. Add one helper:

```python
null = setup + "SET decisions_on_error='null';\n"
def errors(sql, prefix=null):
    return run(sql + "; SELECT function, question, input, kind, message, request_id, rows::INTEGER AS rows FROM decision_errors() ORDER BY input", prefix=prefix)
```

The assertions, each run in its own session:

```python
    rows = run("SELECT i, decision_choice('row ' || i,'Q', CASE WHEN i = 1 THEN ['a','a'] ELSE ['a','b'] END) AS v FROM range(3) t(i) ORDER BY i", prefix=null)
    assert [r['v'] for r in rows] == ['a', None, 'a'], rows
    e = errors("SELECT decision_choice('row ' || i,'Q', CASE WHEN i = 1 THEN ['a','a'] ELSE ['a','b'] END) FROM range(3) t(i)")
    assert [(x['function'], x['input'], x['kind'], x['rows']) for x in e] == [('decision_choice', 'row 1', 'invalid', 1)] and 'unique' in e[0]['message'] and not e[0]['message'].startswith('Decisions')
    e = errors("SELECT decision('x','Q', 2) FROM range(3)")
    assert [(x['kind'], x['rows']) for x in e] == [('invalid', 3)] and 'Threshold' in e[0]['message']
    rows = run("SELECT decision_prob(x,'Q') AS v FROM (VALUES ('yes'), (repeat('x',10000000))) t(x)", prefix=null)
    assert sorted(r['v'] is None for r in rows) == [False, True]
    assert errors("SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), (repeat('x',10000000))) t(x)")[0]['kind'] == 'too_large'
    before = len(requests)
    rows = run("SELECT x, decision_prob(x,'Q') AS v FROM (VALUES ('yes'), ('refuse')) t(x) ORDER BY x", prefix=null)
    assert [r['v'] for r in rows] == [None, .8] and len(requests) == before + 1
    e = errors("SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), ('refuse')) t(x)")
    assert [(x['input'], x['kind'], x['message']) for x in e] == [('refuse', 'refusal', 'OpenAI Decisions refused this decision')]
    assert run("SELECT decision_choice_detail('refuse','Q',['a','b']) IS NULL AS v", prefix=null)[0]['v'] is True
    # NULL arguments are not failures; two functions in one statement both record.
    e = errors("SELECT decision_prob(NULL,'Q'), decision_prob('refuse','Q1'), decision_score('x','Q2',['low']) ")
    assert sorted(x['kind'] for x in e) == ['invalid', 'refusal'], e
    # The log: replaced by the next statement that runs a decide function, kept when read, empty in a new session.
    log = "SELECT count(*)::INTEGER AS n FROM decision_errors()"
    assert run(f"SELECT decision_prob('refuse','Q'); {log}; {log}", prefix=null)[0]['n'] == 1
    assert run(f"SELECT decision_prob('refuse','Q'); SELECT decision_prob('yes','Q'); {log}", prefix=null)[0]['n'] == 0
    assert run(log, prefix=null)[0]['n'] == 0
    assert run(f"SELECT decision_prob('refuse','Q'); SELECT 1; {log}", prefix=null)[0]['n'] == 1
    run("SET decisions_on_error='skip'; SELECT decision_prob('x','Q')", fail="decisions_on_error must be 'fail' or 'null'")
    run("SELECT decision_prob('refuse','Q')", fail='refused')  # 'fail' stays the default
```

If the mock's behaviour for `refuse` or for oversized input differs from these assumptions, keep each assertion's intent and adjust to the mock. Record any change in the report.

- [ ] **Step 2: Build and run it to see it fail**, with `Unrecognized configuration parameter "decisions_on_error"` or similar.
- [ ] **Step 3: Implement** the interfaces above. Route all record-building through one helper in `decide_extension.cpp`, e.g. `static void Fail(ErrorLog &log, Vector &result, const char *function, const PendingRow &row, const decide::DecisionError &e)`, which sets NULL on the row and on each of its copies.
- [ ] **Step 4: Build, then run the integration suite and the unit test.** Both must pass.
- [ ] **Step 5: Commit** with `git commit -m "Add decisions_on_error and decision_errors() for per-row failures"`.

---

### Task 3: Request failures and the cutoff

**Files:**
- Modify: `src/decide_extension.cpp` (`EvaluateAll`, `Execute`), `test/integration.py` (mock triggers and tests)

**Interfaces:**
- Consumes: `ErrorLog` with its cutoff members, `GetErrorLog`, `KeepGoing`, and the `Fail` helper from Task 2; `DecisionError` from Task 1.
- Produces: `EvaluateAll` with `ErrorLog *log` as an extra parameter, where `nullptr` means `'fail'` mode. It returns `vector<Outcome>`, where `struct Outcome { Json answers; string model; std::shared_ptr<decide::DecisionError> error; };`.
  - **In `'fail'` mode (`log == nullptr`)** behaviour is exactly today's. The first error stops the others and is rethrown.
  - **In `'null'` mode:**
    - Before sending each request, if `log->CutoffReached()`, don't send it. Set its outcome error to `NotSent` with the message `Not sent: 10 requests in a row failed; last failure: <log->LastFailure()>`.
    - A `DecisionError` of kind `Fatal`, a `CancelledError`, an interrupt, or any non-`DecisionError` exception stops everything and is rethrown, as in `'fail'` mode.
    - A `DecisionError` of another kind becomes that request's outcome and calls `log->RequestFailed(e.what())`. It does not stop sibling requests.
    - Success calls `log->RequestSucceeded()`.
  - `ErrorLog::CutoffReached()` is true once 10 consecutive `RequestFailed` calls have happened with no `RequestSucceeded` between them.
- In `Execute`, a request whose outcome has an error calls `Fail` for every row in that request, including duplicates, and for `decision_answers` for every slot that maps to it.

- [ ] **Step 1: Add the mock triggers and write the failing tests.**

Mock triggers (in the `/v1/decisions` handler, next to the existing ones):
- `text.startswith('reject ')` → 422 with header `x-request-id: req_<rest of text>` and body `{"error":{"message":"bad request"}}`.
- `text == 'not-found'` → 404 with no body.

Tests (`null` and `errors` come from Task 2):

```python
    # One bad answer fails its whole batch; other batches keep their answers.
    q = "SELECT i, decision_prob(CASE WHEN i = 7 THEN 'invalid' ELSE 'row ' || i END,'Q') AS v FROM range(45) t(i) ORDER BY i"
    rows = run(q, prefix=null)
    assert [r['v'] is None for r in rows] == [i < 20 for i in range(45)] and rows[20]['v'] == .9
    e = errors(q.replace(' ORDER BY i', ''))
    assert len(e) == 20 and {x['kind'] for x in e} == {'bad_answer'} and all('out of range' in x['message'] for x in e)
    # rejected carries the request id; network after retries; a failure does not cancel siblings.
    e = errors("SET decisions_batch_size=1; SELECT decision_prob(x,'Q') FROM (VALUES ('reject 1'), ('slow-down')) t(x)")
    assert [(x['kind'], x['request_id']) for x in e] == [('rejected', 'req_1'), ('network', None)], e
    before = len(requests)
    rows = run("SET decisions_batch_size=1; SET decisions_concurrency=2; SELECT decision_prob(x,'Q') AS v FROM (VALUES ('reject 1'), ('sleep 0.5 a'), ('sleep 0.5 b')) t(x)", prefix=null)
    assert len(requests) == before + 3 and sorted(r['v'] for r in rows if r['v'] is not None) == [.8, .8]
    # decision_answers: NULL plus a record holding the question list.
    e = errors(f"SELECT decision_answers('reject 2','{two}')")
    assert e[0]['function'] == 'decision_answers' and e[0]['question'] == two and e[0]['kind'] == 'rejected'
    # Still fatal in 'null' mode.
    run("SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), ('unauthorized')) t(x)", prefix=null, fail='HTTP 401')
    run("SELECT decision_prob('no-quota','Q')", prefix=null, fail='exceeded your current quota')
    run("SET decisions_provider='nope'; SELECT decision_prob('x','Q')", prefix=null, fail='Unknown decisions_provider')
    # The cutoff: exactly 10 sent at concurrency 1; earlier answers kept; the rest not_sent.
    cut = "SET decisions_batch_size=1; SET decisions_concurrency=1; "
    before = len(requests)
    rows = run(cut + "SELECT i, decision_prob(CASE WHEN i = 0 THEN 'yes' ELSE 'reject ' || i END,'Q') AS v FROM range(16) t(i) ORDER BY i", prefix=null)
    assert len(requests) == before + 11 and rows[0]['v'] == .8 and all(r['v'] is None for r in rows[1:])
    e = errors(cut + "SELECT decision_prob(CASE WHEN i = 0 THEN 'yes' ELSE 'reject ' || i END,'Q') FROM range(16) t(i)")
    assert sorted(x['kind'] for x in e) == ['not_sent'] * 5 + ['rejected'] * 10
    assert all(x['message'].startswith('Not sent: 10 requests in a row failed; last failure: OpenAI Decisions HTTP 422') for x in e if x['kind'] == 'not_sent')
    # A success resets the count.
    before = len(requests)
    run(cut + "SELECT decision_prob(CASE WHEN i = 9 THEN 'yes' ELSE 'reject ' || i END,'Q') FROM range(19) t(i)", prefix=null)
    assert len(requests) == before + 19
    # 404 for every request trips it too; at default concurrency at most 13 are sent.
    before = len(requests)
    run("SET decisions_batch_size=1; SELECT decision_prob('not-found' || repeat(' ', i),'Q') FROM range(40) t(i)", prefix=null)
    assert 10 <= len(requests) - before <= 13
```

The 404 query needs the `not-found` trigger to match after stripping trailing spaces (`text.strip() == 'not-found'`), so that the 40 inputs stay distinct. Adjust the trigger, not the intent.

- [ ] **Step 2: Build and run them to see them fail.** Expect the 45-row case to raise `out of range` instead of returning rows.
- [ ] **Step 3: Implement** the interfaces above.
- [ ] **Step 4: Build, then run the integration suite and the unit test.** Both must pass.
- [ ] **Step 5: Commit** with `git commit -m "Keep going after failed requests, with a cutoff after 10 failures in a row"`.

---

### Task 4: Dry run and README

**Files:**
- Modify: `src/dry_run.cpp` (copied settings, `Columns()`, `Row`), `src/include/dry_run.hpp` (`DryRunTotals`, `Record`), `src/decide_extension.cpp` (the counting branch), `README.md`
- Test: `test/integration.py`

**Interfaces:**
- Consumes: Task 2's per-row failure path. In counting mode, `invalid` and `too_large` rows are already excluded from `pending` and the batches before the counting branch.
- Produces:
  - `DryRunTotals.rows_failing` (uint64_t), and `Record(calls, rows_failing, rows_sent, request_bytes)`.
  - The column `rows_failing` UBIGINT, placed right after `duplicates_merged`.
  - The definitions change as follows:
    - `calls` = rows whose arguments are all non-NULL;
    - `rows_failing` = those that fail before sending, counted with their duplicates;
    - `duplicates_merged = calls − rows_failing − rows_sent`.
  - `decisions_on_error` joins the settings the dry run copies onto its internal connection.
  - Records written on the internal connection never reach the caller's log, because it is a separate `ClientContext`.

- [ ] **Step 1: Write the failing tests**

```python
    d = dry("SELECT decision_choice('row ' || i,'Q', CASE WHEN i = 1 THEN ['a','a'] ELSE ['a','b'] END) FROM range(3) t(i)", prefix=null)
    assert (d['calls'], d['rows_failing'], d['rows_sent'], d['duplicates_merged'], d['requests']) == (3, 1, 2, 0, 1), d
    assert dry("SELECT decision_prob('x','Q')")['rows_failing'] == 0
    dry("SELECT decision_choice('x','Q',['a','a'])", fail='unique')  # 'fail' mode still errors
    log = "SELECT count(*)::INTEGER AS n FROM decision_errors()"
    assert run(f"SELECT decision_prob('refuse','Q'); FROM decision_dry_run('SELECT decision(''x'',''Q'',2)'); {log}", prefix=null)[0]['n'] == 1
```

- [ ] **Step 2: Build and run them to see them fail**, with a `KeyError: 'rows_failing'`.
- [ ] **Step 3: Implement** the interfaces above.
- [ ] **Step 4: Write the README.** Add a section `### When some rows fail` under `## Execution and limits`. Cover:
  - The setting, with the workflow example from the spec's "Joining back" section.
  - A table of the seven kinds, saying which mean data and which mean network.
  - What still stops the query.
  - The cutoff, in one paragraph: exact numbers and the `not_sent` message.
  - The log's lifetime, and that it can't be read in the same statement.
  - That a struct input is logged in DuckDB's text form, plus advice to include an id in the input.
  - Why `TRY(...)` isn't recommended: it re-sends rows one at a time and gives no reason.
  - The dry run's `rows_failing`.
  - A version note: "Added in 0.2.3".

  Also:
  - Add `decision_errors()` to the functions table.
  - Add `rows_failing` to the dry-run column table.
  - Add `decisions_on_error` wherever the README lists the settings.
- [ ] **Step 5: Build, then run the integration suite and the unit test.** Both must pass.
- [ ] **Step 6: Commit** with `git commit -m "Count failing rows in decision_dry_run and document decisions_on_error"`.
