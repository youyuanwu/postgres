/*-------------------------------------------------------------------------
 *
 * walstorage.h
 *	  Experimental primary WAL storage provider interface.
 *
 * src/include/access/walstorage.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef WALSTORAGE_H
#define WALSTORAGE_H

#ifdef USE_WAL_STORAGE_MANAGER

#include "access/xlogdefs.h"

#define WAL_STORAGE_API_VERSION 3

/*
 * One contiguous batch within a segment.  Native I/O writes whole pages,
 * but only [start_lsn, end_lsn) is new, stable WAL.  Never retain the
 * buffer or inspect the unfinished suffix of a partially filled page.
 */
typedef struct WalStorageWrite
{
	TimeLineID	tli;
	XLogSegNo	segno;
	uint32		offset;
	const char *pages;
	Size		nbytes;
	XLogRecPtr	start_lsn;
	XLogRecPtr	end_lsn;
} WalStorageWrite;

/*
 * A local WAL page requested by the startup process.  Only inspect page
 * bytes returned by WalStorageNativeRead(), never retain the buffer.
 */
typedef struct WalStorageRead
{
	TimeLineID	tli;
	XLogRecPtr	page_lsn;
	int			required;
	bool		fetching_checkpoint;
	const char *page;
} WalStorageRead;

/*
 * Startup's decision before it enables insertion.  An incomplete continuation
 * can make insert_lsn differ from the last complete record's end.  Neither
 * value establishes an external store's durable end.
 */
typedef struct WalStorageRecovery
{
	TimeLineID	tli;
	XLogRecPtr	record_end;
	XLogRecPtr	insert_lsn;
	XLogRecPtr	aborted_record;
	XLogRecPtr	missing_continuation;
} WalStorageRecovery;

/*
 * Init_process runs once in BaseInit, before WAL use, not in the postmaster.
 * Write and flush run in a critical section under WALWriteLock.  A flush
 * can cover writes by another process.  Read and finish_recovery run only
 * during primary startup, outside archive/standby recovery.  All I/O must
 * delegate exactly once with the original arguments.  The finish callback
 * is notification only, not permission to truncate WAL.
 */
typedef struct WalStorageProvider
{
	uint32		api_version;
	void		(*init_process) (void);
	void		(*write) (const WalStorageWrite *request);
	void		(*flush) (TimeLineID tli, XLogRecPtr end_lsn);
	void		(*read) (const WalStorageRead *request);
	void		(*finish_recovery) (const WalStorageRecovery *result);
} WalStorageProvider;

extern void RegisterWalStorageProvider(const WalStorageProvider *provider);
extern const WalStorageProvider *GetWalStorageProvider(void);

/* Separate from v3: this contract never delegates a read to a local file. */
#define WAL_STORAGE_RECOVERY_API_VERSION 2

typedef struct WalStorageSnapshot
{
	uint64		id;
	uint64		system_id;
	XLogRecPtr	first;
	XLogRecPtr	limit;
	XLogRecPtr	through;
} WalStorageSnapshot;

typedef struct WalStorageRecoveryProvider
{
	uint32		api_version;
	bool		require_binding;
	bool		(*startup) (WalStorageSnapshot *snapshot);
	/* One full page and one coverage bit per byte, least significant first. */
	int			(*read_page) (XLogRecPtr page, char *data, unsigned char *coverage);
	bool		(*resume) (uint64 snapshot_id, const WalStorageRecovery *result);
} WalStorageRecoveryProvider;

struct ControlFileData;
struct XLogReaderState;
extern void RegisterWalStorageRecoveryProvider(const WalStorageRecoveryProvider *callbacks);
extern bool WalStorageExternalActive(void);
extern void WalStorageRequireLocal(void);
extern void WalStorageRequireActiveGuard(const struct ControlFileData *control);
extern void WalStorageExternalStart(const struct ControlFileData *control);
extern int	WalStorageExternalRead(struct XLogReaderState *reader, XLogRecPtr page,
								   int required, TimeLineID tli, char *buf);
extern void WalStorageExternalRecord(struct XLogReaderState *reader, bool checkpoint);
extern void WalStorageExternalFinish(const WalStorageRecovery *result,
									 XLogRecPtr last, XLogRecPtr rejected);

/* A separate preload registration keeps recovery-only providers read-only. */
#define WAL_STORAGE_WRITER_API_VERSION 2

typedef struct WalStorageWriter
{
	uint32		api_version;
	void		(*init_process) (void);
	/* Only the first stable bytes of pages may be read. Return that count. */
	Size		(*write) (const WalStorageWrite *request, Size stable);
	XLogRecPtr	(*flush) (TimeLineID tli, XLogRecPtr through);
	/* Return the retained lower bound, zero on failure. Only checkpointer removes. */
	XLogSegNo	(*oldest) (TimeLineID tli);
	XLogSegNo	(*remove) (TimeLineID tli, XLogSegNo segno);
} WalStorageWriter;

extern void RegisterWalStorageWriter(const WalStorageWriter *callbacks);
extern void WalStorageInitProcess(void);
extern void WalStorageExternalWrite(const WalStorageWrite *request);
extern void WalStorageExternalFlush(TimeLineID tli, XLogRecPtr through);
extern XLogSegNo WalStorageExternalOldest(TimeLineID tli);
extern void WalStorageExternalRemove(TimeLineID tli, XLogSegNo last,
									 void (*removed) (char *filename));

typedef void (*WalStorageWritePages) (TimeLineID, uint32, const char *, Size);
typedef void (*WalStorageFlushPages) (TimeLineID, XLogRecPtr);
extern void WalStorageWriteBatch(const WalStorageWrite *request, WalStorageWritePages native);
extern void WalStorageFlushBatch(TimeLineID tli, XLogRecPtr through, WalStorageFlushPages native);

extern TimeLineID WalStorageCheckpointTimeLine(void);
extern XLogRecPtr WalStorageBootstrapEnd(XLogRecPtr *checkpoint);

/*
 * Optional, startup-process-only source for a freshly verified shutdown
 * checkpoint.  Supply exactly the requested bytes or fail; never delegate
 * these reads to WalStorageNativeRead().  This does not enable external redo.
 */
typedef int (*WalStorageBootstrapReader) (XLogRecPtr page_lsn, int len, char *page);
extern void WalStorageUseBootstrapReader(XLogRecPtr checkpoint, XLogRecPtr end,
										 WalStorageBootstrapReader reader);

/* Optional, inside finish_recovery only.  Never infer EOF from native I/O. */
typedef enum WalStorageStop
{
	WAL_STORAGE_COMPLETE = 1,
	WAL_STORAGE_INCOMPLETE
} WalStorageStop;

typedef struct WalStorageEvidence
{
	WalStorageStop stop;
	XLogRecPtr	previous_record;
	XLogRecPtr	record_start;
	XLogRecPtr	first_unavailable;
	uint32		total_len;		/* zero if xl_tot_len itself is incomplete */
} WalStorageEvidence;

extern void WalStorageValidateRecovery(XLogRecPtr durable_end,
									   WalStorageBootstrapReader reader,
									   WalStorageEvidence *evidence);
extern void WalStorageNativeWrite(const WalStorageWrite *request);
extern void WalStorageNativeFlush(TimeLineID tli, XLogRecPtr end_lsn);
extern int	WalStorageNativeRead(const WalStorageRead *request);

#else
#define WalStorageRequireLocal() ((void) 0)
#endif							/* USE_WAL_STORAGE_MANAGER */
#endif							/* WALSTORAGE_H */
