# duckdb-decide

A native DuckDB extension that asks decision models yes/no, multiple-choice, and
rubric questions from SQL. It supports the **OpenAI Decisions API** (`gpt-6-luna`,
the default), **TypeSafe Jev**, and **Cloudflare Clef**. Each provider is a small
JSON file in [`providers/`](providers/), so other hosts with a supported API format
can be added without new code.

## Install from community

`decide` is available in the [DuckDB Community Extensions repository](https://duckdb.org/community_extensions/extensions/decide)
for DuckDB **2.0.0** on supported platforms:

```sql
INSTALL decide FROM community;
LOAD decide;
```

Community builds are signed and load in the normal DuckDB CLI. Configure your
provider credentials before evaluating rows; see [Setting API keys](#setting-api-keys).
TypeSafe Jev, provider files, `decision_providers()`, and per-provider secret
scopes need extension 0.2.1 or later. `decision_choice_detail`,
`decision_score_detail`, `decisions_concurrency`, and per-provider request limits
need 0.2.2 or later. `decision_dry_run`, option descriptions as a `MAP`, the
`decision_eval_*` evaluation functions, `decisions_on_error`,
`decision_errors()`, `decision_answers_detail`, and the typed `decision_answers`,
which returns a STRUCT instead of JSON text, need 0.3.0 or later; see
[Upgrading from 0.2](#several-questions-at-once). From 0.3.1, `duckdb_functions()`
lists each function's description, parameter names, and an example. Check your
installed version with
`SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'decide';`
and run `UPDATE EXTENSIONS (decide);` to pick up the latest community build.

## DuckDB compatibility

DuckDB loads an extension only into the DuckDB version it was built for. Only
DuckDB **2.0.x** (LTS) is supported, on the
[`v2.x`](https://github.com/gzheng92/duckdb-decide/tree/v2.x) branch with extension
releases `v0.2.*` and `v0.3.*`.

DuckDB versions before 2.0 are no longer supported. The last release for DuckDB
1.5.x is [`v0.1.1`](https://github.com/gzheng92/duckdb-decide/releases/tag/v0.1.1);
its code stays on the [`v1.x`](https://github.com/gzheng92/duckdb-decide/tree/v1.x)
branch but receives no further fixes or releases. Upgrade to DuckDB 2.0 for new
features and fixes.

Prebuilt binaries for each release are attached to
[GitHub Releases](https://github.com/gzheng92/duckdb-decide/releases). Supported
platforms: Linux (x86_64, ARM64), macOS on Apple Silicon, and Windows (x86_64).
Intel Macs and DuckDB-Wasm are not supported. See [RELEASING.md](RELEASING.md).

Each release has one zip per platform, holding `decide.duckdb_extension`. Keep that
file name when you `LOAD` it: DuckDB derives the extension's entry point from the
file name, so a renamed file fails with "did not contain the expected entrypoint".
Releases `v0.1.1`, `v0.2.0`, and `v0.2.1` attach bare binaries named like
`decide-v0.2.1-duckdb-v2.0.0-linux_amd64.duckdb_extension`. Rename the download to
`decide.duckdb_extension` before loading it.

## Build from source

Requires Git, CMake, a C++17 compiler, libcurl development headers, Python 3 for
mock tests, and DuckDB **2.0.0** (LTS). On an Apple Silicon Mac, Homebrew's tools are
usually in `/opt/homebrew/bin`.

Clone with `--recurse-submodules`, or run `git submodule update --init --recursive`.
The repo includes the standard DuckDB extension Makefile and a vcpkg manifest for
portable distribution builds: `make release` then `make test_release`.

```sh
./scripts/build.sh
# Run with your installed DuckDB 2.0.0 CLI:
duckdb -unsigned
```

```sql
LOAD 'build/release/extension/decide/decide.duckdb_extension';
CREATE OR REPLACE SECRET openai_key (TYPE decisions, API_KEY 'your-openai-key', SCOPE 'decisions://openai');
-- Or export OPENAI_API_KEY before starting DuckDB. See "Setting API keys" for other providers.

SELECT decision('A solar panel stores energy.', 'Does this mitigate climate change?');
SELECT decision_prob('A solar panel stores energy.', 'Does this mitigate climate change?');
SELECT decision('A solar panel stores energy.', 'Does this mitigate climate change?', 0.8);
SELECT decision_choice('A solar panel stores energy.', 'Which sector?',
                       ['energy', 'transportation', 'other']);
SELECT decision_score('The task fails but has a workaround.', 'How severe?',
                      ['cosmetic', 'workaround', 'blocked']);

-- A row STRUCT is passed as DuckDB's textual representation, preserving field names.
SELECT patent_id, decision_prob(p, 'Does this mitigate climate change?') AS green_prob
FROM patents p;
-- Use to_json(p) when you prefer JSON text as evidence.
```

Secrets are temporary by default, with API keys redacted from DuckDB's secret
listing; see [Setting API keys](#setting-api-keys). The `-unsigned` flag above is
for local build artifacts; community installation does not require it. The accepted
submission and maintenance procedure are documented in
[community/SUBMISSION.md](community/SUBMISSION.md).

## Providers

| Provider | `decisions_provider` | Default model | Key variable |
| --- | --- | --- | --- |
| OpenAI Decisions | `openai` (default) | `gpt-6-luna` | `OPENAI_API_KEY` |
| [TypeSafe Jev](https://docs.typesafe.ai/api) | `jev` | `jev-latest` | `TYPESAFE_API_KEY` |
| [Cloudflare Clef](https://developers.cloudflare.com/workers-ai/models/clef/) | `cloudflare` | `clef` | `CLOUDFLARE_API_TOKEN` |

`SELECT * FROM decision_providers()` lists the providers built into your binary,
with their formats, models, secret keys, and limits.

Pick a provider per session (or per query block), and optionally a model:

```sql
SET decisions_provider = 'jev';        -- 'openai' (default), 'jev', or 'cloudflare'
SET decisions_model = 'jev-1.14.0';    -- optional; empty uses the provider's default
SELECT decision_prob('Checkout fails for every customer.', 'Is this urgent?');
RESET decisions_model;                 -- before switching to another provider
```

`decisions_model` applies to whichever provider is selected, so reset it when you
switch.

### Setting API keys

Each provider looks for its key in this order:

1. a `decisions` secret scoped to that provider (`SCOPE 'decisions://<provider>'`);
2. a `decisions` secret with no scope;
3. the provider's environment variable.

> **Version note:** per-provider scopes need extension 0.2.1 or later. Version
> 0.2.0 and the unsupported 0.1.x releases only look for secrets without a scope.
> On those versions, omit `SCOPE` (for example `CREATE OR REPLACE SECRET openai_key (TYPE decisions, API_KEY
> 'sk-...')`) or use the environment variables below. Those versions support only
> OpenAI and Cloudflare Clef.

**Scope every secret to its provider.** An unscoped secret is used for every
provider, so switching `decisions_provider` would send that key to a different
company. Keys are redacted in `duckdb_secrets()`, and the HTTP client never logs
them.

**OpenAI** uses an API key from the OpenAI platform.

```sql
CREATE OR REPLACE SECRET openai_key (TYPE decisions, API_KEY 'sk-...', SCOPE 'decisions://openai');
-- openai is the default provider; nothing else to set.
```

**TypeSafe Jev** uses an API key from the TypeSafe developer console.

```sql
CREATE OR REPLACE SECRET jev_key (TYPE decisions, API_KEY 'your-typesafe-key', SCOPE 'decisions://jev');
SET decisions_provider = 'jev';
```

**Cloudflare Clef** uses an API token that can call Workers AI, plus your account
ID (shown in the Cloudflare dashboard).

```sql
CREATE OR REPLACE SECRET cf_key (TYPE decisions, API_KEY 'your-workers-ai-token',
                      ACCOUNT_ID 'your-account-id', SCOPE 'decisions://cloudflare');
SET decisions_provider = 'cloudflare';
```

You can keep all three secrets at once and switch with `SET decisions_provider`.
Each key is sent only to its own provider.

**Environment variables** are used when no secret matches. Set them before
starting DuckDB:

```sh
export OPENAI_API_KEY='sk-...'
export TYPESAFE_API_KEY='your-typesafe-key'
export CLOUDFLARE_API_TOKEN='your-workers-ai-token'
export CLOUDFLARE_ACCOUNT_ID='your-account-id'
duckdb -unsigned
```

**Saving a key across sessions:** secrets are temporary by default. `CREATE
PERSISTENT SECRET` keeps one for later sessions. DuckDB stores it **unencrypted**
under `~/.duckdb/stored_secrets/` (in a file only your user can read). Prefer
environment variables or a secrets manager on shared machines. Run
`LOAD decide` (or the `LOAD` path above) at the start of each session before
using a stored secret.

```sql
CREATE PERSISTENT SECRET jev_key (TYPE decisions, API_KEY 'your-typesafe-key', SCOPE 'decisions://jev');
DROP PERSISTENT SECRET jev_key;   -- to remove it
```

**Checking which key a provider will use:**

```sql
SELECT name, persistent, scope FROM duckdb_secrets() WHERE type = 'decisions';
SELECT name FROM which_secret('decisions://jev', 'decisions');
```

If no secret matches and the environment variable is unset, queries fail with
`Create a decisions secret or set <VARIABLE>`. If you add a provider of your own,
it reads its key the same way, from the scope `decisions://<name>` and its
`key_env` variable.

OpenAI Decisions accepts up to 400 questions per request, 2 to 255 choices, and
2 to 10 score levels, and an input of up to 10 MB; the extension keeps OpenAI
requests under 9 MiB so batched input stays within that. Since general
availability, OpenAI caches a long input shared across requests automatically
(see `cached_tokens` in your usage); typed functions batch different rows into
each request, so expect few cache hits from them.

Jev and Clef share the "System One" request format. Predicates become `noul`
questions, choices `choice`, and scores `score` (a probability-weighted index
starting at 0), so results mean the same as with OpenAI. Neither returns refusal
answers. Clef has extra limits: 64 questions per request (so batches are capped
at 64), 13 MiB per request (larger batches are split), 2 to 255 choices, 2 to 10
score levels, question names of letters, digits, `_`, `.`, `-` only, and
truncation of long text to fit its 65,536-token context. Jev has no question cap,
1 to 255 choices, up to 10 score levels, and a 64K-token request limit (32K for
the input plus any one question). Option counts are checked for every row before
any request is sent. Images are
not supported for any provider.

### Adding a provider

A host that speaks the OpenAI Decisions format or the System One format needs only
a JSON file in `providers/` and a rebuild. For example, a file for another Jev host
(an illustration, not shipped or tested) could be:

```json
{
  "name": "electronhub",
  "display_name": "Electron Hub Jev",
  "format": "systemone",
  "url": "https://api.electronhub.ai/v1/systemone",
  "default_model": "jev",
  "key_env": "ELECTRONHUB_API_KEY"
}
```

[`providers/README.md`](providers/README.md) documents every field. Provider files
are compiled into the extension and checked when it loads and in CI. API keys are
only sent to the URLs that shipped with your build. A new wire format needs a
small C++ class registered in `WireFormats()` in `src/include/providers.hpp`.

## Functions

| Function | SQL result |
| --- | --- |
| `decision(input, question[, threshold])` | BOOLEAN, probability >= threshold (default 0.5) |
| `decision_prob(input, question)` | DOUBLE, probability the condition is true |
| `decision_choice(input, question, labels \| MAP(label, description))` | VARCHAR, one supplied label |
| `decision_score(input, question, ordered_labels \| MAP(label, description))` | DOUBLE, weighted level index starting at 0 |
| `decision_choice_detail(input, question, labels \| MAP(label, description))` | STRUCT(choice, confidence, probabilities, model) |
| `decision_score_detail(input, question, ordered_labels \| MAP(label, description))` | STRUCT(score, confidence, probabilities, model) |
| `decision_answers(input, questions_json)` | STRUCT with one field per question, then `_refused`; see [Several questions at once](#several-questions-at-once) |
| `decision_answers_detail(input, questions_json)` | STRUCT with one STRUCT per question (answer, confidence, probabilities, `refused`), then `_model`; see [Several questions at once](#several-questions-at-once) |
| `decision_errors()` | Table of the rows that failed in the last statement run with `decisions_on_error = 'null'`; see [When some rows fail](#when-some-rows-fail) |
| `decision_dry_run(query[, price_per_million_tokens := ..., seconds_per_request := ...])` | Table with one row: what `query` would send; see [Dry run](#dry-run) |
| `decision_eval_binary(label, prob[, threshold])` | STRUCT(n, positives, best_threshold, threshold, agreement, kappa, precision, recall, calibration); `prob` may be a BOOLEAN |
| `decision_eval_choice(label, choice, labels[, confidence])` | STRUCT(n, agreement, kappa, per_label, confusion, routing) |
| `decision_eval_score(label, score, levels)` | STRUCT(n, exact_agreement, within_one, mean_abs_error, weighted_kappa, confusion) |

```sql
SELECT decision_choice(body, 'Which team?',
  MAP {'support': 'Faulty products', 'billing': 'Payments and refunds'});
```

Map keys are the labels, in the order written; a NULL description uses the label.

Any top-level NULL argument produces SQL NULL without making a request, with one
exception: `decision_answers` and `decision_answers_detail` need a question
list, so a NULL list fails the query. Empty, duplicate, or NULL option labels,
and empty-string descriptions, are errors. Typed functions raise an error on refusal instead of turning it into
false or zero. `decision_answers` marks refused questions in its `_refused` field
instead, and `decision_answers_detail` sets each refused question's `refused`.
The detail functions return the same answer as `decision_choice` and
`decision_score`, plus what the provider reports about it:

- `confidence`: DOUBLE from 0 (probability spread evenly) to 1 (all on one option).
- `probabilities`: MAP(VARCHAR, DOUBLE) from each label to its probability, in
  the order you gave them. Score levels are keyed by label, not index.
- `model`: the model id that answered. Providers often resolve an alias to a
  version (Jev reports a version such as `jev-1.14.0` for `jev-latest`); when a response names no
  model, this is the requested model.

`confidence` and `probabilities` are NULL when a provider omits them. A
distribution that is present must cover exactly the supplied labels, with values
from 0 to 1 summing to 1, or the query fails. Use them to route uncertain rows to
review instead of acting on them:

```sql
WITH d AS (
  SELECT ticket_id, decision_choice_detail(body, 'Which team?', ['support', 'billing', 'shipping']) AS r
  FROM tickets
)
SELECT ticket_id, r.choice,
       CASE WHEN r.confidence >= 0.8 THEN 'auto' WHEN r.confidence >= 0.4 THEN 'review' ELSE 'manual' END AS route,
       r.probabilities['billing'] AS billing_share, r.model
FROM d;
```

Pick the cutoffs from labeled examples; confidence describes the spread of the
answer, not whether it is correct.

### Several questions at once

For multiple independent questions about a shared input,
pass a questions array to `decision_answers`. It returns a STRUCT with one field
per question, named by the question's `name`, in list order:

```sql
WITH d AS (
  SELECT ticket_id, decision_answers(body, '[
    {"type":"predicate","name":"damaged","instructions":"Does this report damage?"},
    {"type":"choice","name":"route","instructions":"Which team?","choices":[
      {"value":"support","description":"Faulty products"},
      {"value":"billing","description":"Payments and refunds"}
    ]}
  ]') AS r
  FROM tickets
)
SELECT ticket_id, r.route, r.damaged >= 0.7 AS damaged
FROM d;
-- r is {'damaged': 0.92, 'route': 'support', '_refused': []}
```

| Question type | Field type | Value |
| --- | --- | --- |
| `predicate` | DOUBLE | probability the condition is true, as `decision_prob` |
| `choice` | VARCHAR | the chosen value, as `decision_choice` |
| `score` | DOUBLE | weighted level index from 0, as `decision_score` |

The last field, `_refused`, is a `VARCHAR[]` of the names of refused questions,
in list order; it is empty when none were. A refused question's field is NULL,
and the other questions in the row keep their answers.

The question list must be a constant (a literal, or an expression of literals),
because each question becomes a field of the result. A column, a subquery, or a
prepared-statement parameter fails with `decision_answers needs a constant
question list, because each question becomes a field of the result`. The list
is checked before anything is sent, in both `decisions_on_error` modes: its
shape, the active provider's limits and name rules, its names, and its options.
Every question needs a string `name`, names must be unique ignoring case (`Route`
and `route` clash, since DuckDB field names ignore case), and `_refused` and
`_model` are reserved. Each choice needs a nonempty string `value` and each level
a nonempty string `label`, unique within the question, and a `description`, if given, must
be a string. Quote names that are not plain identifiers: `r."has space"`.

A macro cannot take the list as a parameter: `CREATE MACRO m(x, q) AS
decision_answers(x, q)` fails, because the list must be constant. Put the
literal list in the macro body instead. The functions are volatile, so `SELECT
decision_answers(x, q).a, decision_answers(x, q).b` makes two paid requests per
row; compute the result once in a CTE or subquery, as above, and read its
fields from there.

`decision_answers_detail` takes the same arguments and returns, for each
question, a STRUCT with the answer plus what the provider reports about it, then
a last `_model` field (VARCHAR) with the model that answered:

| Question type | Field type |
| --- | --- |
| `predicate` | STRUCT(probability DOUBLE, refused BOOLEAN) |
| `choice` | STRUCT(choice VARCHAR, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN) |
| `score` | STRUCT(score DOUBLE, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN) |

`confidence` and `probabilities` mean what they do in `decision_choice_detail`
and `decision_score_detail`, and are NULL when the provider omits them; a
distribution that is present but invalid fails the request as a `bad_answer`. A
refused question has `refused = true` and every other field NULL; answered
questions have `refused = false`. There is no `_refused` list. Store the whole
result to keep the probabilities for later threshold work:

```sql
CREATE TABLE t AS
SELECT id, decision_answers_detail(body, '[
  {"type":"predicate","name":"damaged","instructions":"Does this report damage?"},
  {"type":"choice","name":"route","instructions":"Which team?","choices":[
    {"value":"support"},{"value":"billing"}]}
]') AS d
FROM tickets;
-- d is {'damaged': {'probability': 0.92, 'refused': false},
--       'route': {'choice': 'support', 'confidence': 0.53, 'probabilities': {'support': 0.9, 'billing': 0.1}, 'refused': false},
--       '_model': 'gpt-6-luna'}
```

Upgrading from 0.2: `decision_answers` returned the answers as JSON text. Read
fields instead, or use `to_json(decision_answers(...))` for JSON:

```sql
-- 0.2: decision_answers(x, q)->>'$[1].choice'
-- 0.3: decision_answers(x, q).route
```

0.3 also rejects, when the query starts, a per-row question list, questions
without names, and a NULL list.

## Execution and limits

Typed functions batch up to **20 non-NULL rows per request** by default. Within
each DuckDB chunk, rows with identical questions and options are grouped. Each
request contains a JSON array of records, with one uniquely named question that
explicitly targets each record. Results are checked for matching names, types,
and counts before they are assigned back to SQL rows. NULL rows are skipped.
Rows with the same input, question, and options are sent once per chunk, and
every copy gets that answer (each `decision` row still applies its own
threshold), so repeated values cost one evaluation per chunk. Large batches are
split to stay within the provider's request limit (16 MiB at most).

```sql
SET decisions_batch_size = 20; -- allowed extension range: 1 through 128
SET decisions_batch_size = 1;  -- disable cross-row batching; original input format
```

Batching shares evidence across records, so compare results against batch size 1
on representative labeled data before choosing a larger batch. This is an
extension technique using multiple API questions, not a native multi-input API.
`decision_answers` and `decision_answers_detail` preserve user-defined question
names and make one request per distinct row (identical inputs in a chunk share
one request);
its explicit questions already share that row's input.

Each chunk's requests run up to **4 at a time** by default:

```sql
SET decisions_concurrency = 8; -- allowed range: 1 through 32
SET decisions_concurrency = 1; -- one request at a time
```

Results keep row order. The first failed request in a chunk (for example an HTTP
error) stops new requests and aborts those in flight, and that first error is
reported; requests already sent may still be billed. (To keep going past failed
rows instead, see [When some rows fail](#when-some-rows-fail).) Refusals are answers, so they
are reported once the chunk's requests finish. Ctrl-C
and other query interrupts abort in-flight requests and retry waits within about
a second. DuckDB can run several chunks at once on its own threads, so the
number of requests in flight can reach `decisions_concurrency` times the thread
count; lower either setting (or `SET threads`) if your provider rate-limits you.

Deduplication applies only within a chunk (about 2,048 rows); there is no
persistent cache across chunks or queries. To evaluate each value exactly once
across a whole table, run the function over `SELECT DISTINCT` and join back.
Functions are marked volatile to prevent the SQL optimizer from precomputing
network calls. Repeating calls can incur repeated charges, so materialize results
you plan to reuse.

Requests time out after 30 seconds (10-second connection timeout). HTTP 429
(rate limited), 503 (OpenAI: overloaded), and 529 (System One: overloaded) are
retried at most twice with backoff, except a 429 for an exhausted quota, which
fails at once. Retries wait at least as long as the server's `Retry-After` or `retry-after-ms`
header asks; if the server asks for more than 20 seconds, the query fails at once
with that wait in the message. Transport failures are not retried because
billing status is ambiguous. Other HTTP failures are reported by status code, with
the server's explanation (up to 300 characters, API key redacted) and its request
id when it sends one. Input text and API keys are not logged by the HTTP client.
The extension limits request and response payloads to 16 MiB, or less when the
provider file sets `max_request_mib`. It respects
DuckDB's `enable_external_access=false` setting. Images and custom regional
endpoints are not supported.

Default local builds resolve DuckDB symbols from the CLI at load time (verified
with Homebrew on macOS). For Linux, embedding runtimes, or runtimes that hide
C++ symbols, use `EXTENSION_STATIC_BUILD=ON ./scripts/build.sh` to build a larger
binary with DuckDB linked in. CI uses this mode to avoid unresolved RTTI symbols
when loading into the Linux CLI. C++ extension binaries must match
the DuckDB version and platform.

### Dry run

`decision_dry_run` runs a SELECT and reports what its decide functions would
send, without sending anything:

```sql
FROM decision_dry_run('SELECT decision(description, ''Is this firm environmentally minded?'') FROM firms',
                      price_per_million_tokens := 1.25, seconds_per_request := 4);
```

Pass the query as a string, so double each quote inside it. The price and
seconds are optional. The result is one row:

| Column | Meaning |
| --- | --- |
| `exact` | true when the counts are exact; false when they are a lower bound (see below) |
| `provider`, `model` | the provider and model a real run would use |
| `calls` | rows whose arguments are all non-NULL |
| `rows_sent` | records sent after merging duplicates within each chunk |
| `duplicates_merged` | `calls - rows_failing - rows_sent` |
| `rows_failing` | rows that would fail before sending, with their duplicates; 0 unless `decisions_on_error = 'null'` |
| `requests` | HTTP requests a real run would send |
| `mb_sent` | total size of the request bodies, in MiB |
| `largest_request_mb` | size of the largest request body, in MiB |
| `est_input_tokens` | request bytes / 4, rounded |
| `est_cost` | `est_input_tokens / 1e6 * price_per_million_tokens`; NULL without a price |
| `rounds_best`, `rounds_worst` | rounds of requests if chunks run fully in parallel, or one after another |
| `est_minutes_low`, `est_minutes_high` | the rounds times `seconds_per_request`, in minutes; NULL without seconds |

`est_input_tokens` uses the rough rule of 4 bytes per token, and it and
`est_cost` cover input only. Real time also depends on rate limits, retries, and
how fast DuckDB reads the input.

During a dry run every decide function returns NULL. When a decide result feeds
a filter, sort, join, grouping, or another decide function, even through a CTE
or subquery, later steps see NULL where a real run sees an answer, so `exact` is
false and the counts are a lower bound. For example,
`WHERE decision(a, ...) AND decision(b, ...)` counts no calls for the second
function. Two decide results combined in CASE, COALESCE, AND, or OR also give
`exact = false`, because one can decide whether the other runs; so do two decide
calls in the lambdas of a list function such as `list_filter`. A sort, LIMIT, or
set operation such as UNION over the results also gives `exact = false`, even
when the decide results are not part of the sort: the check accepts decide calls
only in the final projections of the query. A decide result that only reaches
the output columns, even inside a cast or a CASE with no other decide result,
keeps `exact` true.

- The whole query runs, including reading all of its input, so a dry run is free
  but not instant.
- A SELECT that calls functions with side effects, such as `nextval`, still runs
  them.
- The query runs on a separate connection, so it does not see temporary tables
  or views, or uncommitted changes in an open transaction. Use a real table or a
  file instead.
- It needs no API key and sends nothing.
- It follows your `decisions_on_error` setting. With `'null'`, rows that would fail
  before sending are counted in `rows_failing` and left out of `rows_sent`,
  `requests`, and the byte counts. With `'fail'` such a row is an error, as in a
  real run. A dry run never changes your `decision_errors()` log.

> **Version note:** added in 0.3.0.

### When some rows fail

By default the first failed request ends the query, and answers already paid for
are thrown away. To keep them, ask for NULL on failed rows:

```sql
SET decisions_on_error = 'null';   -- 'fail' (default) or 'null'
CREATE TABLE labelled AS
  SELECT *, decision(description, 'Is this firm environmentally minded?') AS green FROM firms;
FROM decision_errors();                                      -- why each row failed
SELECT kind, count(*) FROM decision_errors() GROUP BY kind;  -- data or network?
```

Every NULL this mode produces has a record in `decision_errors()`. Failed rows
are NULL, and the query finishes with every answer that succeeded. The failed
rows are not retried; rerun them yourself. The setting accepts only `'fail'` and
`'null'`, in lower case; `SET` rejects any other value. `decision_errors()` has
one row per failed distinct input in a chunk:

| Column | Meaning |
| --- | --- |
| `function` | the function, such as `decision_prob` |
| `question` | the instructions text; for `decision_answers` and `decision_answers_detail`, the questions JSON |
| `input` | the input as sent for that row |
| `kind` | why it failed; see below |
| `message` | the text the error would have had in `'fail'` mode, without the `Decisions: ` prefix |
| `request_id` | the provider's request id when it gave one, else NULL |
| `rows` | how many rows in the chunk shared this input and question |

| `kind` | Means | Cause |
| --- | --- | --- |
| `invalid` | data | the row's own arguments, before any request: a NULL, empty, or duplicate label, a threshold outside 0 to 1, or a provider limit on choices or levels (a `decision_answers` or `decision_answers_detail` question list is checked when the query starts, so a bad one fails the query instead) |
| `too_large` | data | the row alone exceeds the request size limit |
| `refusal` | data | the model refused that row (typed functions; `decision_answers` lists refused questions in `_refused`, and `decision_answers_detail` sets each one's `refused`, instead) |
| `bad_answer` | provider | the response could not be used: an answer out of range, an unknown choice, a count, identity, or type mismatch, or malformed probabilities |
| `rejected` | data or request | any other HTTP 4xx, such as 400, 413, or 422 |
| `network` | network | 429 (not quota), 503, or 529 after the retries described above; or, without a retry, 408, any other 5xx, or a transport failure such as the 30-second timeout |
| `not_sent` | network or request | never sent, because the cutoff below had tripped |

A failed request affects every row in it (`bad_answer`, `rejected`, `network`):
each row is NULL and gets its own record with the same message and request id. A
failed request does not stop the other requests in its chunk.

Some errors still stop the query, because every later request would fail too:
setup and setting errors (an unknown provider, a bad model or endpoint, a missing
key, `decisions_batch_size` or `decisions_concurrency` out of range, external
access disabled), HTTP 401 and 403, a 429 for an exhausted quota, and interrupts
such as Ctrl-C and `max_execution_time`.

**Cutoff.** If 10 requests in a row fail (kinds `bad_answer`, `rejected`, or
`network`), the extension sends no more requests for the rest of the statement.
Rows that needed one get NULL and a `not_sent` record whose message is
`Not sent: 10 requests in a row failed; last failure: ` followed by the last
failure's message. Requests already in flight finish, and DuckDB runs chunks on
several threads at once, so a few more than 10 can be sent even with
`decisions_concurrency = 1`: at most about 10 + `decisions_concurrency` ×
`threads` − 1. Any success resets the count; `invalid`, `too_large`, and
`refusal` rows do not count. The count is shared across threads, so "in a row"
means in the order requests finish. The number 10 is fixed. A provider outage, a wrong model (404), or a
billing problem (402) ends in this cutoff instead of trying every row.

The log belongs to your session. It holds the failures of the most recent
statement that ran a decide function with `decisions_on_error = 'null'`, and the
next such statement replaces it. Reading it does not clear it. It is empty in a
new session and after a statement with no failures. A statement run in `'fail'`
mode leaves it alone. If a `'null'`-mode statement later stops on an error that
ends the query, the records it made before stopping stay in the log.
`decision_errors()` cannot be read in the same statement that fills it; read it
afterwards.

When the input is a struct or row, `input` is DuckDB's text form of that value,
the same text the request carries, so you cannot always join back on the raw
column. Include an id in the input (for example a struct with `id` and
`description`), and read it from the logged text. The log keeps one record per
failed distinct input, with no size limit.

DuckDB's `TRY(...)` is not recommended here. It re-sends a failed batch one row at
a time, which costs more, and it returns NULL with no reason.

> **Version note:** added in 0.3.0.

## Evaluating against labels

A model that disagrees with a person might need better inputs, a different
question, or a different model. The `decision_eval_*` aggregates help you tell
which. Give them answers you saved earlier next to human labels. They report
how well the model agrees, so you can check whether the inputs are enough for
the model to match a person, and compare setups (description alone, description
plus other columns, question wording, model) side by side with `GROUP BY`. They
make no API calls and cost nothing to run.

First save the answers, one row per item and setup, next to the human label.
Here `firm_preds` has `variant`, `human_green` (BOOLEAN) and `prob` (the saved
`decision_prob` result):

```sql
-- One row per setup, scored at the same fixed cutoff so the variants are comparable.
SELECT variant, e.n, e.kappa, e.agreement, e.precision, e.recall
FROM (SELECT variant, decision_eval_binary(human_green, prob, 0.5) AS e FROM firm_preds GROUP BY variant);
```

`decision_eval_binary` returns one STRUCT per group. With a third argument, as
above, `agreement`, `kappa`, `precision`, and `recall` are measured at that
cutoff, which is what you want when comparing setups. Without it they are
measured at `best_threshold`, the cutoff with the most agreement on these same
rows. Treat `best_threshold` as a suggested cutoff for `decision()`, not as a
fair score for comparing variants: it is chosen and scored on the same rows, so
it is optimistic.

The rule is exact. A row with `prob >= t` counts as yes, so every cutoff between
two neighbouring predicted probabilities gives the same answers. Among those
ranges with the highest agreement, the one whose midpoint is closest to 0.5 (the
default of `decision`) wins, then the lower one, and `best_threshold` is that
range's midpoint, which leaves the most room on both sides for new scores. For
rows (0.1, no) and (0.9, yes), any cutoff above 0.1 and up to 0.9 agrees fully,
so `best_threshold` is 0.5. The lowest range starts at 0 and the
predict-nothing range ends at 1. If the best cutoff predicts nothing positive, `kappa`
is 0 and `precision` is NULL, so with imbalanced labels do not rank variants
that way. If you saved `decision()` results, pass the BOOLEAN instead of the
probability; then there is no threshold or calibration.

`best_threshold` is stored exactly, so a midpoint can print with floating-point
noise, such as `0.30000000000000004` for the range (0.2, 0.4]. Round it where
you display it, and pass the exact value on to `decision()`:

```sql
SELECT variant, round(e.best_threshold, 3) AS best_threshold, e.agreement
FROM (SELECT variant, decision_eval_binary(human_green, prob) AS e FROM firm_preds GROUP BY variant);
```

`calibration` is a list of ten bins over [0, 1] showing whether a stated
probability means what it says. Compare `mean_prediction` with `positive_rate`
in each bin; empty bins are left out:

```sql
SELECT variant, c.*
FROM (SELECT variant, unnest(decision_eval_binary(human_green, prob).calibration) AS c
      FROM firm_preds GROUP BY variant);
```

For categories, pass the same list you gave `decision_choice`. If you saved
`decision_choice_detail` results, pass `r.confidence` too to see how agreement
changes as you route only the confident rows to automation:

```sql
-- tickets_preds has human_team (VARCHAR) and r, a saved decision_choice_detail result.
SELECT e.n, e.agreement, e.kappa, e.per_label, e.confusion
FROM (SELECT decision_eval_choice(human_team, r.choice, ['support', 'billing', 'shipping']) AS e
      FROM tickets_preds);

-- Agreement among the rows at or above each confidence cutoff.
SELECT m.min_confidence, m.coverage, m.agreement
FROM (SELECT unnest(decision_eval_choice(human_team, r.choice,
                    ['support', 'billing', 'shipping'], r.confidence).routing) AS m
      FROM tickets_preds);
```

`routing` has one row per cutoff 0.0, 0.1, ..., 0.9. `coverage` is the share of
rows at or above the cutoff, and `agreement` is measured on those rows. Read down
the table and pick the lowest `min_confidence` whose agreement you accept, then
use that value as the `'auto'` cutoff (the `r.confidence >= 0.8` test) in the
routing example above.

For ordered levels, pass the same list you gave `decision_score` and the saved
score. The model's level is the score rounded to the nearest index, with halves
rounding up:

```sql
SELECT e.n, e.exact_agreement, e.within_one, e.mean_abs_error, e.weighted_kappa
FROM (SELECT decision_eval_score(human_severity, score, ['cosmetic', 'workaround', 'blocked']) AS e
      FROM severity_preds);
```

`within_one` counts levels that differ by at most one, `mean_abs_error` uses the
unrounded score, and `weighted_kappa` penalizes larger misses more.

**Reading kappa.** Plain agreement flatters a model when one class is common: a
model that always says "no" agrees with people on 90% of rows when 90% are "no".
Cohen's kappa corrects for the agreement that chance alone would give. 0 means no
better than chance, 1 means perfect agreement, and below 0 means worse than
chance. As a rough guide only, Landis and Koch (1977) call 0.00 to 0.20 slight,
0.21 to 0.40 fair, 0.41 to 0.60 moderate, 0.61 to 0.80 substantial, and above
0.80 almost perfect; below 0 is worse than chance. The bands are conventions, not tests; judge by what an error
costs you. `weighted_kappa` is the same idea for ordered levels, with partial
credit for near misses. Kappa is NULL when it is undefined, for example when
the human labels use only one class. Precision is likewise NULL when nothing was predicted positive.

**Rules to know.**

- `threshold`, `labels`, and `levels` must be constants (not a column or a `$1`
  parameter), and they are checked when the query is planned. `threshold` must
  be in [0, 1]; `labels` must be nonempty and unique; `levels` must be unique
  and have at least 2.
- Rows with any NULL argument are skipped, and a group with no usable rows
  returns NULL. A NaN is an error. A probability, confidence, or score out of
  range is an error.
- Labels must match the option list exactly, for both the human label and the
  model's answer. A value that is not in the list is an error that names it, such
  as `Label 'Energy ' is not one of the labels`, so a typo cannot pass for a model
  mistake. Normalize human labels first, for example with `lower(trim(label))`,
  or map them through a correction table:

```sql
SELECT decision_eval_choice(lower(trim(human_sector)), r.choice, ['energy', 'transportation', 'other'])
FROM patents_preds;
```

**Comparing batch sizes.** The [Execution and limits](#execution-and-limits)
section advises checking a larger `decisions_batch_size` against batch size 1. To do it, answer each item twice,
store both as variants, and compare. This makes two full runs, and you pay for
both:

```sql
SET decisions_batch_size = 1;
CREATE TABLE firm_preds AS
  SELECT 'batch 1' AS variant, human_green, decision_prob(description, 'Is this firm green?') AS prob FROM firms;
RESET decisions_batch_size;  -- back to the default of 20
INSERT INTO firm_preds
  SELECT 'batch 20', human_green, decision_prob(description, 'Is this firm green?') FROM firms;

SELECT variant, e.n, e.kappa, e.agreement
FROM (SELECT variant, decision_eval_binary(human_green, prob, 0.5) AS e FROM firm_preds GROUP BY variant);
```

## Tests

```sh
DUCKDB_CLI=/opt/homebrew/bin/duckdb python3 test/integration.py
c++ -std=c++17 -Isrc/include -Ithird_party test/providers_test.cpp -o providers_test
./providers_test providers/*.json
c++ -std=c++17 -Wall -Isrc/include test/evaluate_test.cpp -o evaluate_test && ./evaluate_test
```

Tests use a loopback mock service, replace the API key with a dummy credential,
and exercise the actual loadable extension. No live API calls are made by this
suite. The `decisions_endpoint` setting is empty (use the provider's URL) or
HTTP on `127.0.0.1` for these tests; redirects are disabled. `providers_test`
checks every provider file with the extension's own parser, along with the
validator's rejection of malformed files, without building DuckDB.

## References

- [Official Decisions guide](https://developers.openai.com/api/docs/guides/decisions)
- [Official API reference](https://developers.openai.com/api/reference/resources/decisions/methods/create)
- [TypeSafe System One API reference](https://docs.typesafe.ai/api)
- [Cloudflare Clef model page](https://developers.cloudflare.com/workers-ai/models/clef/)

Probabilities are model estimates; set thresholds using labeled examples for your
application. This project is an independent DuckDB integration, not an official
extension of OpenAI, TypeSafe, Cloudflare, or DuckDB.
