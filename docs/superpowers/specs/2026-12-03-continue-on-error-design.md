# Continue on error — design

## Intent and the why

A long `decide` run over a real table (the maintainer's case: classifying firms from their
descriptions and other columns) can fail on a handful of rows. Today the first failure ends the
query: requests still in flight are aborted and answers that already came back, and were paid for,
are thrown away. Rerunning pays for them again.

The maintainer wants the run to finish, and then to **inspect the failed rows to decide whether
each failure came from the data or from the network.** So a failed row must carry a reason that
separates those two, and the answers that succeeded must be kept.

## Goals

- An opt-in mode in which a failed request or row yields NULL for the affected rows, and the query
  finishes with every answer that succeeded.
- A per-row record of each failure, with a `kind` that separates data problems from network
  problems, the provider's message and its request id.
- Works with every decide function, including `decision()` and `decision_prob()`.

## Non-goals

- No automatic re-sending of a failed batch one row at a time (it costs money). The user reruns the
  failed rows.
- No durable log across sessions.
- No change to the default behaviour.

## Anti-goals

- **A NULL that looks like a real answer with no way to tell why.** Every NULL produced by this
  mode has a matching record.
- **Paying for many failures that were certain.** Errors that would fail every remaining request
  (bad key, exhausted quota, bad settings) still stop the query.
- **Hours spent on a run that can only produce NULLs.** A provider outage, a wrong model (404) or a
  billing problem (402) trips a cutoff instead of trying every row.

## Approaches considered

- **A. NULL results plus a `decision_errors()` table function (chosen by the maintainer).** Works
  with every function and keeps the reason. The reason lives beside the results, not on the row.
- B. An `error` field on the detail functions. Rejected: only the detail functions could carry it.
- C. DuckDB's `TRY(...)`. Rejected: it re-sends the failed batch one row at a time and gives a NULL
  with no reason. The README mentions it as not recommended for this.

## Design

### Setting

`SET decisions_on_error = 'fail' | 'null'`. The default is `'fail'`, which is today's behaviour
exactly. Any other value is an error: `decisions_on_error must be 'fail' or 'null'`.

### What still stops the query in `'null'` mode

- Setting and setup errors: unknown provider, bad model, bad endpoint, missing key or provider
  parameter, `decisions_batch_size` or `decisions_concurrency` out of range, external access
  disabled.
- **Authentication and quota:** HTTP 401 and 403, and a 429 whose body says the quota is exhausted
  (`insufficient_quota`). Every later request would fail the same way. *(my call)*
- Interrupts (Ctrl-C, `max_execution_time`).
- Errors that are not tied to one row's data: an invalid `decision_answers` question list is
  per-row data, so it is *not* in this list (see below).

### What becomes a NULL plus a record

| `kind` | Data or network | Raised by |
| --- | --- | --- |
| `invalid` | data | the row's own arguments, before any request: a NULL option, a bad or duplicate label, a threshold outside 0–1, a provider limit (too many choices, too few levels, too many questions), an invalid `decision_answers` question list *(my call: labels and thresholds can come from columns, so they can be wrong for some rows only)* |
| `too_large` | data | one row alone exceeds the request size limit |
| `refusal` | data | the model refused that row (typed functions; `decision_answers` already returns refusals as JSON and is unchanged) |
| `bad_answer` | provider | the response could not be used: answer out of range, unknown choice, count, identity or type mismatch, malformed probabilities |
| `rejected` | data or request | any other HTTP 4xx, such as 400, 413 or 422 |
| `network` | network | transport failure, or 408, 429 (not quota) and 5xx/529 after the retries the client already makes, including a retry-after above the cap |
| `not_sent` | network or request | never sent, because the cutoff below had tripped; the message names the cutoff and repeats the last failure's message |

A request failure (`bad_answer`, `rejected`, `network`) affects every row in that request. Each of
those rows gets NULL and its own record with the same message and request id.

Rows not affected keep their answers. In `'null'` mode, a failed request no longer stops the other
requests in its chunk.

### The cutoff

Decided by the maintainer: when requests keep failing, stop sending but let the query finish.
- Within one statement, count **consecutive failed requests** (kinds `bad_answer`, `rejected`,
  `network`) across all chunks and threads. Any request that succeeds resets the count to 0.
  Failures raised before sending (`invalid`, `too_large`) and refusals do not count.
- When the count reaches **10**, no further request is sent for the rest of the statement. Rows that
  would have needed one get NULL and a `not_sent` record. Requests already in flight finish normally.
- The query ends normally with every answer it received. Rerunning the NULL rows picks up where it
  stopped.
- 10 is fixed, not a setting. *(my call)* The count is shared across threads, so "consecutive" means
  in the order requests finish. *(my call)*

### `decision_errors()`

```sql
FROM decision_errors();
```

One row per failed distinct (function, question, input) in a chunk:

| Column | Type | Meaning |
| --- | --- | --- |
| `function` | VARCHAR | e.g. `decision_prob` |
| `question` | VARCHAR | the instructions text (for `decision_answers`, the question list JSON) |
| `input` | VARCHAR | the input exactly as sent for that row (the same text a real request would carry) |
| `kind` | VARCHAR | as above |
| `message` | VARCHAR | the same text the error would have shown in `'fail'` mode, without the `Decisions: ` prefix |
| `request_id` | VARCHAR | the provider's request id when it gave one, else NULL |
| `rows` | UBIGINT | how many rows in the chunk shared this input and question (duplicates are merged) |

Lifetime *(my call)*:
- The log is per session.
- It holds the failures of the **most recent statement that ran a decide function in `'null'`
  mode**, and is replaced when the next such statement starts. Reading it with `FROM
  decision_errors()` does not clear it.
- It is empty in a new session and after a statement that ran in `'null'` mode with no failures.
- Using `decision_errors()` in the same statement as the decide functions that fill it is not
  supported; the README says to read it afterwards.

### Joining back

The README shows the intended workflow:

```sql
SET decisions_on_error = 'null';
CREATE TABLE labelled AS
  SELECT *, decision(description, 'Is this firm environmentally minded?') AS green FROM firms;
FROM decision_errors();                                   -- why each row failed
SELECT kind, count(*) FROM decision_errors() GROUP BY kind;  -- data or network?
```

For a function whose input is a struct or row, `input` is DuckDB's text form of that value, the
same text the request carries (as the README's input section already documents). A join back on the
raw column is not always possible. The README says to read the log, or to add an id to the input.
The log keeps one record per failed distinct input with no size limit. *(my call: those inputs are
already in the user's table)*

### Dry run

`decision_dry_run` follows the caller's `decisions_on_error`. *(my call: the dry run should predict
the real run)*
- The setting is copied onto the dry run's internal connection along with the other decide settings.
- In `'null'` mode, rows that fail before sending (`invalid`, `too_large`) are left out of
  `rows_sent`, `requests` and the byte counts, and counted in a new column `rows_failing` (UBIGINT,
  placed after `duplicates_merged`). In `'fail'` mode the dry run errors as today, and
  `rows_failing` is 0.
- A dry run never writes to or replaces the caller's `decision_errors()` log. Its records stay on
  the internal connection.

## Constraints

- DuckDB 2.0.0 extension API, C++17. Work goes on `feat/continue-on-error`, from `v2.x`.
- With `decisions_on_error = 'fail'`, behaviour and messages are unchanged.
- The kind must come from where the error is raised, not from parsing message text.
- The log must be safe to write from several request threads at once.

## Tests and docs

- **Integration tests (mock server):**
  - In `'null'` mode, a 45-row query with one failing input: the other rows keep their answers, the
    failed batch's rows are NULL, and `decision_errors()` lists each of them with the right kind.
  - One test per kind: `invalid`, `too_large`, `refusal`, `bad_answer`, `rejected`, `network`.
  - A failing request does not cancel the others in its chunk; the mock receives all of them.
  - 401, quota-exhausted 429 and setup errors still stop the query in `'null'` mode.
  - In `'fail'` mode, every existing error test still passes unchanged.
  - The log is replaced by the next statement that runs a decide function, survives reading, and is
    empty in a new session.
  - Duplicates: a failed input repeated in a chunk gives one record with `rows` equal to the count.
  - An invalid setting value is an error.
  - The cutoff: with every request failing (`network`), a query over enough rows sends exactly 10
    requests at `decisions_concurrency = 1` (at most 10 + concurrency − 1 otherwise), finishes, keeps earlier answers, and logs the rest as `not_sent`. A success between
    failures resets the count. A 404 for every request trips it the same way.
  - Dry run in `'null'` mode: an `invalid` row is counted in `rows_failing` and not in `rows_sent`;
    the caller's `decision_errors()` is unchanged by a dry run.
- **README:** a "When some rows fail" section under "Execution and limits": the setting, the
  kinds and which mean data or network, what still stops the query, the cutoff, the dry run's `rows_failing`, the workflow above, the log's
  lifetime, and why not `TRY(...)`.

## Left to the builder

- How the kind travels from the client code to the scalar functions (an exception type carrying a
  kind and request id is the obvious route).
- How the log is stored on the session, and how "most recent statement" is detected.
- Exact wording of new messages beyond those given here.
