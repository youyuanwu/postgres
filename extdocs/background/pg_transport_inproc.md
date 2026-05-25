# Bringing `pg_transport` inside PostgreSQL: in-tree vs. sidecar

> Status: design note. Companion analysis for the
> [`pg_transport`](../../pg_transport) research framework. Written
> against `REL_18_STABLE` (the same target `pg_transport` builds for).
>
> Source-tree findings cited from this doc are tracked in
> [`pg_code.md`](pg_code.md).

## 1. What `pg_transport` actually does (recap)

The companion repository at `../../pg_transport` is a `pgrx 0.18`
extension that runs as a single `shared_preload_libraries` cdylib
and adds two process classes alongside an otherwise-unmodified
PostgreSQL 18:

1. **Frontend bgworker** (1 process, static registration in
   [`_PG_init`](../../../pg_transport/crates/core/src/lib.rs)) —
   owns a tokio current-thread runtime + `LocalSet`, binds a TCP
   listener (`tcp_handoff`, port 5454 in v0), and binds a UDS
   listener at `paths::frontend_socket_path()` for slot
   bookkeeping.
2. **Slot bgworkers** (dynamic, up to `max_backend_pool_size`) —
   each one a normal PG backend with an SPI connection
   (`connect_worker_to_spi("postgres", None)`) plus a per-bgworker
   tokio runtime that drives a Rust-native FE/BE v3 implementation
   (the [`pgwire`](https://crates.io/crates/pgwire) crate +
   in-repo TLS, auth, and SPI/Portal bridges).

On each accept, the frontend ships the raw client fd to a ready
slot over the UDS with `sendmsg(SCM_RIGHTS)`. The slot's
`pg_transport_slot_main` loop receives the fd via `recvmsg`,
upgrades it to a TLS stream if requested, runs FE/BE v3 startup
and authentication itself (it does **not** call
[`PostgresMain`](../../src/backend/tcop/postgres.c#L4226) or
[`BackendInitialize`](../../src/backend/tcop/backend_startup.c#L141)),
then routes every `'Q'` / `'P'+'B'+'E'+'S'` exchange through
either the SPI bridge or a custom `DestReceiver` over
`Portal*`.

Two structural wins from this shape, both measured (see
[bench numbers](../../../pg_transport/docs/bench/README.md)):

- **Connection-churn** (`pgbench -S -C`): vanilla pays fork +
  CatCache/RelCache warm-up per connection (~1–10 ms);
  `pg_transport` hands the fd to an already-warm slot in
  microseconds. Measured **10.9× / 14.4× / 14.7×** at 4 / 16 / 32
  clients.
- **Prepared-statement OLTP past physical-core saturation**:
  measured **1.5× – 2.18×** on sysbench `oltp_read_only` at
  high thread counts.

The thing the extension cannot avoid as an extension is
**rewriting the wire layer in Rust**: the FE/BE v3 dispatch
(`exec_simple_query`, `exec_parse_message`, `exec_bind_message`,
`exec_execute_message`) is `static` in
[`src/backend/tcop/postgres.c`](../../src/backend/tcop/postgres.c#L1188),
and the only exported per-connection entry point
([`PostgresMain`](../../src/backend/tcop/postgres.c#L4226)) assumes
it owns the process — it reads `MyProcPort`, `MyProcPid`, and
`whereToSendOutput` as singletons throughout. That assumption is
correctness-load-bearing across hundreds of call sites in
[`src/backend/libpq/pqcomm.c`](../../src/backend/libpq/pqcomm.c)
and the `DestRemote` `printtup` path. See
[architecture.md §2](../../../pg_transport/docs/design/architecture.md#2-why-pg_transport-owns-the-wire-layer).

This document asks the inverse question: **what would change if we
moved this functionality into PG itself, instead of bolting it on
as an extension?**

There are two natural shapes:

- **Option A — In-tree:** modify PG source so the postmaster's
  own listener path supports a pre-spawned, fd-handoff backend
  pool. No second process class; no `pgwire` crate; no SPI
  detour.
- **Option B — Sidecar executable:** ship a second binary that
  links against the PG source tree (libcommon, libpq, the
  backend object archive) and runs the pool + listener out of
  process, while the standard `postmaster` continues to serve
  port 5432 for connections that opt out.

The two options are not mutually exclusive — Option B is a
realistic stepping stone toward Option A, and is also useful on
its own merits when an upstream patch is not in scope.

---

## 2. Option A — Modify PG source: a pool-aware postmaster

### 2.1 Where the changes land

```
src/backend/postmaster/postmaster.c
    ServerLoop()                   -- listener event loop (postmaster.c:1678)
    BackendStartup(ClientSocket *) -- fork-per-connection path (postmaster.c:3576)
    canAcceptConnections()         -- gating
    LaunchMissingBackgroundProcesses()

src/backend/postmaster/launch_backend.c
    postmaster_child_launch()      -- the actual fork()/exec() seam

src/backend/tcop/backend_startup.c
    BackendMain()                  -- post-fork entry (backend_startup.c:84)
    BackendInitialize()            -- pq_init + ProcessStartupPacket
    ProcessStartupPacket()

src/backend/tcop/postgres.c
    PostgresMain(dbname, username) -- per-connection main loop
    ReadCommand / pq_getbyte / pq_putmessage / ReadyForQuery

src/backend/libpq/pqcomm.c
    MyProcPort, pq_init, secure_open_server
src/backend/libpq/be-secure*.c
    secure_open_server, secure_read/write
src/backend/libpq/auth.c
    ClientAuthentication(Port *port)
```

### 2.2 The minimal in-tree shape

Map each `pg_transport` component to its PG-source equivalent:

| `pg_transport` (extension) | In-tree replacement |
| --- | --- |
| Frontend bgworker + tokio accept loop | New code path in `ServerLoop()` that, instead of calling `BackendStartup(&s)` for every accepted socket, picks a ready pre-spawned backend from a postmaster-owned pool and `sendmsg(SCM_RIGHTS)`s the fd to it. |
| Slot bgworker + `pg_transport_slot_main` | New `BackendType` (e.g. `B_POOL_BACKEND`) launched via `postmaster_child_launch()` at boot, sized by a new GUC (`pool_backends_min` / `pool_backends_max`). Each child runs a modified `BackendMain` that loops on `recvmsg(SCM_RIGHTS)` instead of returning after one `PostgresMain` call. |
| Rust pgwire + Portal/DestReceiver bridge | **Nothing.** This is the big win of going in-tree: once the fd lives in a real PG backend before `BackendInitialize()` runs, the existing `ProcessStartupPacket()` → `ClientAuthentication()` → `PostgresMain()` chain works as-is. |
| `fd_pass.rs` SCM_RIGHTS plumbing | A small new TU (e.g. `src/backend/postmaster/fd_handoff.c`) wrapping `sendmsg`/`recvmsg(SCM_RIGHTS)`. Roughly 150 LOC of straight `<sys/socket.h>` — see [`crates/core/src/backend/fd_pass.rs`](../../../pg_transport/crates/core/src/backend/fd_pass.rs) for a working reference. |
| Frontend's `b'R'` / `b'A'` / `b'X'` / `b'\0'` ctl bytes | Same four-opcode UDS protocol, in C. Or just reuse the postmaster's existing latch + pmsignal channel for readiness, and a dedicated control fd for fd handoffs. |

The **per-child main loop** is the structural change. Today
[`BackendMain`](../../src/backend/tcop/backend_startup.c#L84)
is straight-line:

```c
BackendMain(...)
{
    BackendInitialize(MyClientSocket, bsdata->canAcceptConnections);
    /* InitPostgres, etc. */
    PostgresMain(MyProcPort->database_name, MyProcPort->user_name);
    /* never returns */
}
```

For a pooled backend, this becomes a loop:

```c
PooledBackendMain(...)
{
    InitializeForPooledBackend();    /* shmem attach, signals, etc. */

    for (;;)
    {
        ClientSocket cs;

        /* Block on the postmaster's handoff socket. */
        if (RecvFdFromPostmaster(&cs) < 0)
            proc_exit(0);            /* postmaster gone */

        /* Per-connection init: build MyProcPort, run startup/auth. */
        BackendInitialize(&cs, CAC_OK);

        /* Run the FE/BE v3 loop until disconnect. */
        PostgresMainOneSession(MyProcPort->database_name,
                               MyProcPort->user_name);

        /* Per-handoff reset: drop prepared statements, portals,
         * transaction state, role, GUC stack, search_path, temp
         * namespace, plan caches, snapshot, etc. */
        ResetSessionState();

        /* Tell the postmaster we're free again. */
        SendReadyToPostmaster();
    }
}
```

`PostgresMainOneSession` is a refactor of today's `PostgresMain`
that returns on FE/BE disconnect (`'X'` or socket EOF) instead of
calling `proc_exit(0)`. That returnability is the single biggest
edit in `postgres.c`.

### 2.3 Surgical edit list

In rough effort order:

1. **`PostgresMain` returnability.**
   [`src/backend/tcop/postgres.c`](../../src/backend/tcop/postgres.c)
   currently calls `proc_exit(0)` or longjmps out on every exit
   path. Split the body into a one-shot `PostgresMainOneSession`
   that returns to its caller; keep `PostgresMain` as a thin
   wrapper that calls it once and then `proc_exit(0)` for source
   compatibility. The `sigsetjmp` recovery scope inside
   `PostgresMain` either stays inside `PostgresMainOneSession`
   (one savepoint per session) or moves into a per-handoff outer
   frame (one savepoint per fd).

2. **Per-handoff session reset.** `ResetSessionState()` has to
   restore an idle backend to the same observable state as a
   freshly-forked one. The pieces, in roughly the order they sit
   in PG today:

   - `AbortOutOfAnyTransaction()` (already called on FATAL).
   - Drop all named portals and prepared statements
     (`DropAllPreparedStatements`, `PortalHashTableDeleteAll`).
   - Reset plan caches (`ResetPlanCache`).
   - Reset role / `SET LOCAL` state via the GUC stack
     (`AtEOXact_GUC(false, 1)` plus a top-level `RESET ALL`-ish
     pass).
   - Drop the temp namespace (`RemoveTempRelations`) or rotate
     the temp namespace key so the next session sees a fresh one.
   - Release advisory locks (`LockReleaseAll(USER_LOCKMETHOD,
     true)`).
   - `pgstat` flush + reset of per-session counters.
   - Tear down `MyProcPort` (drop the fd, free the buffers in
     `PqRecvBuffer`/`PqSendBuffer`, reset `whereToSendOutput`).
   - Reset `MyDatabaseId` / `MyDatabaseTableSpace` if the next
     session targets a different DB.

   The biggest open question is **cross-database handoff.** PG's
   `InitPostgres` binds `MyDatabaseId` once and never re-binds —
   relcaches, syscaches, and the per-database lock tag space are
   all keyed off it. A pool of generic backends serving any
   `dbname` would need either:

   - Per-database sub-pools (simplest; matches pgbouncer's
     `pool_mode = session` per-(user,db) pool key); or
   - A new `SwitchDatabase()` primitive (much harder; involves
     a full cache flush and a re-attach to the new database's
     pg_class).

   v0 of an in-tree pool should ship with per-(user, db) sub-pools
   and defer cross-database hot-swap; the slot still serves any
   number of *sequential* connections to the same `(user, db)`.

3. **Postmaster pool management.** Add a state machine in
   `ServerLoop` (or split into a helper) that tracks: which child
   slots are ready, which are in-flight, queue of pending fds,
   demand-driven grow / idle reap. The
   [`crates/core/src/backend/pool.rs`](../../../pg_transport/crates/core/src/backend/pool.rs)
   dispatcher in the extension is the working blueprint —
   notably the `ready` / `in_flight` / `draining` three-bucket
   model and the four-opcode UDS protocol with single-byte
   atomic writes.

4. **Fd-handoff IPC.** Add `src/backend/postmaster/fd_handoff.c`
   (and an `fd_handoff.h`). Postmaster opens an `AF_UNIX`
   `SOCK_STREAM` socket pair per pool slot at child launch and
   passes one end to the child via the existing
   `postmaster_child_launch` plumbing (it already passes a
   socket pair for `EXEC_BACKEND` startup data, see
   [`launch_backend.c`](../../src/backend/postmaster/launch_backend.c)).

5. **`ClientSocket` reconstruction.** On the slot side,
   `RecvFdFromPostmaster` returns a kernel fd; we need to wrap
   it into the
   [`ClientSocket`](../../src/include/libpq/libpq-be.h) shape that
   `BackendInitialize` expects so that `pq_init` and
   `ProcessStartupPacket` work unmodified. This means
   reconstructing `peer_addr` / `peer_port` (call
   `getpeername` after `recvmsg`) and `laddr` (call
   `getsockname`).

6. **GUCs / catalog plumbing.** New GUCs:
   `pool_listener_addresses`, `pool_backends_per_dbuser_min`,
   `pool_backends_per_dbuser_max`, `pool_idle_reap_seconds`.
   No new catalog rows are strictly required for v0; the
   listener picks up `unix_socket_directories` and `port` as
   today.

7. **EXEC_BACKEND parity.** Pool backends must work under
   `EXEC_BACKEND` (Windows; some Linux dev builds). Today
   `postmaster_child_launch` already covers this; the fd-handoff
   UDS socket has to be re-passed across `exec()` via the same
   `EXEC_BACKEND` handover path as `MyClientSocket`.

8. **Cancel routing.** The vanilla path stamps
   `BackendKeyData(pid, key)` on connection startup and the
   postmaster's cancel handler looks up `(pid, key)` against its
   live-backends array. With a pool, `pid` is no longer
   one-per-connection — the same backend pid serves many
   sequential sessions. Two workable answers:

   - **Synthesize a virtual pid per session** and route cancels
     via a postmaster-side `(virtual_pid, key) -> (real_pid,
     session_seq)` registry. Cancels become a postmaster
     pmsignal to the real pid carrying the session seq; the
     slot drops the cancel on the floor if the seq has rolled
     over. This is the in-tree equivalent of
     [`deferred/cancel-routing.md`](../../../pg_transport/docs/design/deferred/cancel-routing.md)
     in the extension.
   - **Refuse cancels on pooled connections.** Simple, but
     breaks libpq's `PQcancel()` and `psql` `^C`. Not
     acceptable for upstream.

### 2.4 What stays unchanged

- `InitPostgres`, `StartTransactionCommand` /
  `CommitTransactionCommand`, the parser, the analyzer, the
  planner, the executor.
- `pg_hba.conf` semantics — `ClientAuthentication` runs as today;
  no parallel Rust HBA dispatcher exists.
- TLS — `secure_open_server` runs as today inside the pooled
  backend; no third-party TLS library is added.
- SCRAM, MD5, password, cert, gss, peer, ident auth methods —
  all work unmodified, no method-coverage gap.
- All the GUCs, all the `pg_stat_*` views.
- Cancel protocol on the wire (`CancelRequest`), assuming we ship
  the virtual-pid registry.
- Replication mode (`replication=true|database`) — works as
  today, since `ProcessStartupPacket` already routes it.

### 2.5 Honest cost picture

| Concern | Estimate |
| --- | --- |
| New code in `src/backend/postmaster/` | ~600–1000 LOC (pool state machine + fd_handoff + GUCs). |
| Edits to `postgres.c` for `PostgresMainOneSession` | ~150 LOC of refactor; touches the per-query sigsetjmp scope, which is sensitive. |
| `ResetSessionState()` and its correctness suite | The hard part. Every subsystem with per-session state (GUC, plan cache, namespace, advisory locks, pgstat, prepared xacts, listen/notify, temp tables, role, search_path, sec context) needs an explicit reset. Probably ~400 LOC plus a per-subsystem test matrix. |
| Cancel routing | ~200 LOC across postmaster + tcop + libpq. |
| EXEC_BACKEND parity | Modest if `postmaster_child_launch` is used unchanged; non-trivial if the UDS socket has to round-trip through `read_backend_variables`. |
| Test surface | Existing `pg_regress` + TAP + isolation should mostly pass against a pooled backend; new TAP suite needed for per-handoff reset correctness (the equivalent of `pg_transport`'s e2e crate at [`crates/e2e/`](../../../pg_transport/crates/e2e)). |
| Upstreamability | This is the right shape for upstream — it's strictly additive on the postmaster side and removes a duplicate wire-protocol implementation entirely. The blocker historically has been `ResetSessionState` correctness, which is also why pgbouncer never made `session_pooling = false` work cleanly. |

### 2.6 Sequencing

A reasonable implementation order, each step shippable as its
own commit/patchset:

1. Refactor `PostgresMain` → `PostgresMainOneSession` + thin
   wrapper. No behaviour change; just makes the per-session loop
   returnable. CI-clean and reviewable on its own.
2. Add `src/backend/postmaster/fd_handoff.c` with unit tests in
   `src/test/modules/`.
3. Add a single hard-coded pool of N pre-spawned backends for
   one `(user, db)` pair, no autoscaling, no cancel routing.
   New `B_POOL_BACKEND` enum value, new `PooledBackendMain`.
4. Add `ResetSessionState()` and the per-subsystem unit tests.
5. Add demand-driven grow / idle reap.
6. Add cancel routing via the virtual-pid registry.
7. Add per-(user, db) sub-pooling.
8. Documentation + GUC reference entries.

---

## 3. Option B — Sidecar executable linked against PG source

The other shape is to keep PostgreSQL untouched and ship a
**second binary** that links against PG's source tree, hosts the
listener and the pool, and runs alongside the standard
`postmaster`. The extension does this today inside the postmaster
via bgworkers; doing it as a sidecar trades the "single process
tree" property for the ability to ship the binary independently
of PG releases.

### 3.1 What the sidecar links against

PG already builds (or can build) most of the backend as a
relocatable archive. The pieces needed:

- `libpgcommon` and `libpgport` — already shipped as static
  libs (`src/common`, `src/port`).
- `libpq` (frontend) — for the client-side protocol library if
  the sidecar speaks back to the real postmaster on behalf of
  client connections.
- The **backend** code — this is where it gets interesting.
  There's no `libpgbackend.so` today: backend objects link
  directly into the `postgres` binary. To build a sidecar that
  runs backend code in-process (the way `pg_transport`'s slot
  bgworkers do), the sidecar must either:

  - Link the whole backend archive into a separate `postgres`-
    compatible binary (effectively a second `postgres` with a
    different `main`); or
  - Run as a non-backend process and use libpq to talk to the
    real `postmaster`, in which case it degrades to a
    `pgbouncer`-class proxy and loses the in-process SPI win.

The first variant is the interesting one. The build system
already produces a relocatable `postgres` binary; a sidecar is
that binary with a different `main()`.

### 3.2 Two sub-shapes

#### 3.2.a "Listener-only" sidecar (proxy)

Plain proxy:

```
client ── TCP ──→ sidecar (in front)
                     │
                     ▼ libpq
                  postmaster (port 5432, unmodified)
                     │
                     ▼ fork()
                  backend
```

This is pgbouncer rewritten in C with libpq linkage and PG's
HBA/SCRAM helpers. **It does not give the connection-churn win
because the real backend is still forked per `pgbouncer`-style
session.** No reason to build this when pgbouncer exists.
Listed only for completeness.

#### 3.2.b "Co-postmaster" sidecar (peer)

This is the interesting variant. Two cooperating postmaster-class
processes share one cluster:

```
                         ┌────────────────────┐
                         │  Shared PGDATA     │
                         │  Shared shmem      │
                         └─────────┬──────────┘
                                   │
            ┌──────────────────────┴──────────────────────┐
            │                                             │
   ┌────────▼──────────┐                       ┌──────────▼─────────┐
   │ postmaster        │                       │ pool_postmaster    │
   │ port 5432         │                       │ port 5454          │
   │ fork-per-conn     │                       │ pre-spawned pool   │
   │ (unmodified)      │                       │ + fd-handoff       │
   └───────────────────┘                       └────────────────────┘
```

`pool_postmaster` is a new binary built from the PG source tree.
It links the backend archive, attaches to the same shared memory
segment, takes the same `PGDATA`-level locks, and spawns its
own pool of backend processes that behave exactly like postmaster
children (same shmem, same WAL, same locks, same catalogs). The
new program runs a `ServerLoop`-class loop tuned for the pool
model.

This is **architecturally equivalent to Option A**, just packaged
as a separate executable instead of an `if (pooled)` branch in
the existing `ServerLoop`. The work items are the same:

- `PostgresMainOneSession` refactor.
- `ResetSessionState()`.
- Fd-handoff IPC.
- Cancel routing.
- EXEC_BACKEND parity.

Plus the sidecar-specific concerns:

- **Shmem coordination.** PG's shmem segment is created by the
  postmaster at boot via
  [`CreateSharedMemoryAndSemaphores`](../../src/backend/storage/ipc/ipci.c).
  The pool_postmaster must *attach* to an existing segment, not
  create one. Easiest path: the pool binary is launched as a
  child of the real postmaster (via a new entry in
  `BackendType` and `LaunchMissingBackgroundProcesses`), so it
  inherits the attach by virtue of being forked. That makes it
  not really a sidecar — more like a privileged bgworker that
  happens to be its own binary.

- **PGDATA locks.** `postmaster.pid` is the only file the
  postmaster takes an exclusive lock on; the pool process
  doesn't try to claim it. Each pool backend writes its own pid
  to `PMChildSlot` like any other backend.

- **`max_connections` accounting.** PG's
  `MaxConnections` GUC + `ProcGlobal->allProcs` array bounds
  total backend count cluster-wide. The pool's slots count
  against the same array. The sidecar must use the standard
  `PMChildSlot` registration so PG's accounting stays honest.

- **Crash containment.** If a pool backend SIGSEGVs, PG's
  policy is "restart the cluster" (because shmem might be
  corrupt). The pool postmaster has to participate in that
  story — i.e. when the real postmaster's crash handler runs,
  the pool postmaster has to be the first thing it kills.
  Implementable, but adds an IPC channel between the two.

### 3.3 The build-system work

PG's autoconf + meson builds don't currently produce a
`libpgbackend` target. To link a second binary:

- **Meson:** declare a new `executable('pool_postmaster', ...)`
  in `src/backend/meson.build` (or a sibling dir under
  `src/`) and reuse the same source list `postgres` uses, with
  a different `main` TU. Roughly mirrors how the `postgres`
  binary itself is defined today.
- **Autoconf:** add a `pool_postmaster` rule in the equivalent
  `Makefile` under `src/backend/` (or a sibling). Same source
  list, different `main.o`. The `Makefile.global` machinery
  already handles per-target object dirs.

Neither is structurally hard, but the `main.o` shuffle is
fiddly: today
[`src/backend/main/main.c`](../../src/backend/main/main.c) is the
process entry point and dispatches into either `PostgresMain` or
`PostmasterMain` based on argv. The cleanest move is to add a
third `PoolPostmasterMain` and have either binary's `main()`
dispatch into it via argv, sharing the actual executable —
i.e. **one binary, two argv personalities**, which is what PG
already does for `--single` (standalone backend) vs. normal
postmaster. That avoids a second target entirely and makes the
sidecar variant a much smaller patch than it first appears.

### 3.4 When the sidecar shape pays off

Compared to in-tree (Option A), the sidecar wins exactly when:

- The pool feature can't go through upstream review on the
  desired timeline. Shipping it as a separately-versioned
  binary keeps the `postmaster` path bit-identical to upstream
  and reduces review surface to "we added a sibling binary".
- The pool feature has its own release cadence (e.g. ship pool
  fixes without bumping the PG minor version).
- Operators want to deploy the pool on some clusters and not
  others, without an `if (GetConfigOption("enable_pool"))`
  branch in `ServerLoop`. Just don't start the sidecar.

The sidecar loses (vs in-tree) on:

- Code duplication of `ServerLoop` and the pool state machine
  — they're essentially the same code in both shapes, and
  carrying two copies in-tree is worse than carrying one
  branch inside `ServerLoop`.
- Operational surface area: two `pg_ctl`-style lifecycle
  surfaces, two log files, two crash policies to align.
- Upstreamability: the sidecar is unlikely to be accepted into
  the canonical PG distribution; it would live as an
  out-of-tree patchset on top of the PG source tarball.

---

## 4. Side-by-side summary

| Axis | Extension (`pg_transport` today) | In-tree (Option A) | Sidecar (Option B, co-postmaster) |
| --- | --- | --- | --- |
| Wire layer | Rust pgwire reimplementation | PG's own `PostgresMain`, unchanged | PG's own `PostgresMain`, unchanged |
| Auth coverage | Subset of HBA methods (trust/reject/password/md5/scram); cert/gss/peer/ident TBD | All of `pg_hba.conf` | All of `pg_hba.conf` |
| TLS | rustls (own implementation) | PG's `secure_open_server` | PG's `secure_open_server` |
| Connection-churn win | Yes (10–15× measured) | Yes (same mechanism) | Yes (same mechanism) |
| Cross-DB pooling | Per-handoff DB selection deferred | Per-(user,db) sub-pools | Per-(user,db) sub-pools |
| Cancel routing | Deferred (drops cancels in v0) | Virtual-pid registry needed | Virtual-pid registry needed |
| Process count | postmaster + 1 FE + N slots | postmaster + N slots | postmaster + pool_postmaster + N slots |
| Per-session reset | `pgwire` `MemPortalStore` drop + GUC drop | New `ResetSessionState()` | New `ResetSessionState()` |
| Cancel-protocol parity | No (v0) | Yes (virtual-pid registry) | Yes (virtual-pid registry) |
| Replication clients | Rejected at startup | Routed unchanged | Routed unchanged |
| Code volume (rough) | ~5 kLOC Rust (today) | ~1.5–2 kLOC C in PG | ~1.5–2 kLOC C in PG + ~500 LOC build/argv glue |
| Build dependency surface | tokio + rustls + pgwire crate + ring | None new | None new |
| Upstreamability | N/A (extension lives outside the tree) | Plausible if `ResetSessionState` is rigorous | Unlikely as-is; useful as a downstream patchset |
| Time-to-first-prototype | Already done | Refactor PostgresMain → returnable, fork-handoff, hard-coded N slots: a focused project | Same as in-tree + build wiring |

---

## 5. Recommendation

If the goal is to **upstream the connection-churn and warm-pool
wins** that `pg_transport` demonstrates, **Option A is the right
shape**. The extension exists to prove the design is sound at the
process-architecture layer; the engineering work that remains is
almost entirely on the per-handoff reset and cancel-routing
edges, which are the same in either shape. Doing it in-tree
deletes the entire Rust wire layer (which exists only to work
around `PostgresMain`'s singleton-`MyProcPort` assumption) and
brings full auth and TLS parity for free.

If the goal is to **ship the feature on a faster cadence than
upstream review allows**, **Option B (co-postmaster sidecar)** is
viable, packaged as a `--pool` argv personality on the existing
`postgres` binary so the build-system work stays small. The
internal mechanics are identical to Option A; the difference is
purely in deployment surface and release management.

If neither of those is the goal — i.e. the goal is to keep
experimenting with **alternative wire protocols** (HTTP/2, QUIC,
custom binary RPC) on top of PG — **the extension shape is
correct** and neither Option A nor B helps. Custom wire protocols
need a Rust-or-equivalent wire reimplementation regardless of
where the listener lives; that's the entire reason
`pg_transport`'s wire layer exists.

---

## 6. Cross-references

- `pg_transport` design doc index:
  [`docs/design/README.md`](../../../pg_transport/docs/design/README.md)
- Why the extension owns the wire layer:
  [`architecture.md §2`](../../../pg_transport/docs/design/architecture.md#2-why-pg_transport-owns-the-wire-layer)
- Backend slot lifecycle (the in-tree pool's `PooledBackendMain`
  is its analog):
  [`backend-handoff.md`](../../../pg_transport/docs/design/backend-handoff.md)
- Pool state machine (autoscaling, single UDS listener, drain
  protocol) — the in-tree `ServerLoop` extension would lift
  this design wholesale:
  [`pool.md`](../../../pg_transport/docs/design/pool.md)
- Fd-passing helpers (reference for the C port):
  [`crates/core/src/backend/fd_pass.rs`](../../../pg_transport/crates/core/src/backend/fd_pass.rs)
- Cancel-routing design that an in-tree pool would also need:
  [`deferred/cancel-routing.md`](../../../pg_transport/docs/design/deferred/cancel-routing.md)
- Comparison with `pgbouncer`, Odyssey, `pg_background`,
  Omnigres — frames where the in-tree shape would sit in the
  ecosystem: [`comparison.md`](../../../pg_transport/docs/design/comparison.md)
- PG source touchpoints called out above:
  - [`src/backend/postmaster/postmaster.c`](../../src/backend/postmaster/postmaster.c) — `ServerLoop`, `BackendStartup`
  - [`src/backend/postmaster/launch_backend.c`](../../src/backend/postmaster/launch_backend.c) — `postmaster_child_launch`
  - [`src/backend/tcop/backend_startup.c`](../../src/backend/tcop/backend_startup.c) — `BackendMain`, `BackendInitialize`, `ProcessStartupPacket`
  - [`src/backend/tcop/postgres.c`](../../src/backend/tcop/postgres.c) — `PostgresMain`, `whereToSendOutput`, `MyProcPort` references
  - [`src/backend/libpq/auth.c`](../../src/backend/libpq/auth.c) — `ClientAuthentication`
  - [`src/backend/libpq/pqcomm.c`](../../src/backend/libpq/pqcomm.c) — `pq_init`, `MyProcPort` plumbing
