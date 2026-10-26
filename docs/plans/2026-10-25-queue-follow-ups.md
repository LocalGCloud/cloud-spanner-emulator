# Queue follow-ups after the upstream v1.5.59 merge

## Status

Open. Nothing here is implemented. The upstream v1.5.59 merge (`323586c5`,
landed with the follow-ups up to `b72f3a12` on 2026-10-25) brought
Cloud Spanner Queues: `CREATE`, `ALTER` and `DROP QUEUE`, `Send` and `Ack`
mutations, and the `RECEIVE_<queue>`, `RENEWLEASE_<queue>` and
`RECEIVE_<queue>_PLACEMENT_<placement>` table functions. The fork then added
queue persistence tests, queue fine-grained access control and the change
stream checks. This record lists what still differs from production, in the
order it should be fixed, with enough detail to start each item without
redoing the research.

Current user-facing behavior is in [capabilities](../capabilities.md) and
[known gaps](../known-gaps.md#schema-and-ddl). Update both in the same commit
as each fix, along with `docs/feature-coverage.yaml` (`schema.queues`), the
emulator comparison checklist and the [changelog](../CHANGELOG.md).

## Production reference

Production behavior below comes from these pages, read on 2026-10-25 (all
under `https://docs.cloud.google.com/spanner/docs/`). Queues went GA on
2026-09-17.

| Short name | Page |
|------------|------|
| Overview | `queues/queues-overview` |
| Using | `queues/queues-using` |
| Examples | `queues/queues-examples` |
| At most once | `queues/queues-at-most-once` |
| FGAC | `fgac-queues` |
| DDL | `reference/standard-sql/data-definition-language#create-queue` |
| PG DDL | `reference/postgresql/data-definition-language` |
| Limits | `limits` |

There's no function reference page for `RECEIVE_` or `RENEWLEASE_`. The
`Send` and `Ack` mutation fields aren't in the published RPC or REST
`Mutation` reference. Facts marked "not documented" must not be invented:
where production behavior is unknown, keep today's behavior and record it as
a known gap instead.

## Where the code is

| Area | File |
|------|------|
| Receive and renew-lease table functions | `backend/query/queue/queryable_queue_tvfs.{h,cc}` |
| Function registration, including per-placement | `backend/query/catalog.cc` (the queue loop after the change stream functions) |
| Streaming receive loop (`max_duration` polling) | `frontend/handlers/queries.cc` (`QueueReceiveStreamState`, `ExecuteQueueReceivePolling`) |
| Receive metadata hook | `backend/query/query_engine.cc` (`FindQueueReceiveTvf`, `set_metadata`) |
| Receive query shape and argument checks | `backend/query/query_validator.cc` (`IllegalQueueQuerySyntax`) |
| `Send` and `Ack` from the API | `frontend/converters/mutations.cc` (`SendFromProto`, `AckFromProto`) |
| `Send`/`Ack` execution | `backend/transaction/read_write_transaction.cc` (`kSend` becomes an insert, `kAck` a delete), `backend/transaction/resolve.cc` |
| Backing table creation | `backend/schema/updater/schema_updater.cc` (`CreateQueueBackingTable`) |
| Queue options and validation | `backend/schema/parser/ddl_parser.cc` (`receive_mode`, `disable_delivery`, `disable_send`), `backend/schema/validators/queue_validator.cc` |
| Constants (column and function names) | `common/constants.h` (`kQueue*`) |
| Tests | `tests/conformance/cases/queue_test.cc`, `backend/schema/updater/schema_updater_tests/queue.cc`, `backend/query/query_engine_test.cc`, `backend/database/database_test.cc` (persistence), `tests/conformance/cases/fine_grained_access_control.cc` |

A queue's messages live in a backing table that has the queue's name and
`owner_queue()` set. The table isn't in `Schema::tables_map_`, so code must
reach it through `FindQueue(name)->backing_table()`. The fork's FGAC fix
depended on this. The backing table always has a `DeliverTime` column
(PostgreSQL also accepts `deliver_time`).

## Reproduced

Checked on 2026-10-25 against `b72f3a12` (native `gateway_main` over REST,
GoogleSQL dialect, queue `Q (Id INT64, Payload BYTES(MAX))`):

| Check | Result |
|-------|--------|
| Two non-streaming `RECEIVE_Q()` calls in a row | Both return message 1, both with token `mock-lease-token-1` |
| `RECEIVE_Q()` in a single-use read with `exactStaleness` | Returns the message |
| `RENEWLEASE_Q(lease_tokens => ['bogus'])` | Row `bogus`, `bogus-renewed`, now + 10s |
| `RENEWLEASE_Q(lease_tokens => [''])` | `INVALID_ARGUMENT`: "The request has an invalid lease token…" |
| `Send` after `ALTER QUEUE Q SET OPTIONS (disable_send = true, disable_delivery = true)` | Commits |
| `RECEIVE_Q()` with `disable_delivery = true` | Returns both messages |
| `SELECT DeliverTime` after a `Send` without a delivery time | A timestamp a few milliseconds before the commit timestamp (not NULL) |

Items 5 to 8 weren't run. The code has no backoff, placement filter or
queue limits; change stream handling is covered by
`schema_updater_tests/queue.cc`.

## Priorities

| # | Item | Why it matters | Size |
|---|------|----------------|------|
| 1 | [Enforce `disable_send` and `disable_delivery`](#1-enforce-disable_send-and-disable_delivery) | Documented production behavior; options are accepted and silently ignored | S |
| 2 | [Shared message leases](#2-shared-message-leases) | Two workers both get every message; the main reason queue code tested locally can behave differently in production | L |
| 3 | [`RENEWLEASE_` semantics](#3-renewlease_-semantics) | Production returns no row, or a NULL token, where the emulator errors or always succeeds | M (after 2) |
| 4 | [Strong reads only](#4-receive-requires-a-strong-read) | Production rejects stale reads for `RECEIVE_` | S |
| 5 | [Redelivery backoff](#5-redelivery-backoff) | Emulator redelivers after 10 seconds, forever | M (after 2) |
| 6 | [Per-placement receive](#6-per-placement-receive) | Returns every placement's messages | M, blocked on production evidence |
| 7 | [Queue limits](#7-queue-limits) | No limits enforced | S |
| 8 | [Things to confirm against real Spanner](#8-confirm-against-real-spanner) | Change streams, `priority`, batch limits, error codes | — |

## 1. Enforce `disable_send` and `disable_delivery`

**Today.** `ddl_parser.cc` accepts both options and `queue_validator.cc`
only checks `receive_mode`. Neither option changes behavior: `Send` still
inserts and `RECEIVE_` still returns messages.

**Production** (DDL page):

- `disable_send = true`: "transactions that attempt to send messages to this
  queue will fail with an `INVALID_ARGUMENT` error."
- `disable_delivery = true`: "`RECEIVE_queue_name()` TVF calls are still
  allowed and won't fail, but no new messages will arrive."
- `ALTER QUEUE ... SET OPTIONS (... = null)` resets an option to its
  default (false).

**Change.**

1. Add `bool disable_send() const` and `bool disable_delivery() const` to
   `Queue` (`backend/schema/catalog/queue.h`), read from `options()`, so
   callers don't parse options.
2. `SendFromProto` (`frontend/converters/mutations.cc`): return a new
   `error::QueueSendDisabled(queue)` (`INVALID_ARGUMENT`) when
   `disable_send()` is set. Also reject DML `INSERT` into the queue: the
   docs say "transactions that attempt to send", and DML insert is a send.
   Do the DML check where `DmlUnsupportedOnQueue` is raised.
3. `QueueReceiveTableIterator::NextRow`: when `disable_delivery()` is set,
   return no rows. The streaming loop then waits out `max_duration` and
   ends normally, which matches "won't fail, but no new messages will
   arrive". `SELECT` and `Read` on the queue are unaffected.
4. Options apply when the transaction runs, so an `ALTER QUEUE` that
   re-enables sending takes effect for the next transaction without a
   restart. Check that GetDatabaseDdl prints the options and that they
   replay from `--data_dir`. The persistence suite already replays queue
   DDL, so add the options to that test.

**Tests.** `queue_test.cc` in both dialects: send fails with
`INVALID_ARGUMENT` after `SET OPTIONS (disable_send = true)` and works again
after `= null`; `RECEIVE_` returns no rows while delivery is disabled and
returns the backlog after it's re-enabled; `SELECT` still sees the messages.

## 2. Shared message leases

**Today.** Lease state is a `QueueReceiveMetadata` owned by one
`ExecuteStreamingSql` call (`QueueReceiveStreamState` in `queries.cc`):

- Within one stream, a delivered message isn't sent again until its 10-second
  mock lease ends (`kDefaultMockLeaseDuration`), then it's redelivered.
- Across streams there's no shared state, so every concurrent or later
  `RECEIVE_` call gets every undelivered, unacknowledged message. Two
  workers process the same message.
- Non-streaming `ExecuteSql` passes no metadata, so there's no
  deduplication at all, and lease tokens restart at `mock-lease-token-1` on
  every call. Tokens aren't unique and carry no information.
- `SpannerLeaseExpirationTimestamp` is `now + 10s`, but nothing enforces it.

**Production.**

- "When a consumer receives a message, Spanner assigns an initial 10-second
  lease" (FGAC). The lease length is fixed: "The lease will be extended by
  10s (not configurable)" (Using).
- "Unacknowledged messages are automatically redelivered after their lease
  expires" (Using). The docs don't say in so many words that a leased
  message is hidden from other receivers. They do say queues give
  "at-least-once delivery and at-most-once acknowledgment" (At most once),
  and that you manage leases "to ensure that Spanner queues don't redeliver
  messages on lease timeout" (Overview). Both only make sense if a leased
  message isn't handed to another receiver while the lease is held.
- Ack is by key only. No lease token is involved, and nothing says an ack
  from a worker that doesn't hold the lease is rejected.
- Lease length, delivery count and maximum attempts aren't exposed: there's
  no attempts column.

**Design.** Move lease state from the stream to the database.

1. Add a `QueueLeaseManager` per database: create it in
   `backend/database/database.{h,cc}` and reach it from the query context
   the way the transaction manager is reached. It maps
   `(queue id, encoded message key)` to `{token, expires_at}`, keeps a
   reverse map from token to message, and uses its own mutex. Use the
   backing table's encoded key (`backend/datamodel/key.h`) rather than the
   `FullDebugString` concatenation `NextRow` builds today.
2. `RECEIVE_` (`QueueReceiveTableIterator::NextRow`): skip a message that has
   an unexpired lease. Otherwise lease it for 10 seconds and give it a fresh
   token. All receive paths use the same manager: streaming, non-streaming
   and per-placement. That removes `QueueReceiveMetadata::leased_row_keys`
   and `lease_token_counter`. Keep the metadata struct for `max_duration`
   only.
3. Tokens: an opaque string that can't be guessed and that the manager can
   look up, for example `base64(queue id | key | random 64-bit nonce)`.
   Production tokens are opaque strings (the Go example scans them as
   `string`). Don't promise a format.
4. Use the emulator clock (`Clock` in `common/clock.h`), not `absl::Now()`.
   Today both table functions call `absl::Now()` directly, unlike the rest
   of the backend. The clock lets tests advance time instead of sleeping 10
   seconds.
5. Ack and delete: when `Ack` (or DML `DELETE`) commits, drop the message's
   lease entry, so a re-sent message with the same key isn't hidden behind
   an old lease. Do this after commit, not when the mutation is buffered,
   because the transaction can still abort. Find the point in
   `ReadWriteTransaction::Commit` (`backend/transaction/read_write_transaction.cc`)
   after the write is applied, and clear leases for the acked keys
   collected in `deleted_key_ranges_by_table_` for queue backing tables.
6. Expired entries: remove them lazily on lookup, plus a sweep when the map
   is touched (bounded work per call). No background thread.
7. Restart: keep leases in memory only. After a `--data_dir` restart every
   message is immediately deliverable. That fits at-least-once delivery and
   is simpler than persisting leases. Document it in `docs/persistence.md`.
8. Lease and visibility are decided when the receive iterator reads a row,
   outside the transaction's lock manager. A single-use strong read is
   enough here. Don't take row locks for leases: production's lease state
   isn't transactional row data either.

**Tests.**

- `queue_test.cc`: two concurrent streaming receives on the same queue
  together get each message exactly once.
- A second `RECEIVE_` within 10 seconds of the first returns nothing for
  messages already leased, through both non-streaming and streaming calls.
- After the lease expires (advance the clock in a unit test; sleep in the
  conformance test only if the clock can't be injected there), the message
  is delivered again with a new token.
- `Ack` of a leased message by key succeeds. A later `Send` with the same
  key is deliverable at once.
- Unit tests for `QueueLeaseManager` (expiry, token lookup, ack cleanup).
- Run the persistence restart test again to show leases are dropped and the
  messages are deliverable after the restart.

**Risks.** Existing tests or user code may expect a second `RECEIVE_` to see
the same messages again. Search `tests/` and `backend/query/query_engine_test.cc`
for repeated receives before changing behavior. The change is intended (it
matches production) and must be listed in the changelog as a behavior change.

## 3. `RENEWLEASE_` semantics

**Today** (`QueueRenewLeaseTableIterator`): for every token in
`lease_tokens` it returns a row with the old token, `<old>-renewed` as the
new token, and `now + 10s`. It never checks the token. A NULL or empty token
raises `error::InvalidQueueLeaseToken()`, which fails the whole query.

**Production** (Using):

- "Unparseable lease tokens don't return a row."
- "Already expired lease tokens don't return a row."
- "Un-renewable lease tokens do return a row with a `SpannerNewLeaseToken`
  of NULL. This can occur if the message was already acknowledged but the
  lease token has not expired."
- The lease is "extended by 10s (not configurable)". Each renewal issues a
  new token.
- Error codes for a bad token: not documented. Production returns rows,
  not errors, for every case it describes.

**Change** (needs item 2's lease manager):

1. Look each token up in `QueueLeaseManager`:
   - unknown, unparseable, NULL or empty: no row (today it's an error);
   - expired: no row;
   - message acked or deleted but lease not yet expired: a row with
     `SpannerNewLeaseToken` NULL and the old expiry;
   - valid: issue a new token, extend the lease to `now + 10s` (renewal
     counts from now, not from the old expiry), invalidate the old token,
     and return both tokens and the new expiry.
2. A token from another queue's lease isn't renewable through this queue's
   function: return no row.
3. Remove `InvalidQueueLeaseToken` if nothing else uses it, or keep it only
   for a non-array argument that analysis already rejects.
4. To answer "acked but not expired", item 2's Ack hook must not delete the
   lease entry outright. Mark it acknowledged and keep it until it expires.
   Write item 2's cleanup with this in mind.

**Tests.** One per case above, in both dialects (`RENEWLEASE_Q(lease_tokens
=> [...])` and `spanner.renewlease_q(lease_tokens => ARRAY[...])`). A renewed
message isn't redelivered after the original 10 seconds.

## 4. `RECEIVE_` requires a strong read

**Today.** No check. `RECEIVE_` runs in any transaction: stale read-only,
bounded staleness, read-write, or a DML statement's query.

**Production** (Using): "Execute the query using a strong read because
Spanner rejects stale reads." The examples use a single-use read-only
transaction (`client.Single().Query`). Behavior inside a read-write
transaction isn't documented, and neither is the error code.

**Change.** In the query engine, where `FindQueueReceiveTvf` finds a receive
function, reject the query unless the transaction is read-only with a strong
timestamp bound: strong, single-use or multi-use. Use `INVALID_ARGUMENT`
(the emulator's usual code for disallowed query shapes) with a message that
names the function. Leave read-write transactions allowed until there's
production evidence either way, and say so in known gaps.

The streaming poll loop already makes strong single-use transactions, so
only the first execution needs the check.

**Tests.** A stale read (`exact_staleness`, `max_staleness`, `read_timestamp`)
fails. Strong single-use and multi-use read-only succeed.

## 5. Redelivery backoff

**Today.** A message whose mock lease ends is redelivered on the next poll
(item 2 keeps that, with a shared lease). There's no backoff.

**Production** (Using): "Spanner queues retry messages that fail processing
with back-off within the first hour, and older messages will be retried
once per hour." Overview: "Spanner continually attempts delivery with backoff
until the message is explicitly acknowledged or deleted." The backoff
schedule isn't documented.

**Change.** Model only the documented shape, and make the schedule
explicit and testable:

1. Track the delivery attempt count per message in `QueueLeaseManager`
   (in memory, so it resets on restart).
2. After a lease ends without an ack, the message becomes deliverable again
   at `lease end + backoff(attempt)`. Production's schedule isn't
   documented, so this is the emulator's choice: exponential backoff from 1
   second, doubling, with messages older than one hour (by `DeliverTime`)
   retried once per hour.
3. Add a flag, `--queue_redelivery_backoff=production|none` (default
   `production`), so local tests can opt out and see immediate redelivery.
   Document it in `docs/configuration.md` and forward it from the gateway
   like the other emulator flags.

Keep this out of item 2's commit. It changes timing that tests may rely on.

**Tests.** With an injected clock: a message isn't redelivered before its
backoff ends and is redelivered after. A message older than one hour is
retried at most once per hour. With `none`, it's redelivered right after the
lease ends.

## 6. Per-placement receive

**Today.** `catalog.cc` registers `RECEIVE_<queue>_PLACEMENT_<placement>` for
every queue and placement (PostgreSQL:
`spanner.receive_<queue>_placement_<placement>`) using the same
`QueryableQueueReceiveTvf`. It returns messages from every placement. The
fork's FGAC requires `EXECUTE` on `RECEIVE_<queue>` for it
(`5a33e3f3`).

**Production.** Not documented. The only placement-related statement is
"geo-partitioned queues are not data residency compliant after executing a
`DROP PARTITION` operation" (Overview). `CREATE QUEUE` has no placement
clause, and the geo-partitioning pages don't mention queues.

**What would be needed.** A queue can only get a placement through
interleaving: its root ancestor table has a `PLACEMENT KEY` column, and that
column needn't be in the primary key. Filtering would mean:

1. At function creation, find the root of the queue's interleave chain.
   If the root has no placement key, the queue has no per-placement split.
   Either don't register per-placement functions (production behavior
   unknown), or treat every message as in `default`.
2. For each candidate message, find the root ancestor row by the shared key
   prefix and read its placement key value. Deliver the message only if it
   equals the function's placement, treating `default` as the implicit
   default placement.
3. A non-interleaved queue has no placement: decide whether it belongs to
   `default` or to every placement.

**Do first.** Get production evidence: run `CREATE PLACEMENT`, a placement
table, an interleaved queue and `RECEIVE_<q>_PLACEMENT_<p>` against a real
geo-partitioned instance, or find Google documentation. Until then, leave
the behavior as is (it's listed in known gaps) and don't implement
guesses.

## 7. Queue limits

**Today.** None are enforced.

**Production** (Limits, Overview):

| Limit | Value |
|-------|-------|
| Queues per instance | 10 per 100 processing units, up to 100 |
| Active receive queries with the same arguments, per queue | 1,000 |
| Concurrent receive functions per project per region | 2,000 |
| Payload size | No hard limit; "under 4 KB" is advice |
| `AddSplits` | Not supported for queues |

**Change.**

1. Queues per instance: enforce in the schema updater when a `CREATE QUEUE`
   would exceed `min(100, 10 * processing_units / 100)` across all of the
   instance's databases. The instance's processing units are known to the
   frontend (`frontend/collections/instance_manager.cc`), not the backend
   schema updater, so the limit has to be passed down with the DDL request
   (for example through the schema change context); check how existing
   instance-level settings reach the updater before adding a new path.
   Count queues in every database of the instance. Error text: follow the
   emulator's existing "too many" limit errors in `common/errors.cc`.
2. Active receives per queue: count open streaming receives per queue (with
   item 2's manager) and fail the 1,001st with `RESOURCE_EXHAUSTED`. Skip the
   per-project-per-region limit: the emulator has no regions, and 2,000
   concurrent streams aren't a realistic local load.
3. If the emulator implements `AddSplits`, reject it for a queue's backing
   table.

**Tests.** Schema updater test for the queue count with a small instance.
Conformance test for the receive limit only if it can run quickly; otherwise
a unit test on the counter.

## 8. Confirm against real Spanner

These don't need code until production behavior is known. Each one
currently matches upstream v1.5.59 and is listed in known gaps.

- **Change streams.** The emulator's `FOR ALL` skips queues (the backing
  table isn't public, so `is_trackable_by_change_stream()` is false) and
  `FOR <queue>` is rejected (`0e34f5dd`). Production docs don't mention
  queues and change streams together. Check both forms against a real
  database. If production tracks queues, the backing table needs a
  trackable flag that isn't tied to `is_public()`, and the change stream
  record must use the queue name.
- **`priority`.** Only `priority => NULL` appears in production examples,
  and its meaning and range aren't documented. The emulator accepts 0 to 3
  (`kMinReceivePriority`, `kMaxReceivePriority`) and ignores the value.
- **Defaults and limits on receive arguments.** The emulator uses
  `max_batch_size` 10 by default with a limit of 1,000, and `max_duration`
  1 second by default with a limit of 59 minutes. These come from upstream.
  Production documents none of them; it recommends `max_duration => '20m'`.
- **`SpannerLastBatchMessage`.** The emulator marks the last row of each
  scan. Production says it's TRUE for "the last message in a batch" and
  that messages with the same `DeliverTime` from one split tend to share a
  batch. With item 2, check that each poll in a streaming receive is one
  batch.
- **Default `DeliverTime`.** When `Send` (or DML `INSERT`) omits it, the
  emulator stores the time the mutation is buffered
  (`backend/transaction/read_write_transaction.cc`, the
  `append_default_deliver_time` branch), a few milliseconds before the
  commit timestamp. Production's stored value isn't documented. Check
  whether production uses the commit timestamp.
- **Ack of a missing message.** The emulator's `Ack` fails with
  `QueueMessageNotFound` unless `ignore_not_found` is set. Production
  doesn't document this case for `Ack`. A DML `DELETE ... ASSERT_ROWS_MODIFIED
  1` fails with `OUT_OF_RANGE` and leaves the transaction open (At most
  once). Check the emulator matches the DML case.
- **Ordering.** Production guarantees no order. The emulator delivers in
  key order. That's allowed, but tests written against the emulator may
  depend on it. Consider documenting it as emulator-specific.
- **`INFORMATION_SCHEMA`.** Production lists queues in `TABLES` and
  `COLUMNS`, and the functions in `ROUTINES`, `ROUTINE_OPTIONS` and
  `PARAMETERS`. In PostgreSQL it shows both `deliver_time` and
  `DeliverTime`, and says `DeliverTime` "will be hidden from the information
  schema in a future release" (Overview). The `TABLE_TYPE` value for a
  queue isn't documented. Compare the emulator's rows with a real database.
- **PostgreSQL schema updater tests.** `schema_updater_tests/queue.cc` skips
  PostgreSQL ("Queues are not supported in PostgreSQL"), but the PostgreSQL
  DDL front end and the conformance tests support queues. Run those tests
  in both dialects.

## Out of scope

- Queue metrics (`spanner.googleapis.com/queue/*`: buffered messages, send and
  ack counts, oldest unacked message age, lease expirations). The emulator
  has no metrics export.
- A dead-letter queue. Production doesn't have one either: it suggests
  "moving messages that fail permanently to a separate queue" (Using).
