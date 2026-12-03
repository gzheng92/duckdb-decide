# Option descriptions in typed functions — design

## Intent

Option descriptions help the model tell labels apart, for example `billing` → "Payments and
refunds". Today they are only available through the JSON questions array of `decision_answers`.
`decision_choice`, `decision_score`, and their `_detail` variants send each label as its own
description. This change lets users of those functions supply real descriptions.

## Goals / non-goals

- Goal: give descriptions in SQL for choice and score questions, with no JSON.
- Goal: existing `LIST(VARCHAR)` calls behave exactly as before, so they send the same request bytes.
- Non-goal: descriptions for predicates (they have no options), and any change to result types.
- Anti-goal: any way for a description to attach silently to the wrong label.

## Approaches considered

- **A. `MAP(VARCHAR, VARCHAR)` from label to description (chosen).** It is compact, DuckDB rejects
  duplicate keys, and map literals keep the order they are written in, which score levels need.
- B. `LIST(STRUCT(value, description))`, which mirrors the API JSON. It is wordy, and the key would
  be `value` for choices but `label` for scores.
- C. A parallel fourth list of descriptions. Dropped: the two lists can fall out of line with each
  other, so a description could end up on the wrong label.

## Design

New overloads, alongside the existing `LIST(VARCHAR)` ones:

| Function | New third argument |
| --- | --- |
| `decision_choice`, `decision_choice_detail` | `MAP(VARCHAR, VARCHAR)` |
| `decision_score`, `decision_score_detail` | `MAP(VARCHAR, VARCHAR)`, levels in map order |

```sql
SELECT decision_choice(body, 'Which team?',
  MAP {'support': 'Faulty products', 'billing': 'Payments and refunds'});
```

Behavior:
- Map keys are the labels. All existing label rules apply: nonempty, unique, and option-count
  limits checked before any request is sent.
- A NULL description falls back to the label, which is today's behavior. *(my call)*
- An empty-string description is an error, consistent with empty labels. *(my call)*
- A NULL map gives a NULL result with no request, like any NULL argument.
- Results are unchanged: `choice` is the label, and `probabilities` in the detail functions is keyed
  by label.
- Requests are deduplicated and grouped by the full question JSON, so rows with the same labels but
  different descriptions are correctly kept apart. Batching keeps descriptions when it rewrites
  names and instructions.

Implementation sketch: `decide::Question()` takes an optional parallel descriptions array, and
`Execute` reads either a list or a map from argument 2, depending on the bound type. No wire-format
changes are needed, because both formats already send `description`.

## Tests and docs

- Mock integration tests: the request body carries the descriptions for OpenAI (in `choices[].description`
  and `levels[].description`) and for System One (in `criteria`). An existing list call sends
  unchanged bytes.
- SQL error cases: an empty-string description, and a map with too few options.
- README: the functions table, one example, and a version note ("need 0.2.3 or later").

## Left to the builder

How the overload is registered (a separate overload or a bind-time type switch), and the exact
wording of error messages.
