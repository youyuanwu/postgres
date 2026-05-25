# PostgreSQL backend code findings

> Companion to [`pg_transport_inproc.md`](pg_transport_inproc.md). A
> running log of *load-bearing* facts about the PG 18 source tree
> uncovered while sizing the in-tree / sidecar pool options. Each
> entry is a verified observation against `REL_18_STABLE` with
> file:line citations.

## 1. `exec_simple_query` and the singleton-socket triangle

**Claim.** `exec_simple_query`'s output path is pinned to one client
socket through *three layers* of file-scope globals; no level of the
call chain takes a socket / `Port *` parameter.

### 1.1 Top-level entry

[`exec_simple_query`](../../src/backend/tcop/postgres.c#L1029) signature:

```c
static void
exec_simple_query(const char *query_string)
{
    CommandDest dest = whereToSendOutput;   // postgres.c:1031
    ...
}
```

The function takes the query string and nothing else. The first
statement reads the file-scope global
[`whereToSendOutput`](../../src/backend/tcop/postgres.c#L97):

```c
/* Note: whereToSendOutput is initialized for the bootstrap/standalone case */
CommandDest whereToSendOutput = DestDebug;   // postgres.c:96-97
```

That's the "where do reply bytes go" handle, captured into the local
`dest` and reused throughout the function.

### 1.2 `CreateDestReceiver` → `printtup`

At [postgres.c:1278](../../src/backend/tcop/postgres.c#L1278):

```c
receiver = CreateDestReceiver(dest);
if (dest == DestRemote)
    SetRemoteDestReceiverParams(receiver, portal);
```

For `dest == DestRemote` the receiver is the `printtup` family in
[`src/backend/access/common/printtup.c`](../../src/backend/access/common/printtup.c).
Its `receiveSlot` method emits `RowDescription` / `DataRow` via:

- [`pq_beginmessage_reuse(buf, PqMsg_RowDescription);`](../../src/backend/access/common/printtup.c#L175)
- [`pq_beginmessage_reuse(buf, PqMsg_DataRow);`](../../src/backend/access/common/printtup.c#L327)

Neither call carries a socket or `Port *`. The destination is
**implicit** — it flushes into file-scope buffers in `pqcomm.c`.

### 1.3 `pqcomm.c` — the actual pinning

The third layer is where the singletons live. From
[`src/backend/libpq/pqcomm.c:123-136`](../../src/backend/libpq/pqcomm.c#L123-L136):

```c
static char  *PqSendBuffer;                       // :123
static int    PqSendBufferSize;                   // :124
static size_t PqSendPointer;                      // :125
static size_t PqSendStart;                        // :126

static char   PqRecvBuffer[PQ_RECV_BUFFER_SIZE];  // :128
static int    PqRecvPointer;                      // :129
static int    PqRecvLength;                       // :130

static bool   PqCommBusy;                         // :135  busy sending
static bool   PqCommReadingMsg;                   // :136  mid-message
```

Plus the `MyProcPort` singleton — declared in
[`src/include/miscadmin.h`](../../src/include/miscadmin.h), defined in
[`src/backend/utils/init/globals.c`](../../src/backend/utils/init/globals.c).
Every I/O call in `pqcomm.c` reads `MyProcPort` directly; there are
no parameterised variants. Sample call sites:

- [`r = secure_read(MyProcPort, PqRecvBuffer + PqRecvLength, ...)`](../../src/backend/libpq/pqcomm.c#L924)
- [`r = secure_read(MyProcPort, c, 1);`](../../src/backend/libpq/pqcomm.c#L1021)
- [`secure_close(MyProcPort);`](../../src/backend/libpq/pqcomm.c#L380)
- [`MyProcPort->sock = PGINVALID_SOCKET;`](../../src/backend/libpq/pqcomm.c#L392)
- [`MyProcPort->noblock = nonblocking;`](../../src/backend/libpq/pqcomm.c#L888)

### 1.4 The triangle

| Global | Defined in | What it pins |
| --- | --- | --- |
| `whereToSendOutput` | [postgres.c:97](../../src/backend/tcop/postgres.c#L97) | Active `CommandDest` (e.g. `DestRemote`) |
| `MyProcPort` | [`globals.c`](../../src/backend/utils/init/globals.c) (decl in [`miscadmin.h`](../../src/include/miscadmin.h)) | Client socket + TLS/GSS context + peer/laddr |
| `PqSendBuffer` / `PqRecvBuffer` + 7 sibling statics | [pqcomm.c:123-136](../../src/backend/libpq/pqcomm.c#L123-L136) | The 8 KB send/recv buffers and their cursors |

These three are *correlated*: the buffers in `pqcomm.c` only make
sense relative to whichever fd `MyProcPort->sock` currently points
at, and `whereToSendOutput == DestRemote` is the signal that wire
output should flush through them.

### 1.5 Consequence for "serve a second fd from this process"

There is no parameterised wire API. Serving a second fd from the
same backend process requires either:

1. **Save/restore the triangle around each fd** — push the current
   `(whereToSendOutput, MyProcPort, Pq*Buffer*)` onto a save stack,
   re-init from the new fd via `pq_init(&new_client_socket)`, run
   one session, then pop. This is what
   [`PooledBackendMain`](pg_transport_inproc.md#22-the-minimal-in-tree-shape)
   does in the in-tree design, but only *sequentially* (one fd at a
   time per backend); the statics rule out parallel sessions in a
   single backend.
2. **Bypass `exec_simple_query` entirely** — call
   `pg_analyze_and_rewrite_fixedparams` + `pg_plan_queries` +
   `PortalRun` directly with a caller-supplied `DestReceiver` that
   writes into a buffer the caller owns. This is what
   [`pg_transport`'s wire layer](../../../pg_transport/crates/core/src/wire/)
   does, and it's the only path that lets a single Unix process
   multiplex *concurrent* sessions on different fds (one slot
   bgworker per session, but each slot is a normal PG process with
   the statics still pinned — pg_transport just doesn't use them).

The in-tree option ([`pg_transport_inproc.md §2`](pg_transport_inproc.md#2-option-a--modify-pg-source-a-pool-aware-postmaster))
picks option 1 (sequential save/restore via the existing
`pq_init` path, which already builds the triangle from a
`ClientSocket *`). It does **not** try to parameterise
`whereToSendOutput` / `MyProcPort` / `Pq*Buffer*`, because the
correctness blast radius (every `printtup`, every `pq_*`, every
`ereport` that sniffs `whereToSendOutput`, every error-recovery
path that touches `MyProcPort->sock`) would require touching
hundreds of call sites for no operational gain — a backend
process only ever serves one client at a time anyway.

### 1.6 Where the triangle is initialised today

[`BackendInitialize`](../../src/backend/tcop/backend_startup.c#L141)
in `src/backend/tcop/backend_startup.c`:

```c
port = MyProcPort = pq_init(client_sock);    // backend_startup.c:177
...
status = ProcessStartupPacket(port);         // :295
```

`pq_init` allocates `MyProcPort` and the `Pq*Buffer*` statics; it
takes a `ClientSocket *` (the kernel fd + addrs that
`postmaster_child_launch` ferried over from `AcceptConnection`).
For an in-tree pool, every handoff would re-enter `pq_init` with a
fresh `ClientSocket *` built from the `recvmsg(SCM_RIGHTS)` fd,
plus `getpeername()`/`getsockname()` to fill peer/laddr — see
[`pg_transport_inproc.md §2.3 item 5`](pg_transport_inproc.md#23-surgical-edit-list).

---

## 2. `exec_simple_query` vs. pg_transport's direct backend — non-socket logic

**Claim.** Once the socket/wire layer is set aside, the *non-socket*
bodies of vanilla `exec_simple_query` and pg_transport's
[`execute_simple_query_direct`](../../../pg_transport/crates/core/src/backend/simple_direct.rs)
diverge in **21 places**. Most are observability / GUC plumbing that
the framework silently drops; **three** (per-statement xact bracketing,
implicit-block semantics for multi-statement `'Q'`, and FETCH-binary
cursor format) are semantic differences that change *what the query
does*, not just *what gets logged*.

The references below cite the vanilla source at
[`src/backend/tcop/postgres.c:1029-1338`](../../src/backend/tcop/postgres.c#L1029)
and the framework source at
[`crates/core/src/backend/simple_direct.rs`](../../../pg_transport/crates/core/src/backend/simple_direct.rs)
+ [`crates/core/src/backend/executor.rs`](../../../pg_transport/crates/core/src/backend/executor.rs).

### 2.1 The shared spine (identical logic)

These calls appear in both implementations in the same order:

| Step | Vanilla | pg_transport direct |
| --- | --- | --- |
| Raw parse | `pg_parse_query(query_string)` ([postgres.c:1082](../../src/backend/tcop/postgres.c#L1082)) | `pg_sys::raw_parser(cstr, RAW_PARSE_DEFAULT)` ([simple_direct.rs §1.1 parse_and_keep](../../../pg_transport/crates/core/src/backend/simple_direct.rs)) |
| Command tag | `CreateCommandTag(parsetree->stmt)` ([postgres.c:1137](../../src/backend/tcop/postgres.c#L1137)) | `pg_sys::CreateCommandTag((*raw_stmt).stmt)` ([simple_direct.rs:278](../../../pg_transport/crates/core/src/backend/simple_direct.rs)) |
| Analyze + rewrite | `pg_analyze_and_rewrite_fixedparams(parsetree, query_string, NULL, 0, NULL)` ([postgres.c:1206](../../src/backend/tcop/postgres.c#L1206)) | identical args ([simple_direct.rs:290-296](../../../pg_transport/crates/core/src/backend/simple_direct.rs)) |
| Plan | `pg_plan_queries(querytree_list, query_string, CURSOR_OPT_PARALLEL_OK, NULL)` ([postgres.c:1209](../../src/backend/tcop/postgres.c#L1209)) | identical args ([simple_direct.rs:300-305](../../../pg_transport/crates/core/src/backend/simple_direct.rs)) |
| Portal create / define | `CreatePortal("", true, true)` + `PortalDefineQuery(portal, NULL, query_string, commandTag, plantree_list, NULL)` ([postgres.c:1232-1247](../../src/backend/tcop/postgres.c#L1232)) | `Portal::create_anonymous` (named `pgxport_N`) + `PortalDefineQuery` with same args ([executor.rs:625-661](../../../pg_transport/crates/core/src/backend/executor.rs#L625)) |
| Portal start | `PortalStart(portal, NULL, 0, InvalidSnapshot)` ([postgres.c:1252](../../src/backend/tcop/postgres.c#L1252)) | `portal.start(&ParamList::empty(), 0, GetActiveSnapshot())` ([simple_direct.rs:325](../../../pg_transport/crates/core/src/backend/simple_direct.rs)) |
| Query completion init | `InitializeQueryCompletion(&qc)` (via local stack `QueryCompletion qc`) | `pg_sys::InitializeQueryCompletion(&mut qc)` ([simple_direct.rs:342](../../../pg_transport/crates/core/src/backend/simple_direct.rs)) |
| Portal run | `PortalRun(portal, FETCH_ALL, true, receiver, receiver, &qc)` ([postgres.c:1290-1295](../../src/backend/tcop/postgres.c#L1290)) | `portal.run(i64::MAX, true, dest, dest, &mut qc)` ([simple_direct.rs:343-349](../../../pg_transport/crates/core/src/backend/simple_direct.rs)) |
| Portal drop | `receiver->rDestroy(receiver); PortalDrop(portal, false)` ([postgres.c:1297-1299](../../src/backend/tcop/postgres.c#L1297)) | `Drop for Portal` → `PortalDrop(self.raw, false)` ([executor.rs:712-718](../../../pg_transport/crates/core/src/backend/executor.rs#L712)) |

The planner/executor entry-point sequence is **byte-for-byte the same
shape**. That's the part of the framework that's "as good as vanilla
PG": it calls the same functions with the same arguments in the same
order, and gets back the same plans and the same tuples.

### 2.2 Semantic differences (these change query behaviour)

#### 2.2.1 Per-statement xact bracket vs. one outer xact + per-statement `start_xact_command`

**Vanilla** ([postgres.c:1062 + per-iter postgres.c:1159 + tail postgres.c:1308-1339](../../src/backend/tcop/postgres.c#L1062)):

```c
start_xact_command();                                /* once, before loop */
...
foreach(parsetree_item, parsetree_list) {
    start_xact_command();                            /* per iter — becomes a
                                                        CommandCounterIncrement
                                                        if already in xact */
    ...
    if (lnext(...) == NULL) {                        /* last iter */
        if (use_implicit_block) EndImplicitTransactionBlock();
        finish_xact_command();
    } else if (IsA(stmt, TransactionStmt)) {
        finish_xact_command();
    } else {
        Assert(!(MyXactFlags & XACT_FLAGS_NEEDIMMEDIATECOMMIT));
        CommandCounterIncrement();
        disable_statement_timeout();
    }
}
```

**pg_transport** ([simple_direct.rs:223-237](../../../pg_transport/crates/core/src/backend/simple_direct.rs)):

```rust
for (text, raw_stmt) in &parsed.statements {
    if text.trim().is_empty() { continue; }
    let resp = with_xact(|ctx| run_one_direct(ctx, raw_stmt, sql_cstr_ref))?;
    responses.push(resp);
}
```

Where [`with_xact`](../../../pg_transport/crates/core/src/backend/executor.rs#L89)
does `StartTransactionCommand` + `PushActiveSnapshot` on entry and
`PopActiveSnapshot` + `CommitTransactionCommand` on exit, *per statement*.

The framework correctly notes in
[executor.rs:67-88](../../../pg_transport/crates/core/src/backend/executor.rs#L67)
that PG's xact state machine collapses inner `StartTransactionCommand`
calls into `CommandCounterIncrement` (and inner `CommitTransactionCommand`
into a no-op for `TBLOCK_INPROGRESS`), so an explicit `BEGIN; ...; COMMIT;`
multi-statement body comes out right by accident. But for the **implicit
multi-statement transaction** case that vanilla handles explicitly
(`use_implicit_block`, see §2.2.2), the per-statement Start/Commit
bracket is observably different.

#### 2.2.2 `use_implicit_block` / `BeginImplicitTransactionBlock` is absent

**Vanilla** ([postgres.c:1097 + 1167-1168 + 1310](../../src/backend/tcop/postgres.c#L1097)):

```c
use_implicit_block = (list_length(parsetree_list) > 1);
...
if (use_implicit_block)
    BeginImplicitTransactionBlock();
...
if (use_implicit_block)
    EndImplicitTransactionBlock();
```

Multiple statements in one `'Q'` execute *as a single transaction*
unless one of them is an explicit `BEGIN`/`COMMIT`/`ROLLBACK`. This
is documented PG semantics and many client patterns rely on it.

**pg_transport** has no `use_implicit_block` analog. With per-statement
`with_xact`, the body `INSERT 1; INSERT 2;` arriving as one `'Q'`
runs as **two separate transactions**, not one. A crash or error
between the two leaves the first committed. The
[`execute_simple_query_direct` doc-comment](../../../pg_transport/crates/core/src/backend/simple_direct.rs)
says "same semantics as `execute_simple_query`" — that claim is
incorrect for multi-statement `'Q'` bodies.

#### 2.2.3 FETCH-binary cursor format is silently dropped

**Vanilla** ([postgres.c:1259-1273](../../src/backend/tcop/postgres.c#L1259)):

```c
format = 0;     /* TEXT is default */
if (IsA(parsetree->stmt, FetchStmt)) {
    FetchStmt *stmt = (FetchStmt *) parsetree->stmt;
    if (!stmt->ismove) {
        Portal fportal = GetPortalByName(stmt->portalname);
        if (PortalIsValid(fportal) &&
            (fportal->cursorOptions & CURSOR_OPT_BINARY))
            format = 1;     /* BINARY */
    }
}
PortalSetResultFormat(portal, 1, &format);
```

**pg_transport** never calls `PortalSetResultFormat` and always uses
text encoders ([simple_direct.rs:319-322 schema_and_encoders_text](../../../pg_transport/crates/core/src/backend/simple_direct.rs)).
`FETCH` from a `DECLARE ... BINARY CURSOR` therefore returns
text-formatted rows over the wire — a wire-format bug for binary
cursors.

#### 2.2.4 Aborted-transaction guard at top of per-statement loop

**Vanilla** ([postgres.c:1150-1156](../../src/backend/tcop/postgres.c#L1150)):

```c
if (IsAbortedTransactionBlockState() &&
    !IsTransactionExitStmt(parsetree->stmt))
    ereport(ERROR,
            (errcode(ERRCODE_IN_FAILED_SQL_TRANSACTION),
             errmsg("current transaction is aborted, "
                    "commands ignored until end of transaction block")));
```

Because pg_transport opens a fresh xact per statement, it never
reaches `IsAbortedTransactionBlockState() == true` *across* statements
in one `'Q'` — so it doesn't need the guard *for that case*. But if a
client uses extended-query to put the session into an aborted block
and then sends a simple-query `SELECT 1`, vanilla rejects it with
the canonical `25P02` SQLSTATE; pg_transport's per-statement-xact
shape would happily run it. Behaviour deviates from PG's documented
error.

#### 2.2.5 `analyze_requires_snapshot` is not consulted

**Vanilla** ([postgres.c:1191-1195](../../src/backend/tcop/postgres.c#L1191)) only
pushes a snapshot when needed:

```c
if (analyze_requires_snapshot(parsetree)) {
    PushActiveSnapshot(GetTransactionSnapshot());
    snapshot_set = true;
}
```

**pg_transport** unconditionally pushes inside `with_xact`. Utility
statements (`SET`, `LISTEN`, transaction-control) pay a pointless
snapshot acquisition. Not wrong, just wasteful — and visible on
profiles for high-throughput utility workloads.

#### 2.2.6 Snapshot passed to `PortalStart` differs

Vanilla passes `InvalidSnapshot` to `PortalStart`
([postgres.c:1252](../../src/backend/tcop/postgres.c#L1252)) — the
executor decides per-portal whether to use the active snapshot or
take a fresh one. pg_transport passes `GetActiveSnapshot()`
([simple_direct.rs:325](../../../pg_transport/crates/core/src/backend/simple_direct.rs)),
forcing the just-pushed snapshot. For SELECTs the observable result
is the same; for cursor-using statements there are edge cases where
the executor's per-scan snapshot policy is preempted.

### 2.3 Observability / introspection gaps (silent drops)

None of these are *wrong* — they're missing. The query still runs;
operators just can't see it the same way.

| Vanilla call | Vanilla location | Effect when missing |
| --- | --- | --- |
| `debug_query_string = query_string;` | [postgres.c:1046](../../src/backend/tcop/postgres.c#L1046) | `ereport` messages from inside planner/executor don't include the originating SQL. `errcontext: while executing ...` lines disappear. |
| `pgstat_report_activity(STATE_RUNNING, query_string);` | [postgres.c:1048](../../src/backend/tcop/postgres.c#L1048) | `pg_stat_activity.query` and `.state` columns stay stuck at the previous value (or `idle`). Operator can't see which backend is running what. |
| `pgstat_report_query_id(0, true);` / `pgstat_report_plan_id(0, true);` | [postgres.c:1131-1132](../../src/backend/tcop/postgres.c#L1131) | `pg_stat_activity.query_id`, `pg_stat_statements` attribution, and `auto_explain` query-id grouping break. `pg_stat_statements` collapses all framework-served queries into one bucket. |
| `TRACE_POSTGRESQL_QUERY_START(query_string)` / `_DONE` | [postgres.c:1050](../../src/backend/tcop/postgres.c#L1050) and end | DTrace / SystemTap probes don't fire for framework-served queries. |
| `set_ps_display_with_len(cmdtagname, cmdtaglen);` | [postgres.c:1139](../../src/backend/tcop/postgres.c#L1139) | `ps`/`top` shows the worker as `pg_transport slot` permanently, not the per-query command name. |
| `BeginCommand(commandTag, dest);` / `EndCommand(&qc, dest, false);` | [postgres.c:1141 / 1322](../../src/backend/tcop/postgres.c#L1141) | No-ops for `DestRemote`, but custom DestReceivers (e.g. extension-provided destinations) lose their per-command setup/teardown hooks. |
| `check_log_statement(parsetree_list)` → `ereport(LOG, ...)` | [postgres.c:1085-1093](../../src/backend/tcop/postgres.c#L1085) | `log_statement = 'all' | 'mod' | 'ddl'` produces no log output for framework-served queries. |
| `check_log_duration(msec_str, was_logged)` → `ereport(LOG, "duration: ...")` | [postgres.c:1346 onward](../../src/backend/tcop/postgres.c#L1346) | `log_duration = on` and `log_min_duration_statement` thresholds never fire. |
| `if (save_log_statement_stats) ResetUsage();` / `ShowUsage("QUERY STATISTICS")` | [postgres.c:1041 / 1370](../../src/backend/tcop/postgres.c#L1041) | `log_statement_stats = on` produces no `QUERY STATISTICS` block. |
| `drop_unnamed_stmt();` | [postgres.c:1071](../../src/backend/tcop/postgres.c#L1071) | Vanilla treats simple-Query as "the unnamed statement"; pg_transport doesn't use PG's named-statement registry at all, so this is a no-op equivalence rather than a gap. |
| `disable_statement_timeout();` between intermediate statements | [postgres.c:1336](../../src/backend/tcop/postgres.c#L1336) | Combined with §2.4 below: `statement_timeout` GUC is silently ignored. |
| `NullCommand(dest);` when `parsetree_list` empty | [postgres.c:1342](../../src/backend/tcop/postgres.c#L1342) | Vanilla emits `EmptyQueryResponse`; pg_transport short-circuits at `parse_and_keep` and pgwire emits it on the framework's behalf. Functionally equivalent. |
| `portal->visible = false;` | [postgres.c:1238](../../src/backend/tcop/postgres.c#L1238) | Vanilla hides the unnamed portal from `pg_cursors`; pg_transport's `pgxport_N` portals are short-lived but during their lifetime they *are* visible to `SELECT * FROM pg_cursors` in another session — a minor introspection wart. |

### 2.4 GUC behaviours silently disabled

These follow from §2.3, called out separately because they're
GUCs operators reach for on day one:

| GUC | Vanilla path | Status in pg_transport direct |
| --- | --- | --- |
| `log_statement` | `check_log_statement` at [postgres.c:1085](../../src/backend/tcop/postgres.c#L1085) | **Inactive** — no log line emitted. |
| `log_duration` / `log_min_duration_statement` | `check_log_duration` at [postgres.c:1346](../../src/backend/tcop/postgres.c#L1346) | **Inactive** — no duration log emitted. |
| `log_statement_stats` / `log_parser_stats` / `log_planner_stats` / `log_executor_stats` | `ResetUsage`/`ShowUsage` at [postgres.c:1041 / 1370](../../src/backend/tcop/postgres.c#L1041) | **Inactive**. |
| `statement_timeout` | `enable_statement_timeout`/`disable_statement_timeout` around each statement | **Inactive** — pg_transport never arms `STATEMENT_TIMEOUT`, so long-running queries are not interrupted. |
| `track_activities` (the `pg_stat_activity.query` column) | `pgstat_report_activity` at [postgres.c:1048](../../src/backend/tcop/postgres.c#L1048) | **Inactive** — query column stays at the prior value. |
| `compute_query_id` + `pg_stat_statements` | `pgstat_report_query_id` at [postgres.c:1131](../../src/backend/tcop/postgres.c#L1131) | **Broken** — all framework queries attribute to query_id 0. |
| `update_process_title` (the `ps`/`top` line) | `set_ps_display_with_len` at [postgres.c:1139](../../src/backend/tcop/postgres.c#L1139) | **Inactive**. |

### 2.5 Memory-context discipline

Vanilla creates a fresh `per_parsetree_context` for each non-final
statement and deletes it after the statement finishes
([postgres.c:1197-1205 + 1331](../../src/backend/tcop/postgres.c#L1197)),
keeping peak memory bounded for many-statement `'Q'` bodies.

pg_transport lets every statement's analyze/plan transients land in
`TopTransactionContext` (set by `with_xact`'s
`StartTransactionCommand`); they're freed *en bloc* at
`CommitTransactionCommand`. For multi-statement bodies this is
identical because each statement gets its own xact (§2.2.1). For
the implicit-single-xact case (which pg_transport doesn't implement
yet, §2.2.2), peak memory would grow linearly with statement count.

### 2.6 Summary scorecard

| Property | Vanilla `exec_simple_query` | pg_transport direct |
| --- | --- | --- |
| Same parser / analyzer / planner / executor calls | ✓ | ✓ |
| Same row encoding (text/binary per-column format codes) | ✓ | text only — no binary-format path |
| `FETCH binary_cursor` returns binary rows | ✓ | ✗ (returns text) |
| Multi-statement `'Q'` runs as single transaction (implicit block) | ✓ | ✗ (per-statement xact) |
| `25P02` rejection of commands in aborted block | ✓ | ✗ |
| `log_statement` / `log_duration` / `log_*_stats` | ✓ | ✗ |
| `statement_timeout` enforced | ✓ | ✗ |
| `pg_stat_activity.query` updated | ✓ | ✗ |
| `pg_stat_statements` query_id attribution | ✓ | ✗ (collapses to 0) |
| Process title / `ps` shows command name | ✓ | ✗ |
| DTrace probes (`query__start` / `query__done`) | ✓ | ✗ |
| `errcontext: while executing ...` carries SQL | ✓ | ✗ |
| Custom-DestReceiver `BeginCommand`/`EndCommand` hooks fire | ✓ | ✗ (own DestReceiver only, so moot) |
| `analyze_requires_snapshot` gating (avoid pointless snapshot push) | ✓ | ✗ (always pushes) |
| `per_parsetree_context` bounded peak memory | ✓ | ≈ (TopTransactionContext per-stmt xact reset) |
| Peak per-stmt `CHECK_FOR_INTERRUPTS` cancel responsiveness | ✓ (3 explicit CFIs) | △ (relies on PortalRun's internal CFIs) |

### 2.7 Verdict

For a **single, simple `SELECT`** on a session that never uses
`statement_timeout`, multi-statement `'Q'` bodies, binary cursors,
`log_statement`, `pg_stat_statements`, or `pg_stat_activity`
introspection, pg_transport's direct path produces the same answer
as vanilla and the benchmark numbers in
[`docs/bench/README.md`](../../../pg_transport/docs/bench/README.md)
are meaningful.

Outside that envelope, pg_transport is **demonstrably less
featureful than vanilla**, and several of the gaps are correctness
issues rather than observability issues:

- **Correctness**: multi-statement `'Q'` semantics (§2.2.2),
  FETCH binary cursors (§2.2.3), aborted-block rejection (§2.2.4).
- **Operability**: `statement_timeout`, `log_statement`,
  `log_duration`, `pg_stat_activity.query` all silently inactive
  (§2.4).
- **Attribution**: `pg_stat_statements` and `auto_explain` query-id
  grouping break (§2.4).

The mechanical reason these gaps exist is the same one that drives
the whole design in [`pg_transport_inproc.md`](pg_transport_inproc.md):
PG's per-statement bookkeeping is intertwined with the singleton
`MyProcPort` / `debug_query_string` / `MyXactFlags` / activity-stats
state. Re-implementing the *executor* portion is straightforward
(§2.1); re-implementing all the *bookkeeping* portion correctly is
a sustained engineering effort that the framework has not done.

This is also the practical argument for **Option A** in
[`pg_transport_inproc.md §2`](pg_transport_inproc.md#2-option-a--modify-pg-source-a-pool-aware-postmaster):
if the pool is in the postmaster, the per-handoff backend runs
`PostgresMainOneSession` and calls `exec_simple_query` *exactly* —
all of §2.2, §2.3, §2.4, §2.5 come along for free, because they're
the same function.

---

## 3. `exec_simple_query` vs. pg_transport direct — performance work differential

> Continues §2. §2 covered *what each side does* (logic). This
> section covers *what each side pays per query* (work) — the
> sources of the residual overhead pg_transport's `direct`
> backend carries even on workloads where §2's semantic gaps
> don't matter.
>
> The performance.md numbers in
> [`docs/bench/README.md`](../../../pg_transport/docs/bench/README.md)
> are the empirical confirmation; this section is the
> mechanistic explanation. Per
> [performance.md §2 "Mechanical reading"](../../../pg_transport/docs/design/performance.md),
> the direct backend lands at **0.94–1.02× vanilla** on pgbench's
> single-row `'Q'`-protocol workloads — i.e. at or just below
> parity, not above it. §3 below enumerates *why*.

### 3.1 Where vanilla has structural access advantages

Vanilla `exec_simple_query` is a backend function that owns the
process; that ownership shows up as cheap access to four
process-globals (the singleton triangle of §1 plus `MyDatabaseId`)
and to one `palloc`'d-once-per-portal piece of cached I/O state.

#### 3.1.1 Per-portal cached `FmgrInfo` array (vanilla) vs. per-cell `OidOutputFunctionCall` (pg_transport)

**Vanilla.**
[`printtup_prepare_info`](../../src/backend/access/common/printtup.c#L251)
builds a `PrinttupAttrInfo[]` array on the receiver — one entry
per output column — exactly **once**, on the first call to
[`printtup`](../../src/backend/access/common/printtup.c#L305):

```c
if (myState->attrinfo != typeinfo || myState->nattrs != natts)
    printtup_prepare_info(myState, typeinfo, natts);
```

Each entry caches a fully-resolved `FmgrInfo` (the per-function
struct that holds the resolved function pointer, return-type
info, and call-context). The hot row loop then dispatches the
text-output path through the cached info ([printtup.c:361](../../src/backend/access/common/printtup.c#L361)):

```c
outputstr = OutputFunctionCall(&thisState->finfo, attr);
```

`OutputFunctionCall` is a direct call through the cached function
pointer — no syscache lookup, no `fmgr_info` work.

**pg_transport.** [`ColumnEncoder::for_type`](../../../pg_transport/crates/core/src/backend/dest_receiver.rs)
caches only the **OID** of the `typoutput` function
([spi.rs:548-560](../../../pg_transport/crates/core/src/backend/spi.rs)):

```rust
pub struct TypeOutput { pub(crate) typoutput: pg_sys::Oid }
```

The per-row encoder then calls
[`OidOutputFunctionCall`](../../src/backend/utils/fmgr/fmgr.c#L1764)
([dest_receiver.rs in `ColumnEncoder::encode_into`](../../../pg_transport/crates/core/src/backend/dest_receiver.rs)):

```rust
let ptr = pg_sys::OidOutputFunctionCall(fns.typoutput, datum);
```

The body of `OidOutputFunctionCall`
([fmgr.c:1764-1771](../../src/backend/utils/fmgr/fmgr.c#L1764)) is:

```c
char *
OidOutputFunctionCall(Oid functionId, Datum val)
{
    FmgrInfo    flinfo;
    fmgr_info(functionId, &flinfo);          /* SearchSysCache1(PROCOID, ...) per call */
    return OutputFunctionCall(&flinfo, val);
}
```

So pg_transport pays a `fmgr_info` — i.e. a syscache lookup on
`pg_proc` — **per cell, per row**. Vanilla pays it **once per
portal**, then reuses the cached `FmgrInfo` for every row × every
column.

The syscache hit is cheap (~50–100 ns when warm) but it scales
multiplicatively: an N-row × M-column SELECT pays N × M extra
syscache lookups in pg_transport that vanilla does not pay. For
the 1-row × 1-column pgbench `-S` query, this is in the noise.
For a 1000-row × 10-column result, it's measurable (~0.5–1 ms).

This is the single most fixable performance gap — building
`ColumnEncoder` from a resolved `FmgrInfo` instead of an `Oid`
would put pg_transport's row loop on parity with vanilla's.

#### 3.1.2 Reused per-portal `StringInfo` (vanilla) vs. fresh `BytesMut` per row (pg_transport)

**Vanilla.** [`printtup_startup`](../../src/backend/access/common/printtup.c#L112)
allocates **one** `StringInfo` for the receiver
([printtup.c:122](../../src/backend/access/common/printtup.c#L122)):

```c
initStringInfo(&myState->buf);   /* one StringInfo per portal */
```

The hot row loop reuses it ([printtup.c:327](../../src/backend/access/common/printtup.c#L327)):

```c
pq_beginmessage_reuse(buf, PqMsg_DataRow);
... pq_sendcountedtext(buf, outputstr, strlen(outputstr)) ...
pq_endmessage_reuse(buf);
```

`pq_beginmessage_reuse` is the variant that does *not* allocate
a fresh `StringInfo`; it `resetStringInfo`s the existing one and
sets the message type. Once the buffer grows to its high-water
mark, **zero allocations occur per row** for the buffer itself.

**pg_transport.** [`wire_receive_slot`](../../../pg_transport/crates/core/src/backend/dest_receiver.rs)
allocates a fresh `BytesMut` per row:

```rust
let mut buf = BytesMut::with_capacity(64);
for c in 0..ncols { ... encoder.encode_into(datum, &mut buf); ... }
unsafe { (*(*recv).rows).push(DataRow::new(buf, (*recv).ncols)) };
```

One `BytesMut::with_capacity(64)` per row = one heap allocation
per row from the global allocator. Pre-sizing at 64 B avoids the
growth chain for small rows but doesn't remove the alloc itself.

Note also the wider `Vec<DataRow>` itself: pg_transport
materializes the whole result set into a Rust-side Vec before
pgwire iterates it via `futures::stream::iter` and re-encodes
each `DataRow` into pgwire's output `BytesMut`. Vanilla streams
straight through the StringInfo into the libpq send buffer with
no intermediate per-row container. This is the
"`Vec<DataRow>` intermediate" cost
[`performance.md §2` Mechanical reading](../../../pg_transport/docs/design/performance.md)
calls out explicitly.

#### 3.1.3 Per-row palloc churn freed by `MemoryContextReset` (vanilla) vs. per-cell `pfree` (pg_transport)

**Vanilla.** [`printtup_startup`](../../src/backend/access/common/printtup.c#L128)
creates a dedicated `tmpcontext`:

```c
myState->tmpcontext = AllocSetContextCreate(CurrentMemoryContext,
                                            "printtup",
                                            ALLOCSET_DEFAULT_SIZES);
```

The hot row loop switches into it, runs the column output
functions (which `palloc` their result cstrings), then
`MemoryContextReset(myState->tmpcontext)` reaps the *entire*
per-row allocation set in one O(1) "reset the AllocSet free
list" operation ([printtup.c:381](../../src/backend/access/common/printtup.c#L381)):

```c
MemoryContextSwitchTo(oldcontext);
MemoryContextReset(myState->tmpcontext);
```

Per-row cost: one context-switch pair + one reset, regardless
of column count.

**pg_transport.** [`ColumnEncoder::encode_into`](../../../pg_transport/crates/core/src/backend/dest_receiver.rs)
`pfree`s the output cstring **per cell**:

```rust
unsafe {
    let ptr = pg_sys::OidOutputFunctionCall(fns.typoutput, datum);
    let slice = CStr::from_ptr(ptr).to_bytes();
    buf.put_i32(slice.len() as i32);
    buf.put_slice(slice);
    pg_sys::pfree(ptr as *mut _);   // per-cell pfree
}
```

`pfree` on an `AllocSet` chunk is O(1) but does more work than
the bulk reset path: it has to walk the chunk header to find
its owning context, unlink from the freelist, etc. For N rows
× M columns that's N × M `pfree` calls vs. vanilla's N resets.

#### 3.1.4 Direct write to `PqSendBuffer` (vanilla) vs. `Vec<DataRow>` intermediate (pg_transport)

> Audited 2026-05-24 against `REL_18_STABLE`. The original draft
> of this section claimed vanilla pays "two memcpys" while
> pg_transport pays "many"; that framing turned out to be
> imprecise on both sides. What follows is the corrected
> mechanical picture.

**Vanilla.** [`pq_endmessage_reuse(buf)`](../../src/backend/libpq/pqformat.c)
→ [`socket_putmessage(msgtype, s, len)`](../../src/backend/libpq/pqcomm.c#L1492)
→ [`internal_putbytes(s, len)`](../../src/backend/libpq/pqcomm.c#L1278)
→ either `PqSendBuffer` (the 8 KB buffer sized by
[`PQ_SEND_BUFFER_SIZE = 8192`](../../src/backend/libpq/pqcomm.c#L120))
or, on the fast-path bypass, the caller's buffer directly →
[`internal_flush_buffer`](../../src/backend/libpq/pqcomm.c#L1363)
→ [`secure_write(MyProcPort, ...)`](../../src/backend/libpq/be-secure.c#L309)
→ either [`secure_raw_write` → `send(port->sock, ...)`](../../src/backend/libpq/be-secure.c#L381)
(no TLS) or [`be_tls_write` → `SSL_write(port->ssl, ...)`](../../src/backend/libpq/be-secure-openssl.c#L1257)
(TLS).

There is a **fast-path bypass** in `internal_putbytes` worth
calling out — at
[pqcomm.c:1295-1304](../../src/backend/libpq/pqcomm.c#L1295):

```c
/*
 * If the buffer is empty and data length is larger than the buffer
 * size, send it without buffering.  Otherwise, copy as much data as
 * possible into the buffer.
 */
if (len >= PqSendBufferSize && PqSendStart == PqSendPointer)
{
    size_t start = 0;
    socket_set_nonblocking(false);
    if (internal_flush_buffer(s, &start, &len))
        return EOF;
}
else {
    ...
    memcpy(PqSendBuffer + PqSendPointer, s, amount);
    ...
}
```

So for a single `pq_putmessage(... s, len)` of ≥8 KB into an
empty `PqSendBuffer`, PG calls `internal_flush_buffer` **directly
on the caller's buffer `s`** with zero PG-userspace memcpy. For
<8 KB messages (the common single-row `'Q'` case), one memcpy
into `PqSendBuffer`.

Userspace memcpys in PG, per `pq_putmessage`:

| Case | Memcpy into `PqSendBuffer`? | Memcpy at flush time? |
| --- | --- | --- |
| `len < PqSendBufferSize` and there's room | **1** (into `PqSendBuffer`) | 0 (`secure_write` reads `PqSendBuffer` in place) |
| `len ≥ PqSendBufferSize` and `PqSendBuffer` empty | **0** (fast-path bypass) | 0 (`secure_write` reads caller's buffer in place) |
| `len ≥ PqSendBufferSize` and `PqSendBuffer` partial | 1 (fill `PqSendBuffer`) + 0 (rest goes via fast path) | 0 |

The "PqSendBuffer → kernel" step is a syscall (`send()` or
`SSL_write()`), not a PG-userspace memcpy. (The kernel does its
own copy into the socket buffer, but that's symmetric to every
implementation, including pg_transport.)

**`PqSendBuffer` is allocated once at backend startup** ([pqcomm.c:280](../../src/backend/libpq/pqcomm.c#L280)
sets `PqSendBufferSize = PQ_SEND_BUFFER_SIZE`); it can grow
on-demand for messages larger than 8 KB ([pqcomm.c:1538](../../src/backend/libpq/pqcomm.c#L1538)),
but that's a one-time grow, not a per-write allocation.

**TLS adds an OpenSSL-internal plaintext→ciphertext pass on the
vanilla side too.** `be_tls_write` is a one-liner around
`SSL_write(port->ssl, ptr, len)`. OpenSSL's `SSL_write` doesn't
write the caller's plaintext directly to the socket — it
encrypts each TLS record into its own internal write buffer
(`s->rlayer.wbuf` in OpenSSL 3.x; was `s3->wbuf` in 1.1.x) and
then `BIO_write`s the ciphertext to the underlying socket BIO.
PG uses a custom socket-BIO (defined around
[be-secure-openssl.c:1453](../../src/backend/libpq/be-secure-openssl.c#L1453))
that calls `secure_raw_write` → `send()`; the BIO itself does
no extra buffering, but the **record-encryption copy is real
and unavoidable**. Same pattern in rustls on the pg_transport
side. The TLS step is symmetric, not an asymmetric cost.

**pg_transport.** After `PortalRun` returns:

1. The result rows are already materialized in `Vec<DataRow>`
   (built per-row by
   [`wire_receive_slot`](../../../pg_transport/crates/core/src/backend/dest_receiver.rs)
   from a fresh per-row `BytesMut::with_capacity(64)` — see §3.1.2).
2. pgwire iterates that Vec via
   `futures::stream::iter(data_rows).map(Ok)`
   ([simple_direct.rs:357-360](../../../pg_transport/crates/core/src/backend/simple_direct.rs)).
3. pgwire's `QueryResponse` writer polls the stream and copies
   each `DataRow`'s bytes into pgwire's output `BytesMut`.
4. The output `BytesMut` is written to
   `tokio_rustls::server::TlsStream`.
5. tokio_rustls encrypts each TLS record (ring AES-GCM) into its
   own output buffer and calls the underlying `AsyncWrite`, which
   reaches the kernel via tokio's mio reactor and `write(2)`.

**Userspace memcpys in pg_transport, per row:**

| Step | Memcpy? |
| --- | --- |
| Cell encoder → per-row `BytesMut` (`wire_receive_slot`) | **1** (encoder bytes into the row's `BytesMut`) |
| Per-row `BytesMut` → `Vec<DataRow>` | 0 (move; `Vec::push(BytesMut)` is a struct move) |
| Per-row `BytesMut` (via `Vec<DataRow>` walk) → pgwire output `BytesMut` | **1** (pgwire serializer copies the DataRow into its output buffer) |
| pgwire output `BytesMut` → rustls record encrypt | **1** (TLS record encryption; symmetric to vanilla OpenSSL — see above) |

Plus the per-row `BytesMut` allocation from §3.1.2 (one
heap-alloc per row).

**The honest comparison.**

| Quantity | Vanilla `printtup` (text) | pg_transport direct |
| --- | --- | --- |
| Per-row alloc | 0 (reused StringInfo) | 1 (`BytesMut::with_capacity(64)`) |
| Per-row userspace memcpy into "the next stage" | 1 (StringInfo → PqSendBuffer for small msgs; 0 for ≥8KB) | 1 (encoder → per-row BytesMut) |
| Per-`'Q'` userspace memcpy to "send buffer" | 0 (`secure_write` reads in place) | 1 (Vec\<DataRow\> walk into pgwire output BytesMut) |
| TLS plaintext→ciphertext pass | 1 (OpenSSL `s->rlayer.wbuf`) | 1 (rustls record buffer) |
| Syscalls per ≥8KB output | 1 (`send`/`SSL_write`) | 1 (rustls's underlying `write`) |

So the actual asymmetry is one full extra userspace memcpy on
the pg_transport side (`Vec<DataRow>` → pgwire output `BytesMut`)
that vanilla doesn't have — not "many extra copies" as the
original draft implied. Plus the per-row `BytesMut` alloc from
§3.1.2.

The earlier draft's claim "vanilla = two memcpys" was wrong
twice over: it counted the kernel's socket-buffer copy (which
isn't a PG memcpy) and missed the fast-path bypass for ≥8KB
messages. Its TLS framing was also wrong — OpenSSL has its own
record-encryption pass that the original ignored.

**What this means for performance**: rustls's record-layer
crypto throughput is within a few percent of OpenSSL's for
AES-GCM on modern x86 (both use AES-NI/CLMUL via ring vs.
OpenSSL's assembler), so the TLS pass is a wash. The remaining
gap is the one extra `Vec<DataRow>` → output-BytesMut memcpy
plus the per-row `BytesMut::with_capacity(64)` alloc — both
recoverable in principle by a pgwire-side change that exposes
the output `BytesMut` to the receiver. Tokio's poll/wake
bookkeeping per write is separately costed in §3.3.

#### 3.1.5 Per-portal `FieldInfo` (`RowDescription`) build cost

Vanilla's `SendRowDescriptionMessage`
([printtup.c:175](../../src/backend/access/common/printtup.c#L175))
writes the description directly into the receiver's reused
`StringInfo` using `pq_sendstring(buf, NameStr(attrs[i].attname))`
— **zero heap allocations**, the name comes straight out of the
tupdesc's `NameData` field.

pg_transport's
[`schema_and_encoders_text`](../../../pg_transport/crates/core/src/backend/dest_receiver.rs)
walks the tupdesc and builds a `Vec<FieldInfo>` where each
`FieldInfo` owns a `String` for the column name (from
`pg_ident_to_string`, which copies the bytes into a Rust `String`),
then wraps the whole thing in `Arc::new` for `QueryResponse`.
For an N-column result that's N + 1 heap allocations per `'Q'`
that vanilla doesn't pay. Already called out in
[performance.md §2 Mechanical reading](../../../pg_transport/docs/design/performance.md)
under "Per-`'Q'` schema build (simple-query only)".

This is per `'Q'`, not per row, so the relative cost shrinks as
result size grows. The fix is the same as §3.1.1: a per-slot
schema cache keyed on the SQL string + portal tupdesc identity.

### 3.2 Per-FFI sigsetjmp overhead

Vanilla's calls to `pg_analyze_and_rewrite_fixedparams`,
`pg_plan_queries`, `CreatePortal`, `PortalDefineQuery`,
`PortalStart`, `PortalRun`, `PortalDrop`, `CreateCommandTag`,
`InitializeQueryCompletion`, and `GetActiveSnapshot` are
**plain C-to-C function calls**. No setjmp, no try block.

pg_transport's calls to the same functions go through pgrx's
`#[pg_guard]` wrappers (or are wrapped at the call site in
`PgTryBuilder`/`AssertUnwindSafe`). Each wrapper installs a
`sigsetjmp` savepoint so a PG ERROR raised inside the C function
becomes a catchable Rust panic via pgrx's
[`PgTryBuilder`](../../../pg_transport/crates/core/src/backend/executor.rs#L67)
machinery.

`sigsetjmp` on Linux/x86_64 is ~40–80 ns of saved-register +
sigmask-swap work. With ~10 FFI shims on the hot path of one
`'Q'`, that's ~0.5–1 µs of overhead per query that vanilla does
not pay. Called out in
[performance.md §2 Mechanical reading](../../../pg_transport/docs/design/performance.md)
("Each pgrx FFI shim installs a `sigsetjmp` savepoint for
PG-ERROR catching that vanilla PG's internal C-to-C calls do
not pay").

At ~20 µs per `'Q'` round-trip on the bench host, this is ~3–5%
overhead — non-trivial but bounded.

### 3.3 Per-`'Q'` async-dispatch overhead

Vanilla's `exec_simple_query` runs straight-line inside
`PostgresMain`'s `ReadCommand` loop: the C function returns and
control flows back to `pq_getbyte` for the next message.

pg_transport's `'Q'` dispatch goes through:

1. pgwire's `process_socket` poll loop reads bytes via tokio's
   `AsyncRead`.
2. The `Q` frame is decoded.
3. The `Arc<dyn SimpleQueryHandler>::do_query(...)` `async fn`
   is awaited — one vtable call + one `Pin<Box<dyn Future>>`
   allocation per `'Q'`.
4. The handler body calls `execute_simple_query_direct(...)`
   synchronously inside the tokio executor.
5. The returned `Vec<Response>` is then re-streamed back through
   pgwire's async write path (§3.1.4).

Per-`'Q'` cost: one `Box<dyn Future>` alloc, one vtable dispatch,
one or two tokio poll/wake cycles. The runtime is
`current_thread` (no thread hop, no work-stealing), so this is
~100–500 ns of bookkeeping, not microseconds. Real, but small.

### 3.4 Snapshot acquisition policy

Vanilla gates on
[`analyze_requires_snapshot(parsetree)`](../../src/backend/tcop/postgres.c#L1191)
before calling `PushActiveSnapshot(GetTransactionSnapshot())`.
Utility statements (`SET`, `LISTEN`, `BEGIN`, `COMMIT`, etc.)
skip the snapshot.

pg_transport unconditionally `PushActiveSnapshot(GetTransactionSnapshot())`
inside `with_xact`
([executor.rs:96-98](../../../pg_transport/crates/core/src/backend/executor.rs#L96)).
`GetTransactionSnapshot` is cheap when a snapshot already
exists for the current xact (~tens of ns); on first call per
xact it's a `pg_export_snapshot`-class operation
(~hundreds of ns: builds the running-xids set from procarray).
Combined with §2.2.1's per-statement xact bracket, that means
a hot loop of `SET` statements pays one fresh snapshot per
statement that vanilla would not.

### 3.5 Per-statement xact bracket (already noted in §2.2.1)

Per-statement `StartTransactionCommand` + `CommitTransactionCommand`
vs. vanilla's one-`start_xact_command` + per-iter `CommandCounterIncrement`.
For a *single-statement* `'Q'` (the common case) both paths do
exactly one xact bracket, so this is **zero overhead at the
typical workload**. For multi-statement `'Q'`, pg_transport pays
N full Start/Commit pairs vs. vanilla's 1 Start + N CCI + 1
Commit. Each Start/Commit pair vs. CCI is ~hundreds of ns
extra.

### 3.6 Where pg_transport *saves* work vs. vanilla

The missing observability calls from §2.3 are negative cost:
pg_transport doesn't do them, so it doesn't pay for them.

| Skipped vanilla call | Approximate per-`'Q'` cost saved |
| --- | --- |
| `pgstat_report_activity(STATE_RUNNING, ...)` | ~200–400 ns (atomic stores to shmem + memcpy of query text into `PgBackendStatus->st_activity_raw`) |
| `pgstat_report_query_id(0, true)` / `pgstat_report_plan_id(0, true)` | ~100 ns each (atomic stores) |
| `set_ps_display_with_len(cmdtagname, cmdtaglen)` | ~50–200 ns (writes `argv[0]` region) |
| `debug_query_string = query_string` | ~0 ns (pointer assignment) |
| `check_log_statement(parsetree_list)` walk | ~tens of ns (early return when `log_statement = none`) |
| `check_log_duration(...)` | ~tens of ns (early return when off) |
| `enable_statement_timeout(...)` / `disable_statement_timeout()` | ~hundreds of ns each (timer arm/disarm via `timer_settime`/`setitimer`) |
| `TRACE_POSTGRESQL_QUERY_START(query_string)` | ~1 ns (USDT probe is a no-op nop when no probes attached) |

Sum: roughly **0.5–1 µs of bookkeeping per `'Q'` that vanilla
pays and pg_transport doesn't**. Comparable in magnitude to §3.2's
sigsetjmp overhead — i.e. they roughly cancel for a single-row,
single-statement `'Q'`. That cancellation is *part of why the
benchmark numbers land near parity*: pg_transport gives up the
schema build (§3.1.5) + per-cell `fmgr_info` (§3.1.1) +
per-row alloc (§3.1.2), but recovers the observability tax
(§3.6) on the other side.

### 3.7 Workload-scaled summary

Per-`'Q'` cost decomposition for **single-row, single-column,
text-format SELECT** (the pgbench `-S` shape):

| Cost source | Vanilla | pg_transport direct | Delta |
| --- | --- | --- | --- |
| Parse | x | x | 0 |
| Analyze + rewrite | x | x + sigsetjmp | +~80 ns |
| Plan | x | x + sigsetjmp | +~80 ns |
| Snapshot push (analyze) | conditional | unconditional | +~50 ns (always on) |
| Portal create / define / start | x | x + 3× sigsetjmp | +~240 ns |
| Schema/`FieldInfo` build | inline into pq buf | `Vec<FieldInfo>` + Arc + per-col String | +~500 ns (1 col) |
| Per-cell typeoutput dispatch | cached `FmgrInfo` | per-cell `OidOutputFunctionCall` | +~80 ns × cells = +80 ns (1 cell) |
| Per-row buffer | reused StringInfo | fresh `BytesMut::with_capacity(64)` | +~50 ns × rows = +50 ns (1 row) |
| Per-cell memory cleanup | bulk `MemoryContextReset` | per-cell `pfree` | +~30 ns × cells = +30 ns (1 cell) |
| Send path — userspace memcpys | 1 (StringInfo → PqSendBuffer; 0 for ≥8KB fast-path) | 2 (encoder → per-row BytesMut; Vec\<DataRow\> walk → pgwire output BytesMut) | +1 memcpy per row |
| Send path — TLS encrypt | OpenSSL `SSL_write` record buffer | rustls record buffer | ~0 (symmetric; ring AES-GCM is within a few % of OpenSSL) |
| Async/futures dispatch | none | `Pin<Box<dyn Future>>` + vtable | +~150 ns |
| Per-Q observability (saved) | reported | not reported | −~500–1000 ns |

Net per-`'Q'`: a few hundred nanoseconds of overhead, well
under 5% at the ~20 µs round-trip baseline of pgbench `-S`.
That matches the empirical 0.94–0.95× on
[`bench.md` "pgbench, 15 s, 8 clients"](../../../pg_transport/docs/design/performance.md#pgbench-15-s-8-clients).

For **wide-row or many-row SELECTs**, the per-row and per-cell
costs (§3.1.1, §3.1.2, §3.1.3) start to dominate. The schema
build (§3.1.5) and observability savings (§3.6) are per-`'Q'`
and so dilute. Extrapolating: a 1000-row × 10-col SELECT pays
~10 ms of extra work in pg_transport vs. vanilla, dominated by
the 10 000 `OidOutputFunctionCall` syscache lookups.

### 3.8 Recoverable vs. structural overhead

| Cost | Recoverable in pg_transport? | How |
| --- | --- | --- |
| Per-cell `fmgr_info` lookup (§3.1.1) | **Yes** | Cache `FmgrInfo` in `ColumnEncoder` instead of just the Oid. Looks up once at `for_type` time. Single most impactful fix. |
| Per-row `BytesMut` alloc (§3.1.2) | **Partly** | pgwire's `DestReceiver` API forces a `DataRow` per row. Could shrink the alloc by holding a per-portal pool of reusable buffers. |
| `Vec<DataRow>` intermediate (§3.1.2 / 3.1.4) | **Partly** | Requires pgwire change to let the receiver write into pgwire's output `BytesMut` directly. Upstream-wide change. |
| Per-cell `pfree` (§3.1.3) | **Yes** | Route output through a per-row `MemoryContext` and reset rather than per-cell free. Matches vanilla shape. |
| TLS *crypto cost* (§3.1.4) | **N/A — symmetric** | Both sides do one plaintext→ciphertext pass per record (OpenSSL `SSL_write` vs. rustls record layer); throughput is within a few % for AES-GCM. Not a recoverable gap; was originally listed as one in error. |
| TLS *dependency surface* (§3.1.4) | **No** | Using tokio_rustls instead of OpenSSL is structural to the async/pgwire stack — a different choice would mean a different async runtime. Cost-wise this doesn't matter (previous row); dependency-wise it's locked in. |
| `Vec<FieldInfo>` per `'Q'` (§3.1.5) | **Yes for extended-query**; **partly for simple-query** | Already cached for extended (`schema_and_encoders` is per-Prepared); simple-query needs a per-slot SQL→schema map. |
| Per-FFI `sigsetjmp` (§3.2) | **Partly** | Removable on calls that are statically known not to PG-ERROR (rare; analyze/plan/PortalRun all can). pgrx 0.18 doesn't expose a no-guard variant. |
| Async dispatch overhead (§3.3) | **Partly** | Smaller `Box<dyn Future>` (e.g. by inlining the handler) trims allocation. Cannot remove the runtime entirely without forking pgwire. |
| Unconditional snapshot push (§3.4) | **Yes** | Mirror `analyze_requires_snapshot` gate in `with_xact`. |
| Per-stmt xact bracket (§3.5) | **N/A for single-stmt `'Q'`** | Same cost as vanilla. |

The "Yes" rows together account for an estimated ~70–80% of
the current direct-path overhead vs. vanilla. The "No" / "Partly"
rows (TLS, async dispatch, sigsetjmp) are structural costs of
the extension shape: they go away in
[Option A from `pg_transport_inproc.md` §2](pg_transport_inproc.md#2-option-a--modify-pg-source-a-pool-aware-postmaster)
because the in-tree pool reuses vanilla's straight-line
C-to-C path entirely.

### 3.9 Things vanilla has access to that pg_transport simply cannot use

These are not "compensation costs" — they're structural
inaccessibility of vanilla's internals from outside the
backend binary:

| Vanilla affordance | Why pg_transport can't use it | Workaround pg_transport uses |
| --- | --- | --- |
| `static` functions in `postgres.c` (`exec_simple_query`, `exec_parse_message`, `exec_bind_message`, `exec_execute_message`) | Not linkable — see [`pg_transport_inproc.md §1`](pg_transport_inproc.md#1-what-pg_transport-actually-does-recap) | Re-implements equivalents on top of `pg_analyze_and_rewrite_fixedparams` + `pg_plan_queries` + `Portal*` |
| `printtup` `DR_printtup` private state (per-portal `tmpcontext`, reused `StringInfo`, cached `PrinttupAttrInfo[]`) | Tied to `DestRemote`, which wants `MyProcPort` (§1) | Builds parallel state in `WireDestReceiver` + `ColumnEncoder` |
| `PqSendBuffer` / `PqRecvBuffer` direct access | Statics in `pqcomm.c` keyed on `MyProcPort` | Goes through pgwire's `BytesMut` + tokio writer |
| `secure_write` / `secure_read` on `MyProcPort` (OpenSSL) | Bound to `MyProcPort`, would require swapping the singleton mid-process | Uses rustls via tokio_rustls on its own `OwnedFd` |
| `ClientAuthentication(Port *)` | Bound to `MyProcPort` | Re-implements auth methods in [`crates/core/src/wire/auth/`](../../../pg_transport/crates/core/src/wire/auth/) |
| Postmaster's `BackendKeyData` registry for cancel routing | Internal to postmaster; no exported API | Drops cancels in v0; see [`deferred/cancel-routing.md`](../../../pg_transport/docs/design/deferred/cancel-routing.md) |
| `pg_hba.conf` HBA chain via `ClientAuthentication` | Only exported helper is `hba_getauthmethod` for the lookup | Calls `hba_getauthmethod` for lookup, runs methods itself |

The first four rows are the same singleton-`MyProcPort` problem
from §1: vanilla's per-connection I/O state is process-global,
and any pg_transport slot wanting to serve a fd that *isn't* the
one postmaster gave it has to build a parallel implementation.
The last three are smaller specific exclusions.

The cost of building these parallel implementations is real and
documented; the cost of *running* them per query is what §§3.1–3.7
quantify above.

### 3.10 Verdict (perf)

On a per-query basis pg_transport's `direct` backend is
**slightly slower than vanilla `exec_simple_query`** for the
typical pgbench `-S` workload — by a few hundred nanoseconds,
or ~3–5% at a 20 µs RTT. The wins shown in
[`docs/bench/README.md`](../../../pg_transport/docs/bench/README.md)
come from a **different axis**: connection-establishment cost
(10–15× from skipping fork+CatCache warm-up) and
prepared-statement OLTP past physical-core saturation (~2× from
the warm-pool multiplexing). Per-query work-shape is at parity
or slightly worse; per-connection work-shape is dramatically
better.

The recoverable items in §3.8 would close most of the per-query
gap. The structural items (tokio + rustls + pgwire async
dispatch + per-FFI sigsetjmp) are inherent to the extension
shape and only disappear under Option A in
[`pg_transport_inproc.md`](pg_transport_inproc.md).

---

## 4. Does PG have a wire-protocol layer? Or is it tangled?

**Claim.** PG's FE/BE protocol code is organised as **five concentric
layers**, exactly one of which (`PQcommMethods`) is a clean
swappable abstraction. The other four range from "header-only
constants" through "globally-coupled to `MyProcPort`/`PqSendBuffer`"
to "`static` in one TU and therefore non-linkable".

This explains both *why* pg_transport could re-use some pieces
(the protocol-constant headers, the `DestReceiver` vtable) and
*why* it had to re-implement others wholesale (the FE/BE
dispatcher, the input side, the auth flow).

### 4.1 The five layers

```
┌─────────────────────────────────────────────────────────────────┐
│ L5 — Wire dispatch (the FE/BE message loop)                     │
│   PostgresMain → ReadCommand → SocketBackend → switch(firstchar)│
│     → exec_simple_query / exec_parse_message /                  │
│       exec_bind_message / exec_execute_message / ...            │
│   Files: src/backend/tcop/postgres.c                            │
│   Pluggable? NO — the exec_* functions are `static`.            │
├─────────────────────────────────────────────────────────────────┤
│ L4 — Tuple routing (where do result rows go?)                   │
│   DestReceiver vtable: rStartup / receiveSlot / rShutdown /     │
│     rDestroy  +  CreateDestReceiver(CommandDest)                │
│   Impls: DestRemote (printtup), DestSPI, DestTuplestore,        │
│     DestIntoRel, DestCopyOut, DestSQLFunction, DestNone, ...    │
│   Files: src/backend/tcop/dest.c (registry),                    │
│          src/backend/access/common/printtup.c (DestRemote),     │
│          src/backend/executor/* (other Dest impls)              │
│   Pluggable? YES — CreateDestReceiver() dispatches on enum,     │
│     and extensions can return their own *DestReceiver struct.   │
├─────────────────────────────────────────────────────────────────┤
│ L3 — Output transport (how bytes leave this backend)            │
│   PQcommMethods vtable: comm_reset / flush / flush_if_writable /│
│     is_send_pending / putmessage / putmessage_noblock           │
│   Macros: pq_putmessage(msgtype, s, len) etc. — every caller    │
│     goes through the macro, which dereferences the vtable.      │
│   Files: src/include/libpq/libpq.h (vtable decl),               │
│          src/backend/libpq/pqcomm.c  (PqCommSocketMethods),     │
│          src/backend/libpq/pqmq.c    (PqCommMqMethods)          │
│   Pluggable? YES — one global indirection, two impls in tree.   │
├─────────────────────────────────────────────────────────────────┤
│ L2 — Wire encoding (how a message is laid out as bytes)         │
│   pq_beginmessage / pq_sendint16/32 / pq_sendstring /           │
│     pq_sendcountedtext / pq_endmessage / ...  +  matching       │
│     pq_getmsgint / pq_getmsgstring / pq_getmsgbytes / ...       │
│   Constants: PqMsg_Query='Q' / PqMsg_DataRow='D' / ...          │
│     (src/include/libpq/protocol.h)                              │
│   Wire-format constants: PG_PROTOCOL(3,0) / CANCEL_REQUEST_CODE │
│     / NEGOTIATE_SSL_CODE / NEGOTIATE_GSS_CODE                   │
│     (src/include/libpq/pqcomm.h)                                │
│   Files: src/backend/libpq/pqformat.c                           │
│   Pluggable? N/A — pure helpers operating on `StringInfo`.      │
│     The format itself is fixed (it's the protocol).             │
├─────────────────────────────────────────────────────────────────┤
│ L1 — Kernel I/O (the actual socket, the TLS context)            │
│   PqSendBuffer / PqRecvBuffer statics + MyProcPort →            │
│     secure_read / secure_write → kernel send/recv               │
│   Files: src/backend/libpq/pqcomm.c       (the buffers),        │
│          src/backend/libpq/be-secure.c    (TLS/GSS dispatch),   │
│          src/backend/libpq/be-secure-openssl.c (OpenSSL impl),  │
│          src/backend/libpq/be-secure-gssapi.c  (GSS impl)       │
│   Pluggable? NO — see §1. MyProcPort and the Pq*Buffer statics  │
│     are singletons.                                             │
└─────────────────────────────────────────────────────────────────┘
```

### 4.2 The one clean abstraction: `PQcommMethods` (L3)

The most "wire-layer-shaped" piece of PG is the
[`PQcommMethods`](../../src/include/libpq/libpq.h#L36-L46) vtable:

```c
typedef struct {
    void (*comm_reset)        (void);
    int  (*flush)             (void);
    int  (*flush_if_writable) (void);
    bool (*is_send_pending)   (void);
    int  (*putmessage)        (char msgtype, const char *s, size_t len);
    void (*putmessage_noblock)(char msgtype, const char *s, size_t len);
} PQcommMethods;

extern const PGDLLIMPORT PQcommMethods *PqCommMethods;
```

Every output-side macro in [`libpq.h`](../../src/include/libpq/libpq.h#L48-L55)
dereferences this vtable:

```c
#define pq_flush()                       (PqCommMethods->flush())
#define pq_putmessage(msgtype, s, len)   (PqCommMethods->putmessage(msgtype, s, len))
```

There are **two implementations in the tree**:

1. [`PqCommSocketMethods`](../../src/backend/libpq/pqcomm.c#L156) — writes
   to the kernel socket through `PqSendBuffer` and `secure_write`.
   Installed by default ([`pqcomm.c:165`](../../src/backend/libpq/pqcomm.c#L165)):

   ```c
   const PQcommMethods *PqCommMethods = &PqCommSocketMethods;
   ```

2. [`PqCommMqMethods`](../../src/backend/libpq/pqmq.c#L42) — writes to a
   `shm_mq` queue. Installed by
   [`pq_redirect_to_shm_mq`](../../src/backend/libpq/pqmq.c#L56) when a
   parallel worker, logical-apply parallel worker, or `pg_background`-style
   worker needs to ship its FE/BE-shaped output (`ErrorResponse`,
   `NoticeResponse`, `CommandComplete`, `NotificationResponse`) back
   to the leader process.

Call sites of `pq_redirect_to_shm_mq`:

- [`src/backend/access/transam/parallel.c:1383`](../../src/backend/access/transam/parallel.c#L1383)
  — vanilla parallel-query workers.
- [`src/backend/replication/logical/applyparallelworker.c:954`](../../src/backend/replication/logical/applyparallelworker.c#L954)
  — parallel logical-replication apply workers.
- [`src/backend/commands/repack_worker.c:105`](../../src/backend/commands/repack_worker.c#L105)
  — repack workers.

So the **send-side** transport is genuinely abstracted. PG already
has a precedent for "FE/BE protocol over something that isn't a
socket" — that's exactly what `pqmq.c` is.

**But** `PQcommMethods` is a single process-global pointer
(`PqCommMethods`), not per-fd. Switching it switches *all* output
from the backend. It also has no `init`/`open` hooks: the methods
assume per-impl state that's pre-set up (the socket buffers for
`PqCommSocketMethods`; `pq_mq_handle` for `PqCommMqMethods`). And
the **read side is not in the vtable at all** — `pq_getbyte`,
`pq_getmessage`, `pq_getbytes` are direct symbols in
[`pqcomm.c`](../../src/backend/libpq/pqcomm.c) keyed off
`MyProcPort` and `PqRecvBuffer`. `pqmq.c` doesn't read; it's
output-only.

### 4.3 The clean *receiver* abstraction: `DestReceiver` (L4)

The other proper vtable in the chain is
[`DestReceiver`](../../src/include/tcop/dest.h):

```c
struct DestReceiver {
    bool (*receiveSlot)(TupleTableSlot *slot, DestReceiver *self);
    void (*rStartup)   (DestReceiver *self, int operation, TupleDesc typeinfo);
    void (*rShutdown)  (DestReceiver *self);
    void (*rDestroy)   (DestReceiver *self);
    CommandDest mydest;
};
```

[`CreateDestReceiver(dest)`](../../src/backend/tcop/dest.c#L113) dispatches
on the `CommandDest` enum and returns the matching vtable:

- `DestRemote` → [`printtup_create_DR`](../../src/backend/access/common/printtup.c)
  (→ `pq_*` via L3).
- `DestSPI` → SPI tuptable receiver.
- `DestTuplestore` → tuplestore_receive.
- `DestNone` → [`donothingDR`](../../src/backend/tcop/dest.c#L71).
- `DestIntoRel`, `DestCopyOut`, `DestSQLFunction`, `DestTransientRel`,
  `DestExplainSerialize` — each with its own DestReceiver impl.

This is what pg_transport uses on the
[receiveSlot side](../../../pg_transport/crates/core/src/backend/dest_receiver.rs)
— it builds a `#[repr(C)] WireDestReceiver` matching this exact
vtable layout and hands it to `PortalRun`. **That part is properly
pluggable and works without any framework gymnastics.**

The DestReceiver abstraction is also why an in-tree `DestRemote`
that's routed through `PQcommMethods` is double-pluggable: you can
change L3 (where bytes go) without changing L4 (what tuples
become), or change L4 (capture tuples as something other than wire
bytes) without changing L3.

### 4.4 Wire encoding (L2) is pure helpers on `StringInfo`

[`pqformat.c`](../../src/backend/libpq/pqformat.c) and its header
[`pqformat.h`](../../src/include/libpq/pqformat.h) are 100% pure
byte-layout helpers operating on a `StringInfo`:

```c
extern void pq_beginmessage(StringInfo buf, char msgtype);
extern void pq_sendint16   (StringInfo buf, int16 i);
extern void pq_sendstring  (StringInfo buf, const char *str);
extern void pq_sendcountedtext(StringInfo buf, const char *str, int slen);
extern void pq_endmessage  (StringInfo buf);
/* ... read side ... */
extern unsigned int pq_getmsgint   (StringInfo msg, int b);
extern const char  *pq_getmsgstring(StringInfo msg);
```

These don't touch any socket, don't touch `MyProcPort`, don't touch
`PqSendBuffer`. They just lay out FE/BE v3 bytes into a buffer.
`pq_endmessage` is the one helper that calls `pq_putmessage`
(via the macro → L3 vtable) to actually ship the buffer.

Wire-protocol *constants* live in two headers:

- [`src/include/libpq/protocol.h`](../../src/include/libpq/protocol.h) —
  the per-message-type opcode characters: `PqMsg_Query='Q'`,
  `PqMsg_DataRow='D'`, `PqMsg_ReadyForQuery='Z'`,
  `PqMsg_ParameterStatus='S'`, `PqMsg_BackendKeyData='K'`,
  `PqMsg_AuthenticationRequest='R'`, etc.
- [`src/include/libpq/pqcomm.h`](../../src/include/libpq/pqcomm.h) —
  protocol-version constants (`PG_PROTOCOL_EARLIEST = PG_PROTOCOL(3,0)`,
  `PG_PROTOCOL_LATEST = PG_PROTOCOL(3,2)`) and the magic startup-packet
  codes (`CANCEL_REQUEST_CODE`, `NEGOTIATE_SSL_CODE`, `NEGOTIATE_GSS_CODE`).

These two headers *are* the closest thing PG has to a "wire-protocol
spec in code". They're consumable from any extension or sibling
binary.

### 4.5 What's tangled with the static buffers

The pieces that are *not* abstracted and *are* welded to
`MyProcPort` / `PqSendBuffer` / `PqRecvBuffer`:

1. **The read path.** No `PQcommMethods.getmessage` exists.
   `pq_getbyte`, `pq_getmessage`, `pq_getbytes`, `pq_buffer_remaining_data`,
   `pq_startmsgread`, `pq_endmsgread`, `pq_peekbyte` are all
   direct symbols in [`pqcomm.c`](../../src/backend/libpq/pqcomm.c)
   that read `PqRecvBuffer` and call `secure_read(MyProcPort, ...)`.
   `pqmq.c` ships no read implementation: shm_mq workers are
   write-only on the FE/BE protocol (they read commands via a
   different IPC mechanism: parallel-query DSM, logical-apply
   message queues, repack's own channel).

2. **TLS / GSS termination.** [`be-secure.c`](../../src/backend/libpq/be-secure.c)
   dispatches `secure_read`/`secure_write` to OpenSSL or GSS based
   on per-`Port` state — but always on `MyProcPort`. There's no
   "TLS context not bound to MyProcPort" path.

3. **Startup negotiation.** [`ProcessStartupPacket`](../../src/backend/tcop/backend_startup.c#L486)
   reads the startup packet via L1 (`pq_getbytes`), parses the
   `(major, minor)` version + parameter list, handles
   `NEGOTIATE_SSL_CODE` / `NEGOTIATE_GSS_CODE` / `CANCEL_REQUEST_CODE`
   probes. The function is exported but writes its replies via the
   L3 macros assuming `MyProcPort` is set up.

4. **Authentication.** [`ClientAuthentication(Port *port)`](../../src/backend/libpq/auth.c)
   takes `Port *` but uses it to look up the matching `pg_hba.conf`
   line and then dispatches to method-specific impls
   (`auth-scram.c`, `auth-sasl.c`, `auth-oauth.c`, password,
   trust, peer, ident) that all assume `MyProcPort` for the wire
   exchange (`sendAuthRequest` → `pq_beginmessage` → L3).
   `hba_getauthmethod` is the only piece exposed as a "give me
   the right method for `(role, db, addr)`" without doing the
   exchange — and that's what pg_transport uses.

5. **The FE/BE dispatcher.** `exec_simple_query`,
   `exec_parse_message`, `exec_bind_message`, `exec_execute_message`,
   `exec_describe_*_message`, `exec_close_message`, `SocketBackend`,
   `ReadCommand` are all `static` in
   [`postgres.c`](../../src/backend/tcop/postgres.c). The exported
   entry point is `PostgresMain`, which assumes it owns the
   process. See §1 for why this is the structural blocker.

### 4.6 So is there a "wire-protocol layer"?

**Partially.**

- **For output bytes (L3)**: yes, `PQcommMethods` is a clean
  vtable with two in-tree impls (socket, shm_mq). Any new
  destination — a different IPC mechanism, a different in-memory
  buffer — fits the existing extension point. This is the layer
  that says "I have a FE/BE v3 message; ship it somewhere."

- **For wire encoding/decoding (L2)**: yes, `pqformat.c` plus
  the `protocol.h` / `pqcomm.h` constant headers form a clean
  byte-layout layer with no transport tangles. Any code anywhere
  in the backend can build a FE/BE v3 message into a
  `StringInfo`.

- **For tuple routing (L4)**: yes, `DestReceiver` is a clean
  vtable. pg_transport uses it directly without modification.

- **For input bytes**: **no.** There's no vtable on the read side
  and no shm_mq input reader.

- **For TLS / GSS termination**: **no.** Both are bound to
  `MyProcPort` and the per-`Port` callback state in
  `be-secure-*.c`.

- **For the message loop / dispatcher**: **no.** The
  `exec_simple_query` / `exec_parse_message` / `exec_bind_message`
  / `exec_execute_message` functions are `static` in
  `postgres.c`. There's no exported "given a FE/BE message
  StringInfo, do the right thing" entry point. The only exported
  loop is `PostgresMain`, which owns the process.

- **For authentication**: **no.** `ClientAuthentication` is
  monolithic and bound to `Port *port → MyProcPort` flows; only
  the HBA lookup helper (`hba_getauthmethod`) is exposed as a
  standalone primitive.

### 4.7 How pg_transport's surface maps onto these layers

| Layer | Vanilla artefact | pg_transport's relationship |
| --- | --- | --- |
| L5 dispatch | `static exec_simple_query` etc. | **Re-implemented** in [`crates/core/src/backend/simple_direct.rs`](../../../pg_transport/crates/core/src/backend/simple_direct.rs) + [`extended/direct.rs`](../../../pg_transport/crates/core/src/backend/extended/direct.rs) on top of `pg_analyze_and_rewrite_fixedparams` + `pg_plan_queries` + `Portal*` (§2.1). |
| L4 DestReceiver | `printtup_create_DR` / `DR_printtup` | **Re-uses the vtable** with its own `#[repr(C)] WireDestReceiver` — see [`crates/core/src/backend/dest_receiver.rs`](../../../pg_transport/crates/core/src/backend/dest_receiver.rs). |
| L3 PQcommMethods | `PqCommSocketMethods` / `PqCommMqMethods` | **Bypassed entirely** — pg_transport writes to a `BytesMut` and ships through `pgwire` + `tokio_rustls`, not through `PqCommMethods` at all. (Could in principle install a third `PqCommMethods` impl, but that would still keep the global-singleton constraint, so it doesn't buy multiplexing.) |
| L2 wire format | `pqformat.c` helpers + `protocol.h` constants | **Re-implemented in Rust** via the `pgwire` crate, which has its own opcode constants and `BytesMut`-based encoders. Could in principle FFI to the `pq_send*` helpers, but they want `MyProcPort`-bound state for `pq_endmessage` so the saving would be small. |
| L1 socket + TLS | `pqcomm.c` statics + `be-secure-openssl.c` | **Bypassed** — pg_transport owns its own `OwnedFd` and runs `tokio_rustls` on it. |
| Auth | `auth.c` `ClientAuthentication` | **Re-implemented** in [`crates/core/src/wire/auth/`](../../../pg_transport/crates/core/src/wire/auth/), with `hba_getauthmethod` (the only sufficiently-decoupled helper) called via FFI for the HBA lookup. |
| Startup | `ProcessStartupPacket` | **Re-implemented** in [`crates/core/src/wire/pgwire_v3.rs::on_startup`](../../../pg_transport/crates/core/src/wire/pgwire_v3.rs). |
| Read side | `pq_getbyte` / `pq_getmessage` | **Bypassed** — pg_transport reads via tokio's `AsyncRead` on its own fd. |

### 4.8 Summary

The honest answer is: **PG has a clean *output* abstraction
(`PQcommMethods`), a clean *receiver* abstraction (`DestReceiver`),
and clean *encoding* helpers (`pqformat.c` + `protocol.h`). It
does not have a clean input abstraction, a clean TLS abstraction,
or a clean message-dispatch abstraction — those three are tangled
with `MyProcPort` and the file-scope statics from §1.**

Read another way: PG's existing wire-layer abstractions are
exactly sufficient for the "FE/BE protocol over an alternative
*output* channel" case (parallel-query workers' error-channel,
`pg_background`-style RPC results), because that's the only case
PG itself needed internally. They are *not* sufficient for the
"serve a second client connection from this process" case —
which is the case pg_transport is built around and the case
[`pg_transport_inproc.md` Option A](pg_transport_inproc.md#2-option-a--modify-pg-source-a-pool-aware-postmaster)
addresses by not trying to abstract it at all (one fd at a time
per backend, just like today).

---
