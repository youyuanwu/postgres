/*-------------------------------------------------------------------------
 *
 * test_wal_storage.c
 *	  Pass-through primary WAL provider with backend-local counters.
 *
 * src/test/modules/test_wal_storage/test_wal_storage.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/walstorage.h"
#include "access/xlog.h"
#include "access/xlog_internal.h"
#include "fmgr.h"
#include "postmaster/walwriter.h"
#include "replication/message.h"

PG_MODULE_MAGIC;

static uint64 writes;
static uint64 flushes;
static uint64 segment_flushes;
static XLogRecPtr last_write;
static XLogRecPtr last_flush;
static bool skip_write;
static bool skip_flush;

static void
test_write(const WalStorageWrite *request)
{
	XLogRecPtr	page_start;

	if (skip_write)
		return;

	XLogSegNoOffsetToRecPtr(request->segno, request->offset,
							wal_segment_size, page_start);
	if (request->start_lsn < page_start ||
		request->start_lsn >= page_start + XLOG_BLCKSZ ||
		request->end_lsn <= request->start_lsn ||
		request->end_lsn > page_start + request->nbytes ||
		request->offset + request->nbytes > wal_segment_size)
		elog(PANIC, "invalid WAL storage write range");

	WalStorageNativeWrite(request);
	last_write = request->end_lsn;
	writes++;
}

static void
test_flush(TimeLineID tli, XLogRecPtr end_lsn)
{
	if (skip_flush)
		return;

	WalStorageNativeFlush(tli, end_lsn);
	last_flush = end_lsn;
	flushes++;
	if (XLogSegmentOffset(end_lsn, wal_segment_size) == 0)
		segment_flushes++;
}

void
_PG_init(void)
{
	WalStorageProvider provider = {
		.api_version = WAL_STORAGE_API_VERSION,
		.write = test_write,
		.flush = test_flush
	};
	const char *mode = getenv("PG_TEST_WAL_STORAGE");

	if (mode && strcmp(mode, "version") == 0)
		provider.api_version++;
	if (mode && strcmp(mode, "missing") == 0)
		provider.flush = NULL;
	RegisterWalStorageProvider(&provider);
	if (mode && strcmp(mode, "duplicate") == 0)
		RegisterWalStorageProvider(&provider);
}

PG_FUNCTION_INFO_V1(test_wal_storage);
PG_FUNCTION_INFO_V1(test_wal_storage_skip);

/* Deliberately omit one delegation in this backend only. */
Datum
test_wal_storage_skip(PG_FUNCTION_ARGS)
{
	skip_write = PG_GETARG_BOOL(0);
	skip_flush = !skip_write;
	LogLogicalMessage("test", "b", 1, false, true);
	elog(ERROR, "missing delegation was not detected");
}

Datum
test_wal_storage(PG_FUNCTION_ARGS)
{
	static const char payload[XLOG_BLCKSZ] = {0};
	XLogRecPtr	lsn;
	uint64		old_writes;
	uint64		old_flushes;
	uint64		old_switches = segment_flushes;
	int			saved_flush_after = WalWriterFlushAfter;

	lsn = LogLogicalMessage("test", "a", 1, false, true);
	if (writes == 0 || flushes == 0 || last_write != lsn || last_flush != lsn)
		elog(ERROR, "missing partial-page WAL write or flush");
	RequestXLogSwitch(false);
	if (segment_flushes != old_switches + 1)
		elog(ERROR, "missing segment completion flush");

	/*
	 * Prime the backend's lastflush time. The next background write should
	 * leave a complete page written but unflushed. Force a barrier without
	 * inserting any further WAL.
	 */
	LogLogicalMessage("test", payload, sizeof(payload), false, false);
	XLogBackgroundFlush();
	old_writes = writes;
	old_flushes = flushes;
	LogLogicalMessage("test", payload, sizeof(payload), false, false);
	XLogBackgroundFlush();
	if (writes == old_writes || flushes != old_flushes)
		elog(ERROR, "expected a buffered WAL write without a flush");

	old_writes = writes;
	PG_TRY();
	{
		WalWriterFlushAfter = 0;
		XLogBackgroundFlush();
	}
	PG_FINALLY();
	{
		WalWriterFlushAfter = saved_flush_after;
	}
	PG_END_TRY();
	if (writes != old_writes || flushes != old_flushes + 1 ||
		last_flush != last_write)
		elog(ERROR, "missing flush-only WAL barrier");
	PG_RETURN_VOID();
}
