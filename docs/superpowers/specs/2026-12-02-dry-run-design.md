# Dry run — design

## Intent and the why

Before running `decide` over a real table (the maintainer's case: classifying firms from their
descriptions and other columns), users want to know **what it will cost and how long it will take**.
Today the only way to find out is to run the query and pay. A dry run counts exactly what would be
sent, without sending anything, and turns that into rough cost and time estimates.

## Goals

- Run the user's query with the decide functions counting instead of sending.
- Report the exact requests, rows and bytes, after the same per-chunk deduplication, batching and
  splitting a real run would do.
- Estimate input tokens, cost when a price is given, and time when seconds-per-request is given.
- Strictly free: no network requests, and no API key needed.
- Surface the errors a real run would hit before sending (too many choices, oversized rows, bad
  thresholds) for free.

## Non-goals

- No paid sampling. The maintainer chose rougher estimates over spending on a sample.
- No built-in prices or latencies. They go stale, and a stale default makes the whole report wrong.
- No token-exact counts (there is no tokenizer), and no output-token estimate.
- No tracking of real usage from actual runs. That is separate work.

## Anti-goals

- **The dry run must never produce output that looks like real results.** It must never let a
  query write data. That rules out a session setting that makes the functions return NULL.
- No network access, whatever the settings.

## Approaches considered

- **A. A table function that takes the query as text (chosen).** It runs the query on an internal
  connection whose decide functions count instead of send, and discards the query's output. Nothing
  escapes, so nothing can be written. The cost: quotes inside the string need doubling, and
  temporary tables and views from the caller's session are not visible.
- B. A `SET decisions_dry_run` setting plus a report function. Rejected: `CREATE TABLE AS` or a
  forgotten setting would silently produce NULL "results".
- C. Estimate from table sizes without running the query. Rejected: it cannot see filters,
  duplicates or batch splitting, so it is often badly off.

## Design

### SQL

```sql
FROM decision_dry_run(query VARCHAR
                      [, price_per_million_tokens := DOUBLE]
                      [, seconds_per_request := DOUBLE]);
```

`query` must be exactly one `SELECT` statement. Anything else (INSERT, CREATE, COPY, SET, PRAGMA,
or more than one statement) is an error before anything runs:
`decision_dry_run accepts a single SELECT statement`.

That check is why the dry run cannot write data. A `SELECT` that calls a table function with side
effects is out of scope; this guard is for the decide functions. *(my call)*

### Result: one row

| Column | Type | Meaning |
| --- | --- | --- |
| `exact` | BOOLEAN | true when every decide function result only feeds the query's output columns. False when any feeds a filter, sort, limit, join, grouping or another decide function, because then the counts are a **lower bound** (see "Chained queries") |
| `provider`, `model` | VARCHAR | the provider and model the real run would use |
| `calls` | UBIGINT | decide function calls that reach planning: rows the function does not skip for having a NULL argument *(my call)* |
| `rows_sent` | UBIGINT | records sent after per-chunk deduplication |
| `duplicates_merged` | UBIGINT | `calls − rows_sent` |
| `requests` | UBIGINT | HTTP requests that would be sent |
| `mb_sent` | DOUBLE | total encoded request bodies, in MiB |
| `largest_request_mb` | DOUBLE | the largest single body |
| `est_input_tokens` | UBIGINT | `bytes_sent / 4`, rounded. A rough English-text rule of thumb, labelled as an estimate in the docs. *(my call)* |
| `est_cost` | DOUBLE | `est_input_tokens / 1e6 × price_per_million_tokens`, or NULL when no price is given. Input tokens only. |
| `rounds_best`, `rounds_worst` | UBIGINT | rounds of requests: see below |
| `est_minutes_low`, `est_minutes_high` | DOUBLE | `rounds × seconds_per_request / 60`, or NULL when not given |

**Rounds.** Requests are sent per chunk, up to `decisions_concurrency` at once, and DuckDB runs
chunks on up to `threads` threads at once. The two bounds are:
- `rounds_worst`: the sum, over chunks, of `ceil(chunk_requests / concurrency)`. This is as if
  chunks ran one after another.
- `rounds_best`: `max(ceil(requests / (concurrency × threads)), max over chunks of ceil(chunk_requests / concurrency))`.

The docs say that real time also depends on rate limits, retries and how fast DuckDB reads input.

### How it runs

- Bind parses `query` and checks that it is a single SELECT. Nothing runs at bind, so `EXPLAIN` and
  `PREPARE` stay cheap. The query runs once, when the table function initializes its scan. Errors
  from the query surface at execution. *(my call)*
- That step opens a **new `Connection` on the same `DatabaseInstance`**.
- The caller's current values are read and set locally on that connection: `decisions_provider`,
  `decisions_model`, `decisions_batch_size`, `decisions_concurrency`, `decisions_endpoint`, and
  `search_path` along with the current database and schema (`USE`), so unqualified table names
  resolve the same way. `threads` is database-wide, so it is already shared. No other settings are
  copied. *(my call)*
- A dry-run state object is registered on the internal connection's `ClientContext` (DuckDB's
  per-context registered state). No SQL setting exists for it, so a user cannot turn counting mode
  on in their own session.
- The decide scalar functions check for that state. When it is present, they run their usual
  validation, deduplication, batching and `PlanBatch` splitting, encode each request body to measure
  it, then record counts in the state instead of calling `EvaluateAll`, and set every output row to
  NULL. Those NULLs never leave the internal connection.
- Counters are updated from several threads, so they are thread-safe. Per-chunk request counts are
  kept to compute the rounds.
- The query result is consumed and discarded. Its output rows are never streamed to the caller.
- `enable_external_access = false` does not block a dry run, because no request is ever made.
  *(my call)* API keys are never read in counting mode.
- `decision_answers` counts one request per distinct row, just as a real run sends it. A real run
  has no size check before sending these requests, so the dry run adds no new error. It only
  reports the size in `largest_request_mb`. *(my call)*

### Chained queries

In counting mode every decide function yields NULL inside the internal connection. When a decide
result feeds something other than an output column, later operators see NULL where a real run
sees an answer. The counts are then a lower bound, for example
`WHERE decision(a,'q1') AND decision(b,'q2')` counts no calls for the second function.

Decided by the maintainer: count what can be counted, and flag it rather than guess or refuse.
- Before running, the dry run plans the query and walks the logical plan.
- `exact` is false if any decide function appears in a filter, join condition, ORDER BY, LIMIT or
  aggregate group or argument, or inside the arguments of another decide function.
- A decide function that appears only in the final projection, possibly wrapped in other scalar
  expressions, leaves `exact` true.
- If the walk can't classify an operator, `exact` is false. *(my call: it may wrongly report an
  inexact count, but it can never wrongly claim exactness)*

### Limitations, documented

- The internal connection sees committed tables, views and files. It does not see the caller's
  temporary tables or views, or uncommitted changes in an open transaction. A query that refers to
  them fails with DuckDB's usual "table does not exist" error. The docs suggest a real table or a
  file instead.
- The whole query runs, including reading all of its input. It is free but not instant on large
  inputs.

## Constraints

- DuckDB 2.0.0 extension API, C++17. Work goes on `feat/dry-run`, from `v2.x`.
- With no dry-run state present, the real path is unchanged: same requests, same bytes.
- The counting path must use the same planning code as the real path (`PlanBatch`, grouping and
  deduplication), so the counts cannot drift. Branch only at the point where requests would be sent.

## Tests and docs

- **Integration tests (mock server):**
  - For a set of representative queries, compare the dry run's `requests` and `rows_sent` with the
    request count the mock server records from a real run of the same query. Cover 45 rows at
    batch 20, 2,065 rows across chunks, duplicates, NULL rows, payload splitting, and Clef's
    64-question cap.
  - The mock server receives **no** requests during a dry run.
  - The dry run works with no secret and no key environment variable.
  - The dry run works with `enable_external_access = false`.
  - Non-SELECT and multi-statement input fails before anything runs.
  - Price and seconds arguments fill the estimate columns; without them those columns are NULL.
  - A query whose rows break a provider limit gives the same error as a real run.
  - `exact` is true for plain projections, including ones wrapped in casts or CASE. It is false
    for: a decide result in WHERE, two decide functions joined with AND in WHERE, ORDER BY ... LIMIT
    on a decide result, GROUP BY on a decide result, and a decide function nested inside another.
- **README:** explain `exact` and the lower-bound meaning.
- **README:** a "Dry run" section under "Execution and limits": the example, the meaning of each
  column, the bytes/4 rule of thumb and that it covers input only, the limitations, and a version
  note.

## Left to the builder

- How the dry-run state is passed to the scalar functions, and how results are collected.
- Whether `PlanBatch`'s encoded size is reused, or bodies are encoded again for `mb_sent`.
- Exact error wording beyond the single-SELECT message.
