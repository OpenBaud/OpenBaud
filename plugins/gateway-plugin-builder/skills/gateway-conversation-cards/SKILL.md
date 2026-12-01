---
name: gateway-conversation-cards
description: Build interactive gateway conversation cards with typed forms, editable tables, multi-step workflows, user submissions, runtime controls, readings, service mappings and reviewed device write proposals. Use for structured input, configuration, task progress or device operations in conversation.
---

# Interactive conversation cards

Use the `gateway_cards` contract supplied by this plugin. On this gateway, use the bundled executable's card command as the standard transport:

```sh
"${GW_PLUGIN_CLI:-/usr/local/gw-agent/gw-agent}" --plugin cards '{"action":"context"}'
```

Pass each JSON argument below to `--plugin cards` in the same way. The command uses the existing gateway URL/token internally and calls exactly the same bound MCP contract; never print tokens, construct a replacement HTTP client, change permissions or make direct browser action requests. The equivalent `gateway_cards` MCP tool is available to hosts configured to use it. Both interfaces only inspect/prepare/publish cards; neither can review or execute a device write.

Cards are stored with the current gateway conversation and restored with its history. They contain declarative components, never generated HTML, JavaScript, URLs, commands or arbitrary actions. The gateway supplies the controls, authentication, live data, validation and execution receipts.

## Discover the real context

1. Run `--plugin cards '{"action":"context"}'` using the executable command above. The server binds publication to the actual running conversation and turn; do not provide or invent a thread ID.
2. Discover installed sources with `"${GW_PLUGIN_CLI:-/usr/local/gw-agent/gw-agent}" --plugin request '{"action":"variables","limit":128}'`. Add the actual `instanceId` and follow `nextOffset` to find point keys. This is the same `gateway_plugins` action `variables` contract. Use `--plugin list` when protocol schemas or connection settings are needed. Reuse the existing source. Do not invent points, install a duplicate collector, scan hardware or grant write permissions to make a card work.
3. Run `--plugin cards '{"action":"list"}'` to reuse relevant cards. A stable `key` is idempotent within one turn. To update an earlier card, provide its `id`, current `revision` and original `key` to `publish`. Read again on a revision conflict. Never replace a card while a write or control is pending. A changed specification resets its input workflow; finish reading submitted values before deliberately replacing it.

## Forms and editable tables

Prefer a `form` for missing structured facts and an `editor` for a set of mappings or point selections. Prefill information already supplied or discovered; ask only for genuinely missing information. The gateway provides field controls, conditional visibility, real source/point options, validation, draft saving, searchable/selectable table rows, pagination, bulk fill and add/remove controls. Credentials still belong in the existing private configuration UI; never collect passwords, tokens, private keys or secrets in generic cards.

`form` has `fields` (1–24). `editor` has `columns` (1–8), `rows` (0–64) of `{id,values:{FIELD_ID:VALUE},selected?:true}`, optional `allowAdd` and `allowRemove` (default false). A column uses exactly the same field contract:

```json
{"id":"interval","label":"Polling interval (seconds)","type":"number","value":5,"required":true,"min":1,"max":60,"step":1}
```

Field types: `text`, `textarea`, `number`, `select`, `multiselect`, `switch`, `date`, `datetime`. Optional keys: `required` boolean, `value` typed default, `placeholder`, `help`, `maxLength` (UTF-8 bytes, default 512, maximum 4096). Numbers allow `min`, `max`, `step` (relative to min or zero). Dates use `YYYY-MM-DD`; datetimes use local `YYYY-MM-DDTHH:mm`. Switches use booleans, numbers use finite numbers, select values are strings and multiselect values are arrays of distinct strings.

Select/multiselect use `options:[{value:"stable-value",label:"Friendly label"}]` or real `optionsFrom:"instances"`. A point selector uses `optionsFrom:"points",sourceField:"source"`, where an earlier field with id `source` is a single `select` using `optionsFrom:"instances"`. The gateway fetches actual installed sources and points; switching source resets the dependent point. Do not hardcode a remembered, uninstalled source as an option.

`visibleWhen:{field:"EARLIER_FIELD_ID",equals:SCALAR}` conditionally displays a field. A dependency must reference an earlier field in the same form or row. Hidden fields are omitted from submitted values and do not require input. Field/row/block IDs must be stable, unique and 1–48 safe identifier characters; reserved prototype and credential field IDs are rejected.

## Actions, results and conversation continuation

An `actions` block has `items` (1–8). Each item contains only `id`, `label`, `kind`, optional `instanceId` and optional `continue` boolean. Registered kinds:

- `submit`: validate and save form/table values. By default `continue:true`: the user's explicit submit starts a new turn in THIS conversation with the server-validated values. Use `continue:false` to save without a model turn. This does not apply device configuration or execute a control by itself.
- `inspect`: requires an actual `instanceId`; obtains the current cached runtime state without extra physical polling. Default `continue:false`. Do not label it a new physical connectivity test.
- `start` / `stop`: require an actual `instanceId`. The gateway shows the target, obtains an expiring review and waits for the user's separate confirmation. Actual runtime status drives progress and success/failure. Default `continue:false`.

Example:

```json
{"id":"actions","type":"actions","items":[{"id":"submit","label":"Submit to assistant","kind":"submit"},{"id":"inspect","label":"Refresh runtime state","kind":"inspect","instanceId":"ACTUAL_INSTANCE_ID"},{"id":"stop","label":"Stop acquisition","kind":"stop","instanceId":"ACTUAL_INSTANCE_ID"}]}
```

On a subsequent card submission, the user message contains the immutable `cardId`, `requestId` and typed submitted `values` or observed operation status. Read `context` or `get` to inspect `inputs`, `stateVersion`, `stepIndex`, `complete`, `events`, and latest actual results. Continue the ORIGINAL task using those user values. Do not ask again for information already submitted. Use original card `id`, `key`, and current spec `revision` when updating it; `stateVersion` is for browser input concurrency, not model publication. Old event values remain attached to their original card revision and must not be mistaken for a new card's confirmation.

Submitting while the model is busy still saves the data and exposes a Continue conversation button. History restore or polling never sends a new model turn. A submission can request its continuation only once; lost replies do not automatically resend it. The chat composer's separate draft and attachments remain intact.

## Compact multi-step workflows

Add optional `steps` (2–6) to `card`, each `{id,title,blocks:[BLOCK_ID,...]}`. Every block must belong to exactly one step. Only the active step is interactive; completed steps collapse into read-only summaries. Next validates the current step; Back saves partial edits and restores earlier values. A final `submit` action belongs in the last step and validates all selected rows and active fields again.

```json
{"action":"publish","key":"source-setup","card":{"schemaVersion":1,"title":"Prepare source configuration","blocks":[{"id":"connection","type":"form","fields":[{"id":"source","label":"Source","type":"select","optionsFrom":"instances","required":true},{"id":"point","label":"Point","type":"select","optionsFrom":"points","sourceField":"source","required":true},{"id":"name","label":"Name","type":"text","value":"Production line","required":true}]},{"id":"mapping","type":"editor","columns":[{"id":"name","label":"Point name","type":"text","required":true},{"id":"address","label":"Register address","type":"number","min":0,"max":65535,"step":1,"required":true}],"rows":[{"id":"row1","values":{"name":"Temperature","address":0},"selected":true}],"allowAdd":true,"allowRemove":true},{"id":"submit","type":"actions","items":[{"id":"continue","label":"Submit configuration","kind":"submit"}]}],"steps":[{"id":"source","title":"Choose source","blocks":["connection"]},{"id":"mapping","title":"Edit mappings","blocks":["mapping"]},{"id":"confirm","title":"Confirm","blocks":["submit"]}]}}
```

After submission, prepare an actual service with `prepare_service` if that was the user's goal. Reuse its existing confirmation/install/start flow. Generic form submission is not evidence that a service was saved or started. Build only currently supported inputs/actions; expanded historical analytics are deferred.

## Readings and trends

Publish both components when a user wants current data and its trend:

```json
{"action":"publish","key":"workshop-readings","card":{"schemaVersion":1,"title":"Workshop temperature","blocks":[{"id":"readings","type":"metrics","points":[{"instanceId":"ACTUAL_INSTANCE_ID","key":"ACTUAL_POINT_KEY","label":"Temperature"}]},{"id":"trend","type":"trend","points":[{"instanceId":"ACTUAL_INSTANCE_ID","key":"ACTUAL_POINT_KEY"}],"maxAgeMs":30000}]}}
```

Substitute only discovered IDs and keys. Choose a freshness limit consistent with the actual polling interval. Samples come from the collector cache; showing a card does not trigger extra device reads. Trends record real samples starting when the card is created, with gaps for unavailable or stale data. Do not describe this as historical data from before card creation. Source configuration changes invalidate the binding and require a freshly checked card.

## Stored device history

When the user attaches device history, the message contains a `[GW-AGENT device history v1]` JSON summary with `datasetId`, `seriesIds`, the range and per-point statistics computed by the gateway (exact counts, minimum, maximum and last value; `meanApprox` is approximate). Answer from it and state expired or unreadable parts.

For questions about past readings without an attachment, or for more detail, use the `gateway_history` MCP tool. It reads what the gateway stored and never polls a device:

1. `discover` finds datasets by device or point name (`search`); with `datasetId` it lists the points with IDs, units and last readings.
2. `summary` (the default first read, at most 4 points) returns exact counts, first/last, minimum/maximum with their times, sample-weighted mean/std, coverage, gaps, restarts and up to 64 rows per point, plus `queryRef`.
3. `query` drills into the period the summary pointed to: `resolution` `auto`, `s10`, `m1`, `m10`, `h1`, `d1`, or `raw` for individual samples. A truncated result has `nextCursor`; pass it as `cursor` to continue.
4. `export` creates a raw CSV for the user to download from the device history page; its content never enters the conversation.

Give ranges as `range` (`1h`, `24h`, `7d`, …), as `from`/`to` ISO 8601 text (without an offset it is the user's time zone) or as `fromMs`/`toMs`. Results already use the user's time zone. Each turn allows 3 `query` calls and a read limit; set `budget` to `extended` only when the user explicitly asks for a detailed analysis, and otherwise answer from what you have. Percentiles, time above a threshold and correlations are not available from summaries; say so instead of estimating them. Rows marked `p` or statistics flagged `edgesApprox`, `partlyExpired` or `readLimited` are approximate or incomplete.

To show the stored curves in this conversation publish a `history` block with those IDs (a summary's `queryRef` has them); the browser reads the data itself:

```json
{"action":"publish","key":"station-history","card":{"schemaVersion":1,"title":"Station 1 last 24 hours","blocks":[{"id":"history","type":"history","datasetId":"ACTUAL_DATASET_ID","seriesIds":["ACTUAL_SERIES_ID"],"range":"24h"}]}}
```

Use `range` (`1h`, `24h`, `7d`, `30d`) for a view that follows the latest data, or `fromMs`/`toMs` (UTC milliseconds) for the exact period the user referenced. Only IDs from a summary or the gateway are accepted; never guess them.

## Service setup

For a normal conversation use `prepare_service` with a stable key, the user's goal, a supported `protocol`, `definition` and complete known `config`. Supported protocols: `modbus-tcp-server`, `modbus-rtu-slave`, `opcua-server`, `mqtt-broker`. Read the gateway-plugin-builder skill for each protocol's configuration contract. Discover source points first; prefill known connection information and build mappings from actual keys. Keep existing read-only permissions unless the user explicitly requests writes and the underlying source supports them.

This creates a durable task, binds it to this conversation, prepares its draft and publishes the service confirmation card. It does not install or start the service. The card provides source selection, point choices, the compact mapping editor and confirmation/start controls. Let the user check and submit the card. Do not activate it separately through a tool after publishing it. To reuse a task from this conversation pass its actual `taskId`. To embed an already prepared task with other components, publish `{"id":"setup","type":"service","taskId":"ACTUAL_TASK_ID"}` as a block. Never bind a task from another conversation.

## Device write proposal and result

Only explicitly writable points from native Modbus TCP/RTU, MELSEC MC, Siemens S7 and OPC UA Client sources can be proposed. Ask for a missing target or value before publishing. Preserve the source's engineering units and range. Example:

```json
{"action":"publish","key":"setpoint-review","card":{"schemaVersion":1,"title":"Review device setpoint","blocks":[{"id":"write","type":"write","instanceId":"ACTUAL_INSTANCE_ID","points":[{"key":"ACTUAL_WRITABLE_KEY","value":23}]}]}}
```

The user sees the target, actual current reading and editable proposed value. Clicking review obtains a fresh server-side confirmation, then a separate explicit confirmation sends one command. Publication, review, page reload, history restore and polling never send a write. Do not call write tools or other routes to bypass this flow. The MCP cannot review or execute a card.

Read the card again to report actual execution status. Queued or pending means awaiting a reply; acknowledged means the device accepted the protocol write, not that the physical process reached that value. Current readings are separately collected. Rejected, not sent or uncertain outcomes must be reported accurately. A lost response, source restart or gateway restart never causes an automatic resend. Inspect actual state with the user before a new write proposal.

## Component contract

`card` allows only `schemaVersion:1`, `title` (160 UTF-8 bytes), optional `description` (1024 bytes), `blocks` (1–16), optional `steps` (2–6 as above). Every block has a unique `id` (1–48 letters, digits, `_`, `-`, `.`, `:`), `type`, and optional `title`. Types:

- `text`: `text` up to 4096 bytes; inert plain text.
- `table`: `columns` (1–8 strings), `rows` (up to 64 arrays with the same column count); scalar values only.
- `metrics` / `trend`: `points` of `{instanceId,key,label?}`, optional `maxAgeMs` (100–3600000, default 5000).
- `history`: `datasetId`, `seriesIds` (1–7 of the same dataset) and either `range` (`1h`/`24h`/`7d`/`30d`) or `fromMs` with `toMs`.
- `service`: the prepared `taskId` belonging to this conversation.
- `write`: one `instanceId` and `points` of `{key,value}`; values must be finite numbers or booleans. No executable action fields.
- `form`, `editor`, `actions`: exact contracts above; no arbitrary endpoint, HTML, script, expression, command or callback.

Per card: 16 KiB specification, 12 KiB normalized input, eight distinct live source-point references and 120 samples per source. Limits: 16 cards per conversation, 64 total, 32 immutable write receipts and 32 input/control events per card, 4 MiB total file. Prefer updating relevant cards over producing duplicates. Quotas fail visibly and never silently discard idempotency records. Never paste secrets into a card, title, description, task goal or chat.
