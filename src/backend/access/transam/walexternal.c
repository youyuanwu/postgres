/*-------------------------------------------------------------------------
 * walexternal.c
 *	  Descriptor-free primary recovery from one immutable segment snapshot.
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/walstorage.h"
#include "access/xlog.h"
#include "access/xlog_internal.h"
#include "access/xlogreader.h"
#include "catalog/pg_control.h"
#include "common/walguard.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "storage/fd.h"
#include "utils/memutils.h"
#include "utils/wait_event.h"

typedef struct SegmentExtent
{
	XLogRecPtr	written;
	XLogRecPtr	nonzero;
} SegmentExtent;

static WalStorageRecoveryProvider external;
static WalStorageWriter writer;
static bool writerReady;
static WalStorageSnapshot snapshot;
static SegmentExtent *extents;
static XLogRecPtr scanStart;
static XLogRecPtr checkpoint;
static CheckPoint checkpointCopy;
static bool cleanShutdown;
static bool sawCheckpoint;
static bool lastWasSwitch;

void
RegisterWalStorageRecoveryProvider(const WalStorageRecoveryProvider *callbacks)
{
	/* The postmaster reconciles ownership during shared memory setup. */
	if (!process_shared_preload_libraries_in_progress ||
		wal_storage_provider != WAL_STORAGE_PG_WSPD ||
		GetWalStorageProvider() || WalStorageExternalActive())
		elog(FATAL, "invalid external WAL recovery provider registration");
	if (!callbacks || callbacks->api_version != WAL_STORAGE_RECOVERY_API_VERSION ||
		!callbacks->startup || !callbacks->read_page || !callbacks->resume)
		elog(FATAL, "incompatible external WAL recovery provider");
	external = *callbacks;
}

bool
WalStorageExternalActive(void)
{
	return external.startup != NULL;
}

/* Startup's IPC reader and the native import reader do not use WALRead. */
void
WalStorageRequireLocal(void)
{
	if (WalStorageExternalActive())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("local WAL segment access is not supported with external WAL storage")));
}

void
RegisterWalStorageWriter(const WalStorageWriter *callbacks)
{
	if (!process_shared_preload_libraries_in_progress ||
		(!external.require_binding &&
		 (wal_storage_file_exists(".", WAL_GUARD_FILE) ||
		  wal_storage_file_exists(".", WAL_BINDING_FILE))) ||
		!WalStorageExternalActive() || writer.init_process)
		elog(FATAL, "invalid external WAL writer registration");
	if (!callbacks || callbacks->api_version != WAL_STORAGE_WRITER_API_VERSION ||
		!callbacks->init_process || !callbacks->write || !callbacks->flush ||
		!callbacks->oldest || !callbacks->remove)
		elog(FATAL, "incompatible external WAL writer");
	writer = *callbacks;
}

void
WalStorageInitProcess(void)
{
	if (writer.init_process)
	{
		writer.init_process();
		writerReady = true;
	}
	else if (GetWalStorageProvider())
		GetWalStorageProvider()->init_process();
}

void
WalStorageExternalWrite(const WalStorageWrite *request)
{
	XLogRecPtr	base;
	Size		stable;
	instr_time	start;

	Assert(CritSectionCount > 0);
	if (!writerReady || !enableFsync || request->tli != 1 ||
		request->offset % XLOG_BLCKSZ || request->nbytes % XLOG_BLCKSZ ||
		request->offset >= wal_segment_size ||
		request->nbytes > wal_segment_size - request->offset ||
		request->segno != request->start_lsn / wal_segment_size)
		elog(PANIC, "invalid external WAL batch or writer state");
	base = request->segno * wal_segment_size + request->offset;
	if (base > request->start_lsn || request->start_lsn >= request->end_lsn ||
		request->end_lsn - base > request->nbytes ||
		request->nbytes - (request->end_lsn - base) >= XLOG_BLCKSZ)
		elog(PANIC, "invalid external WAL batch bounds");
	stable = request->end_lsn - base;

	start = pgstat_prepare_io_time(track_wal_io_timing);
	pgstat_report_wait_start(WAIT_EVENT_WAL_WRITE);
	if (writer.write(request, stable) != stable)
		elog(PANIC, "external WAL write failed at %X/%08X, length %zu",
			 LSN_FORMAT_ARGS(base), stable);
	pgstat_report_wait_end();
	pgstat_count_io_op_time(IOOBJECT_WAL, IOCONTEXT_NORMAL, IOOP_WRITE,
							start, 1, request->nbytes);
}

void
WalStorageExternalFlush(TimeLineID tli, XLogRecPtr through)
{
	instr_time	start;

	Assert(CritSectionCount > 0);
	if (!writerReady || !enableFsync || tli != 1 || !through)
		elog(PANIC, "invalid external WAL barrier or writer state");
	start = pgstat_prepare_io_time(track_wal_io_timing);
	pgstat_report_wait_start(WAIT_EVENT_WAL_SYNC);
	if (writer.flush(tli, through) != through)
		elog(PANIC, "external WAL flush failed through %X/%08X",
			 LSN_FORMAT_ARGS(through));
	pgstat_report_wait_end();
	pgstat_count_io_op_time(IOOBJECT_WAL, IOCONTEXT_NORMAL, IOOP_FSYNC,
							start, 1, 0);
}

XLogSegNo
WalStorageExternalOldest(TimeLineID tli)
{
	XLogSegNo	oldest;

	if (!writerReady || AmStartupProcess() || tli != 1)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("external WAL inventory requires a live timeline 1 writer")));
	oldest = writer.oldest(tli);
	if (!oldest || oldest >= UINT64_MAX / wal_segment_size)
		elog(PANIC, "invalid external WAL retention bound");
	return oldest;
}

/* Only a completed checkpoint, never a restartpoint, supplies this cutoff. */
void
WalStorageExternalRemove(TimeLineID tli, XLogSegNo last,
						 void (*removed) (char *filename))
{
	XLogSegNo	oldest;

	if (!writerReady || !AmCheckpointerProcess() || tli != 1 ||
		last >= UINT64_MAX / wal_segment_size)
		elog(PANIC, "invalid external WAL removal request");
	oldest = WalStorageExternalOldest(tli);
	while (oldest <= last)
	{
		XLogSegNo	next = writer.remove(tli, oldest);
		char		filename[MAXFNAMELEN];

		if (next == oldest)
			break;				/* Busy: recompute at the next checkpoint. */
		if (next != oldest + 1)
			elog(PANIC, "external WAL removal failed for segment " UINT64_FORMAT,
				 oldest);
		XLogFileName(filename, tli, oldest, wal_segment_size);
		removed(filename);
		CheckpointStats.ckpt_segs_removed++;
		oldest = next;
	}
}

static SegmentExtent *
extent(XLogRecPtr pos)
{
	if (pos < scanStart || pos >= snapshot.limit)
		elog(FATAL, "WAL position outside external recovery snapshot");
	return &extents[(pos - scanStart) / wal_segment_size];
}

/* The provider always reads a whole file page, never a manufactured EOF. */
static int
fetch_page(XLogRecPtr page, char *buf)
{
	unsigned char coverage[XLOG_BLCKSZ / 8] = {0};
	instr_time	start = pgstat_prepare_io_time(track_wal_io_timing);
	int			len = 0;

	if (page % XLOG_BLCKSZ || page < scanStart || page >= snapshot.limit ||
		external.read_page(page, buf, coverage) != XLOG_BLCKSZ)
		elog(FATAL, "invalid external WAL page at %X/%08X", LSN_FORMAT_ARGS(page));
	pgstat_count_io_op_time(IOOBJECT_WAL, IOCONTEXT_NORMAL, IOOP_READ,
							start, 1, XLOG_BLCKSZ);
	for (int i = 0; i < XLOG_BLCKSZ; i++)
	{
		if (coverage[i / 8] & (1 << (i % 8)))
		{
			if (i != len)
				elog(FATAL, "gap in external WAL page coverage");
			len++;
		}
		else if (buf[i] != 0)
			elog(FATAL, "nonzero uninitialized external WAL byte");
	}
	return len;
}

void
WalStorageExternalStart(const ControlFileData *control)
{
	DIR		   *dir;
	struct dirent *entry;
	char	   *buf;
	uint64		count;

	if (external.require_binding)
		WalStorageRequireActiveGuard(control);
	else if (wal_storage_file_exists(".", WAL_GUARD_FILE) ||
			 wal_storage_file_exists(".", WAL_BINDING_FILE))
		elog(FATAL, "unbound WAL recovery provider cannot use external metadata");
	if (!AmStartupProcess() || snapshot.id ||
		control->checkPointCopy.PrevTimeLineID != 1 ||
		control->minRecoveryPoint || control->backupStartPoint ||
		control->backupEndPoint || control->backupEndRequired ||
		(control->state != DB_SHUTDOWNED && control->state != DB_IN_PRODUCTION &&
		 control->state != DB_IN_CRASH_RECOVERY && control->state != DB_SHUTDOWNING))
		elog(FATAL, "unsupported external WAL recovery state");
	dir = AllocateDir(XLOGDIR);
	while ((entry = ReadDir(dir, XLOGDIR)) != NULL)
	{
		const char *name = entry->d_name;

		if (IsXLogFileName(name) || IsPartialXLogFileName(name) ||
			strncmp(name, "xlogtemp.", 9) == 0)
			elog(FATAL, "unexpected local WAL file \"%s\" during external recovery", name);
	}
	FreeDir(dir);

	checkpoint = control->checkPoint;
	checkpointCopy = control->checkPointCopy;
	cleanShutdown = control->state == DB_SHUTDOWNED;
	if (!external.startup(&snapshot) || !snapshot.id ||
		snapshot.system_id != control->system_identifier ||
		snapshot.first == 0 || snapshot.first % wal_segment_size ||
		snapshot.limit % wal_segment_size ||
		snapshot.first > checkpointCopy.redo || checkpointCopy.redo > checkpoint ||
		!XRecOffIsValid(checkpointCopy.redo) || !XRecOffIsValid(checkpoint) ||
		checkpoint >= snapshot.through || snapshot.through > snapshot.limit)
		elog(FATAL, "invalid external WAL snapshot or checkpoint bounds");

	/*
	 * Index coverage, not byte values or the flush receipt. PostgreSQL writes
	 * page prefixes. Only a validated switch can skip a segment's unused end.
	 * Keep a single pair of offsets per segment, not a second WAL cache.
	 */
	scanStart = checkpointCopy.redo - XLogSegmentOffset(checkpointCopy.redo, wal_segment_size);
	count = (snapshot.limit - scanStart) / wal_segment_size;
	if (count > MaxAllocSize / sizeof(SegmentExtent))
		elog(FATAL, "external WAL recovery inventory too large");
	extents = palloc0_array(SegmentExtent, count);
	buf = palloc(XLOG_BLCKSZ);
	for (XLogRecPtr page = scanStart; page < snapshot.limit; page += XLOG_BLCKSZ)
	{
		SegmentExtent *seg = extent(page);
		int			len = fetch_page(page, buf);

		if (XLogSegmentOffset(page, wal_segment_size) == 0)
		{
			if (len < SizeOfXLogLongPHD)
				elog(FATAL, "missing external WAL segment header");
			seg->written = page;
		}
		if (len)
		{
			if (seg->written != page)
				elog(FATAL, "gap before later external WAL");
			seg->written += len;
			while (len > 0 && buf[len - 1] == 0)
				len--;
			if (len)
				seg->nonzero = page + len;
		}
	}
	pfree(buf);
}

/*
 * Require actual supplied bytes for a record, even if an initialized zero
 * would happen to satisfy its CRC. Switch padding is checked separately.
 */
static void
require_coverage(XLogRecPtr from, XLogRecPtr end)
{
	if (from >= end || end > snapshot.limit)
		elog(FATAL, "invalid external WAL record bounds");
	while (from < end)
	{
		XLogRecPtr	next = from - XLogSegmentOffset(from, wal_segment_size) + wal_segment_size;

		if (extent(from)->written < Min(next, end))
			elog(FATAL, "external WAL record crosses unwritten space");
		from = next;
	}
}

static int
read_snapshot(XLogRecPtr page, int len, char *buf)
{
	XLogRecPtr	written = extent(page)->written;
	int			available = fetch_page(page, buf);

	/* The final switch re-read can include already verified zero padding. */
	if (written < page || available != Min(written - page, XLOG_BLCKSZ) ||
		(available < len && !lastWasSwitch) || ((XLogPageHeader) buf)->xlp_tli != 1)
		elog(FATAL, "external WAL snapshot changed during recovery");
	return len;
}

int
WalStorageExternalRead(XLogReaderState *reader, XLogRecPtr page,
					   int required, TimeLineID tli, char *buf)
{
	XLogRecPtr	written;

	if (reader->nonblocking)
		return XLREAD_WOULDBLOCK;
	if (tli != 1 || reader->seg.ws_file >= 0 || !extents)
		elog(FATAL, "invalid external WAL recovery reader");
	if (page == snapshot.limit)
		return XLREAD_FAIL;
	written = extent(page)->written;
	if (page >= written || written - page < required)
		return XLREAD_FAIL;
	reader->seg.ws_tli = 1;
	return read_snapshot(page, Min(written - page, XLOG_BLCKSZ), buf);
}

void
WalStorageExternalRecord(XLogReaderState *reader, bool fetching_checkpoint)
{
	XLogRecord *record = &reader->record->header;
	XLogRecPtr	start = reader->ReadRecPtr;
	XLogRecPtr	end = reader->EndRecPtr;
	uint8		info = record->xl_info & ~XLR_INFO_MASK;

	lastWasSwitch = record->xl_rmid == RM_XLOG_ID && info == XLOG_SWITCH;
	if (lastWasSwitch)
	{
		XLogRecPtr	physical = start + SizeOfXLogRecord;

		if (start % XLOG_BLCKSZ + SizeOfXLogRecord > XLOG_BLCKSZ)
			physical += XLogSegmentOffset(physical, wal_segment_size) < SizeOfXLogRecord ?
				SizeOfXLogLongPHD : SizeOfXLogShortPHD;
		require_coverage(start, physical);
		if (record->xl_tot_len != SizeOfXLogRecord || end < physical ||
			end > snapshot.limit || end - physical >= wal_segment_size ||
			extent(end - 1)->nonzero > physical)
			elog(FATAL, "invalid external WAL segment switch padding");
	}
	else
		require_coverage(start, end);

	if (fetching_checkpoint || start == checkpoint)
	{
		if (start != checkpoint || record->xl_rmid != RM_XLOG_ID ||
			(info != XLOG_CHECKPOINT_ONLINE && info != XLOG_CHECKPOINT_SHUTDOWN) ||
			(cleanShutdown && info != XLOG_CHECKPOINT_SHUTDOWN) ||
			end > snapshot.through || XLogRecGetDataLen(reader) != sizeof(CheckPoint) ||
			memcmp(XLogRecGetData(reader), &checkpointCopy, sizeof(CheckPoint)) != 0)
			elog(FATAL, "external WAL checkpoint does not match pg_control");
		if (!fetching_checkpoint)
			sawCheckpoint = true;
	}
}

void
WalStorageExternalFinish(const WalStorageRecovery *result, XLogRecPtr last,
						 XLogRecPtr rejected)
{
	XLogRecPtr	end = extent(snapshot.limit - 1)->written;
	WalStorageEvidence evidence;

	if (result->tli != 1 || last < checkpoint ||
		(checkpointCopy.redo < checkpoint && !sawCheckpoint) ||
		(!cleanShutdown && rejected != result->record_end) ||
		(cleanShutdown && (last != checkpoint || end != result->record_end)) ||
		(end < result->record_end && !lastWasSwitch) ||
		snapshot.through > Max(end, result->record_end))
		elog(FATAL, "inconsistent external WAL recovery boundary");
	if (end > result->record_end)
		require_coverage(result->record_end, end);
	/* A switch advances the logical end without manufacturing WAL bytes. */
	WalStorageValidateRecovery(Max(end, result->record_end), read_snapshot, &evidence);
	if (!external.resume(snapshot.id, result))
		elog(FATAL, "external WAL recovery handoff failed");

	if (!writerReady)
		elog(FATAL, "external WAL recovery complete at %X/%08X; live writes are disabled",
			 LSN_FORMAT_ARGS(result->insert_lsn));
	pfree(extents);
	extents = NULL;
}
