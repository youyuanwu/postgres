/*-------------------------------------------------------------------------
 *
 * walstorage.c
 *	  Registration of the cluster-wide primary WAL storage provider.
 *
 * src/backend/access/transam/walstorage.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/walstorage.h"
#include "access/xlog.h"
#include "access/xlog_internal.h"
#include "access/xlogreader.h"
#include "access/xlogrecovery.h"
#include "catalog/pg_control.h"
#include "common/controldata_utils.h"
#include "miscadmin.h"
#include "storage/fd.h"

static WalStorageProvider provider;
static const EndOfWalRecoveryInfo *finishing;
static const WalStorageRecovery *decision;

void
RegisterWalStorageProvider(const WalStorageProvider *callbacks)
{
	if (!process_shared_preload_libraries_in_progress)
		ereport(ERROR,
				(errmsg("WAL storage provider must be registered during shared_preload_libraries processing")));
	if (provider.write != NULL || WalStorageExternalActive())
		ereport(ERROR,
				(errmsg("a WAL storage provider is already registered")));
	if (callbacks == NULL || callbacks->api_version != WAL_STORAGE_API_VERSION)
		ereport(ERROR,
				(errmsg("incompatible WAL storage provider API version")));
	if (callbacks->init_process == NULL)
		ereport(ERROR,
				(errmsg("WAL storage provider requires an init_process callback")));
	if (callbacks->write == NULL || callbacks->flush == NULL)
		ereport(ERROR,
				(errmsg("WAL storage provider requires write and flush callbacks")));
	if (callbacks->read == NULL || callbacks->finish_recovery == NULL)
		ereport(ERROR,
				(errmsg("WAL storage provider requires read and finish_recovery callbacks")));

	provider = *callbacks;
}

const WalStorageProvider *
GetWalStorageProvider(void)
{
	return provider.write ? &provider : NULL;
}

/* v3 must delegate exactly once. The external contract has no native path. */
static const WalStorageWrite *pendingWrite;
static WalStorageWritePages writePages;
static WalStorageFlushPages flushPages;
static XLogRecPtr pendingFlush;
static TimeLineID pendingFlushTLI;

void
WalStorageNativeWrite(const WalStorageWrite *request)
{
	if (!pendingWrite || request != pendingWrite)
		elog(PANIC, "unexpected native WAL write delegation");
	writePages(request->tli, request->offset, request->pages, request->nbytes);
	pendingWrite = NULL;
}

void
WalStorageNativeFlush(TimeLineID tli, XLogRecPtr end_lsn)
{
	if (!pendingFlush || end_lsn != pendingFlush || tli != pendingFlushTLI)
		elog(PANIC, "unexpected native WAL flush delegation");
	flushPages(tli, end_lsn);
	pendingFlush = InvalidXLogRecPtr;
}

void
WalStorageWriteBatch(const WalStorageWrite *request, WalStorageWritePages native)
{
	if (WalStorageExternalActive())
	{
		WalStorageExternalWrite(request);
		return;
	}
	writePages = native;
	pendingWrite = request;
	provider.write(request);
	if (pendingWrite)
		elog(PANIC, "WAL storage provider did not delegate write");
}

void
WalStorageFlushBatch(TimeLineID tli, XLogRecPtr through, WalStorageFlushPages native)
{
	if (WalStorageExternalActive())
	{
		WalStorageExternalFlush(tli, through);
		return;
	}
	if (!provider.flush)
	{
		native(tli, through);
		return;
	}
	flushPages = native;
	pendingFlush = through;
	pendingFlushTLI = tli;
	provider.flush(tli, through);
	if (pendingFlush)
		elog(PANIC, "WAL storage provider did not delegate flush");
}

void
WalStorageFinishRecovery(const EndOfWalRecoveryInfo *info, TimeLineID tli,
						 XLogRecPtr insert_lsn)
{
	const WalStorageRecovery result = {
		.tli = tli,
		.record_end = info->endOfLog,
		.insert_lsn = insert_lsn,
		.aborted_record = info->abortedRecPtr,
		.missing_continuation = info->missingContrecPtr
	};

	finishing = info;
	decision = &result;
	if (WalStorageExternalActive())
		WalStorageExternalFinish(&result, info->lastRec, info->rejectedAt);
	else
		provider.finish_recovery(&result);
	decision = NULL;
	finishing = NULL;
}

typedef struct RecoverySnapshot
{
	XLogRecPtr	end;
	WalStorageBootstrapReader read;
} RecoverySnapshot;

/* An inaccessible byte inside the snapshot is never an end-of-WAL signal. */
static int
snapshot_read_page(XLogReaderState *reader, XLogRecPtr page, int required,
				   XLogRecPtr record, char *buf)
{
	RecoverySnapshot *snapshot = reader->private_data;
	int			len;

	if (page >= snapshot->end || snapshot->end - page < required)
		elog(FATAL, "missing required WAL in recovery snapshot");
	len = Min(XLOG_BLCKSZ, snapshot->end - page);
	memset(buf, 0, XLOG_BLCKSZ);
	if (snapshot->read(page, len, buf) != len ||
		((XLogPageHeader) buf)->xlp_tli != decision->tli)
		elog(FATAL, "invalid WAL recovery snapshot page");
	reader->seg.ws_tli = decision->tli;
	return len;
}

/*
 * Account for the rejected record from the fixed snapshot, not from the
 * decoder's error text or the zero-filled end of a native segment.  Never
 * allocate based on an unverified length.  If the record fits, even a CRC
 * failure on its last byte is corruption, not evidence for shortening WAL.
 */
static void
verify_fragment(XLogReaderState *reader, XLogRecPtr end, WalStorageEvidence *ev)
{
	XLogRecPtr	pos = decision->record_end;
	XLogRecPtr	missing = InvalidXLogRecPtr;
	XLogRecord	header = {0};
	uint32		copied = 0;

	if (finishing->rejectedAt != pos)
		elog(FATAL, "WAL recovery did not stop at the rejected record");
	while (pos < end)
	{
		uint32		offset = pos % XLOG_BLCKSZ;
		XLogRecPtr	page = pos - offset;
		XLogPageHeader hdr = (XLogPageHeader) reader->readBuf;
		int			size = XLogSegmentOffset(page, wal_segment_size) == 0 ?
			SizeOfXLogLongPHD : SizeOfXLogShortPHD;
		int			len;
		uint32		n;

		len = snapshot_read_page(reader, page, size, pos, reader->readBuf);
		if (XLogPageHeaderSize(hdr) != size ||
			!XLogReaderValidatePageHeader(reader, page, reader->readBuf))
			elog(FATAL, "invalid page in rejected WAL record");
		if (offset == 0)
		{
			if (hdr->xlp_info & XLP_FIRST_IS_OVERWRITE_CONTRECORD ||
				!!(hdr->xlp_info & XLP_FIRST_IS_CONTRECORD) != (copied != 0) ||
				hdr->xlp_rem_len != (copied ? header.xl_tot_len - copied : 0))
				elog(FATAL, "invalid continuation in rejected WAL record");
			offset = size;
			pos += size;
		}
		if (!copied)
			ev->record_start = pos;
		n = len - offset;
		if (copied < SizeOfXLogRecord)
			memcpy((char *) &header + copied, reader->readBuf + offset,
				   Min(n, SizeOfXLogRecord - copied));
		copied += n;
		pos += n;
		if (copied >= sizeof(header.xl_tot_len))
		{
			if (header.xl_tot_len < SizeOfXLogRecord ||
				header.xl_tot_len > XLogRecordMaxSize ||
				header.xl_tot_len <= copied)
				elog(FATAL, "rejected WAL record is not an incomplete tail");
			ev->total_len = header.xl_tot_len;
		}
		if (pos % XLOG_BLCKSZ == 0)
			missing = pos;
	}
	if (!copied ||
		(copied > offsetof(XLogRecord, xl_prev) &&
		 memcmp(&header.xl_prev, &ev->previous_record,
				Min(sizeof(XLogRecPtr), copied - offsetof(XLogRecord, xl_prev))) != 0) ||
		(copied > offsetof(XLogRecord, xl_rmid) && !RmgrIdIsValid(header.xl_rmid)))
		elog(FATAL, "invalid rejected WAL record header");
	if (decision->missing_continuation != missing ||
		decision->aborted_record != (missing ? ev->record_start : InvalidXLogRecPtr) ||
		decision->insert_lsn != (missing ? missing : decision->record_end))
		elog(FATAL, "WAL recovery insertion point does not match the missing continuation");
	ev->stop = WAL_STORAGE_INCOMPLETE;
	ev->first_unavailable = end;
}

/*
 * Check startup's decision against a provider-supplied, integrity-checked
 * snapshot.  This independent reader cannot steer redo or change insertion.
 */
void
WalStorageValidateRecovery(XLogRecPtr durable_end, WalStorageBootstrapReader read_page,
						   WalStorageEvidence *evidence)
{
	RecoverySnapshot snapshot = {durable_end, read_page};
	XLogReaderState *reader;
	WalStorageEvidence ev = {0};
	char	   *error = NULL;

	if (!AmStartupProcess() || !finishing || !read_page || !evidence ||
		decision->tli != finishing->lastRecTLI ||
		durable_end < decision->insert_lsn || durable_end < decision->record_end)
		elog(FATAL, "invalid WAL recovery snapshot boundary");
	ev.previous_record = finishing->lastRec;
	reader = XLogReaderAllocate(wal_segment_size, NULL,
								XL_ROUTINE(.page_read = snapshot_read_page), &snapshot);
	if (!reader)
		elog(FATAL, "could not allocate WAL recovery snapshot reader");
	reader->system_identifier = GetSystemIdentifier();
	XLogBeginRead(reader, ev.previous_record);
	if (!XLogReadRecord(reader, &error) || reader->ReadRecPtr != ev.previous_record ||
		reader->EndRecPtr != decision->record_end ||
		reader->record->header.xl_crc != finishing->lastRecCRC ||
		(finishing->lastPage &&
		 memcmp(reader->readBuf, finishing->lastPage,
				decision->record_end % XLOG_BLCKSZ) != 0))
		elog(FATAL, "WAL recovery snapshot does not match the last complete record");

	if (durable_end > decision->record_end)
		verify_fragment(reader, durable_end, &ev);
	else if (decision->aborted_record || decision->missing_continuation ||
			 decision->insert_lsn != durable_end)
		elog(FATAL, "inconsistent complete WAL recovery boundary");
	else
		ev.stop = WAL_STORAGE_COMPLETE;
	XLogReaderFree(reader);
	*evidence = ev;
}

/*
 * There is no backend, replay state or flush pointer yet.  Read only the
 * shutdown checkpoint segment and, if needed, its continuation segment.
 */
static int
bootstrap_read_page(XLogReaderState *reader, XLogRecPtr page, int required,
					XLogRecPtr record, char *buf)
{
	XLogRecPtr	checkpoint = *((XLogRecPtr *) reader->private_data);
	XLogSegNo	segno;
	char		path[MAXPGPATH];
	int			fd;
	int			nread;

	if (page > checkpoint + XLOG_BLCKSZ)
		return -1;
	XLByteToSeg(page, segno, wal_segment_size);
	reader->seg.ws_tli = 1;
	XLogFilePath(path, 1, segno, wal_segment_size);
	fd = BasicOpenFile(path, O_RDONLY | PG_BINARY);
	if (fd < 0)
		ereport(FATAL, (errcode_for_file_access(),
						errmsg("could not open bootstrap WAL file \"%s\": %m", path)));
	nread = pg_pread(fd, buf, XLOG_BLCKSZ, XLogSegmentOffset(page, wal_segment_size));
	if (close(fd) != 0 || nread != XLOG_BLCKSZ)
		ereport(FATAL, (errmsg("could not read bootstrap WAL page in \"%s\"", path)));
	if (((XLogPageHeader) buf)->xlp_tli != 1)
		ereport(FATAL, (errmsg("unexpected timeline in bootstrap WAL")));
	return nread;
}

/* Called only by the postmaster before it launches any WAL users. */
XLogRecPtr
WalStorageBootstrapEnd(XLogRecPtr *checkpoint)
{
	ControlFileData *control;
	XLogReaderState *reader;
	XLogRecord *record;
	XLogRecPtr	start;
	XLogRecPtr	end;
	char	   *error = NULL;
	bool		crc_ok;

	if (IsUnderPostmaster || !IsPostmasterEnvironment)
		elog(FATAL, "bootstrap validation requires the postmaster");
	control = get_controlfile(DataDir, &crc_ok);
	if (!crc_ok || control->system_identifier != GetSystemIdentifier() ||
		control->state != DB_SHUTDOWNED ||
		control->checkPointCopy.ThisTimeLineID != 1 ||
		control->checkPointCopy.PrevTimeLineID != 1 ||
		control->checkPointCopy.redo != control->checkPoint ||
		!XRecOffIsValid(control->checkPoint) ||
		control->checkPoint < wal_segment_size ||
		control->checkPoint > PG_UINT64_MAX - XLOG_BLCKSZ ||
		control->minRecoveryPoint || control->backupStartPoint ||
		control->backupEndPoint || control->backupEndRequired)
		ereport(FATAL, (errmsg("bootstrap requires a clean primary shutdown checkpoint")));

	*checkpoint = control->checkPoint;
	start = *checkpoint - XLogSegmentOffset(*checkpoint, wal_segment_size);
	reader = XLogReaderAllocate(wal_segment_size, NULL,
								XL_ROUTINE(.page_read = bootstrap_read_page),
								checkpoint);
	if (!reader)
		ereport(FATAL, (errmsg("could not allocate bootstrap WAL reader")));
	reader->system_identifier = control->system_identifier;

	/* A recycled predecessor may no longer contain the first continuation. */
	if (XLogFindNextRecord(reader, start, &error) == InvalidXLogRecPtr)
		ereport(FATAL, (errmsg("invalid bootstrap WAL: %s",
							   error ? error : "no complete record")));
	do
	{
		record = XLogReadRecord(reader, &error);
		if (!record)
			ereport(FATAL, (errmsg("invalid bootstrap WAL: %s",
								   error ? error : "missing shutdown checkpoint")));
	} while (reader->ReadRecPtr < *checkpoint);

	if (reader->ReadRecPtr != *checkpoint ||
		record->xl_rmid != RM_XLOG_ID ||
		(record->xl_info & ~XLR_INFO_MASK) != XLOG_CHECKPOINT_SHUTDOWN ||
		record->xl_tot_len != SizeOfXLogRecord + SizeOfXLogRecordDataHeaderShort + sizeof(CheckPoint) ||
		XLogRecGetDataLen(reader) != sizeof(CheckPoint) ||
		memcmp(XLogRecGetData(reader), &control->checkPointCopy, sizeof(CheckPoint)) != 0)
		ereport(FATAL, (errmsg("bootstrap WAL does not match shutdown checkpoint")));
	end = reader->EndRecPtr;
	XLogReaderFree(reader);
	pfree(control);
	return end;
}
