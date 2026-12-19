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
#include "catalog/pg_control.h"
#include "common/controldata_utils.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "postmaster/walwriter.h"
#include "replication/message.h"

PG_MODULE_MAGIC;

static uint64 writes;
static uint64 flushes;
static uint64 segment_flushes;
static uint64 checkpoint_reads;
static XLogRecPtr last_write;
static XLogRecPtr last_flush;
static bool skip_write;
static bool skip_flush;
static bool skip_read;
static bool double_read;
static bool initialized;

static int
test_short_bootstrap(XLogRecPtr page_lsn, int len, char *page)
{
	/* A short read must fail even when a valid native segment is available. */
	((XLogPageHeader) page)->xlp_tli = 1;
	return len - 1;
}

static void
test_init_process(void)
{
	const char *mode = getenv("PG_TEST_WAL_STORAGE");

	if (initialized)
		elog(FATAL, "WAL storage process initialized twice");
	initialized = true;
	if (AmStartupProcess() && mode &&
		(strcmp(mode, "bootstrap_short") == 0 ||
		 strcmp(mode, "bootstrap_wrong") == 0))
	{
		bool		crc_ok;
		ControlFileData *control = get_controlfile(DataDir, &crc_ok);
		XLogRecPtr	checkpoint = control->checkPoint;

		if (!crc_ok)
			elog(FATAL, "invalid test control file");
		pfree(control);
		if (strcmp(mode, "bootstrap_wrong") == 0)
			checkpoint += XLOG_BLCKSZ;
		WalStorageUseBootstrapReader(checkpoint, checkpoint + XLOG_BLCKSZ,
									 test_short_bootstrap);
	}
}

static void
test_write(const WalStorageWrite *request)
{
	XLogRecPtr	page_start;

	if (!initialized)
		elog(PANIC, "WAL write before process initialization");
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

static void
test_read(const WalStorageRead *request)
{
	int			nread;

	if (!initialized)
		elog(FATAL, "WAL read before process initialization");
	if (skip_read)
		return;
	if (request->tli == 0 || request->page_lsn % XLOG_BLCKSZ != 0 ||
		request->required <= 0 || request->required > XLOG_BLCKSZ)
		elog(FATAL, "invalid WAL storage read request");
	nread = WalStorageNativeRead(request);
	if (double_read)
		WalStorageNativeRead(request);
	if (nread == XLOG_BLCKSZ && request->fetching_checkpoint)
		checkpoint_reads++;
}

static void
test_finish_recovery(const WalStorageRecovery *result)
{
	if (checkpoint_reads == 0 || result->tli == 0 ||
		XLogRecPtrIsInvalid(result->record_end) ||
		result->insert_lsn != (XLogRecPtrIsValid(result->missing_continuation)
							   ? result->missing_continuation : result->record_end))
		elog(FATAL, "invalid WAL storage recovery result");
	elog(LOG, "test_wal_storage: recovered through %X/%08X",
		 LSN_FORMAT_ARGS(result->record_end));
}

void
_PG_init(void)
{
	WalStorageProvider provider = {
		.api_version = WAL_STORAGE_API_VERSION,
		.init_process = test_init_process,
		.write = test_write,
		.flush = test_flush,
		.read = test_read,
		.finish_recovery = test_finish_recovery
	};
	const char *mode = getenv("PG_TEST_WAL_STORAGE");

	if (mode && strcmp(mode, "version") == 0)
		provider.api_version++;
	if (mode && strcmp(mode, "missing_init") == 0)
		provider.init_process = NULL;
	if (mode && strcmp(mode, "missing") == 0)
		provider.flush = NULL;
	if (mode && strcmp(mode, "missing_read") == 0)
		provider.read = NULL;
	if (mode && strcmp(mode, "missing_finish") == 0)
		provider.finish_recovery = NULL;
	skip_read = mode && strcmp(mode, "skip_read") == 0;
	double_read = mode && strcmp(mode, "double_read") == 0;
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
