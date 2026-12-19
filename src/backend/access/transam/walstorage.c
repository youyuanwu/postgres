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
#include "catalog/pg_control.h"
#include "common/controldata_utils.h"
#include "miscadmin.h"
#include "storage/fd.h"

static WalStorageProvider provider;

void
RegisterWalStorageProvider(const WalStorageProvider *callbacks)
{
	if (!process_shared_preload_libraries_in_progress)
		ereport(ERROR,
				(errmsg("WAL storage provider must be registered during shared_preload_libraries processing")));
	if (provider.write != NULL)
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
