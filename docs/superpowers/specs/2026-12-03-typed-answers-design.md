# Typed results from decision_answers

## Intent

`decision_answers(input, questions_json)` asks several questions about one input in one request.
Today it returns VARCHAR holding a JSON array, so every use starts with `->>`, casts, and array
positions. The maintainer uses its results three ways: as join keys, passed downstream, and stored
in tables. Typed results make the first two a plain field reference (`ON t.team = r.route`), and a
detail form keeps the probabilities worth storing for later threshold work and review.

## Goals

- `decision_answers` returns a STRUCT with one field per question, named by the question's `name`,
  holding the plain answer. *(maintainer's choice: change the existing function rather than add a
  new one)*
- `decision_answers_detail` returns a STRUCT with one field per question, each a STRUCT holding the
  answer plus confidence, probabilities, and whether it was refused. *(maintainer's choice: both
  forms; name chosen to match `decision_choice_detail`)*
- The question list must be a constant. A per-row list fails the query before any request is sent.
  *(maintainer's choice: reject, not fall back to JSON text)*
- Requests, batching, deduplication, concurrency, provider limits, and `decisions_on_error`
  behave as they do today for `decision_answers`.

## Non-goals

- No JSON-text form stays behind. Users who want JSON can write `to_json(decision_answers(...))`.
- No new question types, and no change to the question-list JSON format.
- No per-row question lists in any form.

## Anti-goals

- A result type that depends on how the call is written (STRUCT sometimes, VARCHAR other times).
- Refusals silently indistinguishable from missing answers.

## Compatibility

This breaks every existing query that reads `decision_answers` as text, so it ships in **0.3.0**,
not 0.2.x *(my call)*. The README gets a short "Upgrading from 0.2" note with before/after:

```sql
-- 0.2: decision_answers(x, q)->>'$[1].choice'
-- 0.3: decision_answers(x, q).route
```

## Approaches

1. **Change `decision_answers` to return a STRUCT, typed when the query is bound (chosen).** One
   name, one result type. Breaks existing text use, hence 0.3.0.
2. New functions (`decision_struct`, `decision_struct_detail`) typed at bind time, leaving
   `decision_answers` as JSON text. Compatible, but two ways to do the same thing. Not chosen.
3. A README recipe wrapping `decision_answers` in `json_transform` with a hand-written type. No
   code, but every question is written twice and refusals fail the cast or become silent NULLs.
   Not chosen.

The maintainer picked 1.

## Behaviour

### The question list

- Same JSON array as today: objects with `type` (`predicate`, `choice`, `score`), `name`,
  `instructions`, and `choices` or `levels`.
- It must be a constant expression that DuckDB can fold at bind time (a literal, or an expression of
  literals). Anything else — a column, a prepared-statement parameter, a subquery — fails at bind
  with: `decision_answers needs a constant question list, because each question becomes a field of
  the result`. *(wording my call)*
- The list is parsed and fully validated at bind time: the same shape checks `Evaluate` does today
  (nonempty array, known type, choices or levels present, choice/level labels nonempty and unique),
  plus the active provider's name rules and limits that can be checked without an input (question
  count, choice and level counts, name format). A bad list fails the query before anything is sent,
  in both `decisions_on_error` modes. *(my call: since the list is now a constant, it is query-level
  setup, not a row's data; the `invalid` kind no longer applies to `decision_answers` question lists)*
- Every question must have a `name` (today a list without names is accepted by some providers;
  it now fails at bind, since a nameless question has no field). *(my call)* Names must be unique ignoring case, because DuckDB STRUCT field
  names are case-insensitive. Error: `Question names must be unique ignoring case: 'Route' and
  'route'`. *(my call)*
- `_refused` is reserved in `decision_answers` (it is the refusal field) and rejected as a question
  name in both functions, so the two functions accept the same lists. *(my call)*
- A NULL question list (`NULL`, `NULL::VARCHAR`) fails at bind: `decision_answers needs a question
  list, not NULL`. A NULL list has no questions to build fields from, and any fallback type would
  make the result type depend on how the call is written. This is the one exception to "any
  top-level NULL argument gives NULL", and the README says so. *(my call)*

### `decision_answers(input, questions)` — plain form

One field per question, in list order, then `_refused`:

| Question type | Field type | Value |
| --- | --- | --- |
| `predicate` | DOUBLE | probability the condition is true (as `decision_prob`) |
| `choice` | VARCHAR | the chosen value (as `decision_choice`) |
| `score` | DOUBLE | the provider's score, a weighted level index from 0 (as `decision_score`) |

- `_refused`: `VARCHAR[]`, the names of refused questions in list order; empty when none were.
- A refused question's field is NULL. Other questions in the same row still carry their answers.
- A predicate is a probability, not a BOOLEAN, so the caller picks the cutoff
  (`r.damaged >= 0.7`). *(my call: matches `decision_prob` and keeps the information)*

```
{'damaged': 0.92, 'route': 'support', 'urgency': 1.25, '_refused': []}
```

### `decision_answers_detail(input, questions)` — detail form

One field per question, in list order, each a STRUCT; then `_model`:

| Question type | Field type |
| --- | --- |
| `predicate` | STRUCT(probability DOUBLE, refused BOOLEAN) |
| `choice` | STRUCT(choice VARCHAR, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN) |
| `score` | STRUCT(score DOUBLE, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN) |

- `_model`: VARCHAR, the model id that answered (as `model` in the detail functions).
- `probabilities` is keyed by label in the order given, as in `decision_choice_detail` and
  `decision_score_detail`. `confidence` and `probabilities` are NULL when the provider omits them.
  A distribution that is present must be valid, as in the existing detail functions; an invalid one
  is a `bad_answer` for the request (fails the query in 'fail' mode).
- A refused question has `refused = true` and every other field NULL. Answered questions have
  `refused = false`.
- `_model` is reserved alongside `_refused` in both functions. *(my call)*

### Failures and NULLs

- A NULL input gives a NULL STRUCT and sends nothing.
- With `decisions_on_error = 'null'`, a failed row gives a NULL STRUCT (not a STRUCT of NULLs) and
  is logged in `decision_errors()` exactly as today, with `function` = `decision_answers` or
  `decision_answers_detail`.
- Answers are still checked for matching names, types, and counts before they are assigned.

### Other functions

- `decision_dry_run` counts `decision_answers_detail` like `decision_answers`. A query it cannot
  bind (for example a per-row list) fails the dry run with the same bind error.
- `decision_errors()` keeps its columns; its `question` column holds the question-list JSON for both
  functions.

## Constraints

- C++17, DuckDB 2.0.0 loadable extension. The result type comes from a bind function that folds the
  second argument; execution reads the parsed list from bind data, not from the argument vector.
- The wire format, providers, and request path are unchanged; only how answers become a SQL value
  changes.
- All existing integration tests that read `decision_answers` as JSON move to the STRUCT form;
  tests for per-row lists (`invalid` records, the dry-run `rows_failing` case built on them) are
  replaced by bind-time failure tests.

## Left to the builder

- How bind data carries the parsed list and the result type, and how DuckDB equality/hashing of
  bind data is satisfied.
- Whether the plain form is built from the detail form or both from the parsed answers.
- Exact README layout, as long as it covers both forms, the constant-list rule, refusals,
  `_refused`/`_model`, and the 0.2 → 0.3 upgrade note.
