# PostgreSQL AIO — what it covers in v18

> Companion to [`pg_code.md`](pg_code.md) and
> [`pg_transport_inproc.md`](pg_transport_inproc.md). Verified
> observations against `REL_18_STABLE` (`src/backend/storage/aio/`)
> with file:line citations.
>
> TL;DR — AIO in PG 18 is **read‑side data file IO only**. Writes
> still go through synchronous `pwritev`. WAL — neither reads nor
> writes nor `fsync` — touches the AIO subsystem at all. The
> README's pitch about async `fdatasync` for WAL is future work,
> not landed code.

## 1. Subsystem shape

Code lives under [`src/backend/storage/aio/`](../../src/backend/storage/aio)
with public headers [`aio.h`](../../src/include/storage/aio.h),
[`aio_types.h`](../../src/include/storage/aio_types.h),
[`aio_subsys.h`](../../src/include/storage/aio_subsys.h), and the
internal [`aio_internal.h`](../../src/include/storage/aio_internal.h).
Three layers stacked top‑down:

| Layer | Files | Role |
|---|---|---|
| **Helpers** | [`read_stream.c`](../../src/backend/storage/aio/read_stream.c) | High‑level "stream of blocks" abstraction; what callers *should* use. |
| **Core** | [`aio.c`](../../src/backend/storage/aio/aio.c), [`aio_io.c`](../../src/backend/storage/aio/aio_io.c), [`aio_callback.c`](../../src/backend/storage/aio/aio_callback.c), [`aio_target.c`](../../src/backend/storage/aio/aio_target.c), [`aio_init.c`](../../src/backend/storage/aio/aio_init.c), [`aio_funcs.c`](../../src/backend/storage/aio/aio_funcs.c) | `PgAioHandle` lifecycle, callback registry, target dispatch, shmem layout, `pg_aios` SRF. |
| **Methods** | [`method_sync.c`](../../src/backend/storage/aio/method_sync.c), [`method_worker.c`](../../src/backend/storage/aio/method_worker.c), [`method_io_uring.c`](../../src/backend/storage/aio/method_io_uring.c) | Pluggable IO submission/completion backends, selected by the `io_method` GUC. |

The architectural design (deadlock avoidance, critical‑section
safety, shmem placement, ASLR vs function pointers) is documented in
the in‑tree [`README.md`](../../src/backend/storage/aio/README.md).
This doc focuses on **what is actually wired up**.

## 2. The op enum is the ceiling on what AIO can do

[`aio.h` L81‑104](../../src/include/storage/aio.h#L81-L104):

```c
typedef enum PgAioOp
{
    PGAIO_OP_INVALID = 0,

    PGAIO_OP_READV,
    PGAIO_OP_WRITEV,

    /**
     * In the near term we'll need at least:
     * - fsync / fdatasync
     * - flush_range
     *
     * Eventually we'll additionally want at least:
     * - send
     * - recv
     * - accept
     **/
} PgAioOp;
```

Today the only ops the engine can submit are `preadv` and `pwritev`
on file descriptors. No `fsync`, no `fdatasync`, no `sync_file_range`,
no network ops. The comment block is a TODO, not an implementation.

The `io_uring` method confirms this — only two cases in its
submission switch ([`method_io_uring.c` L666, L687](../../src/backend/storage/aio/method_io_uring.c#L666)):

```c
case PGAIO_OP_READV:  ...
case PGAIO_OP_WRITEV: ...
```

## 3. There is exactly one IO target

[`aio.h` L113‑122](../../src/include/storage/aio.h#L113-L122):

```c
typedef enum PgAioTargetID
{
    PGAIO_TID_INVALID = 0,
    PGAIO_TID_SMGR,
} PgAioTargetID;

#define PGAIO_TID_COUNT (PGAIO_TID_SMGR + 1)
```

The target enum models *what kind of file* the IO operates on. The
only registered target is `PGAIO_TID_SMGR` — the storage manager
(heap/index segment files). There is **no** `PGAIO_TID_XLOG`,
`PGAIO_TID_TEMP`, `PGAIO_TID_CTL`, etc. Adding WAL would require a
new target with its own `reopen()` and `describe_identity()`
callbacks (see [`aio_target.c`](../../src/backend/storage/aio/aio_target.c)).

## 4. Real callers in the tree

`pgaio_io_start_readv` / `pgaio_io_start_writev` are both **defined**
in [`aio_io.c` L77‑99](../../src/backend/storage/aio/aio_io.c#L77-L99),
but only the read side has a path from the rest of the backend.

### 4.1 Reads — the only live wiring

`bufmgr.c` → `smgr` → `md.c` → `fd.c` → `pgaio_io_start_readv`:

| Site | File:line | Notes |
|---|---|---|
| Handle acquisition | [`bufmgr.c` L1856‑1861](../../src/backend/storage/buffer/bufmgr.c#L1856-L1861) | `pgaio_io_acquire_nb()` (non‑blocking) then `pgaio_io_acquire()` fallback. |
| Register completion callback | [`bufmgr.c` L1945](../../src/backend/storage/buffer/bufmgr.c#L1945) | `PGAIO_HCB_SHARED_BUFFER_READV` or `LOCAL_BUFFER_READV`. |
| Smgr dispatch | [`bufmgr.c` L1963](../../src/backend/storage/buffer/bufmgr.c#L1963) | `smgrstartreadv(ioh, smgr, forknum, blkno, &page, 1);` |
| Smgr API entry | [`smgr.c` L731‑753](../../src/backend/storage/smgr/smgr.c#L731) | `smgrstartreadv()` — "asynchronous version of smgrreadv()". |
| md callback | [`md.c` L1028](../../src/backend/storage/smgr/md.c#L1028) | `PGAIO_HCB_MD_READV` for partial‑read / segment retry. |
| Kernel submission | [`fd.c` L2241](../../src/backend/storage/file/fd.c#L2241) | `pgaio_io_start_readv(ioh, vfdP->fd, iovcnt, offset);` |

Higher up, [`read_stream.c`](../../src/backend/storage/aio/read_stream.c)
batches block requests into AIO reads. Seq scans, vacuum, bitmap heap
scans, ANALYZE etc. have been migrated onto it.

### 4.2 Writes — defined but no callers

```text
$ grep -rn 'pgaio_io_start_writev\|smgrstartwritev' src/backend
src/backend/storage/aio/aio_io.c:91:pgaio_io_start_writev(...
```

That's the only hit — the **definition itself**. There is no
`smgrstartwritev`, no caller in `bufmgr.c`, `checkpointer.c`,
`bgwriter.c`, or anywhere else. All data file writes still go
through synchronous `smgrwritev` and `smgrwriteback`
([`bufmgr.c` L6532](../../src/backend/storage/buffer/bufmgr.c#L6532)).

### 4.3 WAL — not wired up at all

`grep` over [`src/backend/access/transam/`](../../src/backend/access/transam)
for `pgaio_` / `PgAio` returns only two hits, both in
[`xact.c`](../../src/backend/access/transam/xact.c):

- [`xact.c` L2838](../../src/backend/access/transam/xact.c#L2838) — `pgaio_error_cleanup()` in `AbortTransaction`.
- [`xact.c` L5244](../../src/backend/access/transam/xact.c#L5244) — `pgaio_error_cleanup()` in `AbortSubTransaction`.

Both are abort‑path housekeeping that release any handles still in
flight when a backend errors out. Neither submits an IO.

WAL still calls the synchronous primitives directly:

- **WAL write:** `XLogWrite` in [`xlog.c`](../../src/backend/access/transam/xlog.c) uses `pg_pwrite`, and durability is gated through `issue_xlog_fsync` (`fsync` / `fdatasync` / `open_datasync` / `open_sync` depending on `wal_sync_method`).
- **WAL read (recovery / walsender / logical decoding):** `XLogPageRead` and friends use `pg_pread`, e.g. [`xlogreader.c` L1577](../../src/backend/access/transam/xlogreader.c#L1577): `pg_pread(state->seg.ws_file, p, segbytes, (off_t) startoff);`

## 5. IO methods

Selected by GUC `io_method`. Defined in
[`aio.h` L31‑42](../../src/include/storage/aio.h#L31-L42):

```c
typedef enum IoMethod
{
    IOMETHOD_SYNC = 0,
    IOMETHOD_WORKER,
#ifdef IOMETHOD_IO_URING_ENABLED
    IOMETHOD_IO_URING,
#endif
} IoMethod;

#define DEFAULT_IO_METHOD IOMETHOD_WORKER
```

| Method | When chosen | Mechanism |
|---|---|---|
| `sync` | Debug / fallback. Also re‑used by `worker` for IOs the workers cannot run (e.g. `PGAIO_HF_REFERENCES_LOCAL`). | Just blocks in the calling backend. |
| `worker` (default) | Every platform. | Dispatches via shared queue to `io worker` bgworkers that issue `preadv`/`pwritev` synchronously and post completion. |
| `io_uring` | Linux 5.1+, **not** `EXEC_BACKEND` ([`aio.h` L25‑28](../../src/include/storage/aio.h#L25-L28)). | In‑process submission ring; lower context‑switch / latency than worker mode. |

Worker‑mode submission requires the worker to `reopen()` the target's
file (the issuer's fd is meaningless cross‑process); io_uring submits
from the issuer's own context. Both can complete IOs **on any
backend** — that's the deadlock‑avoidance contract the README spells
out, and it's why callbacks must be re‑entrant.

## 6. Why WAL is hard to bolt on

Three concrete missing pieces, all visible in the source:

1. **No `fsync`/`fdatasync` op.** WAL durability is `pg_fsync()` /
   `pg_fdatasync()` in `issue_xlog_fsync`. The AIO engine cannot
   express that today (see §2). Adding `PGAIO_OP_FSYNC` /
   `PGAIO_OP_FDATASYNC` is the headline TODO in the op enum.
2. **No XLOG target.** Recovery and walsender want to describe IOs
   by `(TimeLineID, XLogRecPtr)`, not `(RelFileLocator, ForkNumber,
   BlockNumber)`. The README's "AIO Targets" section explicitly
   calls this out: *"In contrast, IO for a WAL file would be
   described with TimeLineID and XLogRecPtr and it would not make
   sense to use the same target for smgr and WAL."* No such target
   exists ([`aio.h` L113‑122](../../src/include/storage/aio.h#L113-L122)).
3. **`xlog.c` still owns its own buffer / loop.** `XLogWrite` keeps a
   private write pointer (`LogwrtResult`), splits writes across
   segment boundaries, and synchronously updates shared state after
   each `pg_pwrite`. Making it async requires teaching that loop to
   submit multiple in‑flight IOs and reconcile completions out of
   order — none of which is in v18.

The README does call out the *motivation* — async `fdatasync` + AIO
unlocks `O_DIRECT | O_DSYNC` single‑roundtrip writes via FUA — but
this is **roadmap**, not v18 behaviour.

## 7. Coverage matrix

| IO path | AIO‑capable in v18? | Code evidence |
|---|---|---|
| Heap / index page reads through shared buffers | **Yes** (worker / io_uring / sync) | [`bufmgr.c` L1856‑1963](../../src/backend/storage/buffer/bufmgr.c#L1856-L1963) |
| Local buffer reads (temp tables) | **Yes** | `PGAIO_HCB_LOCAL_BUFFER_READV` callback ([`aio.h` L185](../../src/include/storage/aio.h#L185)) |
| Seq scan / vacuum / bitmap heap scan / ANALYZE prefetch | **Yes** (via `read_stream`) | [`read_stream.h`](../../src/include/storage/read_stream.h) |
| Heap / index page writes, checkpointer, bgwriter | **No** — sync `smgrwritev` | [`bufmgr.c` L6532](../../src/backend/storage/buffer/bufmgr.c#L6532) |
| `smgrwriteback` (writeback hints) | **No** — sync `sync_file_range`/`posix_fadvise` | [`smgr.c` L801‑805](../../src/backend/storage/smgr/smgr.c#L801) |
| WAL writes (`XLogWrite`) | **No** — sync `pg_pwrite` | [`xlog.c`](../../src/backend/access/transam/xlog.c) |
| WAL `fsync` / `fdatasync` (`issue_xlog_fsync`) | **No** — sync, and op not implemented | [`xlog.c`](../../src/backend/access/transam/xlog.c), [`aio.h` L91‑99](../../src/include/storage/aio.h#L91-L99) |
| WAL reads (recovery, walsender, logical decoding) | **No** — sync `pg_pread` | [`xlogreader.c` L1577](../../src/backend/access/transam/xlogreader.c#L1577) |
| Network IO (libpq send/recv/accept) | **No** — op listed as "eventually" | [`aio.h` L100‑103](../../src/include/storage/aio.h#L100-L103) |
| Temp file IO (sorts, hashagg spills) | **No** | no `pgaio_*` in `src/backend/utils/sort/` or `logtape.c` |

## 8. Practical takeaway for the pg_transport / in‑proc work

- AIO is **not** a path to async network IO in v18 — the README's
  `send`/`recv`/`accept` ops do not exist. Any in‑proc transport
  work has to assume the wire side is still synchronous from PG's
  point of view (see [`pg_code.md` §1](pg_code.md), the singleton
  socket triangle).
- AIO is also **not** a free WAL latency win in v18. If a design
  depends on async WAL flush (e.g. group‑commit‑style batching from
  a sidecar pool), it has to either wait for upstream
  `PGAIO_OP_FSYNC` to land or implement its own.
- Where AIO **does** help — page reads — it does so transparently
  through `read_stream` and `bufmgr`. Anything routed through
  shared buffers picks up the benefit without extra work.
